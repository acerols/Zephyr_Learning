#!/bin/bash
set -eu
cd "$HOME/h563-lab"
source buildenv/bin/activate
export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile
export CROSS_COMPILE="$PWD/sdk/usr/bin/arm-none-eabi-"
west build -o=-j3 -b nucleo_h563zi -d zbuild zephyr/samples/net/sockets/echo_server -- -DCONFIG_DEBUG=y -DEXTRA_CONF_FILE="$PWD/Zephyr_Learning/hil/h563/zperf.conf" -DEXTRA_ZEPHYR_MODULES="$PWD/Zephyr_Learning/hil/h563/h563_cache"
