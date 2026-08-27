#!/usr/bin/env bash
# Build natively on the PYNQ 3.0.1 image; it supplies the matching ARM ABI.
set -euo pipefail

repo_dir=${1:-.}
build_dir=${2:-build-pynq}

cmake -S "$repo_dir" -B "$build_dir" \
    -DCMAKE_BUILD_TYPE=Release -DZS_WITH_MMIO=ON
cmake --build "$build_dir" -j2 --target zs-hil zsctl
printf 'host tools: %s/zs-hil %s/zsctl\n' "$build_dir" "$build_dir"
