#!/usr/bin/env bash
set -euo pipefail
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
workspace="$(dirname "$repo")"
sdk="$workspace/sdk-0.17.4"
version=0.17.4
base="https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$version"

if [[ "$(uname -s)" != Linux || "$(uname -m)" != x86_64 ]]; then
    echo "This installer targets x86_64 Linux/WSL2. Install SDK $version manually on other hosts." >&2
    exit 1
fi

if [[ ! -d "$sdk" ]]; then
    temp="$(mktemp -d "$workspace/.sdk-download.XXXXXX")"
    trap 'rm -rf "$temp"' EXIT
    cd "$temp"
    # Fixed release asset hashes from the official v0.17.4 sha256.sum.
    cat > SHA256SUMS <<'HASHES'
1b61084fe12076a3639aa2d028b5258f41eb3d0f7d46a16264949e1d213f1915  toolchain_linux-x86_64_arm-zephyr-eabi.tar.xz
45995599378db070e5cc3849f32f84bd214d98844d8edca93e13cd72d2dbc50c  toolchain_linux-x86_64_riscv64-zephyr-elf.tar.xz
a7258bf50c892c4669712b2aacdfcd5e303245bcf36cb458a296039a664594f5  zephyr-sdk-0.17.4_linux-x86_64_minimal.tar.xz
HASHES
    while read -r hash file; do
        wget -nv "$base/$file" -O "$file"
    done < SHA256SUMS
    sha256sum -c SHA256SUMS
    tar xf "zephyr-sdk-${version}_linux-x86_64_minimal.tar.xz"
    tar xf toolchain_linux-x86_64_arm-zephyr-eabi.tar.xz -C "zephyr-sdk-$version"
    tar xf toolchain_linux-x86_64_riscv64-zephyr-elf.tar.xz -C "zephyr-sdk-$version"
    mv "zephyr-sdk-$version" "$sdk"
fi

if [[ ! -x "$sdk/arm-zephyr-eabi/bin/arm-zephyr-eabi-gcc" ||
      ! -x "$sdk/riscv64-zephyr-elf/bin/riscv64-zephyr-elf-gcc" ||
      "$(cat "$sdk/sdk_version")" != "$version" ]]; then
    echo "Incomplete or mismatched SDK at $sdk. Rename it and rerun." >&2
    exit 1
fi

cd "$sdk"
# Install host tools in the final SDK location, not in a temporary directory.
if [[ ! -x "$sdk/sysroots/x86_64-pokysdk-linux/usr/bin/qemu-system-arm" ||
      ! -x "$sdk/sysroots/x86_64-pokysdk-linux/usr/bin/qemu-system-riscv64" ]]; then
    ./setup.sh -h
fi
