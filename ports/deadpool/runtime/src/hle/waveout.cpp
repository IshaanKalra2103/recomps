// winmm waveOut* on SDL3 audio streams. Used by FMOD Ex (WINMM output) and Bink.
//
// Queued WAVEHDRs are fed to an SDL audio stream from SDL's audio callback; finished headers
// get WHDR_DONE and the client is notified (event, or a guest callback run on a dedicated
// guest thread context).
#include <SDL3/SDL.h>
#include <string.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "hle.h"
#include "kobj.h"

extern bool g_headless;
extern bool g_mute;

namespace {

constexpr uint32_t WHDR_DONE = 1, WHDR_PREPARED = 2, WHDR_INQUEUE = 0x10;
constexpr uint32_t WOM_OPEN = 0x3BB, WOM_CLOSE = 0x3BC, WOM_DONE = 0x3BD;

struct WaveOut {
    uint32_t handle = 0;
    SDL_AudioStream* stream = nullptr;
    uint32_t callback = 0, instance = 0, flags = 0;
    uint32_t block_align = 4, rate = 44100, channels = 2, bits = 16;
    std::mutex lock;
    std::deque<uint32_t> queue;    // WAVEHDR guest addresses
    uint32_t cur_offset = 0;       // bytes consumed from queue.front()
    uint64_t bytes_played = 0;
    bool paused = false;
    // Completed headers awaiting client notification.
    std::deque<uint32_t> done;
    std::condition_variable done_cv;
    std::thread notifier;
    bool closing = false;
    float volume = 1.0f;
};

std::mutex g_lock;
std::unordered_map<uint32_t, WaveOut*> g_devices;
uint32_t g_next = 0x6000;

WaveOut* get(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    auto it = g_devices.find(h);
    return it == g_devices.end() ? nullptr : it->second;
}

void SDLCALL feed(void* userdata, SDL_AudioStream* stream, int additional, int /*total*/) {
    auto* w = (WaveOut*)userdata;
    std::vector<uint8_t> buf((size_t)additional, w->bits == 8 ? 0x80 : 0);
    size_t filled = 0;
    {
        std::lock_guard<std::mutex> l(w->lock);
        while (!w->paused && filled < buf.size() && !w->queue.empty()) {
            uint32_t hdr = w->queue.front();
            uint32_t data = G32(hdr + 0), len = G32(hdr + 4);
            uint32_t n = std::min<uint32_t>(len - w->cur_offset, (uint32_t)(buf.size() - filled));
            memcpy(buf.data() + filled, g_mem + data + w->cur_offset, n);
            filled += n;
            w->cur_offset += n;
            w->bytes_played += n;
            if (w->cur_offset >= len) {
                w->queue.pop_front();
                w->cur_offset = 0;
                G32(hdr + 16) = (G32(hdr + 16) & ~WHDR_INQUEUE) | WHDR_DONE;
                w->done.push_back(hdr);
            }
        }
    }
    if (!w->done.empty()) w->done_cv.notify_one();
    if (g_headless || g_mute) memset(buf.data(), w->bits == 8 ? 0x80 : 0, buf.size());  // tests run muted
    SDL_PutAudioStreamData(stream, buf.data(), additional);
}

// Notify the client about completed buffers. CALLBACK_FUNCTION runs guest code, so this
// thread owns a guest context.
void notifier_main(WaveOut* w) {
    uint32_t tid = 0;
    (void)tid;
    Thread* t = nullptr;
    for (;;) {
        std::vector<uint32_t> batch;
        {
            std::unique_lock<std::mutex> l(w->lock);
            w->done_cv.wait(l, [&] { return w->closing || !w->done.empty(); });
            if (w->closing && w->done.empty()) return;
            batch.assign(w->done.begin(), w->done.end());
            w->done.clear();
        }
        uint32_t type = w->flags & 0x70000;
        for (uint32_t hdr : batch) {
            if (type == 0x50000) {  // CALLBACK_EVENT
                if (auto e = kobj::get_as<kobj::Event>(w->callback)) {
                    std::lock_guard<std::mutex> l(kobj::wait_lock());
                    e->state = true;
                }
                kobj::notify_all();
            } else if (type == 0x30000 && w->callback) {  // CALLBACK_FUNCTION
                if (!t) t = threads::adopt_host_thread("waveOut");
                call_guest(&t->ctx, w->callback, {w->handle, WOM_DONE, w->instance, hdr, 0}, CallConv::Stdcall);
            }
        }
    }
}

}  // namespace

HLE(winmm, waveOutGetNumDevs) { RET_STD(0, 1); }
static void devcaps(uint32_t o, bool wide) {
    memset(g_mem + o, 0, wide ? 84 : 52);
    G16(o) = 1;
    G16(o + 2) = 1;
    G32(o + 4) = 0x0100;
    if (wide) vfs::write_wstr(o + 8, 32, "Speakers (Apple)");
    else vfs::write_str(o + 8, 32, "Speakers (Apple)");
    uint32_t p = o + 8 + (wide ? 64 : 32);
    G32(p) = 0xFFFFF;   // dwFormats
    G16(p + 4) = 2;     // wChannels
    G32(p + 8) = 0x2C;  // dwSupport: VOLUME | LRVOLUME | SAMPLEACCURATE
}
HLE(winmm, waveOutGetDevCapsA) {
    devcaps(ARG(1), false);
    RET_STD(3, 0);
}
HLE(winmm, waveOutGetDevCapsW) {
    devcaps(ARG(1), true);
    RET_STD(3, 0);
}
HLE(winmm, waveOutOpen) {
    // (phwo, uDeviceID, pwfx, dwCallback, dwInstance, fdwOpen)
    uint32_t fmt = ARG(2), flags = ARG(5);
    uint16_t tag = G16(fmt), ch = G16(fmt + 2), bits = G16(fmt + 14), align = G16(fmt + 12);
    uint32_t rate = G32(fmt + 4);
    bool is_float = tag == 3 || (tag == 0xFFFE && bits == 32 && G32(fmt + 24) == 3);
    if (flags & 1) RET_STD(6, 0);  // WAVE_FORMAT_QUERY: we accept PCM/float
    SDL_AudioSpec spec;
    spec.freq = (int)rate;
    spec.channels = ch;
    spec.format = is_float ? SDL_AUDIO_F32LE : bits == 8 ? SDL_AUDIO_U8 : bits == 24 ? SDL_AUDIO_S32LE : SDL_AUDIO_S16LE;
    if (!SDL_WasInit(SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
    auto* w = new WaveOut();
    w->callback = ARG(3);
    w->instance = ARG(4);
    w->flags = flags;
    w->block_align = align ? align : ch * bits / 8;
    w->rate = rate;
    w->channels = ch;
    w->bits = bits;
    w->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, w);
    if (!w->stream) {
        LOG("waveOutOpen: SDL audio failed: %s", SDL_GetError());
        delete w;
        RET_STD(6, 2);  // MMSYSERR_BADDEVICEID
    }
    {
        std::lock_guard<std::mutex> l(g_lock);
        w->handle = g_next++;
        g_devices[w->handle] = w;
    }
    w->notifier = std::thread(notifier_main, w);
    SDL_ResumeAudioStreamDevice(w->stream);
    G32(ARG(0)) = w->handle;
    LOG("waveOutOpen: %u Hz, %u ch, %u bits%s, callback type %x -> %x", rate, ch, bits, is_float ? " float" : "",
        flags & 0x70000, w->handle);
    RET_STD(6, 0);
}
HLE(winmm, waveOutPrepareHeader) {
    G32(ARG(1) + 16) |= WHDR_PREPARED;
    RET_STD(3, 0);
}
HLE(winmm, waveOutUnprepareHeader) {
    if (G32(ARG(1) + 16) & WHDR_INQUEUE) RET_STD(3, 33);  // WAVERR_STILLPLAYING
    G32(ARG(1) + 16) &= ~WHDR_PREPARED;
    RET_STD(3, 0);
}
HLE(winmm, waveOutWrite) {
    WaveOut* w = get(ARG(0));
    if (!w) RET_STD(3, 5);
    uint32_t hdr = ARG(1);
    G32(hdr + 16) = (G32(hdr + 16) & ~WHDR_DONE) | WHDR_INQUEUE;
    std::lock_guard<std::mutex> l(w->lock);
    w->queue.push_back(hdr);
    RET_STD(3, 0);
}
HLE(winmm, waveOutPause) {
    if (WaveOut* w = get(ARG(0))) {
        std::lock_guard<std::mutex> l(w->lock);
        w->paused = true;
    }
    RET_STD(1, 0);
}
HLE(winmm, waveOutRestart) {
    if (WaveOut* w = get(ARG(0))) {
        std::lock_guard<std::mutex> l(w->lock);
        w->paused = false;
    }
    RET_STD(1, 0);
}
HLE(winmm, waveOutReset) {
    WaveOut* w = get(ARG(0));
    if (!w) RET_STD(1, 5);
    {
        std::lock_guard<std::mutex> l(w->lock);
        for (uint32_t hdr : w->queue) {
            G32(hdr + 16) = (G32(hdr + 16) & ~WHDR_INQUEUE) | WHDR_DONE;
            w->done.push_back(hdr);
        }
        w->queue.clear();
        w->cur_offset = 0;
        w->bytes_played = 0;
    }
    w->done_cv.notify_one();
    RET_STD(1, 0);
}
HLE(winmm, waveOutClose) {
    WaveOut* w = get(ARG(0));
    if (!w) RET_STD(1, 5);
    SDL_DestroyAudioStream(w->stream);
    {
        std::lock_guard<std::mutex> l(w->lock);
        w->closing = true;
    }
    w->done_cv.notify_one();
    if (w->notifier.joinable()) w->notifier.join();
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_devices.erase(ARG(0));
    }
    delete w;
    RET_STD(1, 0);
}
HLE(winmm, waveOutGetPosition) {
    // (hwo, pmmt, cbmmt): MMTIME {wType, union}
    WaveOut* w = get(ARG(0));
    if (!w) RET_STD(3, 5);
    uint32_t mmt = ARG(1);
    uint64_t bytes;
    {
        std::lock_guard<std::mutex> l(w->lock);
        bytes = w->bytes_played;
    }
    // Account for audio still buffered inside SDL.
    int queued = SDL_GetAudioStreamQueued(w->stream);
    if (queued > 0 && (uint64_t)queued < bytes) bytes -= (uint64_t)queued;
    uint32_t type = G32(mmt);
    if (type == 2) {  // TIME_SAMPLES
        G32(mmt + 4) = (uint32_t)(bytes / w->block_align);
    } else {
        G32(mmt) = 4;  // TIME_BYTES
        G32(mmt + 4) = (uint32_t)bytes;
    }
    RET_STD(3, 0);
}
HLE(winmm, waveOutSetVolume) {
    if (WaveOut* w = get(ARG(0))) {
        float v = (ARG(1) & 0xFFFF) / 65535.0f;
        SDL_SetAudioStreamGain(w->stream, v);
    }
    RET_STD(2, 0);
}
HLE(winmm, waveInGetDevCapsA) { RET_STD(3, 2); }
HLE(winmm, waveInGetDevCapsW) { RET_STD(3, 2); }
HLE(winmm, waveInOpen) { RET_STD(6, 2); }
HLE(winmm, waveInClose) { RET_STD(1, 5); }
HLE(winmm, waveInStart) { RET_STD(1, 5); }
HLE(winmm, waveInReset) { RET_STD(1, 5); }
HLE(winmm, waveInAddBuffer) { RET_STD(3, 5); }
HLE(winmm, waveInPrepareHeader) { RET_STD(3, 5); }
HLE(winmm, waveInUnprepareHeader) { RET_STD(3, 5); }
