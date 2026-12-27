"""Lossless monochrome dirty rectangles with optional PackBits encoding."""
import struct

STRIDE, HEIGHT = 30, 320

def packbits(data):
    result = bytearray()
    i = 0
    while i < len(data):
        j = i + 1
        while j < min(len(data), i + 128) and data[j] == data[i]:
            j += 1
        if j - i >= 3:
            result.extend((0x80 | (j-i-1), data[i]))
            i = j
            continue
        j = i
        while j < min(len(data), i+128):
            if j+2 < len(data) and data[j] == data[j+1] == data[j+2]:
                break
            j += 1
        result.append(j-i-1)
        result.extend(data[i:j])
        i = j
    return bytes(result)

def rectangle(frame, x, y, w, h):
    raw = b"".join(frame[r*STRIDE+x:r*STRIDE+x+w] for r in range(y, y+h))
    packed = packbits(raw)
    codec, data = (1, packed) if len(packed) < len(raw) else (0, raw)
    return struct.pack("<BHBHBH", x, y, w, h, codec, len(data)) + data

def choose(frame, previous):
    if previous is None:
        return rectangle(frame, 0, 0, STRIDE, HEIGHT)
    changed = []
    for y in range(HEIGHT):
        a, b = frame[y*STRIDE:(y+1)*STRIDE], previous[y*STRIDE:(y+1)*STRIDE]
        if a != b:
            left = next(i for i in range(STRIDE) if a[i] != b[i])
            right = next(i for i in range(STRIDE-1, -1, -1) if a[i] != b[i])
            changed.append((y, left, right))
    if not changed:
        return b""
    # Pick the lowest estimated wire plus display time among rectangle groupings.
    candidates = []
    for height in (16, 32, 64, 320):
        rects = []
        pixels = 0
        for begin in range(0, HEIGHT, height):
            group = [(y, x0, x1) for y, x0, x1 in changed if begin <= y < begin+height]
            if group:
                y, last = group[0][0], group[-1][0]
                x = min(g[1] for g in group)
                w = max(g[2] for g in group) - x + 1
                h = last-y+1
                rects.append(rectangle(frame,x,y,w,h))
                pixels += w*h*8
        data = b"".join(rects)
        if len(data) <= 9800:
            candidates.append((len(data)*3.333 + pixels*0.39 + len(rects)*350, data))
    return min(candidates, key=lambda a:a[0])[1]

def validate(data, previous, expected):
    out = bytearray(previous if previous is not None else bytes(9600))
    i=0
    while i < len(data):
        x,y,w,h,codec,n=struct.unpack_from("<BHBHBH",data,i)
        i+=9
        enc=data[i:i+n]
        i+=n
        if codec:
            raw=bytearray()
            j=0
            while j<len(enc):
                hdr=enc[j];j+=1
                count=(hdr&127)+1
                if hdr&128:
                    raw.extend([enc[j]]*count);j+=1
                else:
                    raw.extend(enc[j:j+count]);j+=count
        else:
            raw=enc
        if len(raw) != w*h:
            raise ValueError("Rectangle size mismatch")
        for row in range(h):
            out[(y+row)*STRIDE+x:(y+row)*STRIDE+x+w]=raw[row*w:(row+1)*w]
    if out != expected:
        raise ValueError("Reconstructed frame differs from source")
