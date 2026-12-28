// Keeps the busiest threads of the process on dedicated big cores.
//
// Six threads carry the frame (guest render thread, recorder, command worker,
// and three lighter ones) and the scheduler moves them freely: the guest
// render thread was seen on a little core while the prime core idled, and the
// recorder spent ~30% of each frame off-CPU. Every two seconds this ranks the
// process's threads by CPU time over the last interval, gives the top ones a
// big core each (fastest first) and confines every other thread to the
// remaining cores. Threads are re-ranked continuously, so roles that move
// between threads (loading, cutscenes) follow.
//
// Audio threads (ours at nice -16, AAudio's realtime callback) are never
// confined: on the leftover cores they compete with streaming and loading,
// and the little cores alone cannot decode XMA through a load spike.
#include <dirent.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <vector>

#include <android/log.h>

#include <rex/cvar.h>

REXCVAR_DEFINE_UINT32(gta4_thread_pinning, 6, "GTA IV/Performance",
                      "Pin the N busiest threads to big cores (pooled on homogeneous 4+ big-core "
                      "SoCs, 1-to-1 on asymmetric SoCs) and keep others on little cores (0 = off)")
    .range(0, 6);

namespace {

struct ThreadStat {
  uint64_t ticks = 0;
  bool audio = false;  // high priority or realtime: left on every core
};

ThreadStat ReadThreadStat(pid_t tid) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  FILE* file = std::fopen(path, "r");
  if (!file) return {};
  char buffer[512];
  const size_t length = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  std::fclose(file);
  buffer[length] = 0;
  // Fields after the parenthesized name: state is field 3, utime 14, stime 15.
  const char* p = std::strrchr(buffer, ')');
  if (!p) return {};
  // Field 19 is nice, 41 the scheduling policy (1 FIFO, 2 RR).
  unsigned long long utime = 0, stime = 0;
  long nice = 0, policy = 0;
  int field = 2;
  for (const char* c = p + 1; *c && field < 41; ++c) {
    if (*c == ' ') {
      ++field;
      if (field == 14) utime = std::strtoull(c + 1, nullptr, 10);
      if (field == 15) stime = std::strtoull(c + 1, nullptr, 10);
      if (field == 19) nice = std::strtol(c + 1, nullptr, 10);
      if (field == 41) policy = std::strtol(c + 1, nullptr, 10);
    }
  }
  return {utime + stime, nice <= -16 ||policy == 1 || policy == 2};
}

struct CpuClusterInfo {
  std::vector<int> all;
  std::vector<int> big;
  std::vector<int> little;
  bool homogeneous_big = false;
};

CpuClusterInfo DetectCpuClusters() {
  std::vector<std::pair<long, int>> cores;
  const long count = sysconf(_SC_NPROCESSORS_CONF);
  for (int cpu = 0; cpu < count && cpu < CPU_SETSIZE; ++cpu) {
    char path[96];
    std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
    long frequency = 0;
    if (FILE* file = std::fopen(path, "r")) {
      if (std::fscanf(file, "%ld", &frequency) != 1) frequency = 0;
      std::fclose(file);
    }
    cores.emplace_back(frequency, cpu);
  }
  std::stable_sort(cores.begin(), cores.end(),
                   [](const auto& a, const auto& b) { return a.first > b.first; });
  CpuClusterInfo info;
  if (cores.empty()) return info;
  const long min_freq = cores.back().first;
  long big_min_freq = 0;
  long big_max_freq = 0;
  for (const auto& [frequency, cpu] : cores) {
    info.all.push_back(cpu);
    if (frequency > min_freq) {
      if (info.big.empty()) {
        big_max_freq = frequency;
        big_min_freq = frequency;
      } else {
        big_min_freq = std::min(big_min_freq, frequency);
        big_max_freq = std::max(big_max_freq, frequency);
      }
      info.big.push_back(cpu);
    } else {
      info.little.push_back(cpu);
    }
  }
  info.homogeneous_big = info.big.size() >= 4 && !info.little.empty() &&
                         big_max_freq == big_min_freq;
  return info;
}

void SetAffinity(pid_t tid, const cpu_set_t& set) {
  syscall(__NR_sched_setaffinity, tid, sizeof(set), &set);
}

void PinningLoop() {
  const CpuClusterInfo cluster = DetectCpuClusters();
  const std::vector<int>& cores = cluster.all;
  if (cores.size() < 6) return;
  cpu_set_t all;
  CPU_ZERO(&all);
  for (int cpu : cores) CPU_SET(cpu, &all);
  cpu_set_t big_set;
  CPU_ZERO(&big_set);
  for (int cpu : cluster.big) CPU_SET(cpu, &big_set);
  cpu_set_t little_set;
  CPU_ZERO(&little_set);
  for (int cpu : cluster.little) CPU_SET(cpu, &little_set);
  std::unordered_map<pid_t, uint64_t> previous;
  uint32_t applied = 0;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const uint32_t raw_pinned = std::min<uint32_t>(REXCVAR_GET(gta4_thread_pinning), 6);
    const uint32_t pinned = cluster.homogeneous_big ? raw_pinned : std::min<uint32_t>(raw_pinned, 4);
    std::vector<std::pair<uint64_t, pid_t>> usage;
    std::vector<pid_t> audio;
    std::unordered_map<pid_t, uint64_t> current;
    if (DIR* directory = opendir("/proc/self/task")) {
      while (dirent* entry = readdir(directory)) {
        const pid_t tid = pid_t(std::atoi(entry->d_name));
        if (tid <= 0) continue;
        const ThreadStat stat = ReadThreadStat(tid);
        const uint64_t ticks = stat.ticks;
        current[tid] = ticks;
        if (stat.audio) {
          audio.push_back(tid);
          continue;
        }
        const auto old = previous.find(tid);
        usage.emplace_back(old != previous.end() && ticks >= old->second ? ticks - old->second : 0,
                           tid);
      }
      closedir(directory);
    }
    previous.swap(current);
    if (!pinned && !applied) continue;
    std::sort(usage.rbegin(), usage.rend());
    cpu_set_t rest;
    CPU_ZERO(&rest);
    for (size_t i = pinned; i < cores.size(); ++i) CPU_SET(cores[i], &rest);
    for (size_t i = 0; i < usage.size(); ++i) {
      cpu_set_t set;
      CPU_ZERO(&set);
      if (!pinned) {
        set = all;
      } else if (cluster.homogeneous_big) {
        set = (i < pinned) ? big_set : little_set;
      } else if (i < pinned) {
        CPU_SET(cores[i], &set);
      } else {
        set = rest;
      }
      SetAffinity(usage[i].second, set);
    }
    for (pid_t tid : audio) SetAffinity(tid, all);
    if (pinned != applied) {
      if (cluster.homogeneous_big && pinned > 0) {
        const int first_big = cluster.big.front();
        const int last_big = cluster.big.back();
        __android_log_print(
            ANDROID_LOG_WARN, "LibertyRecomp",
            "thread-pinning: pooled top %u threads across %zu big cores (%d..%d), rest on little",
            pinned, cluster.big.size(), first_big, last_big);
      } else {
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "thread-pinning: %u threads on cores %d,%d,%d", pinned, cores[0],
                            cores[1], cores[2]);
      }
    }
    applied = pinned;
  }
}

const bool g_pinning_started = [] {
  std::thread(PinningLoop).detach();
  return true;
}();

}  // namespace
