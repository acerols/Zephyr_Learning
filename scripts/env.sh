#!/usr/bin/env bash
# Source this file to activate the project environment.
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORKSPACE="$(dirname "$REPO")"
if [[ ! -f "$REPO/.venv/bin/activate" ]]; then
    echo "Run scripts/bootstrap.sh first." >&2
    return 1 2>/dev/null || exit 1
fi
source "$REPO/.venv/bin/activate"
export ZEPHYR_BASE="$WORKSPACE/zephyr"
export ZEPHYR_SDK_INSTALL_DIR="$WORKSPACE/sdk-0.17.4"
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr

# macOS SDK 0.17.4 has no bundled QEMU host tools.
if [[ "$(uname -s)" == Darwin && -z "${QEMU_BIN_PATH:-}" ]]; then
    if command -v qemu-system-arm >/dev/null && command -v qemu-system-riscv64 >/dev/null; then
        export QEMU_BIN_PATH="$(dirname "$(command -v qemu-system-arm)")"
    else
        echo "Install QEMU with brew install qemu, then rebuild." >&2
        return 1 2>/dev/null || exit 1
    fi
fi
