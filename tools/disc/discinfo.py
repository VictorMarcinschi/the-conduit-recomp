#!/usr/bin/env python3
"""Read the *unencrypted* parts of a Wii disc image: header, partition table, region,
and each partition's ticket title ID / TMD (title ID, required IOS, content count).

Never reads or uses title keys and never decrypts anything. Usage:
    python -I tools/disc/discinfo.py <image.iso> [--json out.json]
Facts: disc layout from WiiBrew "Wii disc" (partition table at 0x40000, region at 0x4E000,
partition header offsets 0x2A4..0x2BC); TMD layout from WiiBrew "Title metadata".
"""
import argparse, json, struct, sys

PART_TYPES = {0: "DATA", 1: "UPDATE", 2: "CHANNEL"}
REGIONS = {0: "JPN", 1: "USA", 2: "PAL", 4: "KOR"}


def u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def read(f, off, n):
    f.seek(off)
    d = f.read(n)
    if len(d) != n:
        raise SystemExit(f"short read at 0x{off:X}")
    return d


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--json")
    a = ap.parse_args()
    out = {}
    with open(a.image, "rb") as f:
        f.seek(0, 2)
        out["image_size"] = f.tell()
        h = read(f, 0, 0x60)
        out["game_id"] = h[0:6].decode("ascii")
        out["disc_number"] = h[6]
        out["disc_version"] = h[7]
        out["wii_magic"] = f"{u32(h, 0x18):08X}"
        out["gc_magic"] = f"{u32(h, 0x1C):08X}"
        out["title"] = h[0x20:0x60].split(b"\0")[0].decode("ascii", "replace")
        if out["wii_magic"] != "5D1C9EA3":
            raise SystemExit("not a Wii disc (magic mismatch)")
        reg = read(f, 0x4E000, 0x20)
        out["region"] = REGIONS.get(u32(reg, 0), f"?{u32(reg, 0)}")
        out["age_ratings"] = reg[0x10:0x20].hex()
        pt = read(f, 0x40000, 0x20)
        parts = []
        for g in range(4):
            cnt, toff = u32(pt, g * 8), u32(pt, g * 8 + 4) << 2
            if not cnt:
                continue
            ents = read(f, toff, cnt * 8)
            for i in range(cnt):
                poff, ptype = u32(ents, i * 8) << 2, u32(ents, i * 8 + 4)
                ph = read(f, poff, 0x2C0)
                # Ticket: title ID at 0x1DC (the encrypted title key at 0x1BF is NOT read).
                tik_tid = ph[0x1DC:0x1E4].hex()
                tmd_size, tmd_off = u32(ph, 0x2A4), u32(ph, 0x2A8) << 2
                data_off, data_size = u32(ph, 0x2B8) << 2, u32(ph, 0x2BC) << 2
                tmd = read(f, poff + tmd_off, tmd_size)
                ios = struct.unpack_from(">Q", tmd, 0x184)[0]
                tmd_tid = tmd[0x18C:0x194].hex()
                ncontents = struct.unpack_from(">H", tmd, 0x1DE)[0]
                parts.append({
                    "group": g, "index": i,
                    "type": PART_TYPES.get(ptype, f"{ptype:08X}"),
                    "offset": f"0x{poff:X}",
                    "data_offset": f"0x{poff + data_off:X}",
                    "data_size": data_size,
                    "ticket_title_id": tik_tid,
                    "tmd_title_id": tmd_tid,
                    "ios": f"IOS{ios & 0xFFFFFFFF}" if ios >> 32 == 1 else f"{ios:016X}",
                    "tmd_contents": ncontents,
                })
        out["partitions"] = parts
    txt = json.dumps(out, indent=2)
    print(txt)
    if a.json:
        with open(a.json, "w") as o:
            o.write(txt + "\n")


if __name__ == "__main__":
    main()
