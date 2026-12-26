# SPDX-License-Identifier: Apache-2.0
"""Capture receive-only UART output and check peripheral-test PASS markers."""

import argparse
import os
import select
import termios
import time
import tty


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="Serial device path (e.g. /dev/ttyUSB0)")
    parser.add_argument("--timeout", type=float, default=15.0)
    args = parser.parse_args()
    fd = os.open(args.port, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    old = termios.tcgetattr(fd)
    data = bytearray()
    try:
        tty.setraw(fd)
        attrs = termios.tcgetattr(fd)
        attrs[4] = attrs[5] = termios.B115200
        attrs[2] |= termios.CLOCAL | termios.CREAD
        attrs[2] &= ~getattr(termios, "CRTSCTS", 0)
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        print("Listening; reset the target now.", flush=True)
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            readable, _, _ = select.select([fd], [], [], max(0, deadline - time.monotonic()))
            if not readable:
                break
            chunk = os.read(fd, 4096)
            data.extend(chunk)
            print(chunk.decode("ascii", errors="replace"), end="", flush=True)
            if b"RA4E2 PERIPHERAL TEST PASS" in data or b"RA4E2 PERIPHERAL TEST FAIL" in data:
                break
    finally:
        termios.tcsetattr(fd, termios.TCSANOW, old)
        os.close(fd)

    required = (b"K_TIMER PASS", b"AGTW0 ISR count=5 interrupt_context=5 stop=0 PASS",
                b"ADC0 PASS", b"RA4E2 PERIPHERAL TEST PASS")
    if not all(marker in data for marker in required):
        raise SystemExit("FAIL: missing required peripheral-test PASS markers")
    print("\nAll peripheral-test PASS markers received.")


if __name__ == "__main__":
    main()
