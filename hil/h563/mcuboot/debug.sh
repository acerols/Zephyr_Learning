#!/bin/bash
set -eu
cd ~/h563-lab
bash server.sh >mc-lab/openocd.log 2>&1 &
pid=$!
trap 'kill "$pid" 2>/dev/null || true' EXIT
sleep 2
kill -0 "$pid"
grep -q 'Listening on port 5633' mc-lab/openocd.log
timeout 30 gdb-multiarch -nx -batch mc-lab/boot/zephyr/zephyr.elf \
 -ex 'target remote 127.0.0.1:5633' -ex 'monitor reset halt' \
 -ex 'thbreak boot_go' -ex continue -ex 'info registers pc sp' \
 -ex 'symbol-file ota/app/zephyr/zephyr.elf' -ex 'thbreak main' -ex continue \
 -ex 'info registers pc sp' -ex 'x/wx 0xe000ed08' -ex 'monitor resume' -ex detach
