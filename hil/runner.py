#!/usr/bin/env python3
"""FPB-RA4E2 hardware-in-the-loop runner (J-Link GDB/RTT)."""

import argparse
import json
import os
from pathlib import Path
import queue
import re
import socket
import subprocess
import threading
import time

HOST = "127.0.0.1"
GDB_PORT = 2331
RTT_PORT = 19021


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def seconds(value, name, maximum):
    require(type(value) is int and 1 <= value <= maximum,
            f"{name} must be an integer in 1..{maximum}")
    return value


def validate(config):
    require(isinstance(config, dict) and set(config) ==
            {"breakpoints", "breakpoint_timeout_seconds", "rtt"},
            "Unexpected or missing HIL configuration keys")
    bps = config["breakpoints"]
    require(isinstance(bps, list) and len(bps) <= 8,
            "Specify at most eight sequential breakpoints")
    for bp in bps:
        require(isinstance(bp, str) and
                re.fullmatch(r"(?:[A-Za-z_][A-Za-z0-9_]*|[A-Za-z0-9_./-]+:[1-9][0-9]*)", bp),
                f"Invalid breakpoint: {bp!r}")
    bpt = seconds(config["breakpoint_timeout_seconds"], "breakpoint timeout", 30)
    rtt = config["rtt"]
    require(isinstance(rtt, dict) and set(rtt) == {"capture_seconds", "expected"},
            "RTT requires capture_seconds and expected")
    cap = seconds(rtt["capture_seconds"], "RTT capture duration", 60)
    expected = rtt["expected"]
    require(isinstance(expected, list) and len(expected) <= 50 and
            expected and all(isinstance(s, str) and s for s in expected),
            "RTT expected must be a non-empty list of literal strings")
    require(len(bps) * bpt + cap <= 300, "Combined test duration exceeds 300 seconds")
    return config


def check_rtt(data, expected):
    """Match literal messages in sequence, never filter the captured output."""
    position = 0
    for message in expected:
        marker = message.encode("utf-8")
        index = data.find(marker, position)
        require(index >= 0, f"Missing/out-of-order RTT message: {message!r}")
        print(f"PASS RTT: {message}", flush=True)
        position = index + len(marker)


def mi_value(record, field):
    # MI encodes fields with C-string quoting. Values used here are plain ASCII.
    match = re.search(r'(?:^|[,{}])' + re.escape(field) + r'="([^"\\]*)"', record)
    require(match is not None, f"Missing MI field {field}: {record}")
    return match.group(1)


class Gdb:
    def __init__(self, elf, log):
        self.proc = subprocess.Popen(
            ["gdb-multiarch", "--nx", "--quiet", "--interpreter=mi2", str(elf)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, encoding="utf-8", errors="replace", bufsize=1)
        self.lines = queue.Queue()
        self.stops = []
        self.token = 0
        self.log = log
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self):
        with self.log.open("w", encoding="utf-8") as log:
            for line in self.proc.stdout:
                log.write(line)
                log.flush()
                print("GDB | " + line.rstrip("\n"), flush=True)
                self.lines.put(line.rstrip("\r\n"))
        self.lines.put(None)

    def _next(self, deadline):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("GDB response timed out")
        try:
            line = self.lines.get(timeout=remaining)
        except queue.Empty:
            raise TimeoutError("GDB response timed out") from None
        require(line is not None, "GDB exited unexpectedly")
        return line

    def command(self, command, timeout=30):
        self.token += 1
        token = str(self.token)
        self.proc.stdin.write(token + command + "\n")
        self.proc.stdin.flush()
        deadline = time.monotonic() + timeout
        while True:
            line = self._next(deadline)
            if line.startswith("*stopped"):
                self.stops.append(line)
            if line.startswith(token + "^"):
                reply = line[len(token) + 1:]
                require(reply.split(",", 1)[0] in {"done", "running", "connected", "exit"},
                        f"GDB command failed: {command}: {reply}")
                return reply

    def console(self, text, timeout=30):
        return self.command("-interpreter-exec console " + json.dumps(text), timeout)

    def resume(self):
        self.stops.clear()
        self.command("-exec-continue")

    def wait_stop(self, timeout):
        deadline = time.monotonic() + timeout
        while not self.stops:
            line = self._next(deadline)
            if line.startswith("*stopped"):
                self.stops.append(line)
        return self.stops.pop(0)

    def run_window(self, duration):
        """Keep GDB connected while the target emits RTT output."""
        self.resume()
        deadline = time.monotonic() + duration
        while True:
            require(not self.stops, f"Unexpected target stop: {self.stops}")
            try:
                line = self._next(deadline)
            except TimeoutError:
                break
            require(not line.startswith("*stopped"), f"Unexpected target stop: {line}")
        self.command("-exec-interrupt")
        stopped = self.wait_stop(10)
        require(mi_value(stopped, "reason") == "signal-received",
                f"Unexpected stop at end of RTT window: {stopped}")

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.thread.join(timeout=3)
        self.proc.stdin.close()
        self.proc.stdout.close()


class Rtt:
    """Receive channel 0 over the J-Link server's localhost TCP stream."""

    def __init__(self, address, log):
        deadline = time.monotonic() + 15
        while True:
            try:
                self.sock = socket.create_connection((HOST, RTT_PORT), timeout=1)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.2)
        # The optional SEGGER configuration must be sent within 100 ms.
        self.sock.sendall(f"$$SEGGER_TELNET_ConfigStr=RTTCh;0;SetRTTAddr;0x{address:x}$$".encode("ascii"))
        self.sock.settimeout(0.2)
        self.log = log
        self.stop = threading.Event()
        self.error = None
        self.thread = threading.Thread(target=self._receive, daemon=True)
        self.thread.start()

    def _receive(self):
        pending = b""
        try:
            with self.log.open("wb") as raw_log:
                while not self.stop.is_set():
                    try:
                        data = self.sock.recv(4096)
                    except socket.timeout:
                        continue
                    if not data:
                        raise RuntimeError("RTT TCP stream closed before the end of capture")
                    raw_log.write(data)
                    raw_log.flush()
                    pending += data
                    while b"\n" in pending:
                        line, pending = pending.split(b"\n", 1)
                        # Prefix all lines so target text is not a workflow command.
                        print("RTT | " + line.decode("utf-8", errors="replace").rstrip("\r"),
                              flush=True)
        except (OSError, RuntimeError) as exc:
            if not self.stop.is_set():
                self.error = exc
        finally:
            if pending:
                print("RTT | " + pending.decode("utf-8", errors="replace"), flush=True)

    def close(self):
        self.stop.set()
        self.thread.join(timeout=2)
        self.sock.close()
        require(not self.thread.is_alive(), "RTT collector did not stop")
        if self.error:
            raise self.error


def port_free(port):
    # Bind check avoids opening a probe connection to the GDB protocol.
    with socket.socket() as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((HOST, port))


def run_hardware(config, elf, output_dir, program):
    output_dir.mkdir(parents=True, exist_ok=True)
    port_free(GDB_PORT)
    port_free(RTT_PORT)
    server_log = output_dir / "jlink.log"
    with server_log.open("w", encoding="utf-8") as log:
        server = subprocess.Popen(
            ["JLinkGDBServer", "-device", "R7FA4E2B9", "-if", "SWD", "-speed", "4000",
             "-port", str(GDB_PORT), "-RTTTelnetPort", str(RTT_PORT),
             "-localhostonly", "1", "-noreset", "-noir", "-halt", "-nogui", "-vd"],
            stdout=log, stderr=subprocess.STDOUT)
        gdb = None
        rtt = None
        try:
            gdb = Gdb(elf, output_dir / "gdb.log")
            gdb.command("-gdb-set mi-async on")
            gdb.console("set tcp auto-retry on")
            gdb.console("set tcp connect-timeout 30")
            gdb.command(f"-target-select remote {HOST}:{GDB_PORT}", timeout=40)
            gdb.console("monitor halt")
            cpuid = int(mi_value(gdb.command(
                '-data-evaluate-expression "*(unsigned int *)0xe000ed00"'), "value"), 0)
            print(f"CPUID=0x{cpuid:08x}", flush=True)
            require(cpuid >> 24 == 0x41 and (cpuid >> 4) & 0xfff == 0xd21,
                    "Expected Arm Cortex-M33")
            gdb.console("info registers")
            print("PASS: Cortex-M33 CPUID and register access", flush=True)

            if not program:
                gdb.command("-target-detach")
                print("Attach-only validation complete. Firmware was not programmed.", flush=True)
                return

            gdb.console("monitor reset")
            gdb.command("-target-download", timeout=120)
            gdb.console("monitor reset")
            gdb.console("monitor halt")
            address = int(mi_value(gdb.command(
                '-data-evaluate-expression "(unsigned long)&_SEGGER_RTT"'), "value"), 0)
            # Invalidate old RTT control-block ID before the new firmware starts.
            # The Zephyr image initializes this RAM again during its own startup.
            require(0x20000000 <= address < 0x2000a000, "RTT control block not in SRAM")
            gdb.command(f"-data-write-memory-bytes 0x{address:x} " + "00" * 16)
            rtt = Rtt(address, output_dir / "rtt.log")

            for location in config["breakpoints"]:
                inserted = gdb.command("-break-insert -h " + json.dumps(location))
                number = mi_value(inserted, "number")
                gdb.resume()
                stopped = gdb.wait_stop(config["breakpoint_timeout_seconds"])
                require(mi_value(stopped, "reason") == "breakpoint-hit" and
                        mi_value(stopped, "bkptno") == number,
                        f"Did not reach {location}: {stopped}")
                print(f"PASS breakpoint: {location}", flush=True)
                gdb.command(f"-break-delete {number}")

            gdb.run_window(config["rtt"]["capture_seconds"])
            # Drain bytes already emitted while the processor is halted.
            time.sleep(0.5)
            rtt.close()
            rtt = None
            check_rtt((output_dir / "rtt.log").read_bytes(), config["rtt"]["expected"])
            gdb.command("-target-detach")
            print("PASS: all configured breakpoints and RTT messages", flush=True)
        finally:
            try:
                if rtt is not None:
                    rtt.close()
            finally:
                try:
                    if gdb is not None:
                        gdb.close()
                finally:
                    if server.poll() is None:
                        server.terminate()
                        try:
                            server.wait(timeout=3)
                        except subprocess.TimeoutExpired:
                            server.kill()
                            server.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    prepare = sub.add_parser("prepare")
    prepare.add_argument("yaml", type=Path)
    prepare.add_argument("json", type=Path)
    run = sub.add_parser("run")
    run.add_argument("json", type=Path)
    run.add_argument("elf", type=Path)
    run.add_argument("output_dir", type=Path)
    run.add_argument("--program", action="store_true")
    args = parser.parse_args()
    if args.action == "prepare":
        import yaml  # Only required on the hosted build machine.
        config = validate(yaml.safe_load(args.yaml.read_text(encoding="utf-8")))
        args.json.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
        print(f"Validated HIL configuration: {args.yaml}", flush=True)
        return
    config = validate(json.loads(args.json.read_text(encoding="utf-8")))
    if args.program:
        require(os.environ.get("WRITE_CONFIRMATION") == "FLASH",
                "Firmware writing requires explicit FLASH confirmation")
    run_hardware(config, args.elf.resolve(), args.output_dir.resolve(), args.program)


if __name__ == "__main__":
    main()
