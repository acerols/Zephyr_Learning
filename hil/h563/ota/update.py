"""Run from ~/h563-lab with buildenv/bin/python on the Pi, on an isolated lab LAN."""
import argparse
import os
import hashlib
import ipaddress
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import time

import cbor2

parser = argparse.ArgumentParser()
parser.add_argument("ip", type=ipaddress.IPv4Address)
parser.add_argument("action", choices=("list", "test", "confirm", "reboot"))
parser.add_argument("file", type=Path, nargs="?")
args = parser.parse_args()
ip = str(args.ip)
if not args.ip.is_private or args.ip.is_loopback or args.ip.is_multicast:
    parser.error("Use the board IPv4 on the lab LAN")
subprocess.run(["ping", "-c", "1", "-W", "2", ip], check=True, stdout=subprocess.DEVNULL)
neighbor = subprocess.check_output(["ip","neigh","show",ip,"dev","eth0"], text=True)
expected = os.getenv("NUCLEO_MAC", "").lower()
if not re.fullmatch(r"(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", expected):
    parser.error("Set NUCLEO_MAC from net iface")
if "lladdr " + expected not in neighbor.lower():
    sys.exit("NUCLEO MAC mismatch")
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.connect((ip, 1337))
seq = 0

def rpc(group, command, payload=None, attempts=1):
    global seq
    seq = (seq+1) % 256
    op = 0 if payload is None else 2
    body = cbor2.dumps(payload or {})
    packet = struct.pack(">BBHHBB",op,0,len(body),group,seq,command) + body
    for _ in range(attempts):
        s.send(packet)
        deadline = time.monotonic()+4
        while time.monotonic() < deadline:
            s.settimeout(max(.01, deadline-time.monotonic()))
            try:
                resp = s.recv(2048)
            except ConnectionRefusedError:
                sys.exit("UDP port closed. Check ota status on the NUCLEO.")
            except TimeoutError:
                break
            if len(resp)<8:
                continue
            rop,_,n,g,q,c = struct.unpack(">BBHHBB",resp[:8])
            if (rop,g,q,c,n)!=(op+1,group,seq,command,len(resp)-8):
                continue
            out = cbor2.loads(resp[8:]) if n else {}
            if out.get("rc") or out.get("err"):
                sys.exit(f"SMP error {out}")
            return out
    sys.exit("No SMP reply, inspect current state before retry")

def images():
    slots = rpc(1,0)["images"]
    for item in slots:
        print({**item, "hash": item["hash"].hex()},flush=True)
    return {i["slot"]:i for i in slots}

def check(ok, msg):
    if not ok:
        sys.exit(msg)

slots = images()
if args.action == "list":
    sys.exit()
if args.action == "reboot":
    check(slots[0].get("confirmed") and not slots.get(1,{}).get("pending"),"Unsafe reset")
    print(rpc(0,5,{}))
    sys.exit()
check(args.file is not None, "Signed bin is required")
image = args.file.read_bytes()
check(1024<len(image)<0xe0000 and struct.unpack_from("<H",image,8)[0]==1024,"Invalid layout")
result = subprocess.check_output([sys.executable,"bootloader/mcuboot/scripts/imgtool.py",
    "verify","-k","ota/public.pem",str(args.file)],text=True)
digest = bytes.fromhex(re.search(r"Image digest: ([0-9a-f]{64})",result)[1])
version = struct.unpack_from("<BBH",image,20)
if args.action == "confirm":
    check(slots[0]["hash"]==digest and slots[0].get("active"),"Wrong running image")
    rpc(1,0,{"confirm":True})
    check(images()[0].get("confirmed"),"Confirmation failed")
    sys.exit()

check(slots[0].get("confirmed") and not slots.get(1,{}).get("pending"),"Unsafe upload")
check(version>tuple(map(int,slots[0]["version"].split("+")[0].split("."))),"Need newer version")
off = 0
start = time.monotonic()
while off<len(image):
    data = image[off:off+1024]
    req = {"off":off,"data":data}
    if not off:
        req.update(image=0,len=len(image),sha=hashlib.sha256(image).digest(),upgrade=True)
    nxt = rpc(1,1,req,attempts=3)["off"]
    check(off<nxt<=len(image),"Unexpected upload offset")
    off = nxt
print(f"Uploaded {off} bytes in {time.monotonic()-start:.2f} s")
check(images()[1]["hash"]==digest, "Secondary hash mismatch")
rpc(1,0,{"hash":digest,"confirm":False})
check(images()[1].get("pending"),"Test not pending")
print("Test requested. Resetting board.")
print(rpc(0,5,{}))
