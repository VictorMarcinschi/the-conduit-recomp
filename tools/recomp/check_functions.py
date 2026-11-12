#!/usr/bin/env python3
"""Gate 2 regression check: function discovery invariants and the dtk comparison.

    python -I tools/recomp/check_functions.py <main.dol> <wrc_recomp.exe> <dtk symbols.txt> <work dir>

Fails if: any invalid word lies inside a function body, any branch lands inside another
function's body, functions + config data do not cover all of .text, or the function starts differ
from dtk's in any way not listed in tools/recomp/config/RCJP8P/dtk_differences.txt.
"""
import os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = os.path.join(HERE, "config", "RCJP8P")


def main():
    dol, recomp, symbols, work = sys.argv[1:5]
    os.makedirs(work, exist_ok=True)
    out = os.path.join(work, "functions.txt")
    r = subprocess.run([os.path.abspath(recomp), "functions", dol, out, os.path.join(CFG, "analysis.txt")],
                       capture_output=True, text=True, check=True)
    print(r.stderr.strip())
    funcs, other = {}, {}
    for line in open(out):
        p = line.split()
        if p[0] == "func":
            funcs[int(p[1], 16)] = int(p[2], 16)
        else:
            other.setdefault(p[0], []).append(p[1:])
    fails = []
    for key in ("invalid_in_body", "branch_into_body"):
        if other.get(key):
            fails.append(f"{key}: {len(other[key])}")
    covered = sum(e - s for s, e in funcs.items())
    data = sum(int(d[1], 16) - int(d[0], 16) for d in other.get("data", []))
    text = int(re.search(r"/ 0x([0-9a-f]+)", r.stderr).group(1), 16)
    if covered + data != text:
        fails.append(f"coverage: functions 0x{covered:x} + data 0x{data:x} != text 0x{text:x}")
    dtk = set()
    for line in open(symbols):
        m = re.match(r"\S+ = \.\w+:0x([0-9A-F]+); // type:function", line)
        if m:
            dtk.add(int(m.group(1), 16))
    allowed = {"ours": set(), "dtk": set()}
    for line in open(os.path.join(CFG, "dtk_differences.txt")):
        if line.strip() and not line.startswith("#"):
            kind, addr = line.split()[:2]
            allowed[kind].add(int(addr, 16))
    new_o = sorted(set(funcs) - dtk - allowed["ours"])
    new_d = sorted(dtk - set(funcs) - allowed["dtk"])
    gone = sorted((allowed["ours"] - (set(funcs) - dtk)) | (allowed["dtk"] - (dtk - set(funcs))))
    print(f"functions {len(funcs)}  dtk {len(dtk)}  common {len(set(funcs) & dtk)}  "
          f"accepted differences {len(allowed['ours'])} + {len(allowed['dtk'])}")
    if new_o:
        fails.append("new starts not in dtk: " + " ".join(f"{a:08x}" for a in new_o[:20]))
    if new_d:
        fails.append("dtk starts we miss: " + " ".join(f"{a:08x}" for a in new_d[:20]))
    if gone:
        fails.append("listed differences that no longer occur (update the list): " + " ".join(f"{a:08x}" for a in gone[:20]))
    for f in fails:
        print("FAIL", f)
    print("gate 2:", "FAIL" if fails else "PASS")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
