#!/bin/bash
# Host shader tools the gta4-native override cache needs at build time.
#   - DXC: the copy bundled in tools/XenosRecomp (1.8.2407) crashes on the
#     Bink pixel shaders, so a newer official release is used.
#   - glslangValidator: GLSL overrides (motion blur).
#   - spirv-val ships with the NDK and needs no download.
# Everything lands in out/host-tools inside the repository.
set -euo pipefail
. "$(dirname "$0")/env.sh"
DEST="$REPO/out/host-tools"
mkdir -p "$DEST"
cd "$DEST"

case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    DXC_URL="https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/dxc_2026_09_29.zip"
    GLSLANG_URL="https://github.com/KhronosGroup/glslang/releases/download/16.6.0/glslang-16.6.0-windows-x86_64-release.zip"
    if [ ! -x dxc/bin/x64/dxc.exe ]; then
      curl -fsSL -o dxc.zip "$DXC_URL"
      # The archive uses backslash separators, which unzip mangles.
      powershell -NoProfile -Command "Expand-Archive -Force dxc.zip dxc"
    fi
    if [ ! -x glslang/bin/glslangValidator.exe ]; then
      curl -fsSL -o glslang.zip "$GLSLANG_URL"
      unzip -q -o glslang.zip -d glslang
      cp glslang/bin/glslang.exe glslang/bin/glslangValidator.exe
    fi
    dxc/bin/x64/dxc.exe --version
    glslang/bin/glslangValidator.exe --version | head -1
    ;;
  *)
    DXC_URL="https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/linux_dxc_2026_09_28.x86_x64.tar.gz"
    GLSLANG_URL="https://github.com/KhronosGroup/glslang/releases/download/16.6.0/glslang-16.6.0-linux-x86_64-release.zip"
    if [ ! -e dxc/bin/dxc ]; then
      rm -rf dxc dxc.tar.gz
      mkdir -p dxc
      curl -fsSL -o dxc.tar.gz "$DXC_URL"
      tar -xzf dxc.tar.gz -C dxc
      # Flatten if the archive extracted into a single top-level directory.
      if [ ! -e dxc/bin/dxc ]; then
        dxc_bin="$(find dxc \( -type f -o -type l \) -name 'dxc' -path '*/bin/dxc' | sort | sed -n '1p')"
        [ -n "$dxc_bin" ] || { echo "!! dxc binary not found in archive"; exit 1; }
        dxc_root="$(cd "$(dirname "$dxc_bin")/.." && pwd)"
        mv "$dxc_root" dxc_flat
        rm -rf dxc
        mv dxc_flat dxc
      fi
      chmod +x dxc/bin/dxc*
    fi
    if [ ! -e glslang/bin/glslangValidator ]; then
      rm -rf glslang glslang.zip
      curl -fsSL -o glslang.zip "$GLSLANG_URL"
      unzip -q -o glslang.zip -d glslang
      if [ ! -e glslang/bin/glslangValidator ]; then
        [ -f glslang/bin/glslang ] && cp glslang/bin/glslang glslang/bin/glslangValidator
      fi
      chmod +x glslang/bin/glslangValidator
    fi
    ls -la dxc/bin dxc/lib
    LD_LIBRARY_PATH="$DEST/dxc/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" dxc/bin/dxc --version
    glslang/bin/glslangValidator --version
    ;;
esac
