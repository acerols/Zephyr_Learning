#!/usr/bin/env bash
set -euo pipefail
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
workspace="$(dirname "$repo")"
sdk="$workspace/sdk-0.17.4"
version=0.17.4
base="https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$version"

case "$(uname -s):$(uname -m)" in
    Linux:x86_64) host=linux-x86_64 ;;
    Darwin:arm64) host=macos-aarch64 ;;
    Darwin:x86_64)
        if [[ "$(sysctl -in sysctl.proc_translated 2>/dev/null || true)" == 1 ]]; then
            echo "Use a native arm64 shell on Apple Silicon, not Rosetta." >&2
            exit 1
        fi
        host=macos-x86_64
        ;;
    *)
        echo "Unsupported host. Install SDK $version manually." >&2
        exit 1
        ;;
esac

if [[ ! -d "$sdk" ]]; then
    temp="$(mktemp -d "$workspace/.sdk-download.XXXXXX")"
    trap 'rm -rf "$temp"' EXIT
    cd "$temp"
    # SHA-256 digests from the official SDK v0.17.4 release.
    case "$host" in
        linux-x86_64)
            cat > SHA256SUMS <<'HASHES'
1b61084fe12076a3639aa2d028b5258f41eb3d0f7d46a16264949e1d213f1915  toolchain_linux-x86_64_arm-zephyr-eabi.tar.xz
45995599378db070e5cc3849f32f84bd214d98844d8edca93e13cd72d2dbc50c  toolchain_linux-x86_64_riscv64-zephyr-elf.tar.xz
a7258bf50c892c4669712b2aacdfcd5e303245bcf36cb458a296039a664594f5  zephyr-sdk-0.17.4_linux-x86_64_minimal.tar.xz
HASHES
            ;;
        macos-aarch64)
            cat > SHA256SUMS <<'HASHES'
c0fbf111d2232dd533d813f49ddfbcc45014c4e2da7f2a17bf80599ac5bfbdeb  toolchain_macos-aarch64_arm-zephyr-eabi.tar.xz
dacd44301b368acefc4982a077e93c0f62bf98b40f21d7ec4d31661fcc0823d5  toolchain_macos-aarch64_riscv64-zephyr-elf.tar.xz
cc3d26aee46b4264e49f5ef85f72aca8622c30d62b6233ef495837d4303d7c2b  zephyr-sdk-0.17.4_macos-aarch64_minimal.tar.xz
HASHES
            ;;
        macos-x86_64)
            cat > SHA256SUMS <<'HASHES'
25caef36014ee9597d60da3020511f7298f53b08663a0adce33a58d0a9e251bc  toolchain_macos-x86_64_arm-zephyr-eabi.tar.xz
2aeb6f8a9f118c1927f9da549ddef03a8679eb26df87c7457f938b475b9b7217  toolchain_macos-x86_64_riscv64-zephyr-elf.tar.xz
c413afc34367262e2fe109a9754340ee966f1f769deed78c2fe1d5475095b666  zephyr-sdk-0.17.4_macos-x86_64_minimal.tar.xz
HASHES
            ;;
    esac
    while read -r hash file; do
        wget -nv "$base/$file" -O "$file"
    done < SHA256SUMS
    if [[ "$host" == macos-* ]]; then
        shasum -a 256 -c SHA256SUMS
    else
        sha256sum -c SHA256SUMS
    fi
    tar xf "zephyr-sdk-${version}_${host}_minimal.tar.xz"
    tar xf "toolchain_${host}_arm-zephyr-eabi.tar.xz" -C "zephyr-sdk-$version"
    tar xf "toolchain_${host}_riscv64-zephyr-elf.tar.xz" -C "zephyr-sdk-$version"
    mv "zephyr-sdk-$version" "$sdk"
fi

if [[ ! -x "$sdk/arm-zephyr-eabi/bin/arm-zephyr-eabi-gcc" ||
      ! -x "$sdk/riscv64-zephyr-elf/bin/riscv64-zephyr-elf-gcc" ||
      ! -f "$sdk/sdk_version" || "$(cat "$sdk/sdk_version")" != "$version" ]]; then
    echo "Incomplete or mismatched SDK at $sdk. Rename it and rerun." >&2
    exit 1
fi

cd "$sdk"
# Install host tools in the final SDK location, not in a temporary directory.
if [[ "$host" == linux-* ]] && [[ ! -x "$sdk/sysroots/x86_64-pokysdk-linux/usr/bin/qemu-system-arm" ||
      ! -x "$sdk/sysroots/x86_64-pokysdk-linux/usr/bin/qemu-system-riscv64" ]]; then
    ./setup.sh -h
fi
