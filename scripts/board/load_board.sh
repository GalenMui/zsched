#!/usr/bin/env bash
# Program the PYNQ overlay, instantiate its OF node, and bind /dev/zsched.
set -euo pipefail

repo_dir=$(realpath "${1:-.}")
overlay_dir=$(realpath "${2:-$repo_dir/build/overlay}")
dtbo=$repo_dir/build/board/zsched.dtbo
module=$repo_dir/driver/zsched_drv.ko
configfs_dir=/sys/kernel/config/device-tree/overlays/zsched

test -f "$overlay_dir/zsched.bit"
test -f "$overlay_dir/zsched.hwh"
test -f "$dtbo"
test -f "$module"
if test -e "$configfs_dir"; then
    printf 'device-tree overlay already exists: %s\n' "$configfs_dir" >&2
    exit 1
fi

python3 - "$overlay_dir/zsched.bit" <<'PY'
import sys
from pynq import Overlay
overlay = Overlay(sys.argv[1], download=True)
print(f"programmed={overlay.is_loaded()}")
PY

sudo mkdir -p /sys/kernel/config/device-tree/overlays
sudo mkdir "$configfs_dir"
sudo sh -c 'cat "$1" > "$2/dtbo"' sh "$dtbo" "$configfs_dir"
sudo insmod "$module"
test -c /dev/zsched
printf 'bound /dev/zsched; run sudo %s/build-pynq/zs-hil\n' "$repo_dir"
