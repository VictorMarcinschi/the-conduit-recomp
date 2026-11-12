#!/usr/bin/env python3
"""Compare wrc_recomp function starts with dtk's symbols.txt; write the differences.

    python -I tools/recomp/compare_dtk.py <functions.txt> <dtk symbols.txt> <out.txt>
"""
import collections, re, sys


def main():
    fn_path, sym_path, out_path = sys.argv[1:4]
    ours, extra = {}, collections.defaultdict(list)
    for line in open(fn_path):
        p = line.split()
        if not p:
            continue
        if p[0] == "func":
            ours[int(p[1], 16)] = (int(p[2], 16), int(p[3], 16), p[4])
        else:
            extra[p[0]].append(int(p[1], 16))
    dtk = {}
    for line in open(sym_path):
        m = re.match(r"(\S+) = \.\w+:0x([0-9A-F]+); // type:function size:0x([0-9A-F]+)", line)
        if m:
            dtk[int(m.group(2), 16)] = (int(m.group(3), 16), m.group(1))
    only_o = sorted(set(ours) - set(dtk))
    only_d = sorted(set(dtk) - set(ours))
    both = set(ours) & set(dtk)
    # Same start, different body end (ours ignores trailing zero padding).
    end_diff = sorted(a for a in both if ours[a][1] != a + dtk[a][0])
    print(f"ours {len(ours)}  dtk {len(dtk)}  both {len(both)}  ours-only {len(only_o)}  dtk-only {len(only_d)}"
          f"  same-start-different-end {len(end_diff)}")
    print("ours-only by source:", dict(collections.Counter(ours[a][2] for a in only_o).most_common()))
    with open(out_path, "w") as o:
        for a in only_o:
            o.write(f"ours-only {a:08x} {ours[a][2]}\n")
        for a in only_d:
            o.write(f"dtk-only  {a:08x} {dtk[a][1]} size {dtk[a][0]:x}\n")
        for a in end_diff:
            o.write(f"end-diff  {a:08x} ours-body-end {ours[a][1]:08x} dtk-end {a + dtk[a][0]:08x}\n")


if __name__ == "__main__":
    main()
