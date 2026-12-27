#!/bin/bash
set -eu
cd ~/h563-lab
umask 077
tool=(buildenv/bin/python bootloader/mcuboot/scripts/imgtool.py)
key=mc-lab/lab.pem
test -s "$key"
grep -qx 'CONFIG_ROM_START_OFFSET=0x400' ota/app/zephyr/.config
grep -qx 'CONFIG_MCUBOOT_BOOT_MAX_ALIGN=16' mc-lab/boot/zephyr/.config
grep -qx 'CONFIG_BOOT_VALIDATE_SLOT0=y' mc-lab/boot/zephyr/.config
grep -qx 'CONFIG_BOOT_SWAP_USING_MOVE=y' mc-lab/boot/zephyr/.config
if [[ $# == 0 ]]; then echo "Specify version"; exit 2; fi
for v in "$@"; do
  [[ $v =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || exit 2
  out=ota/$v.signed.bin
  if [[ -e $out ]]; then echo "Version already signed: $v" >&2; exit 1; fi
  "${tool[@]}" sign --key "$key" --version "$v" --header-size 0x400 --align 16 --max-align 16 --slot-size 0xf0000 --max-sectors 120 ota/app/zephyr/zephyr.bin "$out"
  "${tool[@]}" verify --key "$key" "$out"
done
