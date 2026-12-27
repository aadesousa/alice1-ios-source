// The Miles Sound System (mss32.dll) as the engine uses it: a digital driver, "samples" that play a whole WAV
// or MP3 file image with volume, pan, rate and loops, and the 3D samples of a provider (positions, distances).
// Written from the library's public interface; nothing of Miles is in here. Everything is mixed to 44.1 kHz
// stereo by host::mix. MP3 is decoded with minimp3 as playback reaches it.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "third_party/minimp3.h"

#include "host.h"
#include "port.h"
#include "win32.h"

using namespace scimitar;
using namespace scimitar::win32;

namespace {
enum { kFree = 1, kDone = 2, kPlaying = 4, kStopped = 8 };

// Sound data: 16-bit frames, all there (WAV) or decoded as far as playback got (MP3).
struct Sound {
    std::vector<int16_t> pcm;
    int channels = 1, rate = 22050;
    size_t frames = 0;  // the whole length
    std::vector<uint8_t> mp3;
    size_t mp3_at = 0;
    mp3dec_t dec;
    bool decoded_all = true;

    size_t have() const { return pcm.size() / (size_t)channels; }
    void need(size_t frame) {  // decodes until `frame` is there
        while (!decoded_all && have() <= frame) {
            int16_t out[MINIMP3_MAX_SAMPLES_PER_FRAME];
            mp3dec_frame_info_t info;
            const int n = mp3dec_decode_frame(&dec, mp3.data() + mp3_at, (int)(mp3.size() - mp3_at), out, &info);
            mp3_at += (size_t)info.frame_bytes;
            if (n > 0 && info.channels == channels) pcm.insert(pcm.end(), out, out + (size_t)n * channels);
            if (info.frame_bytes == 0 || mp3_at >= mp3.size()) decoded_all = true, frames = have();
        }
    }
};

std::shared_ptr<Sound> load_mp3(const uint8_t* data, size_t size) {
    auto s = std::make_shared<Sound>();
    s->mp3.assign(data, data + size);
    mp3dec_init(&s->dec);
    // The length, from the frame headers alone.
    mp3dec_t scan;
    mp3dec_init(&scan);
    size_t at = 0, total = 0;
    bool first = true;
    for (;;) {
        mp3dec_frame_info_t info;
        const int n = mp3dec_decode_frame(&scan, data + at, (int)(size - at), nullptr, &info);
        if (info.frame_bytes == 0) break;
        at += (size_t)info.frame_bytes;
        if (n > 0) {
            if (first) s->channels = info.channels, s->rate = info.hz, first = false;
            total += (size_t)n;
        }
        if (at >= size) break;
    }
    if (first) return nullptr;
    s->frames = total, s->decoded_all = false;
    return s;
}

std::shared_ptr<Sound> load_wav(const uint8_t* data, size_t size) {
    if (size < 12 || std::memcmp(data, "RIFF", 4) || std::memcmp(data + 8, "WAVE", 4)) return nullptr;
    auto s = std::make_shared<Sound>();
    int tag = 0, bits = 16;
    for (size_t at = 12; at + 8 <= size;) {
        uint32_t n;
        std::memcpy(&n, data + at + 4, 4);
        const uint8_t* body = data + at + 8;
        n = (uint32_t)std::min<size_t>(n, size - at - 8);
        if (!std::memcmp(data + at, "fmt ", 4) && n >= 16) {
            uint16_t v[8];
            std::memcpy(v, body, 16);
            tag = v[0], s->channels = v[1], bits = v[7];
            std::memcpy(&s->rate, body + 4, 4);
        } else if (!std::memcmp(data + at, "data", 4)) {
            if (tag == 0x55) return load_mp3(body, n);
            if (tag != 1 || (bits != 8 && bits != 16) || s->channels < 1 || s->channels > 2) {
                port::log("sound: a WAV of a kind not handled (format %d, %d bits, %d channels)", tag, bits, s->channels);
                return nullptr;
            }
            if (bits == 16) {
                s->pcm.resize(n / 2);
                std::memcpy(s->pcm.data(), body, n & ~1u);
            } else {
                s->pcm.resize(n);
                for (uint32_t k = 0; k < n; k++) s->pcm[k] = (int16_t)((body[k] - 128) << 8);
            }
            s->frames = s->have();
            return s;
        }
        at += 8 + n + (n & 1);
    }
    return nullptr;
}

std::shared_ptr<Sound> load_sound(uint32_t image, uint32_t size) {
    if (!image) return nullptr;
    const uint8_t* p = gptr(image);
    if (!std::memcmp(p, "RIFF", 4)) {
        uint32_t n;
        std::memcpy(&n, p + 4, 4);
        return load_wav(p, size ? size : n + 8);
    }
    return size ? load_mp3(p, size) : nullptr;
}

struct Voice {
    std::shared_ptr<Sound> sound;
    int status = kDone;
    double at = 0;  // in frames
    int volume = 127, pan = 64, loops = 1, rate = 0;
    int64_t loop_start = 0, loop_end = -1;  // frames
    bool is3d = false;
    float pos[3] = {}, min_dist = 1, max_dist = 1000;
};

std::mutex g_lock;
std::map<uint32_t, Voice> g_voices;
uint32_t g_driver = 0, g_error_text = 0;
int g_master = 127;
bool g_started = false;
float g_listener[3] = {}, g_face[3] = {0, 0, 1}, g_up[3] = {0, 1, 0};
std::map<uint32_t, float*> g_objects;  // 3D objects by handle: the listener (samples are voices)
constexpr uint32_t kProvider = 0x72000010u, kListener = 0x72000020u;
bool g_active = true;

uint32_t new_handle() {
    const uint32_t h = galloc(64);
    std::memset(gptr(h), 0, 64);
    return h;
}
Voice* voice(uint32_t h) {
    const auto it = g_voices.find(h);
    return it == g_voices.end() ? nullptr : &it->second;
}

// The gains of a voice on the two speakers, 0..1.
void gains(const Voice& v, float* l, float* r) {
    float vol = v.volume / 127.0f * (g_master / 127.0f), pan = v.pan / 127.0f;
    if (v.is3d) {
        const float d[3] = {v.pos[0] - g_listener[0], v.pos[1] - g_listener[1], v.pos[2] - g_listener[2]};
        const float dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (dist > v.max_dist) vol = 0;
        else if (dist > v.min_dist && dist > 0) vol *= v.min_dist / dist;
        // Miles: x to the right, y up, z ahead; the listener's right is up x face.
        const float right[3] = {g_up[1] * g_face[2] - g_up[2] * g_face[1], g_up[2] * g_face[0] - g_up[0] * g_face[2],
                                g_up[0] * g_face[1] - g_up[1] * g_face[0]};
        const float side = dist > 0 ? (d[0] * right[0] + d[1] * right[1] + d[2] * right[2]) / dist : 0;
        pan = 0.5f + 0.4f * std::clamp(side, -1.0f, 1.0f);
    }
    *l = vol * std::min(1.0f, 2 * (1 - pan)), *r = vol * std::min(1.0f, 2 * pan);
}

template <int N> void stub(Context& c) { ret(c, 0, N); }

// ---- the interface (stdcall; the names carry the size of the arguments) ----
#define MSS(name, words) void mss_##name(Context& c)
#define LOCK std::lock_guard<std::mutex> l(g_lock)

MSS(AIL_startup, 0) { ret(c, 1, 0); }
MSS(AIL_shutdown, 0) {
    LOCK;
    g_voices.clear(), ret(c, 0, 0);
}
MSS(AIL_set_preference, 2) { ret(c, 0, 2); }
MSS(AIL_last_error, 0) {
    if (!g_error_text) g_error_text = guest_strdup("no error");
    ret(c, g_error_text, 0);
}
// AIL_waveOutOpen(driver*, waveout*, device, format): 0 is success
MSS(AIL_waveOutOpen, 4) {
    if (!g_driver) g_driver = new_handle();
    wr(arg(c, 0), g_driver);
    if (arg(c, 1)) wr(arg(c, 1), 0);
    if (!g_started) g_started = true, host::audio_start(host::kAudioRate);
    port::log("sound: the driver is open");
    ret(c, 0, 4);
}
MSS(AIL_waveOutClose, 1) {
    LOCK;
    g_voices.clear(), ret(c, 0, 1);
}
// AIL_digital_configuration(driver, rate*, format*, text)
MSS(AIL_digital_configuration, 4) {
    if (arg(c, 1)) wr(arg(c, 1), (uint32_t)host::kAudioRate);
    if (arg(c, 2)) wr(arg(c, 2), 3);  // 16-bit stereo
    if (arg(c, 3)) put_str(arg(c, 3), 64, "the phone's sound output");
    ret(c, 0, 4);
}
MSS(AIL_digital_CPU_percent, 1) { ret(c, 1, 1); }
MSS(AIL_digital_handle_release, 1) { ret(c, 1, 1); }
MSS(AIL_digital_handle_reacquire, 1) { ret(c, 1, 1); }
MSS(AIL_digital_master_volume, 1) { ret(c, (uint32_t)g_master, 1); }
MSS(AIL_set_digital_master_volume, 2) { g_master = std::clamp((int)arg(c, 1), 0, 127), ret(c, 0, 2); }
MSS(AIL_active_sample_count, 1) {
    LOCK;
    uint32_t n = 0;
    for (const auto& [h, v] : g_voices) n += v.status == kPlaying;
    ret(c, n, 1);
}

uint32_t allocate(bool is3d) {
    LOCK;
    const uint32_t h = new_handle();
    g_voices[h].is3d = is3d;
    return h;
}
void release(uint32_t h) {
    LOCK;
    if (g_voices.erase(h)) gfree(h);
}
void init(Voice& v) {
    const bool is3d = v.is3d;
    v = Voice();
    v.is3d = is3d;
}
void set_status(uint32_t h, int status, bool rewind) {
    LOCK;
    if (Voice* v = voice(h)) {
        if (!v->sound) return;
        v->status = status;
        if (rewind) v->at = 0;
    }
}
uint32_t status_of(uint32_t h) {
    LOCK;
    const Voice* v = voice(h);
    return v ? (uint32_t)v->status : kFree;
}

MSS(AIL_allocate_sample_handle, 1) { ret(c, allocate(false), 1); }
MSS(AIL_release_sample_handle, 1) { release(arg(c, 0)), ret(c, 0, 1); }
MSS(AIL_init_sample, 1) {
    LOCK;
    if (Voice* v = voice(arg(c, 0))) init(*v);
    ret(c, 0, 1);
}
// AIL_set_named_sample_file(sample, name or suffix, file image, size, block): nonzero is success
MSS(AIL_set_named_sample_file, 5) {
    std::shared_ptr<Sound> s = load_sound(arg(c, 2), arg(c, 3));
    LOCK;
    Voice* v = voice(arg(c, 0));
    if (!v || !s) {
        static int told = 0;
        if (told++ < 20) port::log("sound: \"%s\" could not be read (%u bytes)", gstr(arg(c, 1)).c_str(), arg(c, 3));
        return ret(c, 0, 5);
    }
    v->sound = s, v->at = 0, v->rate = s->rate, v->status = kDone, v->loop_start = 0, v->loop_end = -1;
    ret(c, 1, 5);
}
MSS(AIL_start_sample, 1) { set_status(arg(c, 0), kPlaying, true), ret(c, 0, 1); }
MSS(AIL_stop_sample, 1) {
    LOCK;
    if (Voice* v = voice(arg(c, 0)); v && v->status == kPlaying) v->status = kStopped;
    ret(c, 0, 1);
}
MSS(AIL_resume_sample, 1) {
    LOCK;
    if (Voice* v = voice(arg(c, 0)); v && v->status == kStopped) v->status = kPlaying;
    ret(c, 0, 1);
}
MSS(AIL_end_sample, 1) {
    LOCK;
    if (Voice* v = voice(arg(c, 0))) v->status = kDone;
    ret(c, 0, 1);
}
MSS(AIL_sample_status, 1) { ret(c, status_of(arg(c, 0)), 1); }
MSS(AIL_set_sample_volume, 2) {
    LOCK;
    if (Voice* v = voice(arg(c, 0))) v->volume = std::clamp((int)arg(c, 1), 0, 127);
    ret(c, 0, 2);
}
MSS(AIL_set_sample_pan, 2) {
    LOCK;
    if (Voice* v = voice(arg(c, 0))) v->pan = std::clamp((int)arg(c, 1), 0, 127);
    ret(c, 0, 2);
}
MSS(AIL_set_sample_loop_count, 2) {
    LOCK;
    if (Voice* v = voice(arg(c, 0))) v->loops = (int)arg(c, 1);
    ret(c, 0, 2);
}
// AIL_set_sample_loop_block(sample, start, end): byte offsets, end -1 is the end
MSS(AIL_set_sample_loop_block, 3) {
    LOCK;
    if (Voice* v = voice(arg(c, 0)); v && v->sound) {
        const int bytes = 2 * v->sound->channels;
        v->loop_start = (int32_t)arg(c, 1) / bytes;
        v->loop_end = (int32_t)arg(c, 2) < 0 ? -1 : (int32_t)arg(c, 2) / bytes;
    }
    ret(c, 0, 3);
}
MSS(AIL_set_sample_playback_rate, 2) {
    LOCK;
    if (Voice* v = voice(arg(c, 0)); v && (int)arg(c, 1) > 0) v->rate = (int)arg(c, 1);
    ret(c, 0, 2);
}
MSS(AIL_sample_playback_rate, 1) {
    LOCK;
    const Voice* v = voice(arg(c, 0));
    ret(c, v ? (uint32_t)v->rate : 0, 1);
}
MSS(AIL_set_sample_position, 2) {
    LOCK;
    if (Voice* v = voice(arg(c, 0)); v && v->sound) v->at = arg(c, 1) / (2.0 * v->sound->channels);
    ret(c, 0, 2);
}
// AIL_sample_ms_position(sample, total*, current*)
MSS(AIL_sample_ms_position, 3) {
    LOCK;
    const Voice* v = voice(arg(c, 0));
    const double rate = v && v->sound ? v->sound->rate : 1;
    if (arg(c, 1)) wr(arg(c, 1), v && v->sound ? (uint32_t)(v->sound->frames * 1000.0 / rate) : 0);
    if (arg(c, 2)) wr(arg(c, 2), v && v->sound ? (uint32_t)(v->at * 1000.0 / rate) : 0);
    ret(c, 0, 3);
}
MSS(AIL_set_sample_ms_position, 2) {
    LOCK;
    if (Voice* v = voice(arg(c, 0)); v && v->sound) v->at = (int32_t)arg(c, 1) / 1000.0 * v->sound->rate;
    ret(c, 0, 2);
}
MSS(AIL_sample_granularity, 1) {
    LOCK;
    const Voice* v = voice(arg(c, 0));
    ret(c, v && v->sound ? 2u * (uint32_t)v->sound->channels : 2, 1);
}

// ---- 3D: one provider, the port's own mixer ----
// AIL_enumerate_3D_providers(next*, provider*, name*): 0 when there are no more
MSS(AIL_enumerate_3D_providers, 3) {
    const uint32_t next = arg(c, 0);
    if (!port::setting("ALICE1_SOUND_3D", true) || rd(next) != 0) return ret(c, 0, 3);
    static uint32_t name = guest_strdup("Miles Fast 2D Positional Audio");
    wr(next, 1), wr(arg(c, 1), kProvider), wr(arg(c, 2), name);
    ret(c, 1, 3);
}
MSS(AIL_open_3D_provider, 1) { ret(c, 0, 1); }
MSS(AIL_close_3D_provider, 1) { ret(c, 0, 1); }
MSS(AIL_3D_provider_attribute, 3) {
    if (arg(c, 2)) wr(arg(c, 2), 0);
    ret(c, 0, 3);
}
MSS(AIL_set_3D_provider_preference, 3) { ret(c, 0, 3); }
MSS(AIL_set_3D_speaker_type, 2) { ret(c, 0, 2); }
MSS(AIL_set_3D_room_type, 2) { ret(c, 0, 2); }
MSS(AIL_open_3D_listener, 1) { ret(c, kListener, 1); }
MSS(AIL_close_3D_listener, 1) { ret(c, 0, 1); }
// AIL_set_3D_position(object, x, y, z)
MSS(AIL_set_3D_position, 4) {
    LOCK;
    float* p = arg(c, 0) == kListener ? g_listener : voice(arg(c, 0)) ? voice(arg(c, 0))->pos : nullptr;
    if (p) p[0] = arg_f32(c, 1), p[1] = arg_f32(c, 2), p[2] = arg_f32(c, 3);
    ret(c, 0, 4);
}
MSS(AIL_3D_position, 4) {
    LOCK;
    const float* p = arg(c, 0) == kListener ? g_listener : voice(arg(c, 0)) ? voice(arg(c, 0))->pos : nullptr;
    for (int k = 0; k < 3; k++)
        if (p && arg(c, 1 + k)) std::memcpy(gptr(arg(c, 1 + k)), &p[k], 4);
    ret(c, 0, 4);
}
MSS(AIL_set_3D_velocity_vector, 4) { ret(c, 0, 4); }
// AIL_set_3D_orientation(object, face x y z, up x y z)
MSS(AIL_set_3D_orientation, 7) {
    LOCK;
    if (arg(c, 0) == kListener)
        for (int k = 0; k < 3; k++) g_face[k] = arg_f32(c, 1 + k), g_up[k] = arg_f32(c, 4 + k);
    ret(c, 0, 7);
}
MSS(AIL_allocate_3D_sample_handle, 1) { ret(c, allocate(true), 1); }
MSS(AIL_release_3D_sample_handle, 1) { release(arg(c, 0)), ret(c, 0, 1); }
// AIL_set_3D_sample_file(sample, file image): nonzero is success
MSS(AIL_set_3D_sample_file, 2) {
    std::shared_ptr<Sound> s = load_sound(arg(c, 1), 0);
    LOCK;
    Voice* v = voice(arg(c, 0));
    if (!v || !s) return ret(c, 0, 2);
    init(*v);
    v->sound = s, v->rate = s->rate, v->status = kDone;
    ret(c, 1, 2);
}
MSS(AIL_start_3D_sample, 1) { set_status(arg(c, 0), kPlaying, true), ret(c, 0, 1); }
MSS(AIL_stop_3D_sample, 1) { mss_AIL_stop_sample(c); }
MSS(AIL_resume_3D_sample, 1) { mss_AIL_resume_sample(c); }
MSS(AIL_end_3D_sample, 1) { mss_AIL_end_sample(c); }
MSS(AIL_3D_sample_status, 1) { ret(c, status_of(arg(c, 0)), 1); }
MSS(AIL_set_3D_sample_volume, 2) { mss_AIL_set_sample_volume(c); }
// AIL_set_3D_sample_distances(sample, max, min)
MSS(AIL_set_3D_sample_distances, 3) {
    LOCK;
    if (Voice* v = voice(arg(c, 0))) v->max_dist = arg_f32(c, 1), v->min_dist = arg_f32(c, 2);
    ret(c, 0, 3);
}
MSS(AIL_set_3D_sample_loop_count, 2) { mss_AIL_set_sample_loop_count(c); }
MSS(AIL_set_3D_sample_loop_block, 3) { mss_AIL_set_sample_loop_block(c); }
MSS(AIL_set_3D_sample_offset, 2) { mss_AIL_set_sample_position(c); }
MSS(AIL_3D_sample_length, 1) {
    LOCK;
    const Voice* v = voice(arg(c, 0));
    ret(c, v && v->sound ? (uint32_t)(v->sound->frames * 2 * (size_t)v->sound->channels) : 0, 1);
}

struct Named {
    const char* name;
    GuestFn fn;
};
#define N(name) {#name, mss_##name}
const Named kNamed[] = {
    N(AIL_startup), N(AIL_shutdown), N(AIL_set_preference), N(AIL_last_error), N(AIL_waveOutOpen), N(AIL_waveOutClose),
    N(AIL_digital_configuration), N(AIL_digital_CPU_percent), N(AIL_digital_handle_release), N(AIL_digital_handle_reacquire),
    N(AIL_digital_master_volume), N(AIL_set_digital_master_volume), N(AIL_active_sample_count), N(AIL_allocate_sample_handle),
    N(AIL_release_sample_handle), N(AIL_init_sample), N(AIL_set_named_sample_file), N(AIL_start_sample), N(AIL_stop_sample),
    N(AIL_resume_sample), N(AIL_end_sample), N(AIL_sample_status), N(AIL_set_sample_volume), N(AIL_set_sample_pan),
    N(AIL_set_sample_loop_count), N(AIL_set_sample_loop_block), N(AIL_set_sample_playback_rate), N(AIL_sample_playback_rate),
    N(AIL_set_sample_position), N(AIL_sample_ms_position), N(AIL_set_sample_ms_position), N(AIL_sample_granularity),
    N(AIL_enumerate_3D_providers), N(AIL_open_3D_provider), N(AIL_close_3D_provider), N(AIL_3D_provider_attribute),
    N(AIL_set_3D_provider_preference), N(AIL_set_3D_speaker_type), N(AIL_set_3D_room_type), N(AIL_open_3D_listener),
    N(AIL_close_3D_listener), N(AIL_set_3D_position), N(AIL_3D_position), N(AIL_set_3D_velocity_vector), N(AIL_set_3D_orientation),
    N(AIL_allocate_3D_sample_handle), N(AIL_release_3D_sample_handle), N(AIL_set_3D_sample_file), N(AIL_start_3D_sample),
    N(AIL_stop_3D_sample), N(AIL_resume_3D_sample), N(AIL_end_3D_sample), N(AIL_3D_sample_status), N(AIL_set_3D_sample_volume),
    N(AIL_set_3D_sample_distances), N(AIL_set_3D_sample_loop_count), N(AIL_set_3D_sample_loop_block), N(AIL_set_3D_sample_offset),
    N(AIL_3D_sample_length),
};
const GuestFn kStubs[] = {stub<0>, stub<1>, stub<2>, stub<3>, stub<4>, stub<5>, stub<6>, stub<7>, stub<8>, stub<9>};
}  // namespace

bool port::sound_available() { return port::setting("ALICE1_SOUND", true); }

// "_AIL_start_sample@4": the name between the underscore and the at sign; the number is the arguments' bytes.
uint32_t port::mss_proc(const std::string& decorated) {
    static std::map<std::string, uint32_t> made;
    if (const auto it = made.find(decorated); it != made.end()) return it->second;
    const size_t at = decorated.rfind('@');
    const std::string name = decorated.substr(decorated[0] == '_' ? 1 : 0, at == std::string::npos ? at : at - (decorated[0] == '_'));
    GuestFn fn = nullptr;
    for (const Named& n : kNamed)
        if (name == n.name) fn = n.fn;
    if (!fn && at != std::string::npos) {
        const int words = std::atoi(decorated.c_str() + at + 1) / 4;
        if (words >= 0 && words < 10) fn = kStubs[words];
        port::log("sound: %s is answered with 0", decorated.c_str());
    }
    return made[decorated] = fn ? register_host_function(fn, strdup(decorated.c_str())) : 0;
}

void host::set_active(bool on) {
    LOCK;
    g_active = on;
}

void host::mix(int16_t* out, int frames) {
    static std::vector<float> acc;
    acc.assign((size_t)frames * 2, 0.0f);
    {
        LOCK;
        if (g_active)
            for (auto& [h, v] : g_voices) {
                if (v.status != kPlaying || !v.sound) continue;
                Sound& s = *v.sound;
                float l, r;
                gains(v, &l, &r);
                const double step = (double)v.rate / host::kAudioRate;
                for (int k = 0; k < frames; k++) {
                    const int64_t end = v.loops != 1 && v.loop_end >= 0 ? v.loop_end : (int64_t)s.frames;
                    if (v.at >= (double)end) {
                        if (v.loops == 1) {
                            v.status = kDone;
                            break;
                        }
                        if (v.loops > 1) v.loops--;
                        v.at = (double)v.loop_start + (v.at - (double)end);
                        if (v.at >= (double)end) v.at = (double)v.loop_start;
                    }
                    const size_t i = (size_t)v.at;
                    s.need(i + 1);
                    if (i >= s.have()) {  // nothing more could be decoded
                        v.at = (double)end;
                        continue;
                    }
                    const size_t j = i + 1 < s.have() ? i + 1 : i;
                    const float t = (float)(v.at - (double)i);
                    float a, b;
                    if (s.channels == 2) {
                        a = s.pcm[2 * i] + (s.pcm[2 * j] - s.pcm[2 * i]) * t;
                        b = s.pcm[2 * i + 1] + (s.pcm[2 * j + 1] - s.pcm[2 * i + 1]) * t;
                    } else {
                        a = b = s.pcm[i] + (s.pcm[j] - s.pcm[i]) * t;
                    }
                    acc[2 * (size_t)k] += a * l, acc[2 * (size_t)k + 1] += b * r;
                    v.at += step;
                }
            }
    }
    for (int k = 0; k < 2 * frames; k++) out[k] = (int16_t)std::clamp(acc[(size_t)k], -32767.0f, 32767.0f);
}
