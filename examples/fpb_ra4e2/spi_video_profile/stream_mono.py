"""Fixed-size monochrome frames, MSB first, one ACK per full frame."""
import struct
import subprocess
import time
from stream import checksum

WIDTH, HEIGHT = 240, 320
FRAME_BYTES = WIDTH * HEIGHT // 8

def frames(path, limit):
    args = [
        "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-ss", "35",
        "-i", str(path), "-map", "0:v:0", "-an", "-vf",
        "fps=30,transpose=2,scale=240:320:flags=lanczos,format=gray,lut=y='if(gte(val,128),255,0)',format=monob",
        "-frames:v", str(limit), "-f", "rawvideo", "-"
    ]
    with subprocess.Popen(args, stdout=subprocess.PIPE) as process:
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

def transmit(link, path, expected=300):
    total = wire_bytes = 0
    start = time.monotonic()
    for seq, frame in enumerate(frames(path, expected)):
        packet = b"ZMON" + struct.pack("<I", seq) + frame + struct.pack("<I", checksum(frame))
        link.send(packet)
        link.wait_for(f"FRAME {seq} PASS".encode(), 5)
        total += 1
        wire_bytes += len(packet)
        if total <= 5 or total % 30 == 0:
            elapsed = time.monotonic() - start
            print(f"PROGRESS total={total} elapsed={elapsed:.3f}s fps={total/elapsed:.2f}", flush=True)
    elapsed = time.monotonic() - start
    assert total == expected, (total, expected)
    print(f"STREAM PASS frames={total} elapsed={elapsed:.3f}s fps={total/elapsed:.2f} wire_bytes={wire_bytes}", flush=True)

if __name__ == "__main__":
    import argparse
    from stream import Link
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--video", required=True)
    parser.add_argument("--frames", type=int, default=120)
    args = parser.parse_args()
    link = Link(args.port)
    try:
        print("Reset the board now.", flush=True)
        link.wait_for(b"VIDEO READY", 20)
        transmit(link, args.video, args.frames)
    finally:
        link.close()
