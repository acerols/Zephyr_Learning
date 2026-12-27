"""Linux raw serial transport for FPB-RA4E2."""
import contextlib
import os
import select
import termios
import time
import tty

def checksum(data):
    value = 2166136261
    for byte in data:
        value = ((value ^ byte) * 16777619) & 0xffffffff
    return value


class Link:
    def __init__(self, port):
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self.saved = termios.tcgetattr(self.fd)
        tty.setraw(self.fd)
        attr = termios.tcgetattr(self.fd)
        attr[4] = attr[5] = termios.B3000000
        attr[2] |= termios.CLOCAL | termios.CREAD
        attr[2] &= ~getattr(termios, "CRTSCTS", 0)
        termios.tcsetattr(self.fd, termios.TCSANOW, attr)
        termios.tcflush(self.fd, termios.TCIFLUSH)
        self.buf = bytearray()

    def close(self):
        termios.tcsetattr(self.fd, termios.TCSANOW, self.saved)
        os.close(self.fd)

    def wait_for(self, expected, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            while b"\n" in self.buf:
                line, _, tail = self.buf.partition(b"\n")
                self.buf = bytearray(tail)
                line = line.strip()
                print(line.decode("utf-8", "replace"), flush=True)
                if expected in line:
                    return
                if b" FAIL" in line or b"BAD_CHECKSUM" in line:
                    raise RuntimeError(line.decode("utf-8", "replace"))
            if select.select([self.fd], [], [], max(0, end-time.monotonic()))[0]:
                with contextlib.suppress(BlockingIOError):
                    self.buf.extend(os.read(self.fd, 4096))
        raise TimeoutError(expected)

    def send(self, data):
        end = time.monotonic() + 2
        view = memoryview(data)
        while view:
            if not select.select([], [self.fd], [], max(0, end-time.monotonic()))[1]:
                raise TimeoutError("UART write")
            try:
                view = view[os.write(self.fd, view):]
            except BlockingIOError:
                pass
