"""Send local VCP shell commands to one explicitly selected ST-LINK."""
import os
import re
import sys
import time
import serial

sn = os.environ.get("SN", "")
if not re.fullmatch(r"[0-9A-Fa-f]{24}", sn):
    sys.exit("Export SN from /dev/serial/by-id/")
path = f"/dev/serial/by-id/usb-STMicroelectronics_STLINK-V3_{sn}-if02"
with serial.Serial(path, 115200, timeout=0.1, exclusive=True) as port:
    def read(seconds):
        until = time.monotonic() + seconds
        while time.monotonic() < until:
            sys.stdout.buffer.write(port.read(port.in_waiting or 1))
            sys.stdout.buffer.flush()

    read(float(sys.argv[1]))
    for command in sys.argv[2:]:
        port.write((command + "\r").encode())
        read(1.3)
