# Boot log: The Conduit (RCJP8P)

Findings in boot order, one entry per thing that stopped progress: what was seen (guest PC,
import / ioctl / register), cause, fix, how it was verified. Runs: `tools\boot_headless.ps1`
(headless, BelowNormal, time limit, own user folder `userdata\test`).

## Boot environment (runtime/os/boot.cpp)

Low-memory globals as the apploader / IOS leave them. Sources: WiiBrew "Memory map" (fetched
2026-11-10); IOS55-specific MEM2 values from Dolphin's IOS memory table
(`Source/Core/Core/IOS/VersionInfo.cpp`, facts only). How this title's `OSInit` (0x8013BAA4)
uses them, from its decompile:
- MEM1 arena low: 0x8000310C, then 0x80000030; both 0 -> the DOL's `__ArenaLo` (0x80769140).
- MEM1 arena high: 0x80003110, then 0x80000034, else 0x81700000. Set to the bi2 copy below the
  FST at the top of MEM1.
- MEM2 arena: 0x80003124 / 0x80003128.
- IOS version check: `(0x80003140 >> 16 & 0xFF) == 0x80003188 >> 16` and
  `(0x80003140 & 0xFFFFFF) >= 0x80003188`, else "This firmware is an improper version".
- 0x8000315C / 0x8000315D must not be 0x81 (OSPanic).
- App type 0x80003184 == 0x80 (disc) -> `__DVDCheckDevice`, OSReturnToMenu if it fails.
- TV format 0x800000CC = 5 (EURGB60): forced 60 Hz as specified.

## Findings (2026-11-10)

1. **`sc` in DCFlushRange** (0x8013D730): the only system-call handler the OS installs
   (`__OSSystemCallVector` 0x80144B60, copied to 0xC00) toggles HID0[ABE] around `sync`: a
   memory barrier. Fix: `sc` is a no-op on the host (logged once).
2. **Hang in `__OSInitAudioSystem`** (0x8013D434): DSP boot handshake (DSP CSR reset, ARAM DMA
   of a 0x80-byte init program, mailbox replies). The DSP is native AX HLE (Phase 7). Fix: HLE
   keeps `__AIClockInit(1)` only; `__OSStopAudioSystem` is a no-op.
3. **`rfi` in BAT setup** (0x80142F70): `RealMode(fn)` (0x80142F5C) enters fn in real mode; fn
   reprograms BATs and returns with `rfi` to LR. No MMU here. Fix: HLE `RealMode` calls fn at its
   cached address; generated `rfi` is accepted only when SRR0 == LR (MSR <- SRR1, then returns),
   anything else stays fatal. BAT SPR writes are ignored.
4. **`OSInit` reached its banner**: "Revolution OS / Kernel built Oct 2 2008 / Retail 33 /
   Firmware 55.22.31 / Memory 88 MB", arenas as expected. Main thread then slept on an IPC queue.
5. **IOS over IPC** (runtime/ios/ipc.cpp): mailbox protocol from the game's own
   `IPCInterruptHandler` (0x8018D504) and reply handler (0x8018D2AC): PPCCTRL X1 0x01, Y2 0x02,
   Y1 0x04, X2 0x08, IY1 0x10, IY2 0x20; requests are physical addresses; the reply sets +0 = 8
   and moves the command to +8; Hollywood IRQ 30 (0xCD000030 / 34) -> PI cause 0x4000 -> OS
   interrupt 27, where IPCCltInit registers its handler. MMIO lookup fixed to exact addresses
   (0xCD... is Hollywood, not a mirror of 0xCC...).
6. **IOS devices in request order** (runtime/ios/devices.cpp): `/dev/stm/immediate` (ioctls
   succeed, logged), `/dev/stm/eventhook` (pending: no power / reset events), `/dev/fs` (NAND
   under `<user>/nand`, CreateDir/File, Get/SetAttr, Delete, Rename, ReadDir, GetUsage,
   GetStats), generated `/shared2/sys/SYSCONF` (WiiBrew format; English, 16:9, 60 Hz,
   progressive, stereo, sensor bar below), generated `setting.txt` (EUR / PAL, WiiBrew XOR
   scheme), `/dev/es` (title ID 00010000-52434A50, data dir, ticket views and DI TMD from the
   extracted ticket.bin / tmd.bin), `/dev/di` (decrypted partition reads from the extracted files
   via the FST, disc ID, open partition with the TMD, cover / status registers). `/dev/net/*`
   stays absent: the network libraries log "-29" and carry on, as intended (offline).
7. **"Error #001, unauthorized device has been detected"**: the game's `__DVDCheckDevice`
   (0x80150B3C) requires (a) an unencrypted read at 0x460A0000 << 2 (past a single-layer disc)
   to fail with drive error 0x052100, then (b) `DVDLowReportKey` to fail with 0x053100 or
   0x052000. Fix: DI returns drive errors with those codes (out-of-range reads past 0x118240000,
   CSS ReportKey refused).
8. **Null write after "MEM2Arena 2.00MB failed"**: MEM2 values were WiiBrew's IOS9 example
   (end 0x93400000 / arena end 0x933E0000). IOS55 uses 0x93600000 / 0x935E0000 with the IPC
   buffer 0x935E0000-0x93600000 (Dolphin table). Fix applied; the 2 MB block now succeeds with
   exactly the 1.17 MB remaining that the log predicted.
9. **Bluetooth stop** (option A chosen, emulated adapter; tag `baseline/pre-bluetooth`):
   main spun in WPAD / WUD after `IOS_Open("/dev/usb/oh1/57e/305")` failed. Fix:
   runtime/ios/bluetooth.cpp (HCI over ioctlv 0 / 1 / 2, events on EP 0x81, ACL on EP 0x82)
   and runtime/input/wiimote.cpp (virtual Wii Remote + Nunchuk, WiiBrew "Wiimote").
10. **AI calibration spin** (0x80159C24, AIInit): reads the AI sample counter 0xCD006C08 to
    measure 32 / 48 kHz. Fix: runtime/hw/ai.cpp, counter advances with host time while playing.
11. **DSP task loader waits for the DSP ROM** (0x801681B8 polls 0xCC005004). The protocol, from
    the game's DSP library: ROM mail 0x8071FEED; task boot as mail pairs 80F3A001 IRAM address,
    80F3C002 IRAM DSP address, 80F3A002 IRAM length, 80F3B002 DRAM length, 80F3D001 start
    vector; then microcode mails with DSPINT: DCD10000 init, DCD10001 resume, DCD10002 yield,
    DCD10003 done, DCD10004 request; CPU answers a yield with CDD10003 (continue) or CDD10001
    (switch task). AX (DSP interrupt 7, AI DMA interrupt 5): on each AI DMA block (0x180 bytes,
    3 ms at 32 kHz) the AX callback sends BABE0080 + command list address and expects a yield
    when the list is done; its resume callback marks the DSP free. Fix: runtime/hw/dsp.cpp, a
    native DSP with ROM + AX task protocol; the AX task's IRAM image (0x80574940, 0x2000 bytes)
    is hashed in the log. Command lists are not mixed yet (Phase 7).
12. **Lost IPC replies**: the PPC's handler released the next reply with X2 and then cleared the
    IRQ flag while acknowledging Y2, so Y1 went unseen. Fix: the IPC interrupt follows Y1 / Y2
    with their enables (level), as on Hollywood.
13. **Bluetooth link-up**, in order (boots bt4-bt11): Role Change before Connection Complete
    when the host accepts as master; the remote's L2CAP request must come after the host has
    taken Connection Complete (separate endpoints) but before BTE's idle-link check (it drops a
    link without channels, disconnect 0x13); Connection Packet Type Changed event; the
    controller must return the remote's stored link key at Read Stored Link Key, else PSM 0x11
    is refused with "security block"; Encryption Change; output reports acknowledge when byte 1
    bit 1 asks for it (WPAD disconnects 4 s after an un-acked 0x12). Now: HID control + interrupt
    up, calibration read, Nunchuk identified (0xA400FA), IR camera set up, mode 0x30 reports,
    speaker data flowing. **Open**: WPAD enables extension encryption (0xA400F0 <- 0xAA + key at
    0x40-0x4F); the remote does not encrypt yet (Phase 8, input).
14. **GXDrawDone** (0x8016B3B0) sleeps until the PE finish interrupt: runtime/gx/command_processor.cpp
    (gather pipe -> PI FIFO in 32-byte bursts, wrap flag PI 0x14 bit 29 as this GX build reads it;
    CP FIFO registers; native command parser for NOP / CP / XF / indexed XF / display list / BP /
    draw commands with vertex sizes from VCD + VAT; BP 0x45 -> PE finish, 0x47 / 0x48 -> PE token).
    Result (boot gx1, 25 s headless): no unknown GX command, EFB->XFB copies ~27 per second,
    5,097 draws by copy 600, "Home Button Menu Data Loaded", main loop running.
    **Next: Phase 5** (present the XFB in a window, frame capture + replay).
    Open: two disc reads touch 1-2 bytes outside every extracted file (0x83F0EA8C, 0x842B4B80;
    read as zero, probably padding between files - to check).
15. **Movies never started** (black screen after the legal screen that waits for A): the Bink
    player (state at 0x8074A484) opens the file with DVDFastOpen, issues DVDSeekAsync and sets
    state 3; the seek callback (0x80106C80) sets state 4, the per-frame update (0x801042EC) then
    calls Bink's own open (0x801E0390). IOS replied synchronously, so the callback ran inside the
    issuing function before it stored state 3, and 3 overwrote 4. Fix: IOS replies become visible
    after a latency (default 200 us, `WRC_IOS_LATENCY_US`). Now the movie opens and streams.
    **Open**: the video stops after its first frame: Bink times video by its audio, which the AX
    HLE does not play yet (next: AX mixing).
16. **Audio (AX microcode, 2026-11-10)**: runtime/audio/ax_hle.cpp runs the AX command lists
    (layout from the game's AX library FUN_8015AC4C: SETUP, PROCESS with the PB list, AUX A / B /
    C upload / download for the CPU's effect callbacks, OUTPUT into the 0x180-byte AI DMA buffer,
    END; compressor / Wii Remote speakers / surround layout not applied yet). Voice parameter
    blocks are 0x140 bytes; the layout comes from the game's PB sync (FUN_8015C340). Decodes
    DSP-ADPCM, PCM16, PCM8 with loops (loop context for non-stream ADPCM), linear sample-rate
    conversion, volume envelope, low-pass filter, 12 ramped mix channels; writes back current
    address, ADPCM / SRC state, envelope, stop state. runtime/audio/audio_out.cpp plays each AI
    DMA block through WASAPI (32 kHz, Windows converts); `WRC_MUTE=1` (headless) keeps it closed,
    `WRC_AUDIO_DUMP=<file.wav>` records it. **Movies play** now: Bink follows its audio voice.
    Checked: 60 s boot dump has the movie sound from 23 s, RMS 1.5k-5.8k, no clipping, lag-1
    autocorrelation 0.93-0.97 (signal, not noise). To confirm by ear (live test).
17. **Audio slow / noisy / cutting out** (live run 2026-11-10): the AI played 333 blocks per
    second but only ~290 AX lists were mixed: when the guest thread was busy for a few ms, two
    block starts merged into one pending AIDINT and a block went out without a fresh mix (the
    old buffer replayed: noise), while the game's audio advanced only 290 x 96 samples per second
    (13 % slow). Fix: the next AI block starts only after the CPU acknowledged the previous
    AIDINT (when unmasked), owed time is caught up block by block (resync beyond 200 ms). Now
    333 lists/s in gameplay (dips only while a level loads). Output side: 60 ms jitter buffer,
    refill after running dry; underruns counted in the AX log line. Block-boundary jumps in the
    output occur at the same rate as other jumps in movie audio (no mixer discontinuity); in
    gameplay they come with sound starts.
18. **Noise, second report** (live run liveaudio2): (a) the buzzy start of the SEGA logo
    movie is the real soundtrack: ffmpeg's independent decode of Logo_Publisher.bik has the same
    content, and the game's Bink decoder output equals ffmpeg's to +-2 LSB (Logo_HVS.bik, half
    the samples identical), so movie decoding and the CPU emulation under it are right.
    (b) The sample-rate conversion was linear interpolation: against a high-quality resample
    of the same input it lost 1-2 dB at 8-14 kHz and added +13.4 dB of aliased energy at
    14-16 kHz (hiss on every non-32 kHz sound). Now a 32-tap Blackman-windowed sinc (cutoff
    0.94 x the lower Nyquist, history per voice): all bands within 0.1 dB of the reference,
    -2 dB roll-off at 14-16 kHz. `WRC_AX_SRC=linear` restores the old path. (c) The DSP / AI
    rate is 54 MHz / 1686 = 32029 Hz (the game's own AX ratio 0x1607B for 44.1 kHz implies it),
    48 kHz mode 54 MHz / 1124; the AI clock and WASAPI now use these.
    Tools: ffmpeg 9.0.2 (gyan.dev essentials, SHA-256 checked) in D:\Tools\ffmpeg, reference
    decodes in logs/audio/ref (git-ignored).
19. **Crackle at 3 ms block boundaries** (live run liveaudio3, "subtle crackling, worse the
    longer I play"): in the output, sample steps over 16x the local median sat at 1.3-2.5 % of
    block boundaries and 0 % of block middles; every voice was continuous across boundaries.
    Cause: buffers played twice. The game double-buffers (FUN_8015B6AC mixes slot M, then
    AIInitDMA(slot M); FUN_8015B90C is the AI callback). Its AIDINT handler acknowledges first and
    the callback mixes and queues after. When the guest thread was late, our AI clock caught up
    by starting blocks back-to-back, and a block that started inside that window latched the old
    address again while the new mix was never heard (event trace P1 A P1 O0 Q0; 394-3,260 per
    100 s replay). Fix (runtime/hw/dsp.cpp): a due block also waits for the AX yield mail to be
    taken and for the CPU to write the DMA length (AIInitDMA), at most 2 ms of host time.
    Verified on the liveaudio3 input replay: played twice 5 per 95 s, boundary steps > 16x
    0.00 % (control 0.00 %). The 5-second AX line counts buffers mixed-not-played / played twice.
    Also in: AX SETUP initialises the buses from the CPU's de-pop table and each voice writes its
    last output per bus back to PB 0x52 (microcode behaviour; no measurable change here;
    `WRC_AX_NO_DPOP=1`). Dev switches: WRC_AX_JUMPS, WRC_AX_MIX_TRACE, WRC_AX_COMPONENTS,
    WRC_AX_NO_AUX_RETURN.
