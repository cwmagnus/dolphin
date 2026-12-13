#!/usr/bin/env python3
"""Writes a minimal GameCube DOL for smoke-testing the emulator.

Default program: increments r5 forever and stores it to 0x80003000 (CPU only, no video).

--video program: sets up the video interface for a 640x480 interlaced framebuffer at physical
0x00100000 and keeps redrawing it from the CPU with a moving gradient (luma varies across each
line and with time, chroma varies by row). No GX is involved, so any video backend that shows
the XFB can display it.

--gx program: draws an animated, vertex-colored triangle with the GPU (TEV, EFB, EFB -> XFB
copy), to test video backends. See gx_command_list().

--bench program: CPU benchmark loop (see bench_program()); compare emulation speed.
--bench-blocks: the same loop split into short blocks (see bench_blocks_program()).
--bench-fp: FP benchmark loop (see bench_fp_program()); buffer loads/stores plus add/sub/mul/fma
chains, the shape of real game FP code (e.g. vertex transforms).
--bench-fp-nofma: the same loop with the fmadds replaced by an fadds, to isolate the FMA cost.

--selftest[=SEED] program: random integer instruction sequence that dumps the registers and sets
a done flag (see selftest_program()). The headless build prints a checksum when it finishes;
compare it across CPU cores (-C Dolphin.Core.CPUCore=0/5/6).

Usage: make-test-dol.py [--video | --gx | --bench | --bench-blocks | --bench-fp | --selftest[=SEED]]
  out.dol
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


# ---- --gx program -------------------------------------------------------------------------------
#
# Draws a vertex-colored triangle with the GPU every frame: sets up the CP/PI command FIFO, then
# repeatedly sends a command list (vertex format, transform, TEV pass-through of the rasterized
# color, one triangle, EFB -> XFB copy with clear) through the write-gather pipe. The first
# vertex's red component changes every frame, so the image animates. This exercises shader
# generation, EFB rendering and EFB copies in the video backend.

DATA_ADDR = 0x80004000
FIFO_PHYS = 0x00200000
FIFO_SIZE = 0x10000
XFB_PHYS = 0x00100000


def _u32(v):
    return struct.pack(">I", v & 0xFFFFFFFF)


def _f32(v):
    return struct.pack(">f", v)


def _cp(reg, value):
    return b"\x08" + bytes([reg]) + _u32(value)


def _xf(address, values):
    data = b"\x10" + _u32(((len(values) - 1) << 16) | address)
    for v in values:
        data += _f32(v) if isinstance(v, float) else _u32(v)
    return data


def _bp(reg, value):
    return b"\x61" + _u32((reg << 24) | (value & 0xFFFFFF))


def gx_command_list():
    """Returns (command bytes, offset of the animated red byte)."""
    cmds = b""
    # Vertex format 0: direct f32 xyz position + direct RGBA8 color.
    cmds += _cp(0x50, (1 << 9) | (1 << 13))  # VCD_LO
    cmds += _cp(0x60, 0)  # VCD_HI
    cmds += _cp(0x70, (1 << 30) | (5 << 14) | (1 << 13) | (4 << 1) | 1)  # VAT_A
    cmds += _cp(0x80, 0)
    cmds += _cp(0x90, 0)
    cmds += _cp(0x30, 0)  # MATINDEX_A
    cmds += _cp(0x40, 0)  # MATINDEX_B
    # Transform: identity position matrix, orthographic projection of 640x480 to clip space.
    cmds += _xf(0x0000, [1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0])
    cmds += _xf(0x1018, [0])  # matrix index A
    cmds += _xf(0x1019, [0])  # matrix index B
    cmds += _xf(0x101A, [320.0, -240.0, 16777215.0, 342.0 + 320.0, 342.0 + 240.0, 16777215.0])
    cmds += _xf(0x1020, [2.0 / 640, -1.0, -2.0 / 480, 1.0, 0.0, -0.5, 1])  # ortho
    cmds += _xf(0x1008, [1])  # one color, no normals or textures
    cmds += _xf(0x1009, [1])  # one color channel
    cmds += _xf(0x100E, [1])  # color0: material color from vertex, no lighting
    cmds += _xf(0x100F, [0])
    cmds += _xf(0x1010, [1])  # alpha0: likewise
    cmds += _xf(0x1011, [0])
    cmds += _xf(0x103F, [0])  # no texgens
    # Pixel pipeline: one TEV stage outputting the rasterized color.
    cmds += _bp(0x00, 1 << 4)  # GENMODE: 1 color channel, 1 TEV stage, no culling
    cmds += _bp(0x28, 0x3F)  # TREF: no texture, color channel 0
    cmds += _bp(0xC0, (1 << 19) | (15 << 12) | (15 << 8) | (15 << 4) | 10)  # color = RASC
    cmds += _bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4))  # alpha = RASA
    cmds += _bp(0xF6, 0x4)  # swap table 0: R G
    cmds += _bp(0xF7, 0xE)  #               B A
    cmds += _bp(0xF3, 7 << 19 | 7 << 16)  # alpha test: always
    cmds += _bp(0x40, 0)  # no depth test
    cmds += _bp(0x41, (1 << 4) | (1 << 3))  # color and alpha updates, no blending
    cmds += _bp(0x43, 0)  # RGB8_Z24
    cmds += _bp(0x20, (342 << 12) | 342)  # scissor
    cmds += _bp(0x21, ((342 + 639) << 12) | (342 + 479))
    cmds += _bp(0x59, (171 << 10) | 171)
    # Triangle.
    cmds += b"\x90" + struct.pack(">H", 3)
    red_offset = len(cmds) + 12
    cmds += _f32(320.0) + _f32(40.0) + _f32(0.0) + bytes([255, 32, 32, 255])
    cmds += _f32(600.0) + _f32(440.0) + _f32(0.0) + bytes([32, 220, 64, 255])
    cmds += _f32(40.0) + _f32(440.0) + _f32(0.0) + bytes([40, 80, 255, 255])
    # EFB -> XFB copy, then clear the EFB to dark blue.
    cmds += _bp(0x49, 0)
    cmds += _bp(0x4A, (479 << 10) | 639)
    cmds += _bp(0x4B, XFB_PHYS >> 5)
    cmds += _bp(0x4D, 640 * 2 // 32)
    cmds += _bp(0x4E, 0x100)
    cmds += _bp(0x53, (22 << 18) | (21 << 12))  # vertical filter 0,0,21,22,21,0,0
    cmds += _bp(0x54, 21)
    cmds += _bp(0x4F, (0xFF << 8) | 0x10)  # clear A, R
    cmds += _bp(0x50, (0x18 << 8) | 0x40)  # clear G, B
    cmds += _bp(0x51, 0xFFFFFF)
    cmds += _bp(0x52, (1 << 14) | (1 << 11) | 0x3)  # copy to XFB, clear, clamp
    # Pad with NOPs so the gather pipe flushes everything.
    cmds += b"\x00" * 32
    cmds += b"\x00" * (-len(cmds) % 4)
    return cmds, red_offset


class Asm:
    """Just enough of a PowerPC assembler for the test programs."""

    def __init__(self):
        self.words = []
        self.labels = {}
        self.fixups = []

    def label(self, name):
        self.labels[name] = len(self.words)

    def _d(self, op, rd, ra, imm):
        self.words.append((op << 26) | (rd << 21) | (ra << 16) | (imm & 0xFFFF))

    def lis(self, rd, imm):
        self._d(15, rd, 0, imm)

    def li(self, rd, imm):
        self._d(14, rd, 0, imm)

    def addi(self, rd, ra, imm):
        self._d(14, rd, ra, imm)

    def ori(self, ra, rs, imm):
        self._d(24, rs, ra, imm)

    def stw(self, rs, d, ra):
        self._d(36, rs, ra, d)

    def sth(self, rs, d, ra):
        self._d(44, rs, ra, d)

    def stb(self, rs, d, ra):
        self._d(38, rs, ra, d)

    def lwzu(self, rd, d, ra):
        self._d(33, rd, ra, d)

    def lwz(self, rd, d, ra):
        self._d(32, rd, ra, d)

    def _x(self, rd, ra, rb, xo, rc=0):
        self.words.append((31 << 26) | (rd << 21) | (ra << 16) | (rb << 11) | (xo << 1) | rc)

    def add(self, rd, ra, rb):
        self._x(rd, ra, rb, 266)

    def subf(self, rd, ra, rb):
        self._x(rd, ra, rb, 40)

    def mullw(self, rd, ra, rb):
        self._x(rd, ra, rb, 235)

    def xor(self, ra, rs, rb):
        self._x(rs, ra, rb, 316)

    def srawi(self, ra, rs, sh):
        self._x(rs, ra, sh, 824)

    def rlwinm(self, ra, rs, sh, mb, me):
        self.words.append((21 << 26) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1))

    def load32(self, rd, value):
        self.lis(rd, value >> 16)
        self.ori(rd, rd, value & 0xFFFF)

    def mtctr(self, rs):
        self.words.append((31 << 26) | (rs << 21) | (0x120 << 11) | (467 << 1))

    def bdnz(self, target):
        self.fixups.append((len(self.words), target, "bc"))
        self.words.append((16 << 26) | (16 << 21))

    def b(self, target):
        self.fixups.append((len(self.words), target, "b"))
        self.words.append(18 << 26)

    def assemble(self):
        for index, target, kind in self.fixups:
            offset = (self.labels[target] - index) * 4
            mask = 0xFFFC if kind == "bc" else 0x3FFFFFC
            self.words[index] |= offset & mask
        return self.words


SELFTEST_DONE_ADDR = 0x80002FF0
SELFTEST_DONE_MAGIC = 0xD0D0CAFE
SELFTEST_DUMP_ADDR = 0x80003000
SELFTEST_BUFFER_ADDR = 0x80100000


def selftest_fp_values(rng):
    """64-bit patterns for the floating-point registers: special values, single and double
    subnormals, values that round in interesting ways, and random singles and doubles."""
    import struct

    def d(x):
        return struct.unpack(">Q", struct.pack(">d", x))[0]

    def s(x):
        return d(struct.unpack(">f", struct.pack(">f", x))[0])

    values = [
        0, 1 << 63, d(1.0), d(-2.5), d(0.1), s(0.1), s(3.14159), d(1e30), s(-1e30), d(1e300),
        d(-1e-300), d(1e-40), s(1e-40), d(1e-310), d(float("inf")), d(float("-inf")),
        0x7FF8000000000000, 0x7FF8000000000123, 0xFFF4000000000001, 0x7FF0000000000001,
        s(3.4028234663852886e38), d(3.5e38), s(1.17549435e-38), d(1.1754942e-38), d(5e-324),
        d(1.0 + 2.0 ** -30), d(1.0 + 2.0 ** -24), d(1.0 + 3 * 2.0 ** -25), s(-0.75), s(65536.5),
        # fmadds operands from Mario Strikers Charged whose result is a rounding tie (see
        # NI_madd_msub): 50.0, -0.0166989..., 1.2941e-22.
        s(50.0), d(struct.unpack(">f", bytes.fromhex("bc88cc38"))[0]),
        d(struct.unpack(">f", bytes.fromhex("1b1c72a0"))[0]),
    ]
    # Mostly full-precision doubles: single multiplies round frC to 25 bits, which only shows
    # with low mantissa bits set.
    while len(values) < 64:
        if rng.randrange(3) == 0:
            values.append(s(rng.uniform(-1e6, 1e6) * 2.0 ** rng.randrange(-40, 40)))
        else:
            values.append(d(rng.uniform(-1e6, 1e6) * 2.0 ** rng.randrange(-300, 300)))
    return values


def selftest_program(seed, count):
    """Random integer instruction sequence for comparing CPU cores (see --selftest).

    After every operation its results (destination register, CR, XER or CTR) are folded into a
    running hash in r28, so a wrong intermediate result changes the final dump even if the value
    is overwritten later.

    Registers: r31 = buffer base, r30 = scratch base for update forms, r29 = dump base,
    r28 = hash, r27 = loop counter (cr7 is reserved for the loop), r24 = scratch for folding,
    r26 = shift amounts / indices. Everything else is fair game.

    Floating point: f0-f30 are tested, f31 is scratch for folding ps1. Buffer + 0x400 holds 64
    test values, buffer + 0x600 is scratch for folding FP registers (stfd, then two lwz). FPSCR
    isn't folded: the JITs, like Dolphin's native ones, don't maintain FPRF and the inexact and
    FI/FR bits that the Interpreter keeps, and for the same reason no FP instruction has Rc set.
    """
    import random

    rng = random.Random(seed)
    a = Asm()
    test_regs = [0] + list(range(3, 24)) + [25, 26]

    def reg():
        return rng.choice(test_regs)

    def mfspr(rd, spr):
        field = ((spr & 0x1F) << 5) | (spr >> 5)
        a.words.append((31 << 26) | (rd << 21) | (field << 11) | (339 << 1))

    def mtspr(spr, rs):
        field = ((spr & 0x1F) << 5) | (spr >> 5)
        a.words.append((31 << 26) | (rs << 21) | (field << 11) | (467 << 1))

    def fold(r):
        a.add(28, 28, r)
        a.rlwinm(28, 28, 5, 0, 31)

    def fold_cr():
        a.words.append((31 << 26) | (24 << 21) | (19 << 1))  # mfcr r24
        fold(24)

    def fold_spr(spr):
        mfspr(24, spr)
        fold(24)

    FP_DATA = 0x400
    FP_SCRATCH = 0x600

    def freg():
        return rng.randrange(31)

    def fp_d(op, frt, ra, d):
        a.words.append((op << 26) | (frt << 21) | (ra << 16) | (d & 0xFFFF))

    def fp_a(op, xo, frt, fra=0, frb=0, frc=0):
        a.words.append((op << 26) | (frt << 21) | (fra << 16) | (frb << 11) | (frc << 6) | (xo << 1))

    def fp_x(op, xo, frt, fra, frb):
        a.words.append((op << 26) | (frt << 21) | (fra << 16) | (frb << 11) | (xo << 1))

    def fold_fp(fr, paired=False):
        fp_d(54, fr, 31, FP_SCRATCH)  # stfd
        a.lwz(24, FP_SCRATCH, 31)
        fold(24)
        a.lwz(24, FP_SCRATCH + 4, 31)
        fold(24)
        if paired:
            fp_x(4, 624, 31, fr, fr)  # ps_merge11 f31, fr, fr
            fold_fp(31)

    a.load32(31, SELFTEST_BUFFER_ADDR)
    a.load32(29, SELFTEST_DUMP_ADDR)
    for r in test_regs:
        a.load32(r, rng.getrandbits(32))
    a.li(28, 0)
    # Fill the buffer with random words.
    for off in range(0, 256, 4):
        a.load32(3, rng.getrandbits(32))
        a.stw(3, off, 31)
    # MSR[FP], and HID2[LSQE, WPE, PSE] for psq_l / psq_st and paired singles.
    a.words.append((31 << 26) | (24 << 21) | (83 << 1))  # mfmsr r24
    a.ori(24, 24, 0x2000)
    a.words.append((31 << 26) | (24 << 21) | (146 << 1))  # mtmsr r24
    mfspr(24, 1008)  # HID0[DCE], for dcbz
    a.ori(24, 24, 0x4000)
    mtspr(1008, 24)
    mfspr(24, 920)
    a.words.append((25 << 26) | (24 << 21) | (24 << 16) | 0xE000)  # oris r24, r24, 0xE000
    mtspr(920, 24)
    fp_values = selftest_fp_values(rng)
    for i, v in enumerate(fp_values):
        a.load32(24, v >> 32)
        a.stw(24, FP_DATA + 8 * i, 31)
        a.load32(24, v & 0xFFFFFFFF)
        a.stw(24, FP_DATA + 8 * i + 4, 31)
    for fr in range(32):
        fp_d(50, fr, 31, FP_DATA + 8 * rng.randrange(64))  # lfd
    for fr in range(31):
        fp_x(4, 528, fr, fr, rng.randrange(31))  # ps_merge00: ps1 from another register
    a.load32(3, rng.getrandbits(32))
    a.load32(4, 0x55)
    a.mtctr(4)
    a.li(27, 3)

    a.label("start")
    for _ in range(count):
        kind = rng.randrange(198)
        rc = rng.getrandbits(1)
        if kind >= 192:
            # rlwnm(.), sraw(.) with shifts up to 63 and beyond, and dcbz of a line of the buffer.
            which = rng.randrange(3)
            if which == 0:
                ra = reg()
                a.words.append((23 << 26) | (reg() << 21) | (ra << 16) | (reg() << 11) |
                               (rng.randrange(32) << 6) | (rng.randrange(32) << 1) | rc)
                fold(ra)
            elif which == 1:
                ra = reg()
                a.words.append((31 << 26) | (reg() << 21) | (ra << 16) | (reg() << 11) | (792 << 1) | rc)
                fold(ra)
                fold_spr(1)  # XER
            else:
                line = rng.randrange(8) * 32
                a.li(24, line + rng.randrange(32))
                a.words.append((31 << 26) | (31 << 16) | (24 << 11) | (1014 << 1))  # dcbz r31, r24
                a.lwz(24, line + 4 * rng.randrange(8), 31)
                fold(24)
                a.stw(reg(), line + 4 * rng.randrange(8), 31)  # keep the buffer from going all zero
            if rc and which < 2:
                fold_cr()
        elif kind >= 184:
            # System register moves and cache / sync instructions: mtcrf (not cr7), mtxer,
            # fctiwz, and isync / sync / eieio / dcbst / dcbf / dcbi, which change nothing.
            which = rng.randrange(4)
            if which == 0:
                crm = rng.getrandbits(8) & 0xFE
                a.words.append((31 << 26) | (reg() << 21) | (crm << 12) | (144 << 1))  # mtcrf
                fold_cr()
            elif which == 1:
                mtspr(1, reg())  # mtxer
                fold_spr(1)
            elif which == 2:
                frt = freg()
                fp_x(63, 15, frt, 0, freg())  # fctiwz
                fold_fp(frt)
            else:
                a.words.append(rng.choice([0x4C00012C, 0x7C0004AC, 0x7C0006AC]))  # isync, sync, eieio
                a.words.append((31 << 26) | (31 << 11) | (54 << 1))  # dcbst 0, r31 (the buffer)
                a.words.append((31 << 26) | (31 << 11) | (86 << 1))  # dcbf 0, r31
                a.words.append((31 << 26) | (31 << 11) | (470 << 1))  # dcbi 0, r31
                fold(reg())
        elif kind >= 178:
            # Calls and computed jumps: bl to a subroutine that returns with blr, or a jump
            # through CTR (bctr) to an address computed with bl / mflr.
            unique = len(a.words)
            d = reg()
            if rng.getrandbits(1):
                a.fixups.append((len(a.words), f"sub{unique}", "b"))
                a.words.append((18 << 26) | 1)  # bl sub
                a.b(f"after{unique}")
                a.label(f"sub{unique}")
                a.addi(d, reg(), rng.getrandbits(15))
                a.words.append(0x4E800020)  # blr
                a.label(f"after{unique}")
            else:
                a.words.append(0x48000005)  # bl +4: LR = the next instruction's address
                mfspr(24, 8)  # mflr r24
                a.addi(24, 24, 20)  # the target, 5 instructions after the mflr
                a.mtctr(24)
                a.words.append(0x4E800420)  # bctr
                a.addi(d, d, 1)  # skipped
            fold(d)
            fold_spr(8)  # LR
            fold_spr(9)  # CTR
        elif kind >= 170:
            # CR logical operations and mcrf, on cr0-cr6.
            if rng.randrange(4) == 0:
                a.words.append((19 << 26) | (rng.randrange(7) << 23) | (rng.randrange(7) << 18))
            else:
                xo = rng.choice([257, 129, 289, 225, 33, 449, 417, 193])
                a.words.append((19 << 26) | (rng.randrange(28) << 21) | (rng.randrange(28) << 16) |
                               (rng.randrange(28) << 11) | (xo << 1))
            fold_cr()
        elif kind < 22:
            # XO-form arithmetic: add, subf, mullw, mulhwu, mulhw, divwu, divw (rD, rA, rB).
            rd = reg()
            xo = rng.choice([266, 40, 235, 11, 75, 459, 491])
            if xo in (459, 491) and rng.randrange(3) == 0:
                # Division edge cases: by zero, and 0x80000000 / -1.
                ra, rb = rng.sample([r for r in test_regs if r != 26], 2)
                a.load32(ra, rng.choice([0x80000000, 5, 0xFFFFFFF0]))
                a.li(rb, rng.choice([0, -1]))
                a._x(rd, ra, rb, xo, rc)
            else:
                a._x(rd, reg(), reg(), xo, rc)
            fold(rd)
            if rc:
                fold_cr()
        elif kind < 34:
            # X-form logical / shifts (rS, rA = dest, rB).
            xo = rng.choice([28, 60, 124, 316, 444, 24, 536])
            ra = reg()
            if xo in (24, 536):
                a.li(26, rng.choice([0, 1, 5, 31, 32, 40, 63]))
                a._x(reg(), ra, 26, xo, rc)
            else:
                a._x(reg(), ra, reg(), xo, rc)
            fold(ra)
            if rc:
                fold_cr()
        elif kind < 40:
            xo = rng.choice([104, 26, 922, 954])  # neg (rD, rA), cntlzw/extsh/extsb (rS, rA)
            dest = reg()
            if xo == 104:
                a._x(dest, reg(), 0, xo, rc)
            else:
                a._x(reg(), dest, 0, xo, rc)
            fold(dest)
            if rc:
                fold_cr()
        elif kind < 44:
            ra = reg()
            a._x(reg(), ra, rng.randrange(32), 824, rc)  # srawi
            fold(ra)
            fold_spr(1)  # XER (carry)
            if rc:
                fold_cr()
        elif kind < 54:
            # D-form immediates: mulli, addi, addis (rD, rA); ori..andis. (rS, rA = dest).
            op = rng.choice([7, 14, 15, 24, 25, 26, 27, 28, 29])
            imm = rng.getrandbits(16)
            if op in (7, 14, 15):
                dest = reg()
                a._d(op, dest, rng.choice([0] + test_regs) if op != 7 else reg(), imm)
            else:
                dest = reg()
                a._d(op, reg(), dest, imm)
            fold(dest)
            if op in (28, 29):
                fold_cr()
        elif kind < 59:
            ra = reg()
            a.words.append((rng.choice([20, 21]) << 26) | (reg() << 21) | (ra << 16) |
                           (rng.randrange(32) << 11) |
                           (rng.randrange(32) << 6) | (rng.randrange(32) << 1) | rc)
            fold(ra)
            if rc:
                fold_cr()
        elif kind < 68:
            # Compares into cr0-cr6.
            crf = rng.randrange(7)
            choice = rng.randrange(4)
            if choice == 0:
                a._d(11, crf << 2, reg(), rng.getrandbits(16))  # cmpi
            elif choice == 1:
                a._d(10, crf << 2, reg(), rng.getrandbits(16))  # cmpli
            else:
                a._x(crf << 2, reg(), reg(), 0 if choice == 2 else 32)  # cmp / cmpl
            fold_cr()
        elif kind < 82:
            # Loads and stores within the buffer: D-form, update form, indexed form.
            size = rng.choice([1, 2, 4])
            off = rng.randrange(0, 256 - 4, size)
            store = rng.getrandbits(1)
            form = rng.randrange(3)
            op = {4: 36, 1: 38, 2: 44}[size] if store else {4: 32, 1: 34, 2: rng.choice([40, 42])}[size]
            rt = rng.choice([r for r in test_regs if r != 26])
            if form == 0:
                a._d(op, rt, 31, off)
            elif form == 1:
                a.addi(30, 31, 0)
                a._d(op | 1, rt, 30, off)
                fold(30)
            else:
                a.li(26, off)
                xo = {32: 23, 34: 87, 40: 279, 42: 343, 36: 151, 38: 215, 44: 407}[op]
                a._x(rt, 31, 26, xo)
            if store:
                a.lwz(24, off & ~3, 31)
                fold(24)
            else:
                fold(rt)
        elif kind < 92:
            # Forward conditional branch over 1-2 instructions.
            bo = rng.choice([12, 4, 20, 16, 18, 8, 0, 13, 5])
            bi = rng.randrange(28)  # not cr7
            skip = rng.choice([2, 3])
            a.words.append((16 << 26) | (bo << 21) | (bi << 16) | ((skip * 4) & 0xFFFC))
            dests = []
            for _ in range(skip - 1):
                d = reg()
                dests.append(d)
                a.addi(d, reg(), rng.getrandbits(15))
            for d in dests:
                fold(d)
            fold_spr(9)  # CTR
        elif kind < 95:
            spr = rng.choice([8, 9])
            if rng.getrandbits(1):
                mtspr(spr, reg())
                fold_spr(spr)
            else:
                d = reg()
                mfspr(d, spr)
                fold(d)
        elif kind < 98:
            # Carrying arithmetic: addc, adde, addze, addme, subfc, subfe, subfze, subfme.
            xo = rng.choice([10, 138, 202, 234, 8, 136, 200, 232])
            dest = reg()
            a._x(dest, reg(), reg(), xo, rc)
            fold(dest)
            fold_spr(1)
            if rc:
                fold_cr()
        elif kind < 101:
            # subfic, addic, addic.
            op = rng.choice([8, 12, 13])
            dest = reg()
            a._d(op, dest, reg(), rng.getrandbits(16))
            fold(dest)
            fold_spr(1)
            if op == 13:
                fold_cr()
        elif kind < 104:
            # stmw rN..r31, patch the words for rN..r26, then lmw them back. r27-r31 get their own
            # values back, so the harness registers survive.
            first = rng.randrange(18, 27)
            count = 32 - first
            off = rng.randrange(0, 256 - 4 * count + 1, 4)
            a._d(47, first, 31, off)  # stmw
            for r in range(first, 27):
                a.load32(24, rng.getrandbits(32))
                a.stw(24, off + 4 * (r - first), 31)
            a._d(46, first, 31, off)  # lmw
            for r in range(first, 27):
                if r != 24:
                    fold(r)
        elif kind < 108:
            # SPRG0-3, GQR0-7 and mfmsr.
            choice = rng.randrange(3)
            spr = rng.choice([272, 273, 274, 275] + list(range(912, 920)))
            if choice == 0:
                mtspr(spr, reg())
                fold_spr(spr)
            elif choice == 1:
                d = reg()
                mfspr(d, spr)
                fold(d)
            else:
                d = reg()
                a.words.append((31 << 26) | (d << 21) | (83 << 1))  # mfmsr
                fold(d)
        elif kind < 110:
            # Still goes through the Interpreter: sraw.
            dest = reg()
            a._x(reg(), dest, reg(), 792, rc)
            fold(dest)
            fold_spr(1)
            if rc:
                fold_cr()
        elif kind < 120:
            # FP loads: lfs, lfsu, lfd, lfdu and the indexed forms, from the value table or from
            # the integer buffer (random bit patterns).
            double = rng.getrandbits(1)
            off = FP_DATA + 8 * rng.randrange(64) + (0 if double else 4 * rng.getrandbits(1))
            if rng.randrange(4) == 0:
                off = rng.randrange(0, 256 - 8, 4)
            frt = freg()
            form = rng.randrange(3)
            if form == 0:
                fp_d(50 if double else 48, frt, 31, off)
            elif form == 1:
                a.addi(30, 31, 0)
                fp_d(51 if double else 49, frt, 30, off)
                fold(30)
            else:
                a.li(26, off)
                if rng.getrandbits(1):
                    a._x(frt, 31, 26, 599 if double else 535)  # lfdx / lfsx
                else:
                    a.addi(30, 31, 0)
                    a._x(frt, 30, 26, 631 if double else 567)  # lfdux / lfsux
                    fold(30)
            fold_fp(frt, paired=not double)
        elif kind < 128:
            # FP stores: stfs, stfsu, stfd, stfdu, the indexed forms, stfiwx.
            choice = rng.randrange(5)
            frs = freg()
            off = rng.randrange(0, 256 - 8, 4)
            if choice == 0:
                fp_d(rng.choice([52, 54]), frs, 31, off)
            elif choice == 1:
                a.addi(30, 31, 0)
                fp_d(rng.choice([53, 55]), frs, 30, off)
                fold(30)
            elif choice == 2:
                a.li(26, off)
                a._x(frs, 31, 26, rng.choice([663, 727]))
            elif choice == 3:
                a.li(26, off)
                a._x(frs, 31, 26, 983)  # stfiwx
            else:
                a.li(26, off)
                a.addi(30, 31, 0)
                a._x(frs, 30, 26, rng.choice([695, 759]))
                fold(30)
            a.lwz(24, off, 31)
            fold(24)
            a.lwz(24, off + 4, 31)
            fold(24)
        elif kind < 140:
            # Scalar arithmetic, single (59) and double (63): fadd, fsub, fmul, fdiv, the fused
            # multiply-adds, fsel, frsp, moves.
            op = rng.choice([59, 63])
            xo = rng.choice([21, 20, 25, 18, 29, 28, 31, 30, 23, 12, 72, 40, 264, 136])
            frt = freg()
            if xo in (12, 72, 40, 264, 136):
                fp_x(63, xo, frt, 0, freg())
            elif xo == 23:
                fp_a(63, 23, frt, freg(), freg(), freg())
            elif xo == 25:
                fp_a(op, 25, frt, freg(), 0, freg())
            elif xo in (21, 20, 18):
                fp_a(op, xo, frt, freg(), freg())
            else:
                fp_a(op, xo, frt, freg(), freg(), freg())
            fold_fp(frt, paired=op == 59 and xo not in (12, 72, 40, 264, 136, 23))
        elif kind < 144:
            # fcmpu / fcmpo into cr0-cr6.
            crf = rng.randrange(7)
            fp_x(63, rng.choice([0, 32]), crf << 2, freg(), freg())
            fold_cr()
        elif kind < 158:
            # Paired singles: arithmetic, sums, scalar-lane multiplies, moves, merges, select.
            choice = rng.randrange(4)
            frt = freg()
            if choice == 0:
                xo = rng.choice([21, 20, 18, 25, 12, 13, 29, 28, 31, 30, 14, 15, 10, 11, 23])
                if xo in (25, 12, 13):
                    fp_a(4, xo, frt, freg(), 0, freg())
                elif xo in (21, 20, 18):
                    fp_a(4, xo, frt, freg(), freg())
                else:
                    fp_a(4, xo, frt, freg(), freg(), freg())
            elif choice == 1:
                fp_x(4, rng.choice([40, 72, 136, 264]), frt, 0, freg())
            else:
                fp_x(4, rng.choice([528, 560, 592, 624]), frt, freg(), freg())
            fold_fp(frt, paired=True)
        elif kind < 162:
            # ps_cmpu0/ps_cmpo0/ps_cmpu1/ps_cmpo1.
            crf = rng.randrange(7)
            fp_x(4, rng.choice([0, 32, 64, 96]), crf << 2, freg(), freg())
            fold_cr()
        else:
            # psq_l / psq_lu / psq_st / psq_stu, usually with a float GQR (type 0). The GQR is
            # always set first: types 1-3 are reserved (and earlier mtsprs write random values).
            gqr = rng.randrange(8)
            if rng.randrange(3) != 0:
                a.li(24, 0)
            else:
                ld_type, st_type = rng.choice([0, 4, 5, 6, 7]), rng.choice([0, 4, 5, 6, 7])
                a.load32(24, (rng.randrange(64) << 24) | (ld_type << 16) |
                         (rng.randrange(64) << 8) | st_type)
            mtspr(912 + gqr, 24)
            if rng.getrandbits(1):
                # End the block with a computed jump to the next instruction, so that the access
                # is compiled with the GQR already set (JitWasm inlines the conversion for the
                # type and scale the GQR has at compile time).
                a.words.append(0x48000005)  # bl +4: LR = the next instruction's address
                mfspr(24, 8)
                a.addi(24, 24, 16)
                a.mtctr(24)
                a.words.append(0x4E800420)  # bctr
            w = rng.getrandbits(1)
            fr = freg()
            store = rng.getrandbits(1)
            update = rng.getrandbits(1)
            off = rng.choice([FP_DATA + 8 * rng.randrange(64), rng.randrange(0, 256 - 8, 4)])
            base = 31
            if update:
                a.addi(30, 31, 0)
                base = 30
            op = (60 if store else 56) + update
            a.words.append((op << 26) | (fr << 21) | (base << 16) | (w << 15) | (gqr << 12) |
                           (off & 0xFFF))
            if update:
                fold(30)
            if store:
                a.lwz(24, off & ~3, 31)
                fold(24)
                a.lwz(24, (off & ~3) + 4, 31)
                fold(24)
            else:
                fold_fp(fr, paired=True)

    # Loop three times (cr7).
    a.addi(27, 27, -1)
    a._d(11, 7 << 2, 27, 0)  # cmpwi cr7, r27, 0
    a.fixups.append((len(a.words), "start", "bc"))
    a.words.append((16 << 26) | (4 << 21) | (30 << 16))  # bne cr7, start

    # Cache flush loops (dcbX 0, r10; addi r10, r10, 32; bdnz), a block of their own each, which
    # the WebAssembly JIT runs at once where it can: short and long loops, one crossing a BAT page
    # (128 KiB) boundary, one far longer than a timeslice, and a dcbf over this program's own
    # (compiled) code. r10 and CTR are folded after each.
    loops = [(1, 0), (2, 0x40), (7, 0x104), (300, 0x200), (300, 0x1FF00), (20000, 0x400)]
    for sub in (54, 86, 470):
        for count, offset in loops:
            unique = len(a.words)
            a.load32(10, SELFTEST_BUFFER_ADDR + offset)
            a.load32(11, count)
            a.mtctr(11)
            a.label(f"cache{unique}")
            a.words.append((31 << 26) | (10 << 11) | (sub << 1))  # dcbX 0, r10
            a.addi(10, 10, 32)
            a.bdnz(f"cache{unique}")
            fold(10)
            mfspr(11, 9)  # CTR
            fold(11)
    unique = len(a.words)
    a.load32(10, LOAD_ADDR)
    a.load32(11, 64)
    a.mtctr(11)
    a.label(f"cache{unique}")
    a.words.append((31 << 26) | (10 << 11) | (86 << 1))  # dcbf 0, r10
    a.addi(10, 10, 32)
    a.bdnz(f"cache{unique}")
    fold(10)

    # Byte copy loops (lbzu r12,1(r10); stbu r12,1(r11); addic. r9,r9,-1; bne), which the
    # WebAssembly JIT also runs at once where it can: (source, destination, count) in the buffer,
    # with destination = source + 1 (each byte copied again: one at a time only), destination
    # below an overlapping source, a source across a BAT page, and one longer than a timeslice.
    copies = [(0x1000, 0x2000, 1), (0x1000, 0x2000, 2), (0x1003, 0x2101, 37), (0x1000, 0x1001, 50),
              (0x1100, 0x10F0, 64), (0x1FFE0, 0x3000, 100), (0x4000, 0x8000, 30000)]
    for src, dst, count in copies:
        unique = len(a.words)
        a.load32(10, SELFTEST_BUFFER_ADDR + src - 1)
        a.load32(11, SELFTEST_BUFFER_ADDR + dst - 1)
        a.load32(9, count)
        a.label(f"copy{unique}")
        a.words.append((35 << 26) | (12 << 21) | (10 << 16) | 1)  # lbzu r12, 1(r10)
        a.words.append((39 << 26) | (12 << 21) | (11 << 16) | 1)  # stbu r12, 1(r11)
        a.words.append((13 << 26) | (9 << 21) | (9 << 16) | 0xFFFF)  # addic. r9, r9, -1
        a.fixups.append((len(a.words), f"copy{unique}", "bc"))
        a.words.append((16 << 26) | (4 << 21) | (2 << 16))  # bne cr0
        for r in (9, 10, 11, 12):
            fold(r)
        fold_cr()
        fold_spr(1)  # XER (CA)
        a.load32(24, SELFTEST_BUFFER_ADDR + (dst & ~3))
        for off in sorted({0, (count // 2) & ~3, max(count - 4, 0) & ~3}):
            a.lwz(23, off, 24)
            fold(23)

    # Dump registers and special registers, then flag completion.
    for r in range(32):
        a.stw(r, r * 4, 29)
    a.words.append((31 << 26) | (3 << 21) | (19 << 1))  # mfcr r3
    a.stw(3, 0x80, 29)
    mfspr(3, 1)  # XER
    a.stw(3, 0x84, 29)
    a.load32(3, SELFTEST_DONE_MAGIC)
    a.stw(3, SELFTEST_DONE_ADDR - SELFTEST_DUMP_ADDR, 29)
    a.label("hang")
    a.b("hang")
    return a.assemble()


def bench_program():
    """CPU benchmark: mixes a 64 KiB buffer forever with an 11-instruction loop (loads, stores,
    adds, rotates, multiplies, shifts). Use the emulation speed to compare CPU cores."""
    a = Asm()
    a.load32(3, 0x80100000)  # buffer
    a.load32(4, 0x12345678)  # running hash
    a.label("outer")
    a.li(9, 16384)  # words
    a.mtctr(9)
    a.addi(5, 3, 0)
    a.label("inner")
    a.lwz(6, 0, 5)
    a.add(6, 6, 4)
    a.rlwinm(7, 6, 5, 0, 31)
    a.xor(4, 4, 7)
    a.mullw(8, 6, 4)
    a.addi(4, 4, 0x1234)
    a.srawi(10, 8, 3)
    a.subf(4, 10, 4)
    a.stw(4, 0, 5)
    a.addi(5, 5, 4)
    a.bdnz("inner")
    a.b("outer")
    return a.assemble()


def bench_fp_program(nofma=False):
    """FP benchmark: mixes a 64 KiB buffer forever with FP loads/stores and a chain of
    single-precision adds, subtracts, multiplies and fused multiply-adds - the shape of real game
    FP code (vertex transforms, physics). Use the emulation speed to compare CPU cores. With
    nofma, the fmadds becomes an fadds so the difference isolates the FMA cost."""
    a = Asm()
    # Encodings verified against Interpreter_Tables.cpp s_table59 (59/21 fadds, 59/20 fsubs,
    # 59/25 fmuls, 59/29 fmadds) and the D-form lfs=48/stfs=52 the selftest uses.
    def fload(fr, ra, d):
        a.words.append((48 << 26) | (fr << 21) | (ra << 16) | d)

    def fstore(fr, ra, d):
        a.words.append((52 << 26) | (fr << 21) | (ra << 16) | d)

    def fa(op, xo, frt, fra, frb, frc=0):
        a.words.append(
            (op << 26) | (frt << 21) | (fra << 16) | (frb << 11) | (frc << 6) | (xo << 1))

    a.load32(3, 0x80100000)  # buffer
    a.label("outer")
    a.li(9, 5000)  # iterations of 12 bytes = 58.6 KiB of the 64 KiB buffer
    a.mtctr(9)
    a.addi(5, 3, 0)
    a.label("inner")
    fload(1, 5, 0)
    fload(2, 5, 4)
    fload(3, 5, 8)
    fa(59, 21, 9, 9, 1)        # fadds f9, f9, f1
    fa(59, 20, 10, 10, 2)      # fsubs f10, f10, f2
    # fmadds f11, f1, f3, f11 - or fadds f11, f1, f3 with the same registers when isolating FMA.
    if nofma:
        fa(59, 21, 11, 1, 3)
    else:
        fa(59, 29, 11, 1, 3, 11)
    fa(59, 25, 12, 2, 3)       # fmuls f12, f2, f3
    fa(59, 21, 13, 13, 12)     # fadds f13, f13, f12
    fstore(9, 5, 0)
    a.addi(5, 5, 12)
    a.bdnz("inner")
    a.b("outer")
    return a.assemble()


def bench_blocks_program():
    """Like bench_program, but the loop body is split into short blocks by unconditional branches
    (11 instructions plus 4 branches in 5 blocks), to measure the cost of going from block to
    block."""
    a = Asm()
    a.load32(3, 0x80100000)  # buffer
    a.load32(4, 0x12345678)  # running hash
    a.label("outer")
    a.li(9, 16384)  # words
    a.mtctr(9)
    a.addi(5, 3, 0)
    a.label("inner")
    a.lwz(6, 0, 5)
    a.add(6, 6, 4)
    a.b("i1")
    a.label("i1")
    a.rlwinm(7, 6, 5, 0, 31)
    a.xor(4, 4, 7)
    a.b("i2")
    a.label("i2")
    a.mullw(8, 6, 4)
    a.addi(4, 4, 0x1234)
    a.b("i3")
    a.label("i3")
    a.srawi(10, 8, 3)
    a.subf(4, 10, 4)
    a.b("i4")
    a.label("i4")
    a.stw(4, 0, 5)
    a.addi(5, 5, 4)
    a.bdnz("inner")
    a.b("outer")
    return a.assemble()


def gx_program(command_count_words, red_offset):
    a = Asm()
    # Video interface: 640x480 interlaced XFB at XFB_PHYS (see VIDEO above).
    a.load32(3, 0xCC002000)
    a.li(4, 0x0F06)
    a.sth(4, 0x00, 3)
    a.load32(4, 0x10000000 | (XFB_PHYS >> 5))
    a.stw(4, 0x1C, 3)
    a.load32(4, 0x10000000 | ((XFB_PHYS + 1280) >> 5))
    a.stw(4, 0x24, 3)
    # Command processor FIFO, linked to the CPU's write-gather pipe.
    fifo_end = FIFO_PHYS + FIFO_SIZE - 32
    a.load32(3, 0xCC000000)
    a.li(4, 0)
    a.sth(4, 0x02, 3)  # CP_CTRL: off while configuring
    for reg, value in [(0x20, FIFO_PHYS), (0x24, fifo_end), (0x28, FIFO_SIZE - 0x4000),
                       (0x2C, FIFO_SIZE // 2), (0x30, 0), (0x34, FIFO_PHYS), (0x38, FIFO_PHYS)]:
        a.li(4, value & 0xFFFF)
        a.sth(4, reg, 3)
        a.li(4, value >> 16)
        a.sth(4, reg + 2, 3)
    a.load32(3, 0xCC003000)
    a.load32(4, FIFO_PHYS)
    a.stw(4, 0x0C, 3)  # PI FIFO base
    a.load32(4, fifo_end)
    a.stw(4, 0x10, 3)  # PI FIFO end
    a.load32(4, FIFO_PHYS)
    a.stw(4, 0x14, 3)  # PI FIFO write pointer
    a.load32(3, 0xCC000000)
    a.li(4, 0x11)
    a.sth(4, 0x02, 3)  # CP_CTRL: GP read enable | GP link enable
    # Frame loop.
    a.load32(20, 0xCC008000)  # write-gather pipe
    a.load32(21, DATA_ADDR)
    a.li(6, 0)
    a.label("frame")
    a.stb(6, red_offset, 21)  # animate the first vertex's red component
    a.li(9, command_count_words)
    a.mtctr(9)
    a.addi(22, 21, -4)
    a.label("send")
    a.lwzu(10, 4, 22)
    a.stw(10, 0, 20)
    a.bdnz("send")
    a.load32(9, 0x00080000)  # crude pacing delay
    a.mtctr(9)
    a.label("delay")
    a.bdnz("delay")
    a.addi(6, 6, 4)
    a.b("frame")
    return a.assemble()


def main() -> None:
    args = sys.argv[1:]
    mode = "cpu"
    seed = 1
    for arg in list(args):
        if arg in ("--video", "--gx", "--bench", "--bench-blocks", "--bench-fp", "--bench-fp-nofma"):
            mode = arg[2:]
            args.remove(arg)
        elif arg.startswith("--selftest"):
            mode = "selftest"
            if "=" in arg:
                seed = int(arg.split("=", 1)[1])
            args.remove(arg)
    if len(args) != 1:
        sys.exit(__doc__)

    data = b""
    if mode == "gx":
        data, red_offset = gx_command_list()
        code = gx_program(len(data) // 4, red_offset)
    elif mode == "bench":
        code = bench_program()
    elif mode == "bench-blocks":
        code = bench_blocks_program()
    elif mode == "bench-fp":
        code = bench_fp_program()
    elif mode == "bench-fp-nofma":
        code = bench_fp_program(nofma=True)
    elif mode == "selftest":
        code = selftest_program(seed, 600)
    else:
        code = VIDEO if mode == "video" else CPU_LOOP
    text = b"".join(struct.pack(">I", word) for word in code)
    text += b"\0" * (-len(text) % 32)
    assert not data or LOAD_ADDR + len(text) <= DATA_ADDR
    data += b"\0" * (-len(data) % 32)

    header = bytearray(0x100)
    struct.pack_into(">I", header, 0x00, 0x100)        # text0 file offset
    struct.pack_into(">I", header, 0x48, LOAD_ADDR)    # text0 load address
    struct.pack_into(">I", header, 0x90, len(text))    # text0 size
    if data:
        struct.pack_into(">I", header, 0x1C, 0x100 + len(text))  # data0 file offset
        struct.pack_into(">I", header, 0x64, DATA_ADDR)           # data0 load address
        struct.pack_into(">I", header, 0xAC, len(data))           # data0 size
    struct.pack_into(">I", header, 0xE0, LOAD_ADDR)    # entry point

    with open(args[0], "wb") as f:
        f.write(header)
        f.write(text)
        f.write(data)


if __name__ == "__main__":
    main()
