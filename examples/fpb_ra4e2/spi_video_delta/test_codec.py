"""Deterministic host tests for the lossless rectangle codec."""
import random
import unittest

from delta_stream import choose, validate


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

    def test_wrong_reference_fails(self):
        black = bytes(9600)
        white = bytes([255]) * 9600
        with self.assertRaises(ValueError):
            validate(choose(black, black), white, black)


if __name__ == "__main__":
    unittest.main()
