"""Write one synthetic Ethernet II packet in classic pcap. No socket I/O."""
import struct
import sys
import zlib


def checksum(data):
    data += bytes(len(data) % 2)
    total = sum(n for n, in struct.iter_unpack("!H", data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return total ^ 65535


def frame():
    pair = bytes.fromhex("c0 a8 64 19 c0 a8 64 04")
    payload = b"ABCD"
    length = 8 + len(payload)
    udp = struct.pack("!HHH", 49152, 4242, length)
    pseudo = pair + struct.pack("!BBH", 0, 17, length)
    check = checksum(pseudo + udp + bytes(2) + payload) or 65535
    udp += struct.pack("!H", check) + payload
    ip = struct.pack("!BBHHHBB", 0x45, 0, 20 + length, 0x1234, 0x4000, 64, 17)
    ip += struct.pack("!H", checksum(ip + bytes(2) + pair)) + pair
    eth = bytes.fromhex("020000000004 020000000019 0800")
    packet = (eth + ip + udp).ljust(60, bytes(1))
    assert checksum(ip) == checksum(pseudo + udp) == 0
    assert ip[10:12].hex() == "df2a" and check == 0x614e
    return packet


if __name__ == "__main__":
    data = frame()
    fcs = struct.pack("<I", zlib.crc32(data))
    assert fcs.hex() == "c3b8797e"
    with open(sys.argv[1], "xb") as out:
        out.write(struct.pack("<IHHIIII", 0xa1b2c3d4, 2, 4, 0, 0, 65535, 1))
        out.write(struct.pack("<IIII", 0, 0, len(data), len(data)))
        out.write(data)
    print("pcap frame:", len(data), "bytes; omitted FCS:", fcs.hex())
