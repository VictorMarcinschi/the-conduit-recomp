// Native AX microcode for RCJP8P (see ax_hle.h).
//
// Command list (16-bit words; from the game's AX library, FUN_8015AC4C, which matches the later
// Wii AX command set as Dolphin's documentation names it):
//   0x00 SETUP addr          0x01 / 0x02 / 0x03 surround into L/R (addr)   0x04 PROCESS pb_list
//   0x05 / 0x06 / 0x07 AUX A / B / C: volume, upload addr, download addr (0x08: surround variant)
//   0x0A COMPRESSOR          0x0B / 0x0C OUTPUT: volume, surround addr, out addr (0xC: DPL2)
//   0x0D WIIMOTE OUT x4      0x0E END
// Voice parameter block (0x140 bytes, layout from the game's PB sync, FUN_8015C340): see the
// offsets below. Sample formats and DSP-ADPCM decoding: YAGCD "DSP ADPCM" / the DSPADPCM format
// (8-byte frames: predictor/scale header, 14 nibbles; sample = (nibble << 11 << scale + 1024 +
// c1 * hist1 + c2 * hist2) >> 11). Addresses are physical, in nibbles (ADPCM), 16-bit samples
// (PCM16) or bytes (PCM8).
#include "audio/ax_hle.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <cmath>
#include <unordered_map>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "cpu/guest.h"
#include "audio/audio_out.h"

namespace wrc::audio {
namespace {
constexpr int kSamples = 96;  // per 3 ms frame
AxStats g_stats;

// PB offsets
constexpr uint32_t kNext = 0x00, kSrcType = 0x08, kCoefSel = 0x0A, kMixCtrl = 0x0C, kState = 0x10, kStream = 0x12,
                   kMix = 0x14, kVeVol = 0x6A, kVeDelta = 0x6C, kLoop = 0x6E, kFormat = 0x70, kLoopAddr = 0x72,
                   kEndAddr = 0x76, kCurAddr = 0x7A, kCoefs = 0x7E, kPredScale = 0xA0, kYn1 = 0xA2, kYn2 = 0xA4,
                   kRatio = 0xA6, kFrac = 0xAA, kLast = 0xAC, kLoopPred = 0xB4, kLoopYn1 = 0xB6, kLoopYn2 = 0xB8,
                   kLpfOn = 0xBA, kLpfYn1 = 0xBC, kLpfA0 = 0xBE, kLpfB0 = 0xC0, kBiquadOn = 0xC2;

uint8_t* gp(uint32_t a) { return host(0x80000000u | (a & 0x1FFFFFFF)); }
uint16_t r16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
void w16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
uint32_t r32(const uint8_t* p) { return uint32_t(r16(p)) << 16 | r16(p + 2); }
void w32(uint8_t* p, uint32_t v) { w16(p, uint16_t(v >> 16)); w16(p + 2, uint16_t(v)); }

// Mixing buses: main / aux A / aux B / aux C, each L R S.
enum { kMainL, kMainR, kMainS, kAL, kAR, kAS, kBL, kBR, kBS, kCL, kCR, kCS, kBuses };
int32_t g_bus[kBuses][kSamples];
// WRC_AX_COMPONENTS=<file>: per list, first / last sample of the main-left bus after SETUP (de-pop),
// after PROCESS (+ voices), the aux return added, and the final output: 8 s32 per list (dev).
FILE* g_comp = nullptr;
int32_t g_comp_vals[8];
// WRC_AX_JUMPS=1: name the voice behind each boundary jump of main left > 3000 (dev).
struct VoiceEdge {
  int32_t first, last;
  uint16_t state, vol;
};
bool g_jump_trace = std::getenv("WRC_AX_JUMPS") != nullptr;
std::map<uint8_t*, VoiceEdge> g_prev_voices, g_cur_voices;
int32_t g_prev_bus_last = 0;

int16_t clamp16(int32_t v) { return int16_t(std::clamp(v, -32768, 32767)); }

// One voice: produce 96 output samples into `out` and update the PB.
struct Voice {
  uint8_t* pb;
  uint32_t fmt, cur, end, loop;
  bool looping, running = true;
  // ADPCM
  int16_t coefs[16];
  uint16_t ps;
  int32_t h1, h2;
  bool checked_loop = false, played = false;
  std::vector<int16_t>* raw_log = nullptr;  // dev: input samples of this block

  int16_t next_sample() {
    if (!running) return 0;
    int32_t s = 0;
    if (fmt == 0x00) {  // DSP-ADPCM, nibble addresses; header nibbles at frame starts
      if ((cur & 15) == 0) {
        ps = *gp(cur >> 1);
        cur += 2;
      }
      if (cur == loop && looping && !checked_loop) {  // decoder check: history must equal the PB's loop context
        checked_loop = true;
        int32_t ly1 = int16_t(r16(pb + kLoopYn1)), ly2 = int16_t(r16(pb + kLoopYn2));
        if (played && (ly1 != h1 || ly2 != h2))
          log_once(0xA0E10000000ull ^ uint64_t(uintptr_t(pb)), LogLevel::Warn,
                   "AX: ADPCM history at the loop start %d %d, PB loop context %d %d (ps 0x%02X / 0x%02X)", h1, h2,
                   ly1, ly2, ps, r16(pb + kLoopPred));
        else if (played)
          log_once(0xA0E20000000ull, LogLevel::Info, "AX: ADPCM history matched the PB loop context at a loop start");
      }
      played = true;
      uint8_t b = *gp(cur >> 1);
      int32_t n = (cur & 1) ? (b & 15) : (b >> 4);
      if (n >= 8) n -= 16;
      int32_t c1 = coefs[(ps >> 4) * 2 & 15], c2 = coefs[((ps >> 4) * 2 + 1) & 15];
      s = clamp16((((n << 11) << (ps & 15)) + 1024 + c1 * h1 + c2 * h2) >> 11);
      h2 = h1;
      h1 = s;
    } else if (fmt == 0x0A) {  // PCM16, sample addresses
      s = int16_t(r16(gp(cur * 2)));
      if (raw_log) raw_log->push_back(int16_t(s));
    } else if (fmt == 0x19) {  // PCM8, byte addresses
      s = int16_t(int8_t(*gp(cur)) << 8);
    } else {
      log_once(0xA0F00000ull | fmt, LogLevel::Warn, "AX: sample format 0x%X not decoded", fmt);
      running = false;
      return 0;
    }
    if (cur == end) {
      if (looping) {
        cur = loop;
        if (fmt == 0x00 && !r16(pb + kStream)) {  // non-stream ADPCM: loop context from the PB
          ps = r16(pb + kLoopPred);
          h1 = int16_t(r16(pb + kLoopYn1));
          h2 = int16_t(r16(pb + kLoopYn2));
        }
      } else {
        running = false;
      }
    } else {
      ++cur;
    }
    return int16_t(s);
  }
};

constexpr int kTaps = 32, kPhaseBits = 8, kPhases = 1 << kPhaseBits;
struct SincState {
  int16_t hist[kTaps];
  uint32_t cur_expected = 0;
  bool valid = false;
};
std::unordered_map<uint32_t, SincState> g_sinc;

// Blackman-windowed sinc, cutoff fc (fraction of the input Nyquist), one row of kTaps per phase,
// normalised to unity gain at DC. Tables cached per cutoff step of 1/64.
const float* sinc_table(uint32_t ratio) {
  static std::unordered_map<int, std::vector<float>> cache;
  double r = double(ratio) / 65536.0;
  double fc = std::min(1.0, 1.0 / r) * 0.94;
  int key = int(std::lround(fc * 64.0));
  auto it = cache.find(key);
  if (it != cache.end()) return it->second.data();
  fc = key / 64.0;
  std::vector<float> t(size_t(kPhases) * kTaps);
  const double pi = 3.14159265358979323846;
  for (int p = 0; p < kPhases; ++p) {
    double f = double(p) / kPhases, sum = 0;
    double row[kTaps];
    for (int k = 0; k < kTaps; ++k) {
      double x = double(k) - (kTaps / 2 - 1) - f;  // distance from the output position
      double sinc = x == 0 ? fc : std::sin(pi * fc * x) / (pi * x);
      double n = (double(k) - f + 1.0) / kTaps;      // window position 0..1
      double w = n <= 0 || n >= 1 ? 0 : 0.42 - 0.5 * std::cos(2 * pi * n) + 0.08 * std::cos(4 * pi * n);
      row[k] = sinc * w;
      sum += row[k];
    }
    for (int k = 0; k < kTaps; ++k) t[size_t(p) * kTaps + k] = float(row[k] / sum);
  }
  return cache.emplace(key, std::move(t)).first->second.data();
}

void process_voice(uint8_t* pb) {
  if (!r16(pb + kState)) return;  // stopped
  ++g_stats.voices;
  Voice v;
  v.pb = pb;
  v.fmt = r16(pb + kFormat);
  v.looping = r16(pb + kLoop) != 0;
  v.loop = r32(pb + kLoopAddr);
  v.end = r32(pb + kEndAddr);
  v.cur = r32(pb + kCurAddr);
  for (int i = 0; i < 16; ++i) v.coefs[i] = int16_t(r16(pb + kCoefs + 2 * i));
  v.ps = r16(pb + kPredScale);
  v.h1 = int16_t(r16(pb + kYn1));
  v.h2 = int16_t(r16(pb + kYn2));

  // Sample-rate conversion: ratio 16.16 input samples per output sample. Windowed-sinc, 32 taps,
  // cutoff just below the lower Nyquist frequency (the DSP filters too, with its polyphase
  // tables; linear interpolation let 16-22 kHz content of 44.1 kHz sources fold back as hiss:
  // 17.6 dB SNR against a reference resample of Logo_HVS.bik). History per voice is kept on the
  // host (keyed by PB address, reset when the voice starts); the PB keeps its last four samples.
  // WRC_AX_SRC=linear restores the old interpolation. src type 2: no conversion.
  uint32_t ratio = r32(pb + kRatio);
  uint32_t frac = r16(pb + kFrac);
  int16_t last[4];
  for (int i = 0; i < 4; ++i) last[i] = int16_t(r16(pb + kLast + 2 * i));
  uint16_t src_type = r16(pb + kSrcType);
  if (src_type == 2 || ratio == 0) ratio = 0x10000;
  static const bool linear = [] {
    const char* e = std::getenv("WRC_AX_SRC");
    return e && std::strcmp(e, "linear") == 0;
  }();
  SincState& ss = g_sinc[uint32_t(pb - host(0x80000000u))];
  if (ss.valid && ss.cur_expected != v.cur) {
    static uint64_t resets = 0;
    if (++resets <= 10)
      log_write(LogLevel::Info, "AX: resampler history reset for PB %p: expected cur 0x%08X, PB has 0x%08X (state %u)",
                (void*)pb, ss.cur_expected, v.cur, r16(pb + kState));
  }
  if (ss.cur_expected != v.cur || !ss.valid) {  // new or restarted voice: no history
    std::memset(ss.hist, 0, sizeof ss.hist);
    ss.valid = true;
  }
  const float* table = sinc_table(ratio);

  static const char* raw_dir = std::getenv("WRC_AX_VOICE_DUMP");
  std::vector<int16_t> raw;
  if (raw_dir) v.raw_log = &raw;
  int32_t samples[kSamples];
  for (int i = 0; i < kSamples; ++i) {
    frac += ratio;
    while (frac >= 0x10000) {
      frac -= 0x10000;
      last[0] = last[1];
      last[1] = last[2];
      last[2] = last[3];
      last[3] = v.next_sample();
      std::memmove(ss.hist, ss.hist + 1, sizeof(ss.hist) - sizeof(ss.hist[0]));
      ss.hist[kTaps - 1] = last[3];
    }
    if (src_type == 2) {
      samples[i] = last[3];
    } else if (linear) {
      samples[i] = (last[2] * int32_t(0x10000 - frac) + last[3] * int32_t(frac)) >> 16;
    } else {
      // output position: between hist[kTaps/2 - 1] and hist[kTaps/2] at frac (fixed delay of
      // kTaps/2 input samples)
      const float* h = table + size_t(frac >> (16 - kPhaseBits)) * kTaps;
      float acc = 0;
      for (int k = 0; k < kTaps; ++k) acc += h[k] * float(ss.hist[k]);
      samples[i] = int32_t(std::lround(acc));
    }
  }
  ss.cur_expected = v.cur;

  // WRC_AX_VOICE_DUMP=<dir>: each voice's own output (after rate conversion, before volume) as
  // <dir>/pb_<guest address>.raw, mono s16 at 32 kHz, with a frame-number index in .idx (dev).
  {
    static const char* dir = std::getenv("WRC_AX_VOICE_DUMP");
    if (dir) {
      static std::map<uint32_t, FILE*> files;
      uint32_t key = uint32_t(pb - host(0x80000000u)) | 0x80000000u;
      FILE*& f = files[key];
      if (!f) {
        char name[512];
        std::snprintf(name, sizeof name, "%s/pb_%08X.raw", dir, key);
        f = std::fopen(name, "wb");
      }
      if (f) {
        int16_t o[kSamples];
        for (int i = 0; i < kSamples; ++i) o[i] = clamp16(samples[i]);
        std::fwrite(o, 2, kSamples, f);
        uint32_t meta[4] = {uint32_t(g_stats.lists), v.fmt, r32(pb + kCurAddr), ratio};
        std::fwrite(meta, 4, 4, f);  // per block: 96 samples + 16 bytes of metadata
        static std::map<uint32_t, FILE*> rawf;
        FILE*& rf = rawf[key];
        if (!rf && v.fmt == 0x0A) {
          char name[512];
          std::snprintf(name, sizeof name, "%s/pb_%08X.input.raw", dir, key);
          rf = std::fopen(name, "wb");
        }
        if (rf && !raw.empty()) std::fwrite(raw.data(), 2, raw.size(), rf);
      }
    }
  }
  // Noise check (dev): a voice whose own output looks like white noise is logged once with its PB
  // fields (HF ratio = mean squared first difference / mean square; white noise ~2, music < 0.3).
  {
    double e = 0, d = 0;
    for (int i = 0; i < kSamples; ++i) {
      e += double(samples[i]) * samples[i];
      if (i) d += double(samples[i] - samples[i - 1]) * (samples[i] - samples[i - 1]);
    }
    if (e > 1e6 * kSamples / 96 && d / e > 1.2)
      log_once(0xA0E00000000ull ^ uint64_t(uintptr_t(pb)), LogLevel::Warn,
               "AX: noisy voice PB %p: format 0x%X src %u ratio 0x%08X loop %u stream %u cur 0x%08X loop 0x%08X end 0x%08X"
               " ps 0x%02X coef %d %d %d %d gain %u hf %.2f",
               (void*)pb, v.fmt, src_type, ratio, v.looping, r16(pb + kStream), r32(pb + kCurAddr), v.loop, v.end,
               v.ps, v.coefs[0], v.coefs[1], v.coefs[2], v.coefs[3], r16(pb + 0x9E), d / e);
  }

  // Volume envelope (1.15 per sample with a per-sample delta), low-pass filter.
  int32_t ve = r16(pb + kVeVol);
  int16_t ved = int16_t(r16(pb + kVeDelta));
  for (int i = 0; i < kSamples; ++i) {
    samples[i] = (samples[i] * ve) >> 15;
    ve = std::clamp(ve + ved, 0, 0xFFFF);
  }
  w16(pb + kVeVol, uint16_t(ve));
  if (r16(pb + kLpfOn)) {
    int32_t y = int16_t(r16(pb + kLpfYn1)), a0 = r16(pb + kLpfA0), b0 = r16(pb + kLpfB0);
    for (int i = 0; i < kSamples; ++i) samples[i] = y = (a0 * samples[i] + b0 * y) >> 15;
    w16(pb + kLpfYn1, uint16_t(int16_t(clamp16(y))));
  }
  if (r16(pb + kBiquadOn)) log_once(0xA0F10000ull, LogLevel::Info, "AX: biquad filter in use (not applied)");

  // Mix into the buses: PB mixer = 12 x (volume, delta) in the order main L R, aux A L R,
  // aux B L R, aux C L R, then surround main / A / B / C (1.15, ramped per sample).
  static const int kOrder[12] = {kMainL, kMainR, kAL, kAR, kBL, kBR, kCL, kCR, kMainS, kAS, kBS, kCS};
  int32_t dpop[kBuses] = {};
  int32_t first_l = 0;
  {
    static const bool tr = std::getenv("WRC_AX_MIX_TRACE") != nullptr;
    static std::map<uint8_t*, int> traced;
    if (tr && r16(pb + kMix) && (traced.size() < 3 || traced.count(pb))) {
      int& n = traced[pb];
      if (++n <= 40)
        log_write(LogLevel::Info, "AX mix %p list %llu: ctrl 0x%08X mainL %04X d %d mainR %04X d %d auxAL %04X d %d ve %04X d %d",
                  (void*)pb, (unsigned long long)g_stats.lists, r32(pb + kMixCtrl), r16(pb + kMix), int16_t(r16(pb + kMix + 2)),
                  r16(pb + kMix + 4), int16_t(r16(pb + kMix + 6)), r16(pb + kMix + 8), int16_t(r16(pb + kMix + 10)),
                  r16(pb + kVeVol), int16_t(r16(pb + kVeDelta)));
    }
  }
  for (int k = 0; k < 12; ++k) {
    uint8_t* m = pb + kMix + 4 * k;
    int32_t vol = r16(m), d = int16_t(r16(m + 2));
    if (!vol && !d) continue;
    int32_t* bus = g_bus[kOrder[k]];
    int32_t last_out = 0;
    for (int i = 0; i < kSamples; ++i) {
      last_out = (samples[i] * vol) >> 15;
      if (i == 0 && kOrder[k] == kMainL) first_l = last_out;
      bus[i] += last_out;
      vol = std::clamp(vol + d, 0, 0xFFFF);
    }
    w16(m, uint16_t(vol));
    dpop[kOrder[k]] = last_out;
  }
  if (g_jump_trace) g_cur_voices[pb] = {first_l, dpop[kMainL], r16(pb + kState), r16(pb + kMix)};
  // De-pop values the CPU adds to the SETUP table when it stops this voice (FUN_8015C1CC): PB
  // 0x52 + 2 * j with j = channel (L R S) * 4 + bus (main A B C).
  for (int b = 0; b < kBuses; ++b) w16(pb + 0x52 + 2 * ((b % 3) * 4 + b / 3), uint16_t(clamp16(dpop[b])));

  // Write back the state the CPU reads and the DSP keeps.
  w32(pb + kCurAddr, v.cur);
  w16(pb + kPredScale, v.ps);
  w16(pb + kYn1, uint16_t(int16_t(v.h1)));
  w16(pb + kYn2, uint16_t(int16_t(v.h2)));
  w16(pb + kFrac, uint16_t(frac));
  for (int i = 0; i < 4; ++i) w16(pb + kLast + 2 * i, uint16_t(last[i]));
  if (!v.running) w16(pb + kState, 0);
  g_stats.samples += kSamples;
  (void)kNext;
  (void)kCoefSel;
  (void)kMixCtrl;
}

// SETUP: the CPU's de-pop table (0x80652FE0 in RCJP8P, FUN_8015BFF8): per bus {s32 start, s16
// per-sample delta}, buses in the order main L R S, aux A L R S, B, C. A voice that stopped left
// its last output values in its PB de-pop fields; the CPU summed them and the bus fades them out
// here instead of cutting to zero (AX microcode behaviour; WRC_AX_NO_DPOP=1 leaves it out).
void comp_mark(int slot) {
  if (!g_comp) return;
  g_comp_vals[2 * slot] = g_bus[kMainL][0];
  g_comp_vals[2 * slot + 1] = g_bus[kMainL][kSamples - 1];
}

void setup(uint32_t addr) {
  static const bool no_dpop = [] {
    const char* e = std::getenv("WRC_AX_NO_DPOP");  // dev
    return e && *e == '1';
  }();
  if (no_dpop) {
    std::memset(g_bus, 0, sizeof g_bus);
    return;
  }
  const uint8_t* p = gp(addr);
  for (int b = 0; b < kBuses; ++b) {
    int32_t init = int32_t(r32(p + 6 * b));
    int32_t delta = int16_t(r16(p + 6 * b + 4));
    for (int i = 0; i < kSamples; ++i) g_bus[b][i] = init + delta * i;
  }
}

void process_list(uint32_t head) {
  for (int guard = 0; head && guard < 256; ++guard) {
    uint8_t* pb = gp(head);
    process_voice(pb);
    head = r32(pb + kNext);
  }
}

// AUX: upload the bus (L, R, S as 96 big-endian s32 each) for the CPU's effect callback and mix
// back what it returned (the CPU side triple-buffers, so this frame's result comes back later).
void aux(int base, uint32_t up, uint32_t down, int chans) {
  if (up) {
    uint8_t* p = gp(up);
    for (int c = 0; c < chans; ++c)
      for (int i = 0; i < kSamples; ++i) w32(p + (c * kSamples + i) * 4, uint32_t(g_bus[base + c][i]));
  }
  static const bool no_return = [] {
    const char* e = std::getenv("WRC_AX_NO_AUX_RETURN");  // dev: leave the effect returns out
    return e && *e == '1';
  }();
  if (down && !no_return) {
    uint8_t* p = gp(down);
    for (int c = 0; c < chans; ++c)
      for (int i = 0; i < kSamples; ++i) g_bus[kMainL + c][i] += int32_t(r32(p + (c * kSamples + i) * 4));
  }
}

// Output buffer bookkeeping (dev counters in the 5 s line): a mixed buffer the AI never played
// (overwritten first) or a buffer the AI played twice without a new mix is a block-boundary click.
struct OutBuf {
  uint32_t phys;
  bool played;
};
OutBuf g_outbufs[8];
int g_noutbufs = 0;
uint64_t g_out_unplayed = 0, g_out_repeats = 0, g_out_unknown = 0;
OutBuf* outbuf(uint32_t phys, bool add) {
  for (int i = 0; i < g_noutbufs; ++i)
    if (g_outbufs[i].phys == phys) return &g_outbufs[i];
  if (!add || g_noutbufs == 8) return nullptr;
  g_outbufs[g_noutbufs] = {phys, true};
  return &g_outbufs[g_noutbufs++];
}

void output(uint16_t volume, uint32_t out) {
  if (OutBuf* b = outbuf(out & 0x1FFFFFFFu, true)) {
    if (!b->played) ++g_out_unplayed;
    b->played = false;
  }
  // Surround folds into both sides (stereo output); interleaved big-endian s16, left first.
  uint8_t* p = gp(out);
  for (int i = 0; i < kSamples; ++i) {
    int32_t s = g_bus[kMainS][i] >> 1;
    int32_t l = ((g_bus[kMainL][i] + s) * int32_t(volume)) >> 15;
    int32_t r = ((g_bus[kMainR][i] + s) * int32_t(volume)) >> 15;
    w16(p + 4 * i, uint16_t(clamp16(l)));
    w16(p + 4 * i + 2, uint16_t(clamp16(r)));
  }
}
}  // namespace

const AxStats& ax_stats() { return g_stats; }

void ax_output_played(uint32_t phys) {
  OutBuf* b = outbuf(phys & 0x1FFFFFFFu, false);
  if (!b) ++g_out_unknown;
  else if (b->played) ++g_out_repeats;
  else b->played = true;
}

bool ax_run_list(uint32_t list) {
  ++g_stats.lists;
  static bool comp_init = [] {
    if (const char* e = std::getenv("WRC_AX_COMPONENTS")) g_comp = std::fopen(e, "wb");
    return true;
  }();
  (void)comp_init;
  if (g_comp) std::memset(g_comp_vals, 0, sizeof g_comp_vals);
  static uint64_t last_voices = 0;
  if (g_stats.lists % 1667 == 0) {  // ~5 s
    log_write(LogLevel::Info,
              "AX: %llu lists, %.1f voices per list over the last 5 s, output underruns %llu, "
              "buffers mixed but not played %llu, played twice %llu, not mixed %llu",
              (unsigned long long)g_stats.lists, double(g_stats.voices - last_voices) / 1667.0,
              (unsigned long long)audio_underruns(), (unsigned long long)g_out_unplayed,
              (unsigned long long)g_out_repeats, (unsigned long long)g_out_unknown);
    last_voices = g_stats.voices;
  }
  const uint8_t* p = gp(list);
  auto u16 = [&]() {
    uint16_t v = r16(p);
    p += 2;
    return v;
  };
  auto u32 = [&]() {
    uint32_t hi = u16();
    return hi << 16 | u16();
  };
  for (int n = 0; n < 64; ++n) {
    uint16_t cmd = u16();
    switch (cmd) {
      case 0x00:
        setup(u32());
        comp_mark(0);
        break;
      case 0x01: case 0x02: case 0x03: u32(); break;                  // surround into L/R: at output
      case 0x04:
        g_cur_voices.clear();
        process_list(u32());
        comp_mark(1);
        if (g_jump_trace) {
          int32_t jump = g_bus[kMainL][0] - g_prev_bus_last;
          if (std::abs(jump) > 3000) {
            static int n = 0;
            uint8_t* who = nullptr;
            int32_t best = 0;
            const char* why = "";
            for (auto& [pb, e] : g_cur_voices) {  // continuing or new voices
              auto it = g_prev_voices.find(pb);
              int32_t d = it == g_prev_voices.end() ? e.first : e.first - it->second.last;
              if (std::abs(d) > std::abs(best)) {
                best = d;
                who = pb;
                why = it == g_prev_voices.end() ? "started" : (it->second.vol != e.vol ? "volume changed" : "continuing");
              }
            }
            for (auto& [pb, e] : g_prev_voices)  // voices gone since the last list
              if (!g_cur_voices.count(pb) && std::abs(e.last) > std::abs(best)) {
                best = -e.last;
                who = pb;
                why = "stopped (not processed this list)";
              }
            if (++n <= 40)
              log_write(LogLevel::Info, "AX jump %d at list %llu: voice %p %s, share %d (state %u)", jump,
                        (unsigned long long)g_stats.lists, (void*)who, why, best,
                        who && g_cur_voices.count(who) ? g_cur_voices[who].state : 0);
          }
          g_prev_voices = g_cur_voices;
          g_prev_bus_last = g_bus[kMainL][kSamples - 1];
        }
        break;
      case 0x05: case 0x06: case 0x07: {
        u16();  // volume
        uint32_t up = u32(), down = u32();
        aux(cmd == 0x05 ? kAL : cmd == 0x06 ? kBL : kCL, up, down, 3);
        comp_mark(2);
        break;
      }
      case 0x08: {  // AUX A surround variant: volume + 6 addresses
        u16();
        uint32_t a[6];
        for (auto& x : a) x = u32();
        aux(kAL, a[0], a[1], 3);
        log_once(0xA0F20000ull, LogLevel::Info, "AX: surround aux layout simplified");
        break;
      }
      case 0x0A: u16(); u16(); u32(); break;  // compressor: not applied
      case 0x0B: case 0x0C: {
        uint16_t vol = u16();
        u32();  // surround upload
        output(vol, u32());
        comp_mark(3);
        if (g_comp) std::fwrite(g_comp_vals, 4, 8, g_comp);
        break;
      }
      case 0x0D: for (int i = 0; i < 4; ++i) u32(); break;  // Wii Remote speakers: not routed yet
      case 0x0E: return true;
      default:
        log_once(0xA0F30000ull | cmd, LogLevel::Error, "AX: unknown command 0x%04X in list 0x%08X", cmd, list);
        return false;
    }
  }
  log_once(0xA0F40000ull, LogLevel::Error, "AX: command list 0x%08X without END", list);
  return false;
}

}  // namespace wrc::audio
