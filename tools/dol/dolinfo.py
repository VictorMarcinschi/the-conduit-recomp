#!/usr/bin/env python3
"""Inspect main.dol and REL modules of an extracted Wii game (reads files, writes a JSON report).

    python -I tools/dol/dolinfo.py <extracted root> [--json gamedata/analysis/dolinfo.json]

Reports: DOL text/data sections, BSS, entry point, small-data anchors (r2 / r13 loaded by
__init_registers: lis/ori pairs right after entry), RVL SDK "<< RVL_SDK - LIB ... >>" build
strings (library inventory + build dates), other version strings (CodeWarrior / MSL / NW4R),
and for each REL: module id, sections, import table (which modules it links against), reloc counts,
prolog / epilog / unresolved entry points.
Facts: DOL header (YAGCD "DOL"), REL format (WiiBrew "REL", YAGCD), relocation types from the
PowerPC EABI (R_PPC_ADDR32=1, ADDR16_LO=4, ADDR16_HI=5, ADDR16_HA=6, REL24=10, REL14=11) plus the
REL-specific R_DOLPHIN_NOP=201, SECTION=202, END=203.
"""
import argparse, collections, json, os, re, struct

RELOC_NAMES = {0: "NONE", 1: "ADDR32", 2: "ADDR24", 3: "ADDR16", 4: "ADDR16_LO", 5: "ADDR16_HI",
               6: "ADDR16_HA", 7: "ADDR14", 10: "REL24", 11: "REL14", 201: "DOLPHIN_NOP",
               202: "DOLPHIN_SECTION", 203: "DOLPHIN_END"}


def u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def parse_dol(b):
    secs = []
    for i in range(18):
        off, addr, size = u32(b, i * 4), u32(b, 0x48 + i * 4), u32(b, 0x90 + i * 4)
        if size:
            secs.append({"name": f"text{i}" if i < 7 else f"data{i - 7}", "file_off": off,
                         "addr": addr, "size": size})
    return {"sections": secs, "bss_addr": u32(b, 0xD8), "bss_size": u32(b, 0xDC), "entry": u32(b, 0xE0)}


def dol_image(b, info):
    """Map address -> bytes for the loaded sections."""
    return [(s["addr"], b[s["file_off"]:s["file_off"] + s["size"]], s["name"]) for s in info["sections"]]


def read_addr(img, addr, n):
    for base, data, _ in img:
        if base <= addr and addr + n <= base + len(data):
            return data[addr - base:addr - base + n]
    return None


def find_anchors(img, entry):
    """Scan the first ~0x200 words from entry (and __init_registers it calls) for lis/ori to r1/r2/r13."""
    regs = {}
    todo, seen = [entry], set()
    while todo and len(seen) < 8:
        pc = todo.pop(0)
        if pc in seen:
            continue
        seen.add(pc)
        hi = {}
        for k in range(0x80):
            w = read_addr(img, pc + k * 4, 4)
            if w is None:
                break
            ins = u32(w, 0)
            op = ins >> 26
            rd, ra, imm = (ins >> 21) & 31, (ins >> 16) & 31, ins & 0xFFFF
            if op == 15 and ra == 0:  # lis
                hi[rd] = imm << 16
            elif op == 24 and rd == ra and ra in hi:  # ori rX,rX,imm (rd==rs field)
                regs.setdefault(f"r{ra}", f"0x{hi[ra] | imm:08X}")
            elif op == 14 and ra in hi and rd == ra:  # addi rX,rX,imm
                v = (hi[ra] + (imm - 0x10000 if imm & 0x8000 else imm)) & 0xFFFFFFFF
                regs.setdefault(f"r{rd}", f"0x{v:08X}")
            elif op == 18 and ins & 1:  # bl
                li = ins & 0x03FFFFFC
                if li & 0x02000000:
                    li -= 0x04000000
                todo.append((pc + k * 4 + li) & 0xFFFFFFFF)
            elif ins == 0x4E800020:  # blr
                break
    return regs


def strings(b, minlen=6):
    for m in re.finditer(rb"[\x20-\x7E\t]{%d,}" % minlen, b):
        yield m.start(), m.group().decode("ascii")


def scan_versions(b):
    sdk, other = {}, collections.OrderedDict()
    for off, s in strings(b, 8):
        m = re.search(r"<< RVL_SDK - (\S+)\s+(release|debug) build: (.+?) >>", s)
        if m:
            sdk[m.group(1)] = {"build": m.group(2), "date": m.group(3).strip(), "file_off": f"0x{off:X}"}
            continue
        m = re.search(r"<< (NW4R|NDEV|RVL|[A-Za-z0-9_]+) ?- ?(\S+).*?build: (.+?) >>", s)
        if m:
            other[s.strip()] = f"0x{off:X}"
            continue
        if re.search(r"(Metrowerks|CodeWarrior|MSL|Runtime PPC|mwcc|Version \d|HBM|libogc|Havok|Bink|RAD Game|Criware|CRI |FMOD|Wwise)", s):
            if len(other) < 200:
                other[s.strip()[:160]] = f"0x{off:X}"
    return sdk, other


def parse_rel(b):
    rid, nxt, prv, nsec, soff, noff, nsize, ver = struct.unpack_from(">8I", b, 0)
    bss_size, rel_off, imp_off, imp_size = struct.unpack_from(">4I", b, 0x20)
    prolog_s, epilog_s, unres_s, bss_s = b[0x30], b[0x31], b[0x32], b[0x33]
    prolog, epilog, unres = struct.unpack_from(">3I", b, 0x34)
    align = bss_align = fix = None
    if ver >= 2:
        align, bss_align = struct.unpack_from(">2I", b, 0x40)
    if ver >= 3:
        fix = u32(b, 0x48)
    secs = []
    for i in range(nsec):
        o, s = struct.unpack_from(">2I", b, soff + i * 8)
        secs.append({"index": i, "offset": o & ~3, "exec": bool(o & 1), "size": s})
    imports = []
    types = collections.Counter()
    for i in range(imp_size // 8):
        mid, off = struct.unpack_from(">2I", b, imp_off + i * 8)
        n = 0
        p = off
        while p + 8 <= len(b):
            _, t, _, _ = struct.unpack_from(">HBBI", b, p)
            p += 8
            types[RELOC_NAMES.get(t, str(t))] += 1
            if t == 203:
                break
            n += 1
        imports.append({"module": mid, "relocs": n})
    return {
        "id": rid, "version": ver, "num_sections": nsec, "sections": [s for s in secs if s["size"]],
        "bss_size": bss_size, "align": align, "bss_align": bss_align, "fix_size": fix,
        "prolog": f"{prolog_s}:0x{prolog:X}", "epilog": f"{epilog_s}:0x{epilog:X}",
        "unresolved": f"{unres_s}:0x{unres:X}", "imports": imports, "reloc_types": dict(types),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root")
    ap.add_argument("--json")
    a = ap.parse_args()
    root = a.root
    if not os.path.isfile(os.path.join(root, "sys", "main.dol")):
        root = next(os.path.join(root, d) for d in os.listdir(root)
                    if os.path.isfile(os.path.join(root, d, "sys", "main.dol")))
    dolb = open(os.path.join(root, "sys", "main.dol"), "rb").read()
    dol = parse_dol(dolb)
    img = dol_image(dolb, dol)
    dol["anchors"] = find_anchors(img, dol["entry"])
    sdk, other = scan_versions(dolb)
    rels = {}
    for dp, _, fns in os.walk(os.path.join(root, "files")):
        for fn in fns:
            p = os.path.join(dp, fn)
            with open(p, "rb") as f:
                head = f.read(0x50)
            if len(head) < 0x50:
                continue
            rid, nxt, prv, nsec, soff = struct.unpack_from(">5I", head, 0)
            ver = u32(head, 0x1C)
            if nxt == 0 and prv == 0 and 0 < nsec < 64 and soff in (0x40, 0x48, 0x4C) and 1 <= ver <= 3:
                b = open(p, "rb").read()
                r = parse_rel(b)
                r["size"] = len(b)
                rs, ro = scan_versions(b)
                r["sdk_strings"] = rs
                for k, v in rs.items():
                    sdk.setdefault(k, v)
                rels[os.path.relpath(p, root).replace(os.sep, "/")] = r
    out = {
        "dol": {**dol, "sections": [{**s, "addr": f"0x{s['addr']:08X}", "end": f"0x{s['addr'] + s['size']:08X}"}
                                    for s in dol["sections"]],
                "entry": f"0x{dol['entry']:08X}", "bss_addr": f"0x{dol['bss_addr']:08X}",
                "text_bytes": sum(s["size"] for s in dol["sections"] if s["name"].startswith("text")),
                "data_bytes": sum(s["size"] for s in dol["sections"] if s["name"].startswith("data"))},
        "rvl_sdk_libraries": dict(sorted(sdk.items())),
        "other_version_strings": other,
        "rels": rels,
    }
    txt = json.dumps(out, indent=2)
    print(txt)
    if a.json:
        os.makedirs(os.path.dirname(os.path.abspath(a.json)), exist_ok=True)
        open(a.json, "w").write(txt + "\n")


if __name__ == "__main__":
    main()
