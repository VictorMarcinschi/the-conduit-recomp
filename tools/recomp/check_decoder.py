#!/usr/bin/env python3
"""Check wrc_recomp's decoder against GNU objdump on every .text word of main.dol.

    python -I tools/recomp/check_decoder.py <main.dol> <wrc_recomp.exe> <work dir> [--objdump PATH]

Reference: powerpc-eabi-objdump -M broadway,raw. Words it prints as ".long" are re-checked with
-M ppc32,750cl,any,raw (Broadway mode does not print mftb); a word both runs reject must decode
as invalid. Prints a mismatch summary by reference mnemonic and up to 5 examples each; exit 1 if
any mismatch. Work dir receives the raw section dumps and both listings (game code: keep it in
gamedata/).
"""
import argparse, collections, os, re, struct, subprocess, sys

DEFAULT_OBJDUMP = r"D:\Tools\powerpc-eabi\bin\powerpc-eabi-objdump.exe"
LINE = re.compile(r"^\s*([0-9a-f]+):\s+(?:[0-9a-f]{2} ){4}\s*(.*)$")


def norm(s):
    return " ".join(s.replace("\t", " ").split()).replace(", ", ",")


def objdump(exe, path, vma, mopt):
    out = subprocess.run([exe, "-D", "-z", "-b", "binary", "-m", "powerpc:750", "-EB", "-M", mopt,
                          f"--adjust-vma=0x{vma:x}", path], capture_output=True, text=True, check=True).stdout
    res = {}
    for line in out.splitlines():
        m = LINE.match(line)
        if m:
            res[int(m.group(1), 16)] = norm(m.group(2))
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dol")
    ap.add_argument("recomp")
    ap.add_argument("work")
    ap.add_argument("--objdump", default=DEFAULT_OBJDUMP)
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    b = open(a.dol, "rb").read()
    ref = {}
    for i in range(7):
        off, vma, size = (struct.unpack_from(">I", b, o + i * 4)[0] for o in (0, 0x48, 0x90))
        if not size:
            continue
        p = os.path.join(a.work, f"text{i}_{vma:08X}.bin")
        open(p, "wb").write(b[off:off + size])
        main_ref = objdump(a.objdump, p, vma, "broadway,raw")
        alt = None
        for addr, txt in main_ref.items():
            if txt.startswith(".long"):
                if alt is None:
                    alt = objdump(a.objdump, p, vma, "ppc32,750cl,any,raw")
                if not alt[addr].startswith(".long"):
                    # POWER mnemonic printed by "any" for the same encoding.
                    txt = re.sub(r"^lm ", "lmw ", alt[addr]) + "  [any]"
            ref[addr] = txt
    mine_path = os.path.join(a.work, "wrc_disasm.txt")
    subprocess.run([a.recomp, "disasm", a.dol, mine_path], check=True)
    mine = {}
    for line in open(mine_path):
        addr, txt = line.rstrip("\n").split(":\t", 1)
        mine[int(addr, 16)] = norm(txt)

    mism = collections.defaultdict(list)
    any_used = collections.Counter()
    for addr, r in ref.items():
        m = mine.get(addr)
        rr = r.replace("  [any]", "")
        if r.endswith("[any]"):
            any_used[rr.split()[0]] += 1
        if m != rr:
            key = rr.split()[0] if rr else "?"
            mism[key].append((addr, rr, m))
    total = sum(len(v) for v in mism.values())
    print(f"words {len(ref)}  mismatches {total}  (accepted from '750cl,any': {dict(any_used)})")
    for k, v in sorted(mism.items(), key=lambda kv: -len(kv[1])):
        print(f"  {len(v):7d}  {k}")
        for addr, r, m in v[:5]:
            print(f"           {addr:08x}  ref: {r:40s} mine: {m}")
    sys.exit(1 if total else 0)


if __name__ == "__main__":
    main()
