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
