#!/usr/bin/env python3
"""Find each RVL SDK library's init function from its version banner.

Every SDK library registers "<< RVL_SDK - LIB release build: ... >>" with OSRegisterVersion from
its LIBInit, through a pointer kept in .sdata / .sdata2 that code loads r13- / r2-relative.
Chain: banner string -> data word pointing at it -> lwz/addi rX, d(r13|r2) sites -> containing
function (dtk symbols.txt boundaries).

    python -I tools/dol/banner_inits.py <main.dol> <dtk symbols.txt> --r13 0x80752260 --r2 0x8075A6E0
                                        [--names tools/recomp/config/RCJP8P/names_RCJP8P.txt]

With --names, writes "dol:<addr> <size> <LIB>Init  # via banner" for functions dtk left unnamed
(existing names and other lines in the file are kept). Names file holds addresses only.
"""
import argparse, bisect, re, struct


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dol")
    ap.add_argument("symbols")
    ap.add_argument("--r13", type=lambda s: int(s, 0), required=True)
    ap.add_argument("--r2", type=lambda s: int(s, 0), required=True)
    ap.add_argument("--names")
    a = ap.parse_args()
    b = open(a.dol, "rb").read()
    secs = []
    for i in range(18):
        off, addr, size = (struct.unpack_from(">I", b, o + i * 4)[0] for o in (0, 0x48, 0x90))
        if size:
            secs.append((addr, off, size, i < 7))
    fns = []
    for line in open(a.symbols):
        m = re.match(r"(\S+) = \.\w+:0x([0-9A-F]+); // type:function size:0x([0-9A-F]+)", line)
        if m:
            fns.append((int(m.group(2), 16), int(m.group(3), 16), m.group(1)))
    fns.sort()
    starts = [f[0] for f in fns]

    def fn_at(x):
        i = bisect.bisect_right(starts, x) - 1
        return fns[i] if i >= 0 and x < fns[i][0] + fns[i][1] else None

    banners, words, loads = {}, {}, {}
    for addr, off, size, text in secs:
        seg = b[off:off + size]
        for m in re.finditer(rb"<< RVL_SDK - (\S+)", seg):
            banners.setdefault(m.group(1).decode(), []).append(addr + m.start())
        if text:
            for k in range(0, size, 4):
                ins = struct.unpack_from(">I", seg, k)[0]
                op, ra, d = ins >> 26, (ins >> 16) & 31, ins & 0xFFFF
                if op in (32, 14) and ra in (13, 2):  # lwz / addi off r13 or r2
                    d = d - 0x10000 if d & 0x8000 else d
                    base = a.r13 if ra == 13 else a.r2
                    loads.setdefault((base + d) & 0xFFFFFFFF, []).append(addr + k)
        else:
            for k in range(0, size - 3, 4):
                words.setdefault(struct.unpack_from(">I", seg, k)[0], []).append(addr + k)

    found = {}
    for lib, addrs in sorted(banners.items()):
        res = set()
        for ba in addrs:
            for back in range(5):  # banners start after a prefix byte or two
                for ptr in words.get(ba - back, []):
                    for site in loads.get(ptr, []):
                        f = fn_at(site)
                        if f:
                            res.add(f)
        found[lib] = sorted(res)
        print(f"{lib:12} " + (", ".join(f"{n}@0x{s:08X}" for s, _, n in sorted(res)) or "(no r13/r2 reference)"))

    if a.names:
        lines = open(a.names, encoding="utf-8").read().splitlines()
        have = {l.split()[0] for l in lines if l and not l.startswith("#")}
        for lib, fs in found.items():
            for i, (s, size, n) in enumerate(fs):
                key = f"dol:0x{s:08X}"
                if key in have:
                    continue
                name = n if not re.match(r"(fn|func|lbl)_", n) else f"{lib}Init" + (f"_{i}" if i else "")
                lines.append(f"{key} 0x{size:X} {name}  # via SDK banner reference")
                have.add(key)
        open(a.names, "w", encoding="utf-8", newline="\n").write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
