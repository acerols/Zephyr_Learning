#!/bin/bash
set -eu
cd ~/h563-lab
source buildenv/bin/activate
export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile CROSS_COMPILE=$PWD/sdk/usr/bin/arm-none-eabi-
d=$PWD/Zephyr_Learning/hil/h563
key=$PWD/mc-lab/lab.pem
test -s "$key"
if [[ $1 == boot ]]; then
 west build -o=-j2 -b nucleo_h563zi -d mc-lab/boot bootloader/mcuboot/boot/zephyr -- -DEXTRA_CONF_FILE="$d/mcuboot/boot.conf" -DCONFIG_BOOT_SIGNATURE_KEY_FILE="\"$key\""
elif [[ $1 == app ]]; then
 west build -o=-j2 -b nucleo_h563zi -d mc-lab/app zephyr/samples/net/sockets/echo_server -- -DCONFIG_DEBUG=y -DEXTRA_CONF_FILE="$d/zperf.conf;$d/mcuboot/app.conf" -DEXTRA_ZEPHYR_MODULES="$d/h563_cache"
else exit 2
fi
