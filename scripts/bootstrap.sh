#!/usr/bin/env bash
set -euo pipefail
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
workspace="$(dirname "$repo")"
if [[ -f "$workspace/.west/config" ]]; then
    manifest_path="$(git config --file "$workspace/.west/config" --get manifest.path || true)"
    if [[ "$manifest_path" != "$(basename "$repo")" ]]; then
        echo "Another west workspace already exists in $workspace." >&2
        exit 1
    fi
fi
"${PYTHON3:-python3}" -m venv "$repo/.venv"
source "$repo/.venv/bin/activate"
python -m pip install 'west==1.5.0'
if [[ ! -f "$workspace/.west/config" ]]; then
    west init -l "$repo"
fi
cd "$repo"
west update --narrow
west packages pip --install
west zephyr-export
bash "$repo/scripts/install-sdk.sh"
