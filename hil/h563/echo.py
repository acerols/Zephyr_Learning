"""Run against the IPv4 address reported by the NUCLEO serial console."""
import ipaddress
import socket
import sys

peer = (str(ipaddress.IPv4Address(sys.argv[1])), 4242)
def test(kind):
    with socket.socket(socket.AF_INET, kind) as s:
        s.settimeout(4)
        s.connect(peer)
        for size in (1, 127, 128, 129, 512, 1200):
            payload = bytes((i + size) % 256 for i in range(size))
            if kind == socket.SOCK_DGRAM:
                s.send(payload)
                reply = s.recv(2048)
            else:
                s.sendall(payload)
                reply = bytearray()
                while len(reply) < size:
                    chunk = s.recv(size - len(reply))
                    if not chunk:
                        raise EOFError("peer closed before echo completed")
                    reply.extend(chunk)
            if payload != reply:
                raise ValueError((kind.name, size, len(reply)))
            print(kind.name, size, 'OK', flush=True)

failed = False
for protocol in (socket.SOCK_DGRAM, socket.SOCK_STREAM):
    try:
        test(protocol)
    except (OSError, ValueError, EOFError) as exc:
        print(protocol.name, "FAIL", str(exc), flush=True)
        failed = True
sys.exit(int(failed))
