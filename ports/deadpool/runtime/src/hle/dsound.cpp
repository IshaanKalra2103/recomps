// dsound.dll: IDirectSound8 / IDirectSoundBuffer8 on SDL3 audio. FMOD Ex mixes into one
// looping secondary buffer and polls its play cursor, so that's what this models: the guest
// ring buffer is drained by SDL's audio callback at the buffer's sample rate.
#include <SDL3/SDL.h>
#include <math.h>
#include <string.h>

#include <atomic>
#include <mutex>

#include "../com.h"
#include "hle.h"

extern bool g_headless;
extern bool g_mute;

namespace {

constexpr uint32_t DS_OK = 0, DSERR_INVALIDPARAM = 0x80070057u, DSERR_NODRIVER = 0x88780078u;

struct SoundBuffer {
    bool primary = false;
    uint32_t mem = 0, size = 0;
    uint32_t rate = 44100, channels = 2, bits = 16, align = 4;
    bool is_float = false;
    SDL_AudioStream* stream = nullptr;
    std::mutex lock;
    std::atomic<uint32_t> play{0};
    std::atomic<bool> playing{false}, looping{false};
    int32_t volume = 0, pan = 0;  // hundredths of dB
    uint32_t freq = 0;
};

com::Registry<SoundBuffer> g_buffers;
uint32_t g_ds_vt = 0, g_buf_vt = 0, g_ds_obj = 0;

void SDLCALL feed(void* userdata, SDL_AudioStream* stream, int additional, int) {
    auto* b = (SoundBuffer*)userdata;
    std::vector<uint8_t> out((size_t)additional, b->bits == 8 ? 0x80 : 0);
    if (b->playing.load() && b->size) {
        uint32_t pos = b->play.load();
        uint32_t want = (uint32_t)additional;
        uint32_t done = 0;
        while (done < want) {
            uint32_t n = std::min(want - done, b->size - pos);
            memcpy(out.data() + done, g_mem + b->mem + pos, n);
            done += n;
            pos += n;
            if (pos >= b->size) {
                pos = 0;
                if (!b->looping.load()) {
                    b->playing.store(false);
                    break;
                }
            }
        }
        b->play.store(pos);
    }
    // Level meter (so headless runs can confirm audio is being produced).
    static uint64_t samples = 0;
    static double energy = 0;
    if (b->bits == 16 && !b->is_float) {
        const int16_t* p = (const int16_t*)out.data();
        for (size_t i = 0; i < out.size() / 2; i++) energy += (double)p[i] * p[i];
        samples += out.size() / 2;
        if (samples >= 48000 * 2 * 10) {
            LOG("dsound: output level %.1f dBFS over the last ~10 s", 10.0 * log10(energy / (double)samples / (32768.0 * 32768.0) + 1e-12));
            samples = 0;
            energy = 0;
        }
    }
    if (g_headless || g_mute) memset(out.data(), b->bits == 8 ? 0x80 : 0, out.size());  // tests run muted
    SDL_PutAudioStreamData(stream, out.data(), additional);
}

void apply_gain(SoundBuffer* b) {
    if (!b->stream) return;
    float gain = b->volume <= -10000 ? 0.0f : powf(10.0f, (float)b->volume / 2000.0f);
    SDL_SetAudioStreamGain(b->stream, gain);
}

SoundBuffer* buf(Ctx* c) { return g_buffers.get(ARG(0)); }

// ---- IDirectSoundBuffer8 ------------------------------------------------------------------
void B_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    g_buffers.add_ref(ARG(0));
    RET_STD(3, DS_OK);
}
void B_AddRef(Ctx* c) { RET_STD(1, g_buffers.add_ref(ARG(0))); }
void B_Release(Ctx* c) {
    SoundBuffer* b = buf(c);
    if (b && G32(ARG(0) + 4) == 1) {
        if (b->stream) SDL_DestroyAudioStream(b->stream);
        b->stream = nullptr;
        if (b->mem) mem::gfree(b->mem);
        b->mem = 0;
    }
    RET_STD(1, g_buffers.release(ARG(0)));
}
void B_GetCaps(Ctx* c) {
    SoundBuffer* b = buf(c);
    uint32_t o = ARG(1);
    G32(o + 4) = b && b->primary ? 1 : 0x10080;
    G32(o + 8) = b ? b->size : 0;
    G32(o + 12) = 0;
    G32(o + 16) = 0;
    RET_STD(2, DS_OK);
}
void B_GetCurrentPosition(Ctx* c) {
    SoundBuffer* b = buf(c);
    if (!b) RET_STD(3, DSERR_INVALIDPARAM);
    uint32_t play = b->primary ? 0 : b->play.load();
    // Write cursor: a little ahead of the play cursor (what's already committed to the device).
    uint32_t ahead = (b->rate / 100) * b->align;  // ~10 ms
    uint32_t write = b->size ? (play + ahead) % b->size : 0;
    if (ARG(1)) G32(ARG(1)) = play;
    if (ARG(2)) G32(ARG(2)) = write;
    RET_STD(3, DS_OK);
}
void B_GetFormat(Ctx* c) {
    SoundBuffer* b = buf(c);
    uint32_t o = ARG(1);
    if (o && ARG(2) >= 18) {
        G16(o) = b->is_float ? 3 : 1;
        G16(o + 2) = (uint16_t)b->channels;
        G32(o + 4) = b->rate;
        G32(o + 8) = b->rate * b->align;
        G16(o + 12) = (uint16_t)b->align;
        G16(o + 14) = (uint16_t)b->bits;
        G16(o + 16) = 0;
    }
    if (ARG(3)) G32(ARG(3)) = 18;
    RET_STD(4, DS_OK);
}
void B_GetVolume(Ctx* c) {
    G32(ARG(1)) = (uint32_t)(buf(c) ? buf(c)->volume : 0);
    RET_STD(2, DS_OK);
}
void B_GetPan(Ctx* c) {
    G32(ARG(1)) = (uint32_t)(buf(c) ? buf(c)->pan : 0);
    RET_STD(2, DS_OK);
}
void B_GetFrequency(Ctx* c) {
    G32(ARG(1)) = buf(c) ? buf(c)->rate : 44100;
    RET_STD(2, DS_OK);
}
void B_GetStatus(Ctx* c) {
    SoundBuffer* b = buf(c);
    uint32_t st = 0;
    if (b && b->playing.load()) st |= 1 | (b->looping.load() ? 4 : 0);  // PLAYING | LOOPING
    G32(ARG(1)) = st;
    RET_STD(2, DS_OK);
}
void B_Initialize(Ctx* c) { RET_STD(3, 0x88780082u); }  // DSERR_ALREADYINITIALIZED
void B_Lock(Ctx* c) {
    // (this, dwOffset, dwBytes, ppvAudioPtr1, pdwAudioBytes1, ppvAudioPtr2, pdwAudioBytes2, dwFlags)
    SoundBuffer* b = buf(c);
    if (!b || !b->size) RET_STD(8, DSERR_INVALIDPARAM);
    uint32_t off = ARG(1), bytes = ARG(2), flags = ARG(7);
    if (flags & 1) off = b->play.load();  // DSBLOCK_FROMWRITECURSOR (approximation)
    if (flags & 2) bytes = b->size;       // DSBLOCK_ENTIREBUFFER
    off %= b->size;
    bytes = std::min(bytes, b->size);
    uint32_t first = std::min(bytes, b->size - off);
    G32(ARG(3)) = b->mem + off;
    G32(ARG(4)) = first;
    if (ARG(5)) G32(ARG(5)) = first < bytes ? b->mem : 0;
    if (ARG(6)) G32(ARG(6)) = bytes - first;
    RET_STD(8, DS_OK);
}
void B_Play(Ctx* c) {
    SoundBuffer* b = buf(c);
    if (!b) RET_STD(4, DSERR_INVALIDPARAM);
    b->looping.store((ARG(3) & 1) != 0);
    b->playing.store(true);
    if (b->stream) SDL_ResumeAudioStreamDevice(b->stream);
    RET_STD(4, DS_OK);
}
void B_SetCurrentPosition(Ctx* c) {
    SoundBuffer* b = buf(c);
    if (b && b->size) b->play.store(ARG(1) % b->size);
    RET_STD(2, DS_OK);
}
void B_SetFormat(Ctx* c) { RET_STD(2, DS_OK); }  // primary buffer format: we mix at each buffer's rate
void B_SetVolume(Ctx* c) {
    if (SoundBuffer* b = buf(c)) {
        b->volume = (int32_t)ARG(1);
        apply_gain(b);
    }
    RET_STD(2, DS_OK);
}
void B_SetPan(Ctx* c) {
    if (SoundBuffer* b = buf(c)) b->pan = (int32_t)ARG(1);
    RET_STD(2, DS_OK);
}
void B_SetFrequency(Ctx* c) {
    if (SoundBuffer* b = buf(c)) {
        b->freq = ARG(1);
        if (b->stream && ARG(1)) SDL_SetAudioStreamFrequencyRatio(b->stream, (float)ARG(1) / (float)b->rate);
    }
    RET_STD(2, DS_OK);
}
void B_Stop(Ctx* c) {
    if (SoundBuffer* b = buf(c)) b->playing.store(false);
    RET_STD(1, DS_OK);
}
void B_Unlock(Ctx* c) { RET_STD(5, DS_OK); }
void B_Restore(Ctx* c) { RET_STD(1, DS_OK); }
void B_SetFX(Ctx* c) { RET_STD(4, DSERR_INVALIDPARAM); }
void B_AcquireResources(Ctx* c) { RET_STD(4, DS_OK); }
void B_GetObjectInPath(Ctx* c) { RET_STD(5, 0x80004002u); }

// ---- IDirectSound8 ---------------------------------------------------------------------------
void D_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    RET_STD(3, DS_OK);
}
void D_AddRef(Ctx* c) { RET_STD(1, 2); }
void D_Release(Ctx* c) { RET_STD(1, 1); }
void D_CreateSoundBuffer(Ctx* c) {
    // (this, pcDSBufferDesc, ppDSBuffer, pUnkOuter)
    uint32_t desc = ARG(1);
    uint32_t flags = G32(desc + 4), bytes = G32(desc + 8), wfx = G32(desc + 16);
    auto* b = new SoundBuffer();
    b->primary = flags & 1;
    if (!b->primary && wfx) {
        uint16_t tag = G16(wfx);
        b->channels = G16(wfx + 2);
        b->rate = G32(wfx + 4);
        b->align = G16(wfx + 12);
        b->bits = G16(wfx + 14);
        b->is_float = tag == 3 || (tag == 0xFFFE && G16(wfx + 16) >= 22 && G32(wfx + 24) == 3);
        b->size = bytes;
        b->mem = mem::galloc(bytes);
        SDL_AudioSpec spec;
        spec.freq = (int)b->rate;
        spec.channels = (int)b->channels;
        spec.format = b->is_float ? SDL_AUDIO_F32LE : b->bits == 8 ? SDL_AUDIO_U8 : SDL_AUDIO_S16LE;
        if (!SDL_WasInit(SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
        b->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, b);
        if (!b->stream) LOG("dsound: SDL audio stream failed: %s", SDL_GetError());
        LOG("dsound: buffer %u bytes, %u Hz, %u ch, %u bits%s", bytes, b->rate, b->channels, b->bits,
            b->is_float ? " float" : "");
    }
    G32(ARG(2)) = g_buffers.create(g_buf_vt, b);
    RET_STD(4, DS_OK);
}
void D_GetCaps(Ctx* c) {
    uint32_t o = ARG(1);
    uint32_t size = G32(o);
    memset(g_mem + o + 4, 0, size > 4 ? size - 4 : 0);
    G32(o + 4) = 0x00000F5F;  // DSCAPS: PRIMARY/SECONDARY mono/stereo/8/16-bit, CONTINUOUSRATE
    G32(o + 8) = 100;         // dwMinSecondarySampleRate
    G32(o + 12) = 200000;
    RET_STD(2, DS_OK);
}
void D_DuplicateSoundBuffer(Ctx* c) { RET_STD(3, DSERR_INVALIDPARAM); }
void D_SetCooperativeLevel(Ctx* c) { RET_STD(3, DS_OK); }
void D_Compact(Ctx* c) { RET_STD(1, DS_OK); }
void D_GetSpeakerConfig(Ctx* c) {
    G32(ARG(1)) = 4;  // DSSPEAKER_STEREO
    RET_STD(2, DS_OK);
}
void D_SetSpeakerConfig(Ctx* c) { RET_STD(2, DS_OK); }
void D_Initialize(Ctx* c) { RET_STD(2, DS_OK); }
void D_VerifyCertification(Ctx* c) {
    G32(ARG(1)) = 0;
    RET_STD(2, DS_OK);
}

void init() {
    if (g_ds_vt) return;
    g_ds_vt = com::make_vtable("IDirectSound8", {{"QueryInterface", D_QueryInterface}, {"AddRef", D_AddRef},
        {"Release", D_Release}, {"CreateSoundBuffer", D_CreateSoundBuffer}, {"GetCaps", D_GetCaps},
        {"DuplicateSoundBuffer", D_DuplicateSoundBuffer}, {"SetCooperativeLevel", D_SetCooperativeLevel},
        {"Compact", D_Compact}, {"GetSpeakerConfig", D_GetSpeakerConfig}, {"SetSpeakerConfig", D_SetSpeakerConfig},
        {"Initialize", D_Initialize}, {"VerifyCertification", D_VerifyCertification}});
    g_buf_vt = com::make_vtable("IDirectSoundBuffer8", {{"QueryInterface", B_QueryInterface}, {"AddRef", B_AddRef},
        {"Release", B_Release}, {"GetCaps", B_GetCaps}, {"GetCurrentPosition", B_GetCurrentPosition},
        {"GetFormat", B_GetFormat}, {"GetVolume", B_GetVolume}, {"GetPan", B_GetPan},
        {"GetFrequency", B_GetFrequency}, {"GetStatus", B_GetStatus}, {"Initialize", B_Initialize},
        {"Lock", B_Lock}, {"Play", B_Play}, {"SetCurrentPosition", B_SetCurrentPosition},
        {"SetFormat", B_SetFormat}, {"SetVolume", B_SetVolume}, {"SetPan", B_SetPan},
        {"SetFrequency", B_SetFrequency}, {"Stop", B_Stop}, {"Unlock", B_Unlock}, {"Restore", B_Restore},
        {"SetFX", B_SetFX}, {"AcquireResources", B_AcquireResources}, {"GetObjectInPath", B_GetObjectInPath}});
    g_ds_obj = mem::galloc(16);
    G32(g_ds_obj) = g_ds_vt;
    G32(g_ds_obj + 4) = 1;
}

void create(Ctx* c) {
    init();
    G32(ARG(1)) = g_ds_obj;
    LOG("DirectSoundCreate -> %08x", g_ds_obj);
    RET_STD(3, DS_OK);
}

void enumerate(Ctx* c, bool wide) {
    // (lpDSEnumCallback, lpContext): like Windows, the primary driver (NULL GUID) followed by
    // the actual output device with its own GUID.
    static uint32_t prim_w, prim_a, dev_w, dev_a, mod_w, mod_a, guid;
    static bool init = false;
    if (!init) {
        init = true;
        prim_w = mem::galloc(128);
        vfs::write_wstr(prim_w, 64, "Primary Sound Driver");
        prim_a = mem::gstrdup("Primary Sound Driver");
        dev_w = mem::galloc(128);
        vfs::write_wstr(dev_w, 64, "Speakers (Apple Audio)");
        dev_a = mem::gstrdup("Speakers (Apple Audio)");
        mod_w = mem::galloc(128);
        vfs::write_wstr(mod_w, 64, "{0.0.0.00000000}.{deadb00f-0000-4000-8000-000000000001}");
        mod_a = mem::gstrdup("{0.0.0.00000000}.{deadb00f-0000-4000-8000-000000000001}");
        guid = mem::galloc(16);
        const uint8_t g[16] = {0x0f, 0xb0, 0xad, 0xde, 0, 0, 0, 0x40, 0x80, 0, 0, 0, 0, 0, 0, 1};
        memcpy(g_mem + guid, g, 16);
    }
    uint32_t cb = ARG(0), ctx = ARG(1);
    uint32_t more = call_guest(c, cb, {0, wide ? prim_w : prim_a, 0, ctx}, CallConv::Stdcall);
    if (more) call_guest(c, cb, {guid, wide ? dev_w : dev_a, wide ? mod_w : mod_a, ctx}, CallConv::Stdcall);
    RET_STD(2, DS_OK);
}

}  // namespace

HLE(dsound, DirectSoundCreate8) { create(c); }
HLE(dsound, DirectSoundCreate) { create(c); }
HLE(dsound, DirectSoundEnumerateW) { enumerate(c, true); }
HLE(dsound, DirectSoundEnumerateA) { enumerate(c, false); }
HLE(dsound, DirectSoundCaptureCreate8) { RET_STD(3, DSERR_NODRIVER); }
HLE(dsound, DirectSoundCaptureEnumerateW) { RET_STD(2, DS_OK); }
HLE(dsound, DirectSoundCaptureEnumerateA) { RET_STD(2, DS_OK); }
