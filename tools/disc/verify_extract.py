#!/usr/bin/env python3
"""Verify your own extracted game partition against the disc's own file table.

    python -I tools/disc/verify_extract.py gamedata/extracted [--manifest gamedata/analysis/manifest.json]
                                           [--hashlist <new list to write>]

Checks: sys/boot.bin game ID is RCJP8P or RCJE8P (USA); main.dol is the one the project's addresses
belong to (both discs must have it); sys/main.dol, apploader.img, bi2.bin, fst.bin present;
every file listed in sys/fst.bin exists with the listed size; every SHA-1 matches the known-good list of the
disc's version (tools/recomp/config/<game ID>/extract_sha1.txt); reports files not in the FST.
Classifies files by magic and extension, hashes everything (SHA-1).
The hash list holds paths, sizes and SHA-1s only (no game bytes) and may be committed as the
regression reference for other people's extractions of the same disc.
Facts: FST layout from YAGCD / WiiBrew (12-byte entries, Wii file offsets stored >> 2).
"""
import argparse, collections, hashlib, json, os, struct, sys

EXPECT_IDS = (b"RCJP8P", b"RCJE8P")
CONFIG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "recomp", "config")
MAIN_DOL_SHA1 = "3f6d15538f7c3634efb350760ea837e0cb367ac0"  # RCJP8P (docs/DISCOVERY_RCJP8P.md)

MAGICS = [
    (b"Yaz0", "Yaz0 (compressed)"),
    (b"Yay0", "Yay0 (compressed)"),
    (b"\x55\xAA\x38\x2D", "U8 archive"),
    (b"RARC", "RARC archive"),
    (b"THP\0", "THP movie"),
    (b"BIK", "Bink movie"),
    (b"KB2", "Bink 2 movie"),
    (b"HVQM4", "HVQM4 movie"),
    (b"MOC5", "Mobiclip movie"),
    (b"RSTM", "BRSTM stream"),
    (b"RSAR", "BRSAR sound archive"),
    (b"RWSD", "BRWSD sound"),
    (b"RBNK", "BRBNK bank"),
    (b"RWAR", "BRWAR wave archive"),
    (b"RIFF", "RIFF"),
    (b"bres", "BRRES"),
    (b"\x00\x20\xAF\x30", "TPL texture"),
    (b"REFT", "BREFT effect tex"),
    (b"REFF", "BREFF effect"),
    (b"RLAN", "BRLAN"),
    (b"RLYT", "BRLYT layout"),
    (b"RFNT", "BRFNT font"),
    (b"RFNA", "BRFNA font"),
    (b"IMD5", "IMD5"),
    (b"PK\x03\x04", "ZIP"),
    (b"\x1F\x8B", "gzip"),
    (b"\x78\x9C", "zlib"),
    (b"\x78\xDA", "zlib"),
    (b"<?xml", "XML"),
    (b"CMPR", "CMPR"),
]


def classify(head, name):
    for m, k in MAGICS:
        if head.startswith(m):
            return k
    if len(head) >= 0x40:
        # REL header (YAGCD / WiiBrew "REL"): id, next=0, prev=0, numSections, sectionInfoOffset,
        # nameOffset, nameSize, version (1..3)
        rid, nxt, prv, nsec, soff = struct.unpack_from(">5I", head, 0)
        ver = struct.unpack_from(">I", head, 0x1C)[0]
        if nxt == 0 and prv == 0 and 0 < nsec < 64 and soff in (0x40, 0x48, 0x4C) and 1 <= ver <= 3:
            return f"REL v{ver}"
    if len(head) >= 0x100 and name.lower().endswith(".dol"):
        return "DOL"
    ext = os.path.splitext(name)[1].lower() or "(none)"
    return f"other{ext}"


def find_root(path):
    for cand in (path, *[os.path.join(path, d) for d in sorted(os.listdir(path))]):
        if os.path.isfile(os.path.join(cand, "sys", "main.dol")):
            return cand
    raise SystemExit(f"no sys/main.dol under {path} (expected <root>/sys and <root>/files)")


def parse_fst(fst):
    def u32(o):
        return struct.unpack_from(">I", fst, o)[0]
    count = u32(8)
    strtab = count * 12
    files = {}
    dirs = 0

    def name_at(i):
        no = u32(i * 12) & 0xFFFFFF
        end = fst.index(b"\0", strtab + no)
        return fst[strtab + no:end].decode("shift_jis", "replace")

    # Walk entries keeping a stack of (end_index, path).
    stack = [(count, "")]
    i = 1
    while i < count:
        while stack and i >= stack[-1][0]:
            stack.pop()
        flags = fst[i * 12]
        nm = name_at(i)
        parent = stack[-1][1]
        p = f"{parent}/{nm}" if parent else nm
        if flags & 1:
            dirs += 1
            stack.append((u32(i * 12 + 8), p))
        else:
            files[p] = (u32(i * 12 + 4) << 2, u32(i * 12 + 8))
        i += 1
    return files, dirs


def sha1(path):
    h = hashlib.sha1()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("extracted")
    ap.add_argument("--manifest")
    ap.add_argument("--hashlist")
    ap.add_argument("--no-hash", action="store_true")
    a = ap.parse_args()
    root = find_root(a.extracted)
    sysd, filesd = os.path.join(root, "sys"), os.path.join(root, "files")
    problems = []
    for n in ("boot.bin", "bi2.bin", "apploader.img", "main.dol", "fst.bin"):
        if not os.path.isfile(os.path.join(sysd, n)):
            problems.append(f"missing sys/{n}")
    if problems:
        raise SystemExit("\n".join(problems))
    boot = open(os.path.join(sysd, "boot.bin"), "rb").read()
    if boot[:6] not in EXPECT_IDS:
        problems.append(f"boot.bin game ID {boot[:6]!r}, expected one of {EXPECT_IDS!r}")
    dol_off, fst_off, fst_size = struct.unpack_from(">III", boot, 0x420)
    fst = open(os.path.join(sysd, "fst.bin"), "rb").read()
    listed, ndirs = parse_fst(fst)

    present = {}
    for dp, _, fns in os.walk(filesd):
        for fn in fns:
            full = os.path.join(dp, fn)
            present[os.path.relpath(full, filesd).replace(os.sep, "/")] = full
    missing = sorted(set(listed) - set(present))
    extra = sorted(set(present) - set(listed))
    badsize = sorted(p for p in listed if p in present and os.path.getsize(present[p]) != listed[p][1])
    problems += [f"missing files/{p}" for p in missing[:20]]
    problems += [f"size mismatch files/{p}" for p in badsize[:20]]

    kinds = collections.Counter()
    kind_bytes = collections.Counter()
    ext_counts = collections.Counter()
    entries = []
    all_files = [("sys/" + n, os.path.join(sysd, n)) for n in sorted(os.listdir(sysd))]
    all_files += [("files/" + p, present[p]) for p in sorted(present)]
    for rel, full in all_files:
        size = os.path.getsize(full)
        with open(full, "rb") as f:
            head = f.read(0x100)
        k = classify(head, rel) if rel.startswith("files/") else "sys"
        if rel == "sys/main.dol":
            k = "DOL"
        kinds[k] += 1
        kind_bytes[k] += size
        ext_counts[os.path.splitext(rel)[1].lower() or "(none)"] += 1
        e = {"path": rel, "size": size, "kind": k}
        if not a.no_hash:
            e["sha1"] = sha1(full)
        entries.append(e)

    summary = {
        "root": os.path.abspath(root),
        "game_id": boot[:6].decode("ascii", "replace"),
        "maker": boot[4:6].decode("ascii", "replace"),
        "boot_dol_offset": f"0x{dol_off << 2:X}",
        "fst_listed_files": len(listed),
        "fst_listed_dirs": ndirs,
        "files_present": len(present),
        "missing": len(missing),
        "extra_not_in_fst": len(extra),
        "size_mismatch": len(badsize),
        "total_bytes": sum(e["size"] for e in entries),
        "kinds": {k: {"count": kinds[k], "bytes": kind_bytes[k]} for k in sorted(kinds, key=lambda k: -kind_bytes[k])},
        "extensions": dict(ext_counts.most_common()),
        "problems": problems,
    }
    if not a.no_hash:
        dol = next(e for e in entries if e["path"] == "sys/main.dol")
        summary["main_dol_sha1"] = dol["sha1"]
        if dol["sha1"] != MAIN_DOL_SHA1:
            problems.append(f"sys/main.dol is other code (SHA-1 {dol['sha1']}, expected {MAIN_DOL_SHA1}): "
                            "the config's addresses do not apply to it")
        known = os.path.join(CONFIG, boot[:6].decode("ascii", "replace"), "extract_sha1.txt")
        if boot[:6] in EXPECT_IDS and os.path.isfile(known):
            with open(known, encoding="utf-8") as f:
                want = {w[2].strip(): w[0] for w in (ln.split(None, 2) for ln in f if ln.strip() and ln[0] != "#")}
            have = {e["path"]: e["sha1"] for e in entries}
            bad = sorted(p for p in want if p in have and have[p] != want[p])
            summary["sha1_mismatch"] = len(bad)
            problems += [f"different content {p} (SHA-1 {have[p]}, expected {want[p]})" for p in bad[:20]]
    print(json.dumps(summary, indent=2))
    if a.manifest:
        os.makedirs(os.path.dirname(os.path.abspath(a.manifest)), exist_ok=True)
        with open(a.manifest, "w") as o:
            json.dump({"summary": summary, "files": entries}, o, indent=1)
    if a.hashlist and not a.no_hash:
        os.makedirs(os.path.dirname(os.path.abspath(a.hashlist)), exist_ok=True)
        with open(a.hashlist, "w", newline="\n") as o:
            o.write(f"# {boot[:6].decode('ascii', 'replace')} extracted game partition: sha1  size  path (hashes only, no game data)\n")
            for e in entries:
                o.write(f"{e['sha1']}  {e['size']}  {e['path']}\n")
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
