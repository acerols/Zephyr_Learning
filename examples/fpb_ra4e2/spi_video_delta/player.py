#!/usr/bin/env python3
"""Play a local video as 240x320 monochrome frames over a Linux serial port."""
import argparse
import struct
import subprocess
import time
from queue import Empty, Full, Queue
from threading import Event, Thread

from delta_stream import choose, validate
from stream import Link, checksum

FRAME_BYTES = 240 * 320 // 8


def frames(path, fps, seek, limit):
    command = [
        "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-ss", str(seek),
        "-i", path, "-map", "0:v:0", "-an", "-vf",
        f"fps={fps},transpose=2,scale=240:320:flags=lanczos,format=gray,"
        "lut=y='if(gte(val,128),255,0)',format=monob",
    ]
    if limit is not None:
        command.extend(["-frames:v", str(limit)])
    command.extend(["-f", "rawvideo", "-"])
    with subprocess.Popen(command, stdout=subprocess.PIPE) as process:
        try:
            while True:
                frame = process.stdout.read(FRAME_BYTES)
                if not frame:
                    if process.wait() != 0:
                        raise RuntimeError("FFmpeg failed")
                    return
                if len(frame) != FRAME_BYTES:
                    raise RuntimeError("Incomplete frame")
                yield frame
        finally:
            if process.poll() is None:
                process.stdout.close()
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def packets(args):
    previous = None
    for seq, frame in enumerate(frames(args.video, args.fps, args.seek, args.frames)):
        data = choose(frame, previous)
        validate(data, previous, frame)
        packet = b"ZDEL" + struct.pack("<II", seq, len(data)) + data
        packet += struct.pack("<I", checksum(data))
        yield packet
        previous = frame


def play(link, args):
    queue = Queue(maxsize=120)
    stop = Event()

    def put(item):
        while not stop.is_set():
            try:
                queue.put(item, timeout=0.2)
                return True
            except Full:
                pass
        return False

    def producer():
        source = packets(args)
        try:
            for packet in source:
                if not put(packet):
                    return
            put(None)
        except Exception as exc:
            put(exc)
        finally:
            source.close()

    thread = Thread(target=producer, daemon=True)
    thread.start()
    started = time.monotonic()
    wire = count = late = 0
    try:
        while True:
            try:
                packet = queue.get(timeout=10)
            except Empty as exc:
                raise RuntimeError("Video producer timed out") from exc
            if packet is None:
                break
            if isinstance(packet, Exception):
                raise packet
            frame_start = time.monotonic()
            link.send(packet)
            link.wait_for(f"FRAME {count} PASS".encode(), 5)
            wire += len(packet)
            count += 1
            remaining = 1 / args.fps - (time.monotonic() - frame_start)
            if remaining > 0 and not args.unpaced:
                time.sleep(remaining)
            elif remaining < 0:
                late += 1
            if count % 150 == 0:
                elapsed = time.monotonic() - started
                print(f"PROGRESS total={count} elapsed={elapsed:.3f}s "
                      f"fps={count/elapsed:.2f} late={late}", flush=True)
        elapsed = time.monotonic() - started
        if count == 0 or (args.frames is not None and count != args.frames):
            raise RuntimeError(f"Unexpected frame count: {count}")
        print(f"STREAM PASS frames={count} elapsed={elapsed:.3f}s "
              f"fps={count/elapsed:.2f} wire_bytes={wire} late={late}", flush=True)
    finally:
        stop.set()
        thread.join(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--video", required=True, help="Local, authorized video file")
    parser.add_argument("--port", help="Linux serial device, for example /dev/ttyUSB0")
    parser.add_argument("--fps", type=float, default=30, help="Source and playback FPS")
    parser.add_argument("--seek", type=float, default=0, help="Start position in seconds")
    parser.add_argument("--frames", type=int, help="Optional exact frame limit")
    parser.add_argument("--unpaced", action="store_true", help="Transfer as fast as possible")
    parser.add_argument("--verify-only", action="store_true", help="Verify encoding without hardware")
    args = parser.parse_args()
    if not 0 < args.fps <= 60 or args.seek < 0 or (args.frames is not None and args.frames < 1):
        parser.error("Invalid FPS, seek or frame count")
    if args.verify_only:
        count = wire = 0
        for packet in packets(args):
            count += 1
            wire += len(packet)
        if not count or (args.frames is not None and count != args.frames):
            raise RuntimeError(f"Unexpected frame count: {count}")
        print(f"ENCODE PASS frames={count} wire_bytes={wire}")
        return
    if not args.port:
        parser.error("--port is required unless --verify-only")
    link = Link(args.port)
    try:
        print("Reset the board now if VIDEO READY has not been emitted.", flush=True)
        link.wait_for(b"VIDEO READY", 20)
        play(link, args)
    finally:
        link.close()


if __name__ == "__main__":
    main()
