#!/usr/bin/env python3
"""Broadway fres / frsqrte estimate model, recovered black-box from Dolphin outputs
(tests/ppc/dolphin_run.py sweeps); used to check the runtime's C++ before it is changed.

    python -I tests/ppc/estimates.py <work dir>      compare the model with every Dolphin estimate
"""
import json, os, struct, sys

M52 = (1 << 52) - 1
# fres: 32 bins by mantissa bits 51..47; single-precision mantissa = base - step * interp / 2,
# interp = mantissa bits 46..37.
FRES_BASE = [0x7ff800, 0x783800, 0x70ea00, 0x6a0800, 0x638800, 0x5d6200, 0x579000, 0x520800, 0x4cc800, 0x47ca00,
             0x430800, 0x3e8000, 0x3a2c00, 0x360800, 0x321400, 0x2e4a00, 0x2aa800, 0x272c00, 0x23d600, 0x209e00,
             0x1d8800, 0x1a9000, 0x17ae00, 0x14f800, 0x124400, 0x0fbe00, 0x0d3800, 0x0ade00, 0x088400, 0x065000,
             0x041c00, 0x020c00]
FRES_DEC = [0x3e1, 0x3a7, 0x371, 0x340, 0x313, 0x2ea, 0x2c4, 0x2a0, 0x27f, 0x261, 0x245, 0x22a, 0x212, 0x1fb, 0x1e5,
            0x1d1, 0x1be, 0x1ac, 0x19b, 0x18b, 0x17c, 0x16e, 0x15b, 0x15b, 0x143, 0x143, 0x12d, 0x12d, 0x11a, 0x11a,
            0x108, 0x106]
# frsqrte: 16 bins by mantissa bits 51..48, per exponent parity; mantissa (units 2^-26 of the
# double mantissa) = base - step * interp, interp = mantissa bits 47..37.
RSQ_BASE = [[0x3ffa000, 0x3c29000, 0x38aa000, 0x3572000, 0x3279000, 0x2fb7000, 0x2d26000, 0x2ac0000, 0x2881000,
             0x2665000, 0x2468000, 0x2287000, 0x20c1000, 0x1f12000, 0x1d79000, 0x1bf4000],
            [0x1a7e800, 0x17cb800, 0x1552800, 0x130c000, 0x10f2000, 0x0eff000, 0x0d2e000, 0x0b7c000, 0x09e5000,
             0x0867000, 0x06ff000, 0x05ab800, 0x046a000, 0x0339800, 0x0218800, 0x0105800]]
RSQ_DEC = [[1956, 1792, 1648, 1522, 1412, 1316, 1228, 1150, 1082, 1018, 962, 910, 862, 818, 778, 742],
           [1384, 1267, 1165, 1077, 999, 930, 869, 814, 764, 720, 680, 643, 609, 579, 550, 523]]
QNAN = 0x7FF8000000000000


def fres(b):
    sign, e, m = b >> 63, (b >> 52) & 0x7FF, b & M52
    if e == 0x7FF:
        return (b | 0x0008000000000000) if m else (sign << 63)  # NaN quieted / 1/inf = 0
    if e == 0 and m == 0:
        return (sign << 63) | 0x7FF0000000000000
    if e == 0:  # denormal input: normalise
        while not m & (1 << 52):
            m <<= 1
            e -= 1
        m &= M52
        e += 1
    u = e - 1023
    if u < -128:  # result exceeds single range
        return (sign << 63) | 0x47EFFFFFE0000000  # largest single (placeholder, checked against data)
    i, interp = m >> 47, (m >> 37) & 0x3FF
    mant = FRES_BASE[i] - (FRES_DEC[i] * interp + 1) // 2
    re = 1023 - 1 - u
    if re < 1023 - 126:  # below the single normal range: signed zero (Dolphin-checked)
        return sign << 63
    return (sign << 63) | (re << 52) | (mant << 29)


def frsqrte(b):
    sign, e, m = b >> 63, (b >> 52) & 0x7FF, b & M52
    if e == 0x7FF:
        if m:
            return b | 0x0008000000000000
        return QNAN if sign else 0
    if e == 0 and m == 0:
        return (sign << 63) | 0x7FF0000000000000
    if sign:
        return QNAN
    if e == 0:
        while not m & (1 << 52):
            m <<= 1
            e -= 1
        m &= M52
        e += 1
    u = e - 1023
    p = u & 1
    i, interp = m >> 48, (m >> 37) & 0x7FF
    mant = RSQ_BASE[p][i] - RSQ_DEC[p][i] * interp
    re = 1023 - ((u + 2) >> 1)
    return (re << 52) | (mant << 26)


def round_single_bits(b):
    """double -> single -> double (as round_single does) for the paired-single forms."""
    f = struct.unpack(">f", struct.pack(">f", struct.unpack(">d", struct.pack(">Q", b))[0]))[0]
    return struct.unpack(">Q", struct.pack(">d", f))[0]


def main(work):
    names = json.load(open(os.path.join(work, "expected.json")))["names"]
    res = {int(k): v for k, v in json.load(open(os.path.join(work, "dolphin_results.json"))).items()}
    vecs = {v[0]: v[2] for v in json.load(open(os.path.join(work, "dolphin_vectors.json")))["vectors"]}
    import collections
    stats = collections.Counter()
    shown = collections.Counter()
    for idx, out in res.items():
        n = names[idx]
        if n not in ("fres f4,f1", "frsqrte f4,f1", "ps_res f4,f1", "ps_rsqrte f4,f1"):
            continue
        fn = fres if "res f4" in n and "rsqrte" not in n else frsqrte
        for lane, key in (("f", "f4"), ("g", "g4")):
            if n.startswith(("fres", "frsqrte")) and lane == "g" and n.startswith("frsqrte"):
                continue  # frsqrte writes ps0 only
            b = vecs[idx].get(lane + "1", 0)
            if n.startswith("fres") and lane == "g":
                pass  # fres writes both slots with the same value
            exp_b = fn(vecs[idx].get("f1", 0) if n.startswith("fres") else b)
            if n.startswith("ps_rsqrte"):
                exp_b = round_single_bits(exp_b)
            stats[(n, exp_b == out[key])] += 1
            if exp_b != out[key] and shown[n] < 6:
                shown[n] += 1
                print(f"{n} lane {lane} in {b:016x} dolphin {out[key]:016x} model {exp_b:016x}")
    for k, v in sorted(stats.items()):
        print(k, v)


if __name__ == "__main__":
    main(sys.argv[1])
