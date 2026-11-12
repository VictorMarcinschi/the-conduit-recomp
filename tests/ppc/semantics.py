#!/usr/bin/env python3
"""Broadway instruction semantics: recompiled code vs an independent reference model.

    python -I tests/ppc/semantics.py gen   <work dir>          assemble cases, write vectors + expected
    python -I tests/ppc/semantics.py check <work dir>          compare results.txt with expected

Pipeline (tools/run_ppc_tests.ps1 drives it): gen -> wrc_recomp generate-blob -> build
ppc_semantics -> run -> check. Each case is one instruction (or a short sequence) followed by
blr, assembled by GNU as, recompiled by the same analysis + code generator as the game.

The reference model is written from IBM's manuals (PEM, 750CL UM) and does float arithmetic
exactly with fractions, rounding once to the target precision. Broadway-specific behaviour the
manuals leave open (fres / frsqrte estimate tables, fctiw high word, frC rounding to 25 bits,
NaN propagation) is compared against Dolphin separately, not here.
"""
import math, os, random, struct, subprocess, sys
from fractions import Fraction

BINUTILS = r"D:\Tools\powerpc-eabi\bin"
BASE = 0x80004000
SCRATCH = 0x80100000
M32 = 0xFFFFFFFF

# ------------------------------------------------------------------------------------------
# Reference model
# ------------------------------------------------------------------------------------------

def s32(v): return v - (1 << 32) if v & 0x80000000 else v
def u32(v): return v & M32
def dbl(bits): return struct.unpack(">d", struct.pack(">Q", bits))[0]
def dbits(x): return struct.unpack(">Q", struct.pack(">d", x))[0]


def round_frac(q, p, emin, emax, zneg=False):
    """Correctly round a Fraction to a binary float with p-bit significand (round half even).
    Fractions have no -0: `zneg` gives the sign of an exact zero result (IEEE 754 6.3)."""
    if q == 0:
        return -0.0 if zneg else 0.0
    neg = q < 0
    a = -q if neg else q
    e = a.numerator.bit_length() - a.denominator.bit_length()
    if Fraction(2) ** e > a:
        e -= 1
    if Fraction(2) ** (e + 1) <= a:
        e += 1
    e = max(e, emin)
    scale = p - 1 - e
    m = a * (Fraction(2) ** scale)
    mi = m.numerator // m.denominator
    rem = m - mi
    if rem > Fraction(1, 2) or (rem == Fraction(1, 2) and mi & 1):
        mi += 1
    if mi == 0:  # underflow to zero keeps the sign of the exact result
        return -0.0 if neg else 0.0
    v = Fraction(mi) / (Fraction(2) ** scale)
    if v >= Fraction(2) ** (emax + 1):
        return float("-inf") if neg else float("inf")
    r = float(v)
    return -r if neg else r


def rd(q, zneg=False): return round_frac(q, 53, -1022, 1023, zneg)
def rs(q, zneg=False): return round_frac(q, 24, -126, 127, zneg)


def neg(x): return math.copysign(1.0, x) < 0
def zmul(x, y): return neg(x) != neg(y)          # sign of a zero product / quotient
def zadd(x, y): return neg(x) and neg(y)         # exact zero sum in round-to-nearest
def F(x): return Fraction(x)


def force25(c):
    """frC rounded to 25 significant bits: round half up at bit 27 of the double (Broadway)."""
    b = dbits(c)
    if (b >> 52) & 0x7FF == 0x7FF:
        return c
    if (b >> 52) & 0x7FF == 0:  # denormal: 25 significant bits from the leading one
        m = b & ((1 << 52) - 1)
        drop = m.bit_length() - 25
        if drop <= 0:
            return c
        m = (m >> drop << drop) + ((1 << drop) if m >> (drop - 1) & 1 else 0)
        return dbl((b & (1 << 63)) | m)
    b = ((b & 0xFFFFFFFFF8000000) + (b & 0x8000000)) & 0xFFFFFFFFFFFFFFFF
    return dbl(b)


def single_bits_to_double(s):
    return struct.unpack(">f", struct.pack(">I", s))[0]  # exact for non-NaN


def double_to_single_bits(x):
    return struct.unpack(">I", struct.pack(">f", x))[0]  # exact when x is single-representable


class State:
    def __init__(self, d):
        self.r = [d.get(f"r{i}", 0) for i in range(32)]
        self.f = [d.get(f"f{i}", 0) for i in range(32)]  # bits
        self.g = [d.get(f"g{i}", 0) for i in range(32)]
        self.cr = d.get("cr", 0)
        self.xer = d.get("xer", 0)
        self.fpscr = d.get("fpscr", 0)
        self.ctr = d.get("ctr", 0)
        self.m = {i * 4: d.get(f"m{i * 4}", 0) for i in range(32)}
        self.q = [d.get(f"q{i}", 0) for i in range(8)]

    def out(self):
        d = {f"r{i}": self.r[i] for i in range(32)}
        for i in range(32):
            d[f"f{i}"] = self.f[i]
            d[f"g{i}"] = self.g[i]
        d.update(cr=self.cr, xer=self.xer, fpscr=self.fpscr, ctr=self.ctr)
        for k, v in self.m.items():
            d[f"m{k}"] = v
        return d

    # CR / XER helpers
    def set_crf(self, n, v):
        sh = 28 - 4 * n
        self.cr = (self.cr & ~(0xF << sh) & M32) | ((v & 0xF) << sh)

    def crbit(self, b): return (self.cr >> (31 - b)) & 1

    def set_crbit(self, b, v):
        self.cr = (self.cr | (1 << (31 - b))) if v else (self.cr & ~(1 << (31 - b)) & M32)

    @property
    def so(self): return (self.xer >> 31) & 1

    @property
    def ca(self): return (self.xer >> 29) & 1

    def set_ca(self, v): self.xer = (self.xer & ~(1 << 29) & M32) | ((v & 1) << 29)

    def set_ov(self, v):
        self.xer = (self.xer & ~(1 << 30) & M32) | ((v & 1) << 30)
        if v:
            self.xer |= 1 << 31

    def cmp_signed(self, n, a, b):
        a, b = s32(a), s32(b)
        self.set_crf(n, (8 if a < b else 4 if a > b else 2) | self.so)

    def cmp_unsigned(self, n, a, b):
        self.set_crf(n, (8 if a < b else 4 if a > b else 2) | self.so)

    def rc(self, v): self.cmp_signed(0, v, 0)

    # memory (scratch only)
    def rd32(self, ea): return (self.rd16(ea) << 16) | self.rd16(ea + 2)

    def wr32(self, ea, v):
        self.wr16(ea, (v >> 16) & 0xFFFF)
        self.wr16(ea + 2, v & 0xFFFF)

    def rd8(self, ea):
        w = self.m[(ea - SCRATCH) & ~3]
        return (w >> (24 - 8 * (ea & 3))) & 0xFF

    def wr8(self, ea, v):
        o = (ea - SCRATCH) & ~3
        sh = 24 - 8 * (ea & 3)
        self.m[o] = (self.m[o] & ~(0xFF << sh) & M32) | ((v & 0xFF) << sh)

    def rd16(self, ea): return (self.rd8(ea) << 8) | self.rd8(ea + 1)

    def wr16(self, ea, v):
        self.wr8(ea, v >> 8)
        self.wr8(ea + 1, v)

    # float lanes as Python floats
    def ps0(self, n): return dbl(self.f[n])
    def ps1(self, n): return dbl(self.g[n])
    def set_ps0(self, n, x): self.f[n] = dbits(x)
    def set_ps1(self, n, x): self.g[n] = dbits(x)


def mask(mb, me):
    a = M32 >> mb
    b = M32 if me == 31 else (~(M32 >> (me + 1))) & M32
    return (a & b) if mb <= me else (a | b)


def rotl(v, n):
    n &= 31
    return ((v << n) | (v >> (32 - n))) & M32 if n else v


def parse(asm):
    op, _, rest = asm.strip().partition(" ")
    args = []
    for a in rest.replace("(", ",").replace(")", "").split(","):
        a = a.strip()
        if not a:
            continue
        if a[0] in "rf" and a[1:].isdigit():
            args.append(int(a[1:]))
        elif a.startswith("cr") and a[2:].isdigit():
            args.append(int(a[2:]))
        else:
            args.append(int(a, 0))
    return op, args


def model(asm, st):
    """Apply one instruction to the State."""
    op, a = parse(asm)
    rc = op.endswith(".")
    base = op.rstrip(".")
    oe = False
    if base.endswith("o") and base[:-1] in ("add", "addc", "adde", "addze", "addme", "subf", "subfc", "subfe",
                                             "subfze", "subfme", "neg", "mullw", "divw", "divwu"):
        oe = True
        base = base[:-1]
    R = st.r

    def arith(x, y, cin, carry, d):
        r = x + y + cin
        res = u32(r)
        if carry:
            st.set_ca(r >> 32)
        if oe:
            st.set_ov(int(((x ^ res) & (y ^ res)) >> 31 & 1))
        R[d] = res
        if rc:
            st.rc(res)

    if base == "add": arith(R[a[1]], R[a[2]], 0, False, a[0])
    elif base == "addc": arith(R[a[1]], R[a[2]], 0, True, a[0])
    elif base == "adde": arith(R[a[1]], R[a[2]], st.ca, True, a[0])
    elif base == "addze": arith(R[a[1]], 0, st.ca, True, a[0])
    elif base == "addme": arith(R[a[1]], M32, st.ca, True, a[0])
    elif base == "subf": arith(u32(~R[a[1]]), R[a[2]], 1, False, a[0])
    elif base == "subfc": arith(u32(~R[a[1]]), R[a[2]], 1, True, a[0])
    elif base == "subfe": arith(u32(~R[a[1]]), R[a[2]], st.ca, True, a[0])
    elif base == "subfze": arith(u32(~R[a[1]]), 0, st.ca, True, a[0])
    elif base == "subfme": arith(u32(~R[a[1]]), M32, st.ca, True, a[0])
    elif base == "neg": arith(u32(~R[a[1]]), 0, 1, False, a[0])
    elif base == "addi": R[a[0]] = u32((R[a[1]] if a[1] else 0) + a[2])
    elif base == "addis": R[a[0]] = u32((R[a[1]] if a[1] else 0) + (a[2] << 16))
    elif base in ("addic", "addic."):
        r = R[a[1]] + u32(a[2])
        st.set_ca(r >> 32)
        R[a[0]] = u32(r)
        if op == "addic.":
            st.rc(R[a[0]])
    elif base == "subfic":
        r = u32(~R[a[1]]) + u32(a[2]) + 1
        st.set_ca(r >> 32)
        R[a[0]] = u32(r)
    elif base == "mulli": R[a[0]] = u32(s32(R[a[1]]) * a[2])
    elif base == "mullw":
        p = s32(R[a[1]]) * s32(R[a[2]])
        R[a[0]] = u32(p)
        if oe:
            st.set_ov(int(p != s32(u32(p))))
        if rc:
            st.rc(R[a[0]])
    elif base == "mulhw":
        R[a[0]] = u32((s32(R[a[1]]) * s32(R[a[2]])) >> 32)
        if rc: st.rc(R[a[0]])
    elif base == "mulhwu":
        R[a[0]] = u32((R[a[1]] * R[a[2]]) >> 32)
        if rc: st.rc(R[a[0]])
    elif base == "divw":
        x, y = s32(R[a[1]]), s32(R[a[2]])
        bad = y == 0 or (x == -0x80000000 and y == -1)
        if bad:
            R[a[0]] = M32 if x < 0 else 0
        else:
            q = abs(x) // abs(y)
            R[a[0]] = u32(q if (x < 0) == (y < 0) else -q)
        if oe: st.set_ov(int(bad))
        if rc: st.rc(R[a[0]])
    elif base == "divwu":
        x, y = R[a[1]], R[a[2]]
        R[a[0]] = x // y if y else 0
        if oe: st.set_ov(int(y == 0))
        if rc: st.rc(R[a[0]])
    elif base in ("and", "andc", "or", "orc", "xor", "nor", "nand", "eqv", "slw", "srw", "sraw"):
        s, b = R[a[1]], R[a[2]]
        if base == "and": v = s & b
        elif base == "andc": v = s & ~b & M32
        elif base == "or": v = s | b
        elif base == "orc": v = (s | ~b) & M32
        elif base == "xor": v = s ^ b
        elif base == "nor": v = ~(s | b) & M32
        elif base == "nand": v = ~(s & b) & M32
        elif base == "eqv": v = ~(s ^ b) & M32
        elif base == "slw": v = 0 if b & 0x20 else u32(s << (b & 31))
        elif base == "srw": v = 0 if b & 0x20 else s >> (b & 31)
        else:  # sraw
            n = b & 0x3F
            if n & 0x20:
                v = M32 if s & 0x80000000 else 0
                st.set_ca(1 if s & 0x80000000 else 0)
            else:
                v = u32(s32(s) >> n)
                st.set_ca(1 if (s & 0x80000000) and n and (s & ((1 << n) - 1)) else 0)
        R[a[0]] = v
        if rc: st.rc(v)
    elif base == "srawi":
        s, n = R[a[1]], a[2]
        v = u32(s32(s) >> n)
        st.set_ca(1 if (s & 0x80000000) and n and (s & ((1 << n) - 1)) else 0)
        R[a[0]] = v
        if rc: st.rc(v)
    elif base in ("ori", "oris", "xori", "xoris", "andi", "andis"):
        imm = a[2] << 16 if base.endswith("s") else a[2]
        s = R[a[1]]
        v = s | imm if base.startswith("or") else s ^ imm if base.startswith("xor") else s & imm
        R[a[0]] = v
        if base.startswith("and"): st.rc(v)  # andi. / andis. always record
    elif base in ("extsb", "extsh", "cntlzw"):
        s = R[a[1]]
        if base == "extsb": v = u32(s - 0x100 if s & 0x80 else s & 0xFF) if True else 0
        if base == "extsb": v = u32((s & 0xFF) - (0x100 if s & 0x80 else 0))
        elif base == "extsh": v = u32((s & 0xFFFF) - (0x10000 if s & 0x8000 else 0))
        else: v = 32 - s.bit_length()
        R[a[0]] = v
        if rc: st.rc(v)
    elif base == "rlwinm":
        v = rotl(R[a[1]], a[2]) & mask(a[3], a[4]); R[a[0]] = v
        if rc: st.rc(v)
    elif base == "rlwnm":
        v = rotl(R[a[1]], R[a[2]] & 31) & mask(a[3], a[4]); R[a[0]] = v
        if rc: st.rc(v)
    elif base == "rlwimi":
        m = mask(a[3], a[4]); v = (rotl(R[a[1]], a[2]) & m) | (R[a[0]] & ~m & M32); R[a[0]] = v
        if rc: st.rc(v)
    elif base == "cmpw": st.cmp_signed(a[0], R[a[1]], R[a[2]])
    elif base == "cmplw": st.cmp_unsigned(a[0], R[a[1]], R[a[2]])
    elif base == "cmpwi": st.cmp_signed(a[0], R[a[1]], u32(a[2]))
    elif base == "cmplwi": st.cmp_unsigned(a[0], R[a[1]], a[2])
    elif base in ("crand", "cror", "crxor", "crnand", "crnor", "creqv", "crandc", "crorc"):
        x, y = st.crbit(a[1]), st.crbit(a[2])
        v = {"crand": x & y, "cror": x | y, "crxor": x ^ y, "crnand": 1 - (x & y), "crnor": 1 - (x | y),
             "creqv": 1 - (x ^ y), "crandc": x & (1 - y), "crorc": x | (1 - y)}[base]
        st.set_crbit(a[0], v)
    elif base == "mfcr": R[a[0]] = st.cr
    elif base == "mtcrf":
        m = 0
        for i in range(8):
            if a[0] & (0x80 >> i): m |= 0xF0000000 >> (4 * i)
        st.cr = (st.cr & ~m & M32) | (R[a[1]] & m)
    elif base == "mcrxr":
        st.set_crf(a[0], (st.xer >> 28) & 0xE)
        st.xer &= 0x0FFFFFFF
    elif base == "mcrf": st.set_crf(a[0], (st.cr >> (28 - 4 * a[1])) & 0xF)
    elif base in ("lwz", "lhz", "lha", "lbz", "stw", "sth", "stb", "lwzu", "stwu", "lbzu", "sthu"):
        d, ra = a[1], a[2]
        ea = u32((R[ra] if ra else 0) + d)
        k = base.rstrip("u")
        if k == "lwz": R[a[0]] = st.rd32(ea)
        elif k == "lhz": R[a[0]] = st.rd16(ea)
        elif k == "lha": v = st.rd16(ea); R[a[0]] = u32(v - 0x10000 if v & 0x8000 else v)
        elif k == "lbz": R[a[0]] = st.rd8(ea)
        elif k == "stw": st.wr32(ea, R[a[0]])
        elif k == "sth": st.wr16(ea, R[a[0]] & 0xFFFF)
        elif k == "stb": st.wr8(ea, R[a[0]])
        if base.endswith("u"): R[ra] = ea
    elif base in ("lwzx", "lwbrx", "stwx", "stwbrx", "lhbrx", "sthbrx"):
        ea = u32((R[a[1]] if a[1] else 0) + R[a[2]])
        if base == "lwzx": R[a[0]] = st.rd32(ea)
        elif base == "lwbrx": R[a[0]] = int.from_bytes(st.rd32(ea).to_bytes(4, "big"), "little")
        elif base == "stwx": st.wr32(ea, R[a[0]])
        elif base == "stwbrx": st.wr32(ea, int.from_bytes(R[a[0]].to_bytes(4, "big"), "little"))
        elif base == "lhbrx": v = st.rd16(ea); R[a[0]] = ((v & 0xFF) << 8) | (v >> 8)
        elif base == "sthbrx": v = R[a[0]] & 0xFFFF; st.wr16(ea, ((v & 0xFF) << 8) | (v >> 8))
    elif base in ("lmw", "stmw"):
        ea = u32((R[a[2]] if a[2] else 0) + a[1])
        for i in range(a[0], 32):
            if base == "lmw": R[i] = st.rd32(ea)
            else: st.wr32(ea, R[i])
            ea += 4
    # ---- floating point ----
    elif base in ("lfs", "lfd", "stfs", "stfd"):
        ea = u32((R[a[2]] if a[2] else 0) + a[1])
        if base == "lfs":
            x = single_bits_to_double(st.rd32(ea)); st.set_ps0(a[0], x); st.set_ps1(a[0], x)
        elif base == "lfd":
            st.f[a[0]] = (st.rd32(ea) << 32) | st.rd32(ea + 4)
        elif base == "stfs":
            st.wr32(ea, double_to_single_bits(st.ps0(a[0])))
        else:
            st.wr32(ea, st.f[a[0]] >> 32); st.wr32(ea + 4, st.f[a[0]] & M32)
    elif base in ("fadd", "fsub", "fmul", "fdiv", "fadds", "fsubs", "fmuls", "fdivs"):
        single = base.endswith("s")
        k = base[:-1] if single else base
        x = st.ps0(a[1])
        y = st.ps0(a[2])
        if k == "fmul" and single: y = force25(y)
        q = {"fadd": lambda: F(x) + F(y), "fsub": lambda: F(x) - F(y), "fmul": lambda: F(x) * F(y),
             "fdiv": lambda: F(x) / F(y)}[k]()
        z = {"fadd": zadd(x, y), "fsub": zadd(x, -y), "fmul": zmul(x, y), "fdiv": zmul(x, y)}[k]
        if single:
            v = rs(q, z); st.set_ps0(a[0], v); st.set_ps1(a[0], v)
        else:
            st.set_ps0(a[0], rd(q, z))
    elif base in ("fmadd", "fmsub", "fnmadd", "fnmsub", "fmadds", "fmsubs", "fnmadds", "fnmsubs"):
        single = base.endswith("s")
        k = base[:-1] if single else base
        x, c, b = st.ps0(a[1]), st.ps0(a[2]), st.ps0(a[3])
        if single: c = force25(c)
        bb = b if k in ("fmadd", "fnmadd") else -b
        q = F(x) * F(c) + F(bb)
        z = zadd(-0.0 if zmul(x, c) else 0.0, bb)
        v = rs(q, z) if single else rd(q, z)
        if k.startswith("fn"): v = -v
        st.set_ps0(a[0], v)
        if single: st.set_ps1(a[0], v)
    elif base == "frsp":
        x = st.ps0(a[1]); v = rs(F(x), neg(x)); st.set_ps0(a[0], v); st.set_ps1(a[0], v)
    elif base in ("fneg", "fabs", "fnabs", "fmr"):
        b = st.f[a[1]]
        st.f[a[0]] = {"fneg": b ^ (1 << 63), "fabs": b & ~(1 << 63), "fnabs": b | (1 << 63), "fmr": b}[base]
    elif base == "fsel":
        st.set_ps0(a[0], st.ps0(a[2]) if st.ps0(a[1]) >= 0.0 else st.ps0(a[3]))
    elif base in ("fctiwz", "fctiw"):
        x = F(st.ps0(a[1]))
        if base == "fctiwz":
            i = int(x)  # truncates toward zero
        else:
            fl = x.numerator // x.denominator
            rem = x - fl
            i = fl + (1 if rem > Fraction(1, 2) or (rem == Fraction(1, 2) and fl & 1) else 0)
        i = max(-0x80000000, min(0x7FFFFFFF, i))
        st.f[a[0]] = 0xFFF8000000000000 | u32(i)
        if i == 0 and neg(st.ps0(a[1])):  # Broadway (Dolphin-checked): negative -> 0 sets bit 32
            st.f[a[0]] |= 1 << 32
    elif base in ("fcmpu", "fcmpo"):
        x, y = st.ps0(a[1]), st.ps0(a[2])
        v = 8 if x < y else 4 if x > y else 2
        st.set_crf(a[0], v)
        st.fpscr = (st.fpscr & ~0xF000 & M32) | (v << 12)
    # ---- paired singles ----
    elif base in ("ps_add", "ps_sub", "ps_mul", "ps_div"):
        res = []
        for lane in (st.ps0, st.ps1):
            x, y = lane(a[1]), lane(a[2])
            if base == "ps_mul": y = force25(y)
            q = {"ps_add": lambda: F(x) + F(y), "ps_sub": lambda: F(x) - F(y), "ps_mul": lambda: F(x) * F(y),
                 "ps_div": lambda: F(x) / F(y)}[base]()
            z = {"ps_add": zadd(x, y), "ps_sub": zadd(x, -y), "ps_mul": zmul(x, y), "ps_div": zmul(x, y)}[base]
            res.append(rs(q, z))
        st.set_ps0(a[0], res[0]); st.set_ps1(a[0], res[1])
    elif base in ("ps_madd", "ps_msub", "ps_nmadd", "ps_nmsub", "ps_madds0", "ps_madds1"):
        res = []
        for li, lane in enumerate((st.ps0, st.ps1)):
            x, b = lane(a[1]), lane(a[3])
            c = st.ps0(a[2]) if base == "ps_madds0" else st.ps1(a[2]) if base == "ps_madds1" else lane(a[2])
            c = force25(c)
            bb = -b if base in ("ps_msub", "ps_nmsub") else b
            q = F(x) * F(c) + F(bb)
            v = rs(q, zadd(-0.0 if zmul(x, c) else 0.0, bb))
            if base in ("ps_nmadd", "ps_nmsub"): v = -v
            res.append(v)
        st.set_ps0(a[0], res[0]); st.set_ps1(a[0], res[1])
    elif base in ("ps_muls0", "ps_muls1"):
        c = force25(st.ps0(a[2]) if base == "ps_muls0" else st.ps1(a[2]))
        x0, x1 = st.ps0(a[1]), st.ps1(a[1])
        r0, r1 = rs(F(x0) * F(c), zmul(x0, c)), rs(F(x1) * F(c), zmul(x1, c))
        st.set_ps0(a[0], r0); st.set_ps1(a[0], r1)
    elif base in ("ps_sum0", "ps_sum1"):
        x, y = st.ps0(a[1]), st.ps1(a[3])
        s = rs(F(x) + F(y), zadd(x, y))
        if base == "ps_sum0":
            cv = st.ps1(a[2]); o1 = rs(F(cv), neg(cv)); st.set_ps0(a[0], s); st.set_ps1(a[0], o1)
        else:
            cv = st.ps0(a[2]); o0 = rs(F(cv), neg(cv)); st.set_ps0(a[0], o0); st.set_ps1(a[0], s)
    elif base.startswith("ps_merge"):
        x = st.f[a[1]] if base[8] == "0" else st.g[a[1]]
        y = st.f[a[2]] if base[9] == "0" else st.g[a[2]]
        st.f[a[0]], st.g[a[0]] = x, y
    elif base in ("ps_neg", "ps_abs", "ps_nabs", "ps_mr"):
        fn = {"ps_neg": lambda b: b ^ (1 << 63), "ps_abs": lambda b: b & ~(1 << 63),
              "ps_nabs": lambda b: b | (1 << 63), "ps_mr": lambda b: b}[base]
        st.f[a[0]], st.g[a[0]] = fn(st.f[a[1]]), fn(st.g[a[1]])
    elif base == "ps_sel":
        x0 = st.ps0(a[2]) if st.ps0(a[1]) >= 0.0 else st.ps0(a[3])
        x1 = st.ps1(a[2]) if st.ps1(a[1]) >= 0.0 else st.ps1(a[3])
        st.set_ps0(a[0], x0); st.set_ps1(a[0], x1)
    elif base in ("ps_cmpu0", "ps_cmpu1", "ps_cmpo0", "ps_cmpo1"):
        lane = st.ps0 if base.endswith("0") else st.ps1
        x, y = lane(a[1]), lane(a[2])
        v = 8 if x < y else 4 if x > y else 2
        st.set_crf(a[0], v)
        st.fpscr = (st.fpscr & ~0xF000 & M32) | (v << 12)
    elif base in ("psq_l", "psq_st"):
        fr, d, ra, w, i = a
        ea = u32((R[ra] if ra else 0) + d)
        g = st.q[i]
        if base == "psq_l":
            typ, sc = (g >> 16) & 7, (g >> 24) & 0x3F
            sc = sc - 64 if sc & 0x20 else sc
            vals = []
            for k in range(1 if w else 2):
                if typ == 0:
                    vals.append(single_bits_to_double(st.rd32(ea))); ea += 4
                else:
                    sz = 1 if typ in (4, 6) else 2
                    raw = st.rd8(ea) if sz == 1 else st.rd16(ea)
                    if typ in (6, 7) and raw & (0x80 if sz == 1 else 0x8000): raw -= 0x100 if sz == 1 else 0x10000
                    vals.append(rs(F(raw) / (Fraction(2) ** sc))); ea += sz
            st.set_ps0(fr, vals[0]); st.set_ps1(fr, vals[1] if len(vals) > 1 else 1.0)
        else:
            typ, sc = g & 7, (g >> 8) & 0x3F
            sc = sc - 64 if sc & 0x20 else sc
            for k, x in enumerate((st.ps0(fr), st.ps1(fr))[: 1 if w else 2]):
                if typ == 0:
                    sb = double_to_single_bits(x)
                    if sb & 0x7F800000 == 0:  # denormals flushed to zero (Dolphin-checked)
                        sb &= 0x80000000
                    st.wr32(ea, sb); ea += 4
                else:
                    sz = 1 if typ in (4, 6) else 2
                    lo, hi = {4: (0, 255), 5: (0, 65535), 6: (-128, 127), 7: (-32768, 32767)}[typ]
                    v = int(F(x) * (Fraction(2) ** sc))  # truncate toward zero
                    v = max(lo, min(hi, v))
                    if sz == 1: st.wr8(ea, v & 0xFF)
                    else: st.wr16(ea, v & 0xFFFF)
                    ea += sz
    else:
        raise ValueError(f"no model for {asm}")


# ------------------------------------------------------------------------------------------
# Cases and inputs
# ------------------------------------------------------------------------------------------
EDGE = [0, 1, 2, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFF, 0xFFFFFFFE, 0xFFFF, 0x10000, 0x8000, 0x7FFF,
        0x12345678, 31, 32, 33, 63]


def int_vectors(rng, n=40):
    out = []
    for x in EDGE:
        for y in (0, 1, 0xFFFFFFFF, 0x80000000, 5, 31, 32):
            out.append((x, y))
    for _ in range(n):
        out.append((rng.getrandbits(32), rng.getrandbits(32)))
    return out


def single_values(rng, n):
    base = [0.0, -0.0, 1.0, -1.0, 0.5, 3.0, -2.25, 1.0e-3, 123456.75, 3.4e38, -3.4e38, 1.0e-38, 1.5e-39, 1.4e-45,
            0.1, 1 / 3]
    vals = [single_bits_to_double(double_to_single_bits(v)) for v in base]
    for _ in range(n):
        e = rng.randint(-30, 30)
        vals.append(single_bits_to_double(double_to_single_bits(rng.uniform(-1, 1) * 2.0 ** e)))
    return vals


def double_values(rng, n):
    vals = [0.0, -0.0, 1.0, -1.0, 0.1, 1 / 3, 1e300, -1e-300, 2.0 ** -1074, 123456789.123]
    for _ in range(n):
        vals.append(rng.uniform(-1, 1) * 2.0 ** rng.randint(-60, 60))
    return vals


def cases():
    """(asm lines, list of input dicts)"""
    rng = random.Random(0xC0DE)
    out = []
    iv = int_vectors(rng)

    def int2(asm):
        out.append(([asm], [dict(r4=x, r5=y, r3=0xA5A5A5A5, xer=xer) for (x, y) in iv for xer in (0, 0x20000000)]))

    for op in ("add", "addc", "adde", "subf", "subfc", "subfe", "mullw", "divw", "divwu"):
        for v in (op, op + ".", op + "o", op + "o."):
            int2(f"{v} r3,r4,r5")
    for op in ("addze", "addme", "subfze", "subfme", "neg"):
        for v in (op, op + ".", op + "o", op + "o."):
            int2(f"{v} r3,r4")
    for op in ("mulhw", "mulhwu"):
        for v in (op, op + "."):
            int2(f"{v} r3,r4,r5")
    for op in ("and", "andc", "or", "orc", "xor", "nor", "nand", "eqv", "slw", "srw", "sraw"):
        for v in (op, op + "."):
            int2(f"{v} r3,r4,r5")
    for op in ("extsb", "extsh", "cntlzw"):
        for v in (op, op + "."):
            int2(f"{v} r3,r4")
    for imm in (0, 1, -1, 0x7FFF, -0x8000, 100):
        int2(f"addi r3,r4,{imm}")
        int2(f"addi r3,0,{imm}")
        int2(f"addis r3,r4,{imm}")
        int2(f"addic r3,r4,{imm}")
        int2(f"addic. r3,r4,{imm}")
        int2(f"subfic r3,r4,{imm}")
        int2(f"mulli r3,r4,{imm}")
        int2(f"cmpwi 3,r4,{imm}")
    for imm in (0, 1, 0x8000, 0xFFFF, 0x1234):
        for op in ("ori", "oris", "xori", "xoris", "andi.", "andis."):
            int2(f"{op} r3,r4,{imm}")
        int2(f"cmplwi 5,r4,{imm}")
    for sh in (0, 1, 15, 31):
        int2(f"srawi r3,r4,{sh}")
        int2(f"srawi. r3,r4,{sh}")
    for (sh, mb, me) in ((0, 0, 31), (1, 0, 30), (31, 1, 31), (16, 16, 31), (8, 24, 7), (5, 30, 2), (2, 0, 29)):
        int2(f"rlwinm r3,r4,{sh},{mb},{me}")
        int2(f"rlwinm. r3,r4,{sh},{mb},{me}")
        int2(f"rlwimi r3,r4,{sh},{mb},{me}")
        int2(f"rlwnm r3,r4,r5,{mb},{me}")
    for f in (0, 1, 7):
        int2(f"cmpw {f},r4,r5")
        int2(f"cmplw {f},r4,r5")
    # CR logic / moves, with random CR contents
    crv = [dict(cr=rng.getrandbits(32), r4=rng.getrandbits(32), xer=rng.getrandbits(32) & 0xE000007F) for _ in range(30)]
    for op in ("crand", "cror", "crxor", "crnand", "crnor", "creqv", "crandc", "crorc"):
        for (d, x, y) in ((0, 1, 2), (31, 4, 30), (13, 13, 7)):
            out.append(([f"{op} {d},{x},{y}"], crv))
    out.append((["mfcr r3"], crv))
    for fxm in (0xFF, 0x80, 0x01, 0x5A):
        out.append(([f"mtcrf {fxm},r4"], crv))
    out.append((["mcrxr 2"], crv))
    out.append((["mcrf 6,1"], crv))
    # Memory: scratch at SCRATCH, r4 = base
    mv = []
    for _ in range(12):
        d = dict(r4=SCRATCH + 16, r3=rng.getrandbits(32), r5=8)
        for i in range(32):
            d[f"m{4 * i}"] = rng.getrandbits(32)
        mv.append(d)
    for asm in ("lwz r3,8(r4)", "lhz r3,6(r4)", "lha r3,2(r4)", "lbz r3,3(r4)", "stw r3,-4(r4)", "sth r3,10(r4)",
                "stb r3,13(r4)", "lwzu r3,4(r4)", "stwu r3,-8(r4)", "lbzu r3,1(r4)", "sthu r3,2(r4)",
                "lwzx r3,r4,r5", "lwbrx r3,r4,r5", "stwx r3,r4,r5", "stwbrx r3,r4,r5", "lhbrx r3,r4,r5",
                "sthbrx r3,r4,r5", "lmw r27,0(r4)", "stmw r28,-16(r4)"):
        out.append(([asm], mv))
    # Floating point
    sv, dv = single_values(rng, 60), double_values(rng, 40)

    def fpairs(vals, k=120):
        res = []
        for _ in range(k):
            x, y, z = rng.choice(vals), rng.choice(vals), rng.choice(vals)
            res.append(dict(f1=dbits(x), g1=dbits(rng.choice(vals)), f2=dbits(y), g2=dbits(rng.choice(vals)),
                            f3=dbits(z), g3=dbits(rng.choice(vals)), f4=0x123456789ABCDEF0, g4=0x0FEDCBA987654321))
        return res

    fs, fd = fpairs(sv), fpairs(dv)
    safe = lambda vs, div: [v for v in vs if not div or dbl(v["f2"]) != 0.0]
    for op in ("fadds", "fsubs", "fmuls", "fdivs"):
        src = "f1,f2" if op != "fmuls" else "f1,f2"
        out.append(([f"{op} f4,{src}"], safe(fs, op == "fdivs")))
    for op in ("fadd", "fsub", "fmul", "fdiv"):
        out.append(([f"{op} f4,f1,f2"], safe(fd, op == "fdiv")))
        out.append(([f"{op} f4,f1,f2"], safe(fs, op == "fdiv")))
    for op in ("fmadds", "fmsubs", "fnmadds", "fnmsubs"):
        out.append(([f"{op} f4,f1,f2,f3"], fs))
    for op in ("fmadd", "fmsub", "fnmadd", "fnmsub"):
        out.append(([f"{op} f4,f1,f2,f3"], fd))
    for op in ("fneg", "fabs", "fnabs", "fmr", "frsp", "fctiwz", "fctiw"):
        out.append(([f"{op} f4,f1"], fd + fs))
    out.append((["fsel f4,f1,f2,f3"], fd))
    out.append((["fcmpu 3,f1,f2"], fd))
    lv = []
    for _ in range(12):
        d = dict(r4=SCRATCH + 16, f1=dbits(rng.choice(sv)), f2=dbits(rng.choice(dv)))
        for i in range(32):
            d[f"m{4 * i}"] = double_to_single_bits(rng.choice(sv)) if i % 2 == 0 else rng.getrandbits(32)
        lv.append(d)
    for asm in ("lfs f3,0(r4)", "lfs f3,8(r4)", "lfd f3,4(r4)", "stfs f1,-4(r4)", "stfd f2,8(r4)"):
        out.append(([asm], lv))
    # Paired singles
    for op in ("ps_add", "ps_sub", "ps_mul", "ps_div", "ps_merge00", "ps_merge01", "ps_merge10", "ps_merge11"):
        out.append(([f"{op} f4,f1,f2"], [v for v in fs if op != "ps_div" or (dbl(v["f2"]) != 0 and dbl(v["g2"]) != 0)]))
    for op in ("ps_madd", "ps_msub", "ps_nmadd", "ps_nmsub", "ps_madds0", "ps_madds1", "ps_sum0", "ps_sum1", "ps_sel"):
        out.append(([f"{op} f4,f1,f2,f3"], fs))
    for op in ("ps_muls0", "ps_muls1"):
        out.append(([f"{op} f4,f1,f2"], fs))
    for op in ("ps_neg", "ps_abs", "ps_nabs", "ps_mr"):
        out.append(([f"{op} f4,f1"], fs))
    for op in ("ps_cmpu0", "ps_cmpu1"):
        out.append(([f"{op} 2,f1,f2"], fs))
    # Quantized loads / stores: GQR types float, u8, u16, s8, s16 with scales
    qv = []
    for typ in (0, 4, 5, 6, 7):
        for sc in (0, 1, 6, 63, 60):
            for _ in range(3):
                d = dict(r4=SCRATCH + 32, q3=(sc << 24) | (typ << 16) | (sc << 8) | typ,
                         f1=dbits(rng.choice(sv)), g1=dbits(rng.choice(sv)))
                for i in range(32):
                    d[f"m{4 * i}"] = double_to_single_bits(rng.choice(sv)) if typ == 0 else rng.getrandbits(32)
                qv.append(d)
    for asm in ("psq_l f2,0(r4),0,3", "psq_l f2,-6(r4),1,3", "psq_st f1,4(r4),0,3", "psq_st f1,-10(r4),1,3"):
        out.append(([asm], qv))
    # ---- control flow: loops, branches over code, calls with frames, indirect calls ----------
    # Lines may use {L} (unique label prefix) and {HELPER} (the helper function "addi r3,r3,7").
    # These cases carry their own expected-state function (third element).
    loopv = [dict(r3=rng.getrandbits(32), r4=n) for n in (1, 2, 3, 17, 50)]

    def m_loop(st):
        st.r[3] = u32(st.r[3] + 3 * st.r[4]); st.ctr = 0
    out.append((["mtctr r4", "{L}a: addi r3,r3,3", "bdnz {L}a"], loopv, m_loop))
    brv = [dict(r4=x) for (x, _) in iv[:60]]

    def m_branch(st):
        x = st.r[4]
        st.cmp_signed(0, x, 0)
        st.r[3] = u32(-s32(x)) if s32(x) < 0 else u32(x + 1)
    out.append((["cmpwi 0,r4,0", "blt {L}neg", "addi r3,r4,1", "blr", "{L}neg: neg r3,r4"], brv, m_branch))
    frame = [dict(r1=SCRATCH + 64, r3=rng.getrandbits(32)) for _ in range(5)]

    def m_call(st):
        r1 = st.r[1]
        st.wr32(r1 + 4, 0xDEAD0000)          # stw r0,4(r1) with r0 = LR from the driver
        st.wr32(r1 - 16, r1)                 # stwu r1,-16(r1) stores the back chain
        st.r[3] = u32(st.r[3] + 7)           # helper
        st.r[0] = 0xDEAD0000
    out.append((["mflr r0", "stw r0,4(r1)", "stwu r1,-16(r1)", "bl {HELPER}", "addi r1,r1,16", "lwz r0,4(r1)",
                 "mtlr r0"], frame, m_call))

    def m_icall(st):
        m_call(st)
        st.r[12] = st.ctr = HELPER_ADDR[0]
    out.append((["mflr r0", "stw r0,4(r1)", "stwu r1,-16(r1)", "lis r12,{HI}", "addi r12,r12,{LO}",
                 "mtctr r12", "bctrl", "addi r1,r1,16", "lwz r0,4(r1)", "mtlr r0"], frame, m_icall))
    out += dolphin_cases(rng, sv, dv)
    return out


DOLPHIN = "dolphin"  # third case element: no model, compared with Dolphin only

SPECIAL = [0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000, 0xFFF8000000000001, 0x7FF4000000000000,
           0x7FFC000012345678, 0x0000000000000000, 0x8000000000000000, 0x3FF0000000000000, 0xBFF8000000000000,
           0x7FEFFFFFFFFFFFFF, 0x0000000000000001, 0x47EFFFFFF0000000, 0x47EFFFFFF8000000, 0x3690000000000000,
           0x36A0000000000001, 0x41F0000000000000, 0xC1E0000000200000]


def dolphin_cases(rng, sv, dv):
    """Cases whose Broadway behaviour the manuals leave open: compared with Dolphin only."""
    out = []
    # Estimates: sweep the mantissa at a few exponents (both parities for frsqrte), plus specials.
    est = []
    for e in (0, 1, -1, 37, -60, 126, -126, 127):
        for k in range(0, 4096, 4 if e else 1):
            est.append(dbits((1.0 + k / 4096.0) * 2.0 ** e))
    for b in SPECIAL:
        est.append(b)
    for b in est[:]:
        est.append(b ^ (1 << 63))
    out.append((["fres f4,f1"], [dict(f1=b) for b in est], DOLPHIN))
    out.append((["frsqrte f4,f1"], [dict(f1=b) for b in est], DOLPHIN))
    pe = [dict(f1=est[i], g1=est[(i * 7 + 13) % len(est)]) for i in range(0, len(est), 3)]
    out.append((["ps_res f4,f1"], pe, DOLPHIN))
    out.append((["ps_rsqrte f4,f1"], pe, DOLPHIN))
    # Special values through arithmetic, conversions and compares.
    sp = [dict(f1=x, g1=y, f2=y, g2=x, f3=SPECIAL[(i + j) % len(SPECIAL)], g3=SPECIAL[(i * 3 + j) % len(SPECIAL)])
          for i, x in enumerate(SPECIAL) for j, y in enumerate(SPECIAL)]
    for asm in ("fadd f4,f1,f2", "fsub f4,f1,f2", "fmul f4,f1,f2", "fdiv f4,f1,f2", "fmadd f4,f1,f2,f3",
                "fadds f4,f1,f2", "fsubs f4,f1,f2", "fmuls f4,f1,f2", "fdivs f4,f1,f2", "fmadds f4,f1,f2,f3",
                "fnmsubs f4,f1,f2,f3", "frsp f4,f1", "fctiw f4,f1", "fctiwz f4,f1", "fcmpu 3,f1,f2", "fcmpo 3,f1,f2",
                "fsel f4,f1,f2,f3", "ps_add f4,f1,f2", "ps_mul f4,f1,f2", "ps_madd f4,f1,f2,f3", "ps_sum0 f4,f1,f2,f3",
                "ps_sum1 f4,f1,f2,f3", "ps_merge00 f4,f1,f2", "ps_merge11 f4,f1,f2", "ps_sel f4,f1,f2,f3",
                "ps_cmpu0 2,f1,f2", "ps_cmpu1 2,f1,f2", "ps_div f4,f1,f2", "ps_muls0 f4,f1,f2"):
        out.append(([asm], sp, DOLPHIN))
    # Single-precision ops on double inputs (ps0 not representable as single).
    dd = [dict(f1=dbits(rng.choice(dv)), g1=dbits(rng.choice(sv)), f2=dbits(rng.choice(dv)),
               g2=dbits(rng.choice(sv)), f3=dbits(rng.choice(dv)), g3=dbits(rng.choice(sv))) for _ in range(150)]
    for asm in ("fadds f4,f1,f2", "fmuls f4,f1,f2", "fdivs f4,f1,f2", "fmadds f4,f1,f2,f3", "frsp f4,f1",
                "ps_add f4,f1,f2", "ps_mul f4,f1,f2", "ps_madd f4,f1,f2,f3", "ps_mr f4,f1", "ps_merge00 f4,f1,f2",
                "fmul f4,f1,f2", "fmadd f4,f1,f2,f3"):
        out.append(([asm], dd, DOLPHIN))
    # Fused single precision: random single triples, looking for double-rounding cases.
    fm = [dict(f1=dbits(rng.choice(sv)), g1=dbits(rng.choice(sv)), f2=dbits(rng.choice(sv)),
               g2=dbits(rng.choice(sv)), f3=dbits(rng.choice(sv)), g3=dbits(rng.choice(sv))) for _ in range(3000)]
    out.append((["fmadds f4,f1,f2,f3"], fm, DOLPHIN))
    out.append((["fnmsubs f4,f1,f2,f3"], fm[:1000], DOLPHIN))
    out.append((["ps_madd f4,f1,f2,f3"], fm[:1500], DOLPHIN))
    out.append((["ps_madds0 f4,f1,f2,f3"], fm[1500:2500], DOLPHIN))
    # Rounding modes RN = 1, 2, 3 (and NI) through the main ops.
    rm = [dict(fpscr=mode, f1=dbits(rng.choice(dv)), f2=dbits(rng.choice(dv)), f3=dbits(rng.choice(dv)),
               g1=dbits(rng.choice(sv)), g2=dbits(rng.choice(sv)), g3=dbits(rng.choice(sv)))
          for mode in (1, 2, 3, 4) for _ in range(60)]
    for asm in ("fadd f4,f1,f2", "fadds f4,f1,f2", "fmuls f4,f1,f2", "fdiv f4,f1,f2", "fmadds f4,f1,f2,f3",
                "frsp f4,f1", "fctiw f4,f1", "fctiwz f4,f1", "ps_add f4,f1,f2"):
        out.append(([asm], rm, DOLPHIN))
    # Estimate validation: random 52-bit mantissas, exponents over the whole range (denormals,
    # tiny inputs that overflow 1/x, huge ones that underflow), both signs.
    ev = []
    for _ in range(6000):
        e = rng.choice([0, rng.randint(1, 30), rng.randint(700, 1300), rng.randint(1023 - 140, 1023 + 140),
                        rng.randint(1, 0x7FE)])
        ev.append(dict(f1=(rng.getrandbits(1) << 63) | (e << 52) | rng.getrandbits(52),
                       g1=(rng.randint(1023 - 140, 1023 + 140) << 52) | rng.getrandbits(52)))
    for asm in ("fres f4,f1", "frsqrte f4,f1", "ps_res f4,f1", "ps_rsqrte f4,f1"):
        out.append(([asm], ev, DOLPHIN))
    # FPSCR moves.
    fv = [dict(fpscr=rng.getrandbits(32) & 0x000000FF, f1=rng.getrandbits(64)) for _ in range(40)]
    out.append((["mffs f4"], fv, DOLPHIN))
    out.append((["mtfsf 255,f1", "mffs f4"], fv, DOLPHIN))
    return out


def dolphin_relevant(name, case):
    """Vectors included in the Dolphin run: float / paired-single cases and Dolphin-only cases."""
    if len(case) > 2 and case[2] == DOLPHIN:
        return True
    op = name.split()[0]
    return op.startswith(("f", "ps_", "psq_", "lfs", "lfd", "stfs", "stfd"))


HELPER_ADDR = [0]


# ------------------------------------------------------------------------------------------
def run(cmd, **kw):
    subprocess.run(cmd, check=True, **kw)


def gen(work):
    os.makedirs(work, exist_ok=True)
    cs = cases()
    obj, binf = os.path.join(work, "cases.o"), os.path.join(work, "cases.bin")
    # The helper is first in .text, so its address is BASE. PowerPC "as" leaves "bl symbol" as a
    # relocation (objcopy applies none), so calls are written PC-relative ("bl .-N"), which needs
    # each case's address: pass 1 assembles with placeholders, pass 2 with the real offsets.
    lo = (BASE & 0xFFFF) - (0x10000 if BASE & 0x8000 else 0)  # addi sign-extends
    hi = ((BASE - lo) >> 16) & 0xFFFF
    addr = {}
    for pass_ in (1, 2):
        src = ["\t.text", "helper:", "\taddi r3,r3,7", "\tblr"]
        for i, case in enumerate(cs):
            src.append(f"\t.globl t{i}\nt{i}:")
            pos = addr.get(i, BASE)
            for l in case[0]:
                rel = f".-{pos - BASE}" if pass_ == 2 else "."
                l = l.format(L=f".L{i}_", HELPER=rel, HI=hi - (0x10000 if hi & 0x8000 else 0), LO=lo)
                if l.split(" ")[0].endswith(":"):
                    src.append(l)
                else:
                    src.append("\t" + l)
                pos += 4  # every line is one instruction ("label: insn" lines too)
            src.append("\tblr")
        open(os.path.join(work, "cases.S"), "w").write("\n".join(src) + "\n")
        run([os.path.join(BINUTILS, "powerpc-eabi-as.exe"), "-mbroadway", "-mregnames", "-o", obj,
             os.path.join(work, "cases.S")])
        nm = subprocess.run([os.path.join(BINUTILS, "powerpc-eabi-nm.exe"), obj], capture_output=True, text=True,
                            check=True).stdout
        new = {}
        for line in nm.splitlines():
            v, t, name = line.split()
            if name.startswith("t") and name[1:].isdigit():
                new[int(name[1:])] = BASE + int(v, 16)
        if pass_ == 2 and new != addr:
            raise SystemExit("case addresses moved between passes")
        addr = new
    run([os.path.join(BINUTILS, "powerpc-eabi-objcopy.exe"), "-O", "binary", "-j", ".text", obj, binf])
    HELPER_ADDR[0] = BASE
    with open(os.path.join(work, "analysis.txt"), "w") as f:
        f.write(f"function 0x{HELPER_ADDR[0]:08X}\n")
        for i in sorted(addr):
            f.write(f"function 0x{addr[i]:08X}\n")
    vec, exp, names, dolphin = [], [], [], []
    for i, case in enumerate(cs):
        lines, inputs = case[0], case[1]
        for d in inputs:
            if dolphin_relevant(lines[0], case):
                dolphin.append((len(vec), addr[i], d))
            vec.append(f"{addr[i]:08x} " + " ".join(f"{k}={v:x}" for k, v in d.items()))
            st = State(d)
            if len(case) > 2 and case[2] == DOLPHIN:
                exp.append(None)
            else:
                if len(case) > 2:
                    case[2](st)
                else:
                    for l in lines:
                        model(l, st)
                exp.append(st.out())
            names.append(" ; ".join(lines))
    open(os.path.join(work, "vectors.txt"), "w").write("\n".join(vec) + "\n")
    import json
    json.dump({"names": names, "expected": exp}, open(os.path.join(work, "expected.json"), "w"))
    json.dump({"vectors": [[i, a, d] for (i, a, d) in dolphin]}, open(os.path.join(work, "dolphin_vectors.json"), "w"))
    print(f"{len(cs)} cases, {len(vec)} vectors ({sum(e is None for e in exp)} Dolphin-only), "
          f"{len(dolphin)} in the Dolphin set -> {work}")


def check(work):
    import collections, json
    e = json.load(open(os.path.join(work, "expected.json")))
    got = {}
    for line in open(os.path.join(work, "results.txt")):
        p = line.split()
        got[int(p[0])] = {k: int(v, 16) for k, v in (t.split("=") for t in p[1:])}
    bad = collections.defaultdict(list)
    for i, (name, ex) in enumerate(zip(e["names"], e["expected"])):
        if ex is None:
            continue  # Dolphin-only case (tests/ppc/dolphin_run.py)
        g = got.get(i)
        if g is None:
            bad[name].append((i, "missing", None, None))
            continue
        for k, v in ex.items():
            if g.get(k) != v:
                bad[name].append((i, k, v, g.get(k)))
                break
    total = sum(x is not None for x in e["expected"])
    nbad = sum(len(v) for v in bad.values())
    print(f"vectors {total}  mismatching {nbad}  instructions with mismatches {len(bad)}")
    for name, lst in sorted(bad.items(), key=lambda kv: -len(kv[1])):
        i, k, v, gv = lst[0]
        exv = f"{v:x}" if isinstance(v, int) else v
        gvv = f"{gv:x}" if isinstance(gv, int) else gv
        print(f"  {len(lst):5d}  {name:32s} first: vector {i} {k} expected {exv} got {gvv}")
    sys.exit(1 if nbad else 0)


if __name__ == "__main__":
    {"gen": gen, "check": check}[sys.argv[1]](sys.argv[2])
