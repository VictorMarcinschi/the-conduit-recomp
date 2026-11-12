#!/usr/bin/env python3
"""Run the float / paired-single semantics vectors on Dolphin (interpreter core) and compare with
the recompiled results.

    python -I tests/ppc/dolphin_run.py <work dir> [--batch 20000] [--timeout 120]

Needs `tests/ppc/semantics.py gen` (cases.bin, dolphin_vectors.json) and a ppc_semantics run
(results.txt). For each batch: builds a DOL (runner stub at 0x80003100, the same assembled cases
at 0x80004000, input records at 0x80200000, scratch-memory images at 0x80180000), starts Dolphin
with its own user folder (GDB stub on, interpreter, null video), sets a breakpoint at the
runner's end over the GDB remote protocol, continues, reads the output records, stops Dolphin.
Writes dolphin_results.txt (same format as results.txt) and prints the comparison.
Dolphin is the behavioural reference only; no Dolphin code is used.
"""
import argparse, collections, json, os, socket, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
BINUTILS = r"D:\Tools\powerpc-eabi\bin"
DOLPHIN = r"D:\Tools\Dolphin-2609b\Dolphin-x64\Dolphin.exe"
USER_DIR = os.path.join(ROOT, "gamedata", "dolphin_user")
GDB_PORT = 55020

STUB_ADDR, CASES_ADDR, MEMTAB_ADDR, IN_ADDR, OUT_ADDR = 0x80003100, 0x80004000, 0x80180000, 0x80200000, 0x80800000
SCRATCH = 0x80100000
IN_SIZE, OUT_SIZE = 224, 320
CELLS = 0x80003000  # in ptr, out ptr, remaining, done flag

# Input record: 0 fn | 8 u32 0, 12 fpscr (as a double's low word) | 16 cr | 20 xer | 24 ctr |
#               28 mem index (0 = none) | 32 r0..r7 | 64 gqr0..7 | 96 f0..f7 ps0 | 160 f0..f7 ps1
# Output record: 0 r0..r7 | 32 f0..f7 ps0 | 96 f0..f7 ps1 | 160 cr | 164 xer | 168 fpscr (double)
#                | 176 ctr | 180 scratch memory (128 bytes) | 308 pad
STUB = r"""
	.text
	.globl _start
_start:
	mfmsr r3
	ori r3,r3,0x2000          # MSR[FP]
	mtmsr r3
	isync
	mfspr r3,920
	oris r3,r3,0xA000          # HID2[LSQE|PSE]
	mtspr 920,r3
	isync
	lis r1,0x80F0
loop:
	lis r31,{CELLS_HI}
	ori r31,r31,{CELLS_LO}
	lwz r3,8(r31)              # remaining
	cmpwi r3,0
	beq done
	lwz r31,0(r31)             # input record
	lfd f0,8(r31)
	mtfsf 255,f0
	lwz r3,64(r31)
	mtspr 912,r3
	lwz r3,68(r31)
	mtspr 913,r3
	lwz r3,72(r31)
	mtspr 914,r3
	lwz r3,76(r31)
	mtspr 915,r3
	lwz r3,80(r31)
	mtspr 916,r3
	lwz r3,84(r31)
	mtspr 917,r3
	lwz r3,88(r31)
	mtspr 918,r3
	lwz r3,92(r31)
	mtspr 919,r3
	lwz r3,28(r31)             # scratch memory image
	lis r4,{SCR_HI}
	ori r4,r4,{SCR_LO}
	li r5,32
	mtctr r5
	cmpwi r3,0
	beq zero_mem
	subi r3,r3,4
	subi r4,r4,4
copy_mem:
	lwzu r5,4(r3)
	stwu r5,4(r4)
	bdnz copy_mem
	b mem_done
zero_mem:
	li r5,0
	subi r4,r4,4
zero_loop:
	stwu r5,4(r4)
	bdnz zero_loop
mem_done:
{FPR_LOAD}
	lwz r3,16(r31)
	mtcrf 255,r3
	lwz r3,20(r31)
	mtxer r3
	lwz r3,24(r31)
	mtctr r3
	lwz r16,0(r31)
	mtlr r16
	lwz r0,32(r31)
	lwz r1,36(r31)
	lwz r2,40(r31)
	lwz r3,44(r31)
	lwz r4,48(r31)
	lwz r5,52(r31)
	lwz r6,56(r31)
	lwz r7,60(r31)
	blrl
	lis r31,{CELLS_HI}
	ori r31,r31,{CELLS_LO}
	lwz r31,4(r31)             # output record
	stw r0,0(r31)
	stw r1,4(r31)
	stw r2,8(r31)
	stw r3,12(r31)
	stw r4,16(r31)
	stw r5,20(r31)
	stw r6,24(r31)
	stw r7,28(r31)
	mfcr r3
	stw r3,160(r31)
	mfxer r3
	stw r3,164(r31)
	mfctr r3
	stw r3,176(r31)
{FPR_STORE}
	mffs f31
	stfd f31,168(r31)
	lis r4,{SCR_HI}
	ori r4,r4,{SCR_LO}
	subi r4,r4,4
	addi r5,r31,176
	li r6,32
	mtctr r6
copy_out:
	lwzu r6,4(r4)
	stwu r6,4(r5)
	bdnz copy_out
	lis r30,{CELLS_HI}
	ori r30,r30,{CELLS_LO}
	lwz r3,0(r30)
	addi r3,r3,{IN_SIZE}
	stw r3,0(r30)
	lwz r3,4(r30)
	addi r3,r3,{OUT_SIZE}
	stw r3,4(r30)
	lwz r3,8(r30)
	subi r3,r3,1
	stw r3,8(r30)
	b loop
done:
	lis r30,{CELLS_HI}
	ori r30,r30,{CELLS_LO}
	li r3,1
	stw r3,12(r30)
	.globl stop
stop:
	b stop
"""


def stub_source():
    load = []
    for i in range(8):
        load += [f"\tlfd f{i},{96 + 8 * i}(r31)", f"\tlfd f31,{160 + 8 * i}(r31)", f"\tps_merge00 f{i},f{i},f31"]
    store = []
    for i in range(8):
        store += [f"\tstfd f{i},{32 + 8 * i}(r31)", f"\tps_merge11 f31,f{i},f{i}", f"\tstfd f31,{96 + 8 * i}(r31)"]
    hi16 = lambda v: (v >> 16) - 0x10000 if v & 0x80000000 else v >> 16  # lis takes a signed immediate
    return STUB.format(CELLS_HI=hi16(CELLS), CELLS_LO=CELLS & 0xFFFF, SCR_HI=hi16(SCRATCH), SCR_LO=SCRATCH & 0xFFFF, IN_SIZE=IN_SIZE,
                       OUT_SIZE=OUT_SIZE, FPR_LOAD="\n".join(load), FPR_STORE="\n".join(store))


def build_stub(work):
    src = os.path.join(work, "dolphin_stub.S")
    obj = os.path.join(work, "dolphin_stub.o")
    binf = os.path.join(work, "dolphin_stub.bin")
    # Branches inside the stub are local labels; "as" resolves them (no symbol relocations).
    open(src, "w").write(stub_source())
    subprocess.run([os.path.join(BINUTILS, "powerpc-eabi-as.exe"), "-mbroadway", "-mregnames", "-o", obj, src], check=True)
    subprocess.run([os.path.join(BINUTILS, "powerpc-eabi-objcopy.exe"), "-O", "binary", "-j", ".text", obj, binf],
                   check=True)
    nm = subprocess.run([os.path.join(BINUTILS, "powerpc-eabi-nm.exe"), obj], capture_output=True, text=True,
                        check=True).stdout
    stop = next(int(l.split()[0], 16) for l in nm.splitlines() if l.split()[2] == "stop")
    return open(binf, "rb").read(), STUB_ADDR + stop


def write_dol(path, texts, datas, entry, bss=(0, 0)):
    """texts / datas: lists of (addr, bytes)."""
    hdr = bytearray(0x100)
    off = 0x100
    body = bytearray()
    for i, (addr, b) in enumerate(texts):
        struct.pack_into(">I", hdr, 0x00 + 4 * i, off)
        struct.pack_into(">I", hdr, 0x48 + 4 * i, addr)
        struct.pack_into(">I", hdr, 0x90 + 4 * i, len(b))
        body += b
        off += len(b)
    for i, (addr, b) in enumerate(datas):
        struct.pack_into(">I", hdr, 0x1C + 4 * i, off)
        struct.pack_into(">I", hdr, 0x64 + 4 * i, addr)
        struct.pack_into(">I", hdr, 0xAC + 4 * i, len(b))
        body += b
        off += len(b)
    struct.pack_into(">III", hdr, 0xD8, bss[0], bss[1], entry)
    open(path, "wb").write(bytes(hdr + body))


def records(batch):
    mem_images, recs = [], bytearray()
    for _, fn, d in batch:
        r = bytearray(IN_SIZE)
        struct.pack_into(">I", r, 0, fn)
        struct.pack_into(">I", r, 12, d.get("fpscr", 0))
        struct.pack_into(">III", r, 16, d.get("cr", 0), d.get("xer", 0), d.get("ctr", 0))
        if any(k.startswith("m") for k in d):
            img = b"".join(struct.pack(">I", d.get(f"m{4 * i}", 0)) for i in range(32))
            struct.pack_into(">I", r, 28, MEMTAB_ADDR + 128 * len(mem_images))
            mem_images.append(img)
        for i in range(8):
            struct.pack_into(">I", r, 32 + 4 * i, d.get(f"r{i}", 0))
            struct.pack_into(">I", r, 64 + 4 * i, d.get(f"q{i}", 0))
            struct.pack_into(">Q", r, 96 + 8 * i, d.get(f"f{i}", 0))
            struct.pack_into(">Q", r, 160 + 8 * i, d.get(f"g{i}", 0))
        recs += r
    return bytes(recs), b"".join(mem_images)


# ---- GDB remote protocol --------------------------------------------------------------------
class Gdb:
    def __init__(self, port, timeout):
        deadline = time.time() + timeout
        while True:
            try:
                self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
                break
            except OSError:
                if time.time() > deadline:
                    raise SystemExit("could not connect to Dolphin's GDB stub")
                time.sleep(0.5)
        self.timeout = timeout
        self.s.settimeout(timeout)
        self.buf = b""

    def _read_packet(self):
        while True:
            while b"$" not in self.buf or b"#" not in self.buf[self.buf.index(b"$"):] or \
                    len(self.buf) < self.buf.index(b"#", self.buf.index(b"$")) + 3:
                chunk = self.s.recv(65536)
                if not chunk:
                    raise SystemExit("GDB connection closed")
                self.buf += chunk
            start = self.buf.index(b"$")
            end = self.buf.index(b"#", start)
            data = self.buf[start + 1:end]
            self.buf = self.buf[end + 3:]
            self.s.sendall(b"+")
            return data.decode("latin-1")

    def cmd(self, c, expect_reply=True):
        cs = sum(c.encode()) & 0xFF
        self.s.sendall(f"${c}#{cs:02x}".encode())
        return self._read_packet() if expect_reply else None

    def drain(self, quiet=0.3):
        """Discard stray packets (Dolphin sends an extra stop reply after an interrupt)."""
        self.s.settimeout(quiet)
        try:
            while True:
                self._read_packet()
        except (TimeoutError, socket.timeout):
            pass
        finally:
            self.s.settimeout(self.timeout)

    def read_mem(self, addr, size):
        out = bytearray()
        while size:
            n = min(size, 0x800)
            r = self.cmd(f"m{addr:x},{n:x}")
            if len(r) == 3 and r.startswith("E"):  # error replies are "Exx"
                raise SystemExit(f"memory read failed at {addr:08x}: {r}")
            out += bytes.fromhex(r)
            addr += n
            size -= n
        return bytes(out)


def write_config():
    cfg = os.path.join(USER_DIR, "Config")
    os.makedirs(cfg, exist_ok=True)
    open(os.path.join(cfg, "Dolphin.ini"), "w").write(
        "[General]\nGDBPort = %d\n[Core]\nCPUCore = 0\nGFXBackend = Null\nCPUThread = False\n"
        "[Interface]\nConfirmStop = False\nUsePanicHandlers = False\nShowAnalyticsPrompt = False\n"
        "[Analytics]\nPermissionAsked = True\nEnabled = False\n[AutoUpdate]\nUpdateTrack = \n"
        "[DSP]\nBackend = No Audio Output\n" % GDB_PORT)


def run_batch(work, batch, stub, stop_addr, cases, timeout):
    recs, mem = records(batch)
    dol = os.path.join(work, "dolphin_test.dol")
    cells = struct.pack(">IIII", IN_ADDR, OUT_ADDR, len(batch), 0)
    datas = [(CELLS, cells), (IN_ADDR, recs)]
    if mem:
        datas.append((MEMTAB_ADDR, mem))
    write_dol(dol, [(STUB_ADDR, stub), (CASES_ADDR, cases)], datas, STUB_ADDR)
    proc = subprocess.Popen([DOLPHIN, "-u", USER_DIR, "-b", "-e", dol])
    try:
        import ctypes
        BELOW_NORMAL = 0x4000
        h = ctypes.windll.kernel32.OpenProcess(0x0200 | 0x0400, False, proc.pid)
        if h:
            ctypes.windll.kernel32.SetPriorityClass(h, BELOW_NORMAL)
            ctypes.windll.kernel32.CloseHandle(h)
        g = Gdb(GDB_PORT, timeout)
        g.cmd("?")
        # Breakpoint stops were not reported by Dolphin's stub in testing: poll instead. Continue,
        # interrupt once a second, read the runner's done flag, continue again until it is set.
        t0 = time.time()
        while True:
            g.s.sendall(b"$c#63")
            time.sleep(1.0)
            g.s.sendall(b"")
            g._read_packet()
            g.drain()
            cells_now = struct.unpack(">IIII", g.read_mem(CELLS, 16))
            if cells_now[3] == 1:
                break
            if time.time() - t0 > timeout:
                pc = g.cmd("p40")
                raise SystemExit(f"runner did not finish in {timeout} s: cells {cells_now}, pc {pc}")
        if cells_now[2] != 0:
            raise SystemExit(f"runner stopped with {cells_now[2]} vectors left")
        out = g.read_mem(OUT_ADDR, OUT_SIZE * len(batch))
        print(f"  batch of {len(batch)}: ran in {time.time() - t0:.1f} s")
        try:
            g.cmd("k", expect_reply=False)
        except OSError:
            pass
        return out
    finally:
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()  # the process this script started
            proc.wait()


def decode(out, batch):
    lines = {}
    for n, (idx, fn, d) in enumerate(batch):
        o = out[n * OUT_SIZE:(n + 1) * OUT_SIZE]
        v = {}
        for i in range(8):
            v[f"r{i}"] = struct.unpack_from(">I", o, 4 * i)[0]
            v[f"f{i}"] = struct.unpack_from(">Q", o, 32 + 8 * i)[0]
            v[f"g{i}"] = struct.unpack_from(">Q", o, 96 + 8 * i)[0]
        v["cr"], v["xer"] = struct.unpack_from(">II", o, 160)
        v["fpscr"] = struct.unpack_from(">Q", o, 168)[0] & 0xFFFFFFFF
        v["ctr"] = struct.unpack_from(">I", o, 176)[0]
        for i in range(32):
            v[f"m{4 * i}"] = struct.unpack_from(">I", o, 180 + 4 * i)[0]
        lines[idx] = v
    return lines


COMPARE = [f"f{i}" for i in range(8)] + [f"g{i}" for i in range(8)] + ["cr"] + [f"m{4 * i}" for i in range(32)]


def compare(work, dol_res):
    e = json.load(open(os.path.join(work, "expected.json")))
    ours = {}
    for line in open(os.path.join(work, "results.txt")):
        p = line.split()
        ours[int(p[0])] = {k: int(v, 16) for k, v in (t.split("=") for t in p[1:])}
    vecs = {v[0]: v[2] for v in json.load(open(os.path.join(work, "dolphin_vectors.json")))["vectors"]}
    accepted = set()
    for line in open(os.path.join(HERE, "dolphin_accepted.txt")):
        if line.strip() and not line.startswith("#"):
            name, _, keys = line.partition("|")
            accepted.add((name.strip(), tuple(sorted(keys.split()))))
    bad = collections.defaultdict(list)
    fpscr_diff = collections.Counter()
    n_accepted = 0
    for idx, dv in dol_res.items():
        name = e["names"][idx]
        o = ours[idx]
        key = (name, tuple(sorted(f"{k}={v:016x}" for k, v in vecs[idx].items() if k[0] in "fg")))
        if key in accepted:
            n_accepted += 1
            continue
        for k in COMPARE:
            if o[k] != dv[k]:
                bad[name].append((idx, k, dv[k], o[k]))
                break
        if (o["fpscr"] ^ dv["fpscr"]) & 0x0001F000:
            fpscr_diff[name] += 1
    n = sum(len(v) for v in bad.values())
    print(f"Dolphin vectors {len(dol_res)}  differing {n}  instructions with differences {len(bad)}  "
          f"accepted (tests/ppc/dolphin_accepted.txt) {n_accepted}")
    for name, lst in sorted(bad.items(), key=lambda kv: -len(kv[1])):
        idx, k, dv, ov = lst[0]
        print(f"  {len(lst):6d}  {name:28s} first: vector {idx} {k} dolphin {dv:x} ours {ov:x}")
    if fpscr_diff:
        print("FPSCR[FPRF] differs (not compared above; the runtime does not track FPRF):",
              sum(fpscr_diff.values()), "vectors in", len(fpscr_diff), "instructions")
    with open(os.path.join(work, "dolphin_diff.json"), "w") as f:
        json.dump({k: v[:50] for k, v in bad.items()}, f)
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("work")
    ap.add_argument("--batch", type=int, default=20000)
    ap.add_argument("--timeout", type=float, default=180)
    ap.add_argument("--compare-only", action="store_true")
    a = ap.parse_args()
    res_path = os.path.join(a.work, "dolphin_results.json")
    if not a.compare_only:
        if subprocess.run(["tasklist", "/FI", "IMAGENAME eq Dolphin.exe"], capture_output=True,
                          text=True).stdout.count("Dolphin.exe"):
            raise SystemExit("Dolphin is already running: not starting another one")
        vecs = [tuple(v) for v in json.load(open(os.path.join(a.work, "dolphin_vectors.json")))["vectors"]]
        cases = open(os.path.join(a.work, "cases.bin"), "rb").read()
        stub, stop_addr = build_stub(a.work)
        write_config()
        res = {}
        for b in range(0, len(vecs), a.batch):
            batch = vecs[b:b + a.batch]
            res.update(decode(run_batch(a.work, batch, stub, stop_addr, cases, a.timeout), batch))
        json.dump({str(k): v for k, v in res.items()}, open(res_path, "w"))
    res = {int(k): v for k, v in json.load(open(res_path)).items()}
    sys.exit(1 if compare(a.work, res) else 0)


if __name__ == "__main__":
    main()
