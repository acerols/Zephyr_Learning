# SPDX-License-Identifier: Apache-2.0
"""Send paced ASCII and binary data through a serial adapter and verify echo."""
import argparse
import os
import secrets
import select
import termios
import time
import tty

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("port", help="Serial device path (e.g. /dev/ttyUSB0)")
args = parser.parse_args()
path = args.port
fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
old = termios.tcgetattr(fd)
try:
    tty.setraw(fd)
    attrs = termios.tcgetattr(fd)
    attrs[4] = attrs[5] = termios.B115200
    attrs[2] |= termios.CLOCAL | termios.CREAD
    attrs[2] &= ~getattr(termios, "CRTSCTS", 0)
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    time.sleep(0.2)
    termios.tcflush(fd, termios.TCIOFLUSH)

    cases = [
        b"Echo-" + secrets.token_hex(8).encode() + b"\r\n",
        bytes([0, 0x55, 0xAA, 0xFF, 0x0D, 0x0A]),
        secrets.token_bytes(32),
    ]
    for index, payload in enumerate(cases, 1):
        rx = bytearray()
        # Pace individual bytes to avoid confusing the basic polling test
        # with a throughput or FIFO stress test.
        for byte in payload:
            os.write(fd, bytes([byte]))
            # Each transmitted byte must return before the next one.
            r, _, _ = select.select([fd], [], [], 0.5)
            if not r:
                raise RuntimeError(f"timeout on case {index}, received {rx.hex()}")
            received = os.read(fd, 1)
            rx.extend(received)
            if received != bytes([byte]):
                raise RuntimeError(f"mismatch on case {index}: sent {byte:02x}, received {received.hex()}")
        print(f"CASE {index}: TX={payload.hex()} RX={rx.hex()} PASS", flush=True)
    print("ALL ECHO TESTS PASS", flush=True)
finally:
    termios.tcsetattr(fd, termios.TCSANOW, old)
    os.close(fd)
