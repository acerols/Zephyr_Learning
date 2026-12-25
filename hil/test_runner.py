"""Host-only tests for HIL configuration, MI parsing and RTT capture."""
import contextlib
import io
import json
from pathlib import Path
import socket
import tempfile
import threading
import unittest
from unittest.mock import patch

import runner


class HilTests(unittest.TestCase):
    def test_config(self):
        import yaml
        config = yaml.safe_load(Path(__file__).with_name("fpb-ra4e2.yml").read_text())
        self.assertEqual(runner.validate(config), config)
        config["breakpoints"] = ["main\nmonitor reset"]
        with self.assertRaises(RuntimeError):
            runner.validate(config)

    def test_rtt_matches_in_order_and_allows_noise(self):
        with contextlib.redirect_stdout(io.StringIO()):
            runner.check_rtt(b"boot\r\nfirst\nextra\nsecond\n", ["first", "second"])
        for data in (b"second\nfirst\n", b"first\n"):
            with self.assertRaises(RuntimeError):
                runner.check_rtt(data, ["first", "second"])

    def test_mi_parser(self):
        self.assertEqual(runner.mi_value('done,bkpt={number="2",type="hw breakpoint"}', "number"), "2")
        stop = '*stopped,reason="breakpoint-hit",bkptno="2",frame={func="worker"}'
        self.assertEqual(runner.mi_value(stop, "reason"), "breakpoint-hit")
        self.assertEqual(runner.mi_value(stop, "bkptno"), "2")
        with self.assertRaises(RuntimeError):
            runner.mi_value('*stopped,reason="signal-received"', "bkptno")

    def test_rtt_socket_streams_all_chunks(self):
        client, peer = socket.socketpair()
        data = b"boot\r\nfirst\nextra\nsecond without newline"
        received_config = []
        sent = threading.Event()
        def sender():
            received_config.append(peer.recv(1024))
            for chunk in (data[:5], data[5:12], data[12:]):
                peer.sendall(chunk)
            sent.set()
        thread = threading.Thread(target=sender)
        thread.start()
        with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()) as output:
            path = Path(temp) / "rtt.log"
            with patch.object(runner.socket, "create_connection", return_value=client):
                receiver = runner.Rtt(0x20001000, path)
                self.assertTrue(sent.wait(1))
                # Wait for the collector to write all bytes, not for arbitrary sleeps.
                import time
                deadline = time.monotonic() + 2
                while (not path.exists() or path.stat().st_size < len(data)) and time.monotonic() < deadline:
                    time.sleep(0.01)
                receiver.close()
            self.assertEqual(path.read_bytes(), data)
            for line in ("boot", "first", "extra", "second without newline"):
                self.assertIn("RTT | " + line, output.getvalue())
        thread.join(timeout=1)
        peer.close()
        self.assertIn(b"SetRTTAddr;0x20001000", received_config[0])


if __name__ == "__main__":
    unittest.main()
