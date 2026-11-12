// WASAPI shared-mode output (see audio_out.h). The guest thread pushes blocks into a ring; a host
// thread feeds the device. AUTOCONVERTPCM lets Windows resample 32 kHz to the mix format.
#include "audio/audio_out.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "core/log.h"

namespace wrc::audio {
namespace {
std::mutex g_mutex;
std::vector<int16_t> g_ring;  // interleaved stereo, host order
size_t g_read = 0, g_write = 0, g_fill = 0;
std::atomic<bool> g_open{false};
uint32_t g_rate = 32000;
bool g_muted = false;
FILE* g_dump = nullptr;  // WRC_AUDIO_DUMP=<file.wav>: everything the AI plays (also when muted)
uint32_t g_dump_bytes = 0;

void dump_header() {
  if (!g_dump) return;
  uint32_t data = g_dump_bytes, riff = 36 + data, rate = g_rate, br = g_rate * 4;
  uint16_t fmt = 1, ch = 2, align = 4, bits = 16;
  uint32_t fmt_len = 16;
  std::fseek(g_dump, 0, SEEK_SET);
  std::fwrite("RIFF", 1, 4, g_dump); std::fwrite(&riff, 4, 1, g_dump); std::fwrite("WAVEfmt ", 1, 8, g_dump);
  std::fwrite(&fmt_len, 4, 1, g_dump); std::fwrite(&fmt, 2, 1, g_dump); std::fwrite(&ch, 2, 1, g_dump);
  std::fwrite(&rate, 4, 1, g_dump); std::fwrite(&br, 4, 1, g_dump); std::fwrite(&align, 2, 1, g_dump);
  std::fwrite(&bits, 2, 1, g_dump); std::fwrite("data", 1, 4, g_dump); std::fwrite(&data, 4, 1, g_dump);
  std::fseek(g_dump, 0, SEEK_END);
}

void push_frames(const int16_t* s, size_t frames) {
  std::lock_guard<std::mutex> lk(g_mutex);
  size_t cap = g_ring.size() / 2;
  for (size_t i = 0; i < frames; ++i) {
    if (g_fill == cap) {  // full (device stalled): drop the oldest
      g_read = (g_read + 1) % cap;
      --g_fill;
    }
    g_ring[2 * g_write] = s[2 * i];
    g_ring[2 * g_write + 1] = s[2 * i + 1];
    g_write = (g_write + 1) % cap;
    ++g_fill;
  }
}

// Jitter buffer: the guest delivers 3 ms blocks unevenly (catch-up after busy frames), so play
// starts at 60 ms of fill and, after running dry, waits until that is back instead of chopping.
bool g_primed = false;
uint64_t g_underruns = 0;
size_t pop_frames(int16_t* d, size_t frames) {
  std::lock_guard<std::mutex> lk(g_mutex);
  size_t cap = g_ring.size() / 2;
  size_t target = size_t(g_rate) * 60 / 1000;
  if (!g_primed) {
    if (g_fill < target) return 0;
    g_primed = true;
  }
  if (g_fill < frames) {  // running dry: play what is there, then refill to the target
    g_primed = false;
    ++g_underruns;
  }
  size_t n = std::min(frames, g_fill);
  for (size_t i = 0; i < n; ++i) {
    d[2 * i] = g_ring[2 * g_read];
    d[2 * i + 1] = g_ring[2 * g_read + 1];
    g_read = (g_read + 1) % cap;
  }
  g_fill -= n;
  return n;
}

}  // namespace
uint64_t audio_underruns() { return g_underruns; }
namespace {

void device_thread() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IMMDeviceEnumerator* en = nullptr;
  IMMDevice* dev = nullptr;
  IAudioClient* client = nullptr;
  IAudioRenderClient* render = nullptr;
  HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  WAVEFORMATEX wf{};
  wf.wFormatTag = WAVE_FORMAT_PCM;
  wf.nChannels = 2;
  wf.nSamplesPerSec = g_rate;
  wf.wBitsPerSample = 16;
  wf.nBlockAlign = 4;
  wf.nAvgBytesPerSec = g_rate * 4;
  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en));
  if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
  if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
  if (SUCCEEDED(hr))
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                            400000 /* 40 ms */, 0, &wf, nullptr);
  if (SUCCEEDED(hr)) hr = client->SetEventHandle(ev);
  if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render));
  UINT32 frames = 0;
  if (SUCCEEDED(hr)) hr = client->GetBufferSize(&frames);
  if (SUCCEEDED(hr)) hr = client->Start();
  if (FAILED(hr)) {
    log_write(LogLevel::Warn, "audio: WASAPI output not available (0x%08lX): no sound", hr);
    return;
  }
  log_write(LogLevel::Info, "audio: WASAPI shared output, %u Hz stereo, buffer %u frames", g_rate, frames);
  g_open = true;
  std::vector<int16_t> tmp;
  for (;;) {
    WaitForSingleObject(ev, 100);
    UINT32 pad = 0;
    if (FAILED(client->GetCurrentPadding(&pad))) break;
    UINT32 want = frames - pad;
    if (!want) continue;
    BYTE* buf = nullptr;
    if (FAILED(render->GetBuffer(want, &buf))) break;
    tmp.assign(size_t(want) * 2, 0);
    pop_frames(tmp.data(), want);  // underrun: silence
    std::memcpy(buf, tmp.data(), size_t(want) * 4);
    render->ReleaseBuffer(want, 0);
  }
  log_write(LogLevel::Warn, "audio: output stopped");
  g_open = false;
}
}  // namespace

void audio_out_init(uint32_t rate) {
  const char* m = std::getenv("WRC_MUTE");
  g_muted = m && *m == '1';
  g_rate = rate;
  g_ring.assign(size_t(rate) / 5 * 2, 0);  // 200 ms
  if (const char* d = std::getenv("WRC_AUDIO_DUMP")) {
    g_dump = std::fopen(d, "wb");
    if (g_dump) {
      dump_header();
      log_write(LogLevel::Info, "audio: dumping the AI output to %s", d);
    }
  }
  if (g_muted) {
    log_write(LogLevel::Info, "audio: muted (WRC_MUTE=1)");
    return;
  }
  std::thread(device_thread).detach();
}

void audio_out_push(const uint8_t* p, uint32_t bytes, uint32_t rate) {
  if (g_dump) {
    int16_t le[2 * 512];
    uint32_t n = std::min<uint32_t>(bytes / 4, 512);
    for (uint32_t i = 0; i < 2 * n; ++i) le[i] = int16_t(p[2 * i] << 8 | p[2 * i + 1]);
    std::fwrite(le, 4, n, g_dump);
    g_dump_bytes += n * 4;
    if ((g_dump_bytes & 0xFFFF) < n * 4) {  // keep the header current (the run ends with _Exit)
      dump_header();
      std::fflush(g_dump);
    }
  }
  if (g_muted || !g_open) return;
  if (rate != g_rate)
    log_once(0xA0D00000ull | rate, LogLevel::Warn, "audio: AI DMA at %u Hz, output opened at %u Hz", rate, g_rate);
  int16_t s[2 * 512];
  uint32_t frames = std::min<uint32_t>(bytes / 4, 512);
  for (uint32_t i = 0; i < 2 * frames; ++i) s[i] = int16_t(p[2 * i] << 8 | p[2 * i + 1]);
  push_frames(s, frames);
}

}  // namespace wrc::audio
