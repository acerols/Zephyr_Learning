#!/usr/bin/env python3
"""Verify that the SDK GDB can reach main on both QEMU targets."""
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
SDK = ROOT.parent / "sdk-0.17.4"


def check_target(target: str, prefix: str) -> None:
    gdb = SDK / prefix / "bin" / f"{prefix}-gdb"
    elf = ROOT / "build" / target / "zephyr" / "zephyr.elf"
    with tempfile.TemporaryFile(mode="w+b") as log:
        server = subprocess.Popen(
            ["bash", "scripts/lab.sh", "debugserver", target],
            cwd=ROOT,
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        try:
            result = subprocess.run(
                [
                    str(gdb), "--batch", "--nx", str(elf),
                    "-ex", "set tcp auto-retry on",
                    "-ex", "set tcp connect-timeout 30",
                    "-ex", "target remote localhost:1234",
                    "-ex", "break main",
                    "-ex", "continue",
                    "-ex", "detach",
                ],
                capture_output=True,
                text=True,
                timeout=60,
                check=False,
            )
            print(result.stdout, end="")
            print(result.stderr, end="")
            if result.returncode or "Breakpoint 1, main" not in result.stdout:
                raise RuntimeError(f"{target}: GDB did not stop at main")
            # After detaching, give the application time to print its first message.
            time.sleep(2)
            output = os.pread(log.fileno(), os.fstat(log.fileno()).st_size, 0).decode(
                errors="replace"
            )
            print(output)
            if "architecture lab: main" not in output:
                raise RuntimeError(f"{target}: expected application output not found")
        finally:
            try:
                os.killpg(server.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(server.pid, signal.SIGKILL)
                server.wait()
            log.seek(0)
            print(log.read().decode(errors="replace"))


if __name__ == "__main__":
    check_target("rv64", "riscv64-zephyr-elf")
    check_target("cm33", "arm-zephyr-eabi")
