#!/usr/bin/env bash
# Deploy the already-built overlay and sources to an explicitly configured host.
set -euo pipefail

board=${ZSCHED_BOARD:-pynq}
overlay_dir=${1:-build/overlay}
remote_dir=${ZSCHED_REMOTE_DIR:-/home/xilinx/zsched}

test -f "$overlay_dir/zsched.bit"
test -f "$overlay_dir/zsched.hwh"
ssh "$board" "mkdir -p '$remote_dir/overlay'"
scp "$overlay_dir/zsched.bit" "$overlay_dir/zsched.hwh" \
    "$board:$remote_dir/overlay/"
printf 'deployed overlay to %s:%s/overlay (runtime/HIL not executed)\n' \
    "$board" "$remote_dir"
