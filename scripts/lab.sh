#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

usage() {
    echo "Usage: $0 {build|run|debugserver|gdb|flash|debug} {rv64|cm33|ra4e2}" >&2
    exit 2
}

[[ $# -eq 2 ]] || usage
action="$1"
target="$2"

case "$target" in
    rv64) board=qemu_riscv64 ;;
    cm33) board=mps2/an521/cpu0 ;;
    ra4e2) board=fpb_ra4e2 ;;
    *) usage ;;
esac

build_dir="$REPO/build/$target"
cd "$REPO"

case "$action" in
    build)
        west build -p auto -b "$board" -d "$build_dir" "$REPO/app"
        ;;
    run)
        [[ "$target" != ra4e2 ]] || usage
        west build -d "$build_dir" -t run
        ;;
    debugserver)
        [[ "$target" != ra4e2 ]] || usage
        west build -d "$build_dir" -t debugserver
        ;;
    gdb)
        [[ "$target" != ra4e2 ]] || usage
        if [[ "$target" == rv64 ]]; then
            gdb="$ZEPHYR_SDK_INSTALL_DIR/riscv64-zephyr-elf/bin/riscv64-zephyr-elf-gdb"
        else
            gdb="$ZEPHYR_SDK_INSTALL_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb"
        fi
        "$gdb" "$build_dir/zephyr/zephyr.elf" \
            -ex 'target remote localhost:1234' -ex 'break main'
        ;;
    flash)
        [[ "$target" == ra4e2 ]] || usage
        west flash -d "$build_dir" -r jlink
        ;;
    debug)
        [[ "$target" == ra4e2 ]] || usage
        west debug -d "$build_dir" -r jlink
        ;;
    *) usage ;;
esac
