#!/usr/bin/env python3
"""Writes a minimal GameCube DOL for smoke-testing the emulator.

Default program: increments r5 forever and stores it to 0x80003000 (CPU only, no video).

--video program: sets up the video interface for a 640x480 interlaced framebuffer at physical
0x00100000 and keeps redrawing it from the CPU with a moving gradient (luma varies across each
line and with time, chroma varies by row). No GX is involved, so any video backend that shows
the XFB can display it.

Usage: make-test-dol.py [--video] out.dol
"""

import struct
import sys

LOAD_ADDR = 0x80003100

CPU_LOOP = [
    0x3C808000,  # lis   r4, 0x8000
    0x38A00000,  # li    r5, 0
    0x38A50001,  # loop: addi r5, r5, 1
    0x90A43000,  # stw   r5, 0x3000(r4)   -> 0x80003000
    0x4BFFFFF8,  # b     loop
]

VIDEO = [
    # Video interface setup (registers at 0xCC002000).
    0x3C60CC00,  # 0  lis    r3, 0xCC00
    0x60632000,  # 1  ori    r3, r3, 0x2000
    0x38800F06,  # 2  li     r4, 0x0F06       VTR: 240 active lines per field, EQU 6
    0xB0830000,  # 3  sth    r4, 0(r3)
    0x3C801000,  # 4  lis    r4, 0x1000
    0x60848000,  # 5  ori    r4, r4, 0x8000   TFBL: POFF | (0x00100000 >> 5)
    0x9083001C,  # 6  stw    r4, 0x1C(r3)
    0x3C801000,  # 7  lis    r4, 0x1000
    0x60848028,  # 8  ori    r4, r4, 0x8028   BFBL: one line (1280 bytes) further
    0x90830024,  # 9  stw    r4, 0x24(r3)
    0x38C00000,  # 10 li     r6, 0            frame counter
    # frame:
    0x3CA0C010,  # 11 lis    r5, 0xC010       uncached XFB at 0xC0100000
    0x390001E0,  # 12 li     r8, 480          rows
    # row:
    0x39200140,  # 13 li     r9, 320          YUYV words per row
    0x7CCA3378,  # 14 mr     r10, r6          luma starts at the frame counter
    # col:
    0x714B00FF,  # 15 andi.  r11, r10, 0xFF   Y
    0x556CC00E,  # 16 rlwinm r12, r11, 24, 0, 7      Y << 24
    0x516C442E,  # 17 rlwimi r12, r11, 8, 16, 23     | Y << 8
    0x658C0080,  # 18 oris   r12, r12, 0x0080        | U = 0x80
    0x710D00FF,  # 19 andi.  r13, r8, 0xFF           V from the row
    0x7D8C6B78,  # 20 or     r12, r12, r13
    0x91850000,  # 21 stw    r12, 0(r5)
    0x38A50004,  # 22 addi   r5, r5, 4
    0x394A0001,  # 23 addi   r10, r10, 1
    0x3529FFFF,  # 24 addic. r9, r9, -1
    0x4082FFD8,  # 25 bne    col
    0x3508FFFF,  # 26 addic. r8, r8, -1
    0x4082FFC8,  # 27 bne    row
    0x38C60002,  # 28 addi   r6, r6, 2
    0x4BFFFFB8,  # 29 b      frame
]


def main() -> None:
    args = sys.argv[1:]
    video = "--video" in args
    args = [a for a in args if a != "--video"]
    if len(args) != 1:
        sys.exit(__doc__)

    code = VIDEO if video else CPU_LOOP
    text = b"".join(struct.pack(">I", word) for word in code)
    text += b"\0" * (-len(text) % 32)

    header = bytearray(0x100)
    struct.pack_into(">I", header, 0x00, 0x100)        # text0 file offset
    struct.pack_into(">I", header, 0x48, LOAD_ADDR)    # text0 load address
    struct.pack_into(">I", header, 0x90, len(text))    # text0 size
    struct.pack_into(">I", header, 0xE0, LOAD_ADDR)    # entry point

    with open(args[0], "wb") as f:
        f.write(header)
        f.write(text)


if __name__ == "__main__":
    main()
