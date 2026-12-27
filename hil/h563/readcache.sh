#!/bin/bash
set -euo pipefail
[[ ${SN:-} =~ ^[[:xdigit:]]{24}$ ]] || { echo "Export SN (ST-LINK serial, 24 hex digits)" >&2; exit 2; }
openocd -f interface/stlink.cfg -c 'adapter serial '"$SN"'; transport select swd; adapter speed 1000; swd newdap h563 cpu; dap create h563.dap -chain-position h563.cpu; target create h563.cpu cortex_m -dap h563.dap; gdb port 5633; tcl port disabled; telnet port disabled; init; sleep 100; echo [read_memory 0x44020c88 32 1]; echo [read_memory 0x40030400 32 1]; echo [read_memory 0x40031400 32 1]; shutdown' 2>&1 | grep '^0x'
