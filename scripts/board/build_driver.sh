#!/usr/bin/env bash
# Build against the running PYNQ kernel so module versioning matches exactly.
set -euo pipefail

repo_dir=${1:-.}
kernel_build=/lib/modules/$(uname -r)/build

if test ! -f "$kernel_build/Makefile"; then
    printf 'missing kernel build tree: %s\n' "$kernel_build" >&2
    exit 1
fi
make -C "$kernel_build" M="$(realpath "$repo_dir/driver")" modules
printf 'driver: %s/driver/zsched_drv.ko\n' "$(realpath "$repo_dir")"
