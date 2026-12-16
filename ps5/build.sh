#!/usr/bin/env bash
# Builds Lucia's two console files into ps5/bin:
#   lucia_companion.elf  the in-game mod (the console keeps it in /data/shvi/mods; the bridge uploads it)
#   shvi_memprobe.elf    the loader payload the bridge sends to load the mod into the running game
#
# Needs: the ps5-payload-dev SDK (https://github.com/ps5-payload-dev/sdk, GPL-3.0) with LLVM/clang 15+,
# CMake 3.20+ and make. Most people don't need this: the installer downloads these files from the release.
#
#   PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk ./ps5/build.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to your ps5-payload-dev SDK folder}"
# the SDK's clang wrappers find LLVM through llvm-config; point LLVM_CONFIG at yours if it isn't on PATH
# (macOS with Homebrew: export LLVM_CONFIG=/opt/homebrew/opt/llvm@18/bin/llvm-config)

# release builds: no debug info and no build-machine paths inside the binaries
MAP="-ffile-prefix-map=$HERE=ps5 -ffile-prefix-map=$HOME=~"
cmake -S "$HERE/mod" -B "$HERE/build/mod" -DSHVI_PLATFORM=ps5 -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS="$MAP" -DCMAKE_CXX_FLAGS="$MAP" \
      -DCMAKE_TOOLCHAIN_FILE="$HERE/engine/sdk/cmake/toolchains/ps5.cmake" -DPS5_PAYLOAD_SDK="$PS5_PAYLOAD_SDK"
cmake --build "$HERE/build/mod" -j
make -C "$HERE/engine/platforms/ps5/payload" BUILD="$HERE/build/payload" CFLAGS="-Wall -Wextra -O2 $MAP" \
     "$HERE/build/payload/shvi_memprobe.elf"

mkdir -p "$HERE/bin"
cp "$HERE/build/mod/lucia_companion.elf" "$HERE/build/payload/shvi_memprobe.elf" "$HERE/bin/"
( cd "$HERE/bin" && { command -v sha256sum >/dev/null && sha256sum lucia_companion.elf shvi_memprobe.elf || shasum -a 256 lucia_companion.elf shvi_memprobe.elf; } > SHA256SUMS )
echo "Built:"; cat "$HERE/bin/SHA256SUMS"
