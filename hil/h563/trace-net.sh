#!/bin/bash
set -eu
cd ~/h563-lab
bash server.sh >netserver.log 2>&1 &
pid=$!
trap 'kill "$pid" 2>/dev/null || true' EXIT
sleep 2
kill -0 "$pid"
grep -q 'Listening on port 5633' netserver.log
timeout 22 gdb-multiarch -nx -batch ota/app/zephyr/zephyr.elf -ex 'target remote 127.0.0.1:5633' -ex 'thbreak HAL_ETH_RxCpltCallback' -ex continue -ex 'p/x $xpsr & 511' -ex 'bt 4' -ex 'thbreak net_recv_data' -ex continue -ex 'p/x $xpsr & 511' -ex 'bt 3' -ex 'p sizeof(dma_rx_buffer)' -ex 'p sizeof(dma_rx_buffer[0])' -ex 'p/x ((ETH_TypeDef*)0x40028000)->MMCTPCGR' -ex 'monitor resume' -ex detach
