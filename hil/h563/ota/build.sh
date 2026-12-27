#!/bin/bash
set -eu
cd ~/h563-lab
source buildenv/bin/activate
export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile CROSS_COMPILE=$PWD/sdk/usr/bin/arm-none-eabi-
d=$PWD/Zephyr_Learning/hil/h563
west build -o=-j3 -b nucleo_h563zi -d ota/app zephyr/samples/net/sockets/echo_server -- -DCONFIG_DEBUG=y -DEXTRA_CONF_FILE="$d/zperf.conf;$d/mcuboot/app.conf;$d/ota/ota.conf" -DEXTRA_ZEPHYR_MODULES="$d/h563_cache;$d/ota/h563_ota"
