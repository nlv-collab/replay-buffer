#!/usr/bin/env bash
# Build helper for the MSYS2 UCRT64 toolchain (used on the development machine).
set -euo pipefail
export PATH="/ucrt64/bin:/usr/bin:$PATH"
root="$(cd "$(dirname "$0")/.." && pwd)"
build_dir="${1:-$root/build}"
cmake -S "$root" -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build "$build_dir" --parallel
