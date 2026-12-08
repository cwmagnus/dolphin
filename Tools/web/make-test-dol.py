#!/usr/bin/env python3
"""Writes a minimal GameCube DOL for smoke-testing the emulator core.

The program increments r5 forever and stores it to 0x80003000, so the CPU is busy and RAM
changes. Usage: make-test-dol.py out.dol
"""

import struct
import sys

LOAD_ADDR = 0x80003100

CODE = [
    0x3C808000,  # lis   r4, 0x8000
    0x38A00000,  # li    r5, 0
    0x38A50001,  # loop: addi r5, r5, 1
    0x90A43000,  # stw   r5, 0x3000(r4)   -> 0x80003000
    0x4BFFFFF8,  # b     loop
]


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(__doc__)

    text = b"".join(struct.pack(">I", word) for word in CODE)
    text += b"\0" * (-len(text) % 32)

    header = bytearray(0x100)
    struct.pack_into(">I", header, 0x00, 0x100)        # text0 file offset
    struct.pack_into(">I", header, 0x48, LOAD_ADDR)    # text0 load address
    struct.pack_into(">I", header, 0x90, len(text))    # text0 size
    struct.pack_into(">I", header, 0xE0, LOAD_ADDR)    # entry point

    with open(sys.argv[1], "wb") as f:
        f.write(header)
        f.write(text)


if __name__ == "__main__":
    main()
