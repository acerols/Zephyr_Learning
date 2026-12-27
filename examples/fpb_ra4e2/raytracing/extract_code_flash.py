# SPDX-License-Identifier: Apache-2.0
"""Extract only FPB-RA4E2 code-flash bytes from a Zephyr ARM ELF."""

import argparse
from pathlib import Path

from elftools.elf.elffile import ELFFile

FLASH_SIZE = 0x20000
RAM_START = 0x20000000
RAM_END = 0x2000A000


def extract(elf_path: Path) -> bytes:
    image = bytearray(b"\xff" * FLASH_SIZE)
    end = 0
    with elf_path.open("rb") as stream:
        elf = ELFFile(stream)
        if elf["e_machine"] != "EM_ARM" or not elf.little_endian:
            raise ValueError("Expected a little-endian ARM ELF")
        for segment in elf.iter_segments():
            if segment["p_type"] != "PT_LOAD" or not segment["p_filesz"]:
                continue
            address = segment["p_paddr"]
            size = segment["p_filesz"]
            # Do not include option-setting memory, data flash, or RAM.
            if address >= FLASH_SIZE:
                continue
            if address + size > FLASH_SIZE:
                raise ValueError("Load segment crosses code-flash boundary")
            image[address:address + size] = segment.data()
            end = max(end, address + size)

    if end < 8:
        raise ValueError("No code-flash vector table found")
    stack = int.from_bytes(image[:4], "little")
    reset = int.from_bytes(image[4:8], "little")
    if not (RAM_START <= stack <= RAM_END and reset & 1 and (reset & ~1) < end):
        raise ValueError("Unexpected initial stack pointer or Thumb reset vector")
    return bytes(image[:end])


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.elf.resolve() == args.output.resolve():
        parser.error("Input and output must differ")
    data = extract(args.elf)
    args.output.write_bytes(data)
    print(f"Code-flash image: {len(data)} bytes (base 0x00000000)")


if __name__ == "__main__":
    main()
