#!/usr/bin/env bash
# Ubuntu 24.04's validator rejects legal CullPrimitiveEXT bool arrays.
# Build just the validator with KhronosGroup/SPIRV-Tools#6155. Keep
# SPIRV-Headers in sync with the SPIRV-Tools v2025.5 DEPS file.
set -euo pipefail
tools=262bdab48146c937467f826699a40da0fdfc0f1a
headers=b824a462d4256d720bebb40e78b9eb8f78bbb305
dir="$RUNNER_TEMP/spirv-tools"
mkdir -p "$dir"
fetch() {
    curl -fsSL --retry 3 "https://codeload.github.com/KhronosGroup/$1/tar.gz/$2" |
        tar -xz --strip-components=1 -C "$3"
}
fetch SPIRV-Tools "$tools" "$dir"
mkdir -p "$dir/external/spirv-headers"
fetch SPIRV-Headers "$headers" "$dir/external/spirv-headers"
cmake -S "$dir" -B "$dir/build" -G Ninja -DSPIRV_SKIP_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O1 -DNDEBUG" \
    -DCMAKE_CXX_COMPILER_LAUNCHER=sccache
cmake --build "$dir/build" --target spirv-val
"$dir/build/tools/spirv-val" --version
echo "SPIRV_VALIDATOR=$dir/build/tools/spirv-val" >> "$GITHUB_ENV"
