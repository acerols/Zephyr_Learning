"""Deterministic host tests for the lossless rectangle codec."""
import random
import struct
import unittest

from delta_stream import choose, validate
from stream import checksum


class DeltaCodecTests(unittest.TestCase):
    def test_roundtrips(self):
        rng = random.Random(123)
        black = bytes(9600)
        white = bytes([255]) * 9600
        random_frame = bytes(rng.randrange(256) for _ in range(9600))
        corner = bytearray(black)
        corner[-1] = 128
        cases = [
            (None, black), (None, white), (None, random_frame),
            (black, black), (black, white), (black, corner),
            (random_frame, black), (white, random_frame),
            (random_frame, bytes(rng.randrange(256) for _ in range(9600))),
        ]
        for previous, frame in cases:
            with self.subTest(previous=previous is not None):
                data = choose(frame, previous)
                self.assertLessEqual(len(data), 9800)
                validate(data, previous, frame)
        self.assertEqual(choose(black, black), b"")

    def test_documented_packets(self):
        black = bytes(9600)
        zmon = b"ZMON" + struct.pack("<I", 0) + black + struct.pack("<I", checksum(black))
        self.assertEqual(len(zmon), 9612)
        self.assertEqual(zmon[-4:], bytes.fromhex("c5 bb 5d 0e"))

        frame = bytearray(black)
        frame[10 * 30 + 2] = 0xA1
        payload = choose(bytes(frame), black)
        validate(payload, black, frame)
        packet = b"ZDEL" + struct.pack("<II", 1, len(payload)) + payload
        packet += struct.pack("<I", checksum(payload))
        self.assertEqual(packet, bytes.fromhex(
            "5a 44 45 4c 01 00 00 00 0a 00 00 00 "
            "02 0a 00 01 01 00 00 01 00 a1 23 fd 4b 68"))

        payload = choose(bytes(frame), bytes(frame))
        packet = b"ZDEL" + struct.pack("<II", 2, len(payload)) + payload
        packet += struct.pack("<I", checksum(payload))
        self.assertEqual(packet, bytes.fromhex(
            "5a 44 45 4c 02 00 00 00 00 00 00 00 c5 9d 1c 81"))

    def test_fnv1a_known_values(self):
        self.assertEqual(checksum(b""), 0x811C9DC5)
        self.assertEqual(checksum(b"a"), 0xE40C292C)
        self.assertEqual(checksum(b"ab"), 0x4D2505CA)
        self.assertEqual(checksum(b"abc"), 0x1A47E90B)
        self.assertEqual(checksum(b"hello"), 0x4F9F2CAB)

    def test_wrong_reference_fails(self):
        black = bytes(9600)
        white = bytes([255]) * 9600
        with self.assertRaises(ValueError):
            validate(choose(black, black), white, black)


if __name__ == "__main__":
    unittest.main()
