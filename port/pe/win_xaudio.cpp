#include <stdlib.h>
#include <string.h>

#include "gone.h"
#include "host_api.h"
#include "win_sound.h"

namespace vp {
namespace pe {
namespace {

constexpr int32_t kOk = 0, kNoInterface = static_cast<int32_t>(0x80004002u), kBadPointer = static_cast<int32_t>(0x80004003u), kNoMemory = static_cast<int32_t>(0x8007000Eu),
                  kBadCall = static_cast<int32_t>(0x88960001u), kNoDevice = static_cast<int32_t>(0x80070490u), kUnsupported = static_cast<int32_t>(0x88890008u);
constexpr uint32_t kEndOfStream = 0x40, kLoopForever = 255, kNoSamples = 0x100, kUseFilter = 8;
constexpr int kVoices = 192, kSends = 4, kOutChannels = 2;

#pragma pack(push, 1)
struct Buffer { uint32_t flags, bytes; const uint8_t* data; uint32_t play_first, play_length, loop_first, loop_length, loops; void* context; };
struct State { void* context; uint32_t queued; uint64_t played; };
struct Send { uint32_t flags; struct Voice* to; };
struct Sends { uint32_t count; const Send* list; };
struct EffectDesc { void* effect; int32_t initial_state; uint32_t out_channels; };
struct EffectChain { uint32_t count; const EffectDesc* list; };
struct Details { uint32_t created, active, channels, rate; };
#pragma pack(pop)
static_assert(sizeof(Buffer) == 44 && sizeof(State) == 20 && sizeof(Send) == 12 && sizeof(Sends) == 12 &&
              sizeof(EffectDesc) == 16 && sizeof(EffectChain) == 12, "xaudio2.h");

using Entry = void*;
struct Filter { uint32_t kind; float cut, width; };
struct Callback { const Entry* table; };
struct Out { Voice* to; SoundGain gain; };
struct Voice {
    const Entry* table;
    enum Kind { Source, Submix, Master } kind;
    struct Engine* engine;
    uint32_t serial, flags, channels, rate;
    float volume, times, sides[2], every[8];
    Filter filter;
    Out outs[kSends];
    int out_count;
    bool has_effect;
    uint32_t effect_count;
    bool effect_on[kSends];
    uint8_t effect_params[64];
    uint32_t effect_param_size;
    int voice;
    bool on;
    uint32_t frame_size;
    const Callback* told;
    struct Record { void* context; bool last, begun; } records[kSoundQueue];
    uint32_t next_record;
};
struct Engine { const Entry* table; uint32_t refs; bool running; };
Voice* g_voices[kVoices];
uint32_t g_serial;
volatile int g_lock;

struct Guard {
    Guard() { while (__atomic_test_and_set(&g_lock, __ATOMIC_ACQUIRE)) {} }
    ~Guard() { __atomic_clear(&g_lock, __ATOMIC_RELEASE); }
};

void once(bool& told, const char* what) {
    if (!told) told = true, logf("[pe] XAudio2: el mod pide %s, sin hacer", what);
}
bool alive_locked(const Voice* v) {
    for (const Voice* one : g_voices)
        if (one && one == v) return true;
    return false;
}

SoundGain times(const SoundGain& a, const SoundGain& b) {
    SoundGain r;
    for (int c = 0; c < 2; c++) r.to_left[c] = a.to_left[0] * b.to_left[c] + a.to_left[1] * b.to_right[c], r.to_right[c] = a.to_right[0] * b.to_left[c] + a.to_right[1] * b.to_right[c];
    return r;
}
SoundGain gain_of_locked(const Voice& v, int depth) {
    const SoundGain own = {{v.volume * v.sides[0], 0.f}, {0.f, v.volume * v.sides[1]}};
    if (v.kind == Voice::Master) return own;
    bool has_dry = false;
    for (int i = 0; i < v.out_count; i++) {
        const Voice* const to = v.outs[i].to;
        if (alive_locked(to) && !(to->kind == Voice::Submix && to->has_effect)) has_dry = true;
    }
    SoundGain sum = {};
    for (int i = 0; i < v.out_count && depth < 8; i++) {
        const Out& o = v.outs[i];
        if (!alive_locked(o.to)) continue;
        // Skip wet-only effect submixes when a dry path exists so dry gain does not double and clip.
        if (has_dry && o.to->kind == Voice::Submix && o.to->has_effect) continue;
        const SoundGain one = times(times(gain_of_locked(*o.to, depth + 1), o.gain), own);
        for (int c = 0; c < 2; c++) sum.to_left[c] += one.to_left[c], sum.to_right[c] += one.to_right[c];
    }
    return sum;
}
void apply_gain_locked() {
    for (const Voice* v : g_voices)
        if (v && v->voice) sound_gain(v->voice, gain_of_locked(*v, 0));
}
SoundGain usual_gain(uint32_t from, uint32_t to) {
    if (to == 1 && from > 1) return {{0.5f, 0.5f}, {0.5f, 0.5f}};
    return {{1.f, 0.f}, {0.f, 1.f}};
}
void apply_run_locked() {
    for (const Voice* v : g_voices)
        if (v && v->voice) sound_run(v->voice, v->on && v->engine->running);
}

Voice::Record& record_of(Voice& v, uint64_t tag) { return v.records[tag % kSoundQueue]; }
bool busy_locked(Voice& v) {
    SoundNow now;
    if (!v.told || !v.voice) return false;
    return sound_waiting(v.voice) || (v.on && v.engine->running && sound_now(v.voice, &now) && now.queued && !record_of(v, now.tag).begun);
}
bool any_busy(void*) {
    const Guard g;
    for (Voice* v : g_voices)
        if (v && busy_locked(*v)) return true;
    return false;
}
void drop_done(Voice& v) {
    uint64_t tag;
    while (!v.told && sound_done(v.voice, &tag)) {}
}
template <class... A> void call(const Callback* c, int which, A... a) { reinterpret_cast<MsFn<void, const Callback*, A...>>(c->table[which])(c, a...); }
bool tell_one(int index) {
    constexpr int kStreamEnd = 2, kBegin = 3, kEnd = 4;
    const Callback* c = nullptr;
    Voice* v = nullptr;
    uint32_t serial = 0;
    Voice::Record rec = {};
    bool done_buf = false;
    {
        const Guard g;
        v = g_voices[index];
        if (!v || !busy_locked(*v)) return false;
        c = v->told;
        serial = v->serial;
        uint64_t tag = 0;
        SoundNow now = {};
        if (sound_done(v->voice, &tag)) {
            rec = record_of(*v, tag);
            done_buf = true;
        } else if (sound_now(v->voice, &now) && now.queued) {
            Voice::Record& r = record_of(*v, now.tag);
            r.begun = true;
            rec = r;
        } else {
            return false;
        }
    }
    if (!done_buf) {
        call(c, kBegin, rec.context);
        return true;
    }
    const auto still = [&] {
        const Guard g;
        return alive_locked(v) && v->serial == serial;
    };
    if (!rec.begun) call(c, kBegin, rec.context);
    if (still()) call(c, kEnd, rec.context);
    if (rec.last && still()) call(c, kStreamEnd);
    return true;
}
void pump() {
    for (int i = 0; i < kVoices; i++)
        while (tell_one(i)) {}
}
constexpr SoundPump kPump = {&any_busy, &pump};

void GetVoiceDetails(Voice* v, Details* d) {
    const Guard g;
    if (!v || !d) return;
    *d = {v->flags, v->flags, v->channels, v->rate};
}
int32_t set_output_voices_locked(Voice* v, const Sends* sends) {
    if (!v || v->kind == Voice::Master) return kBadCall;
    Out outs[kSends] = {};
    int n = 0;
    if (sends) {
        if (sends->count > kSends || (sends->count && !sends->list)) return kBadCall;
        for (; n < static_cast<int>(sends->count); n++) {
            Voice* const to = sends->list[n].to;
            if (!alive_locked(to) || to->kind == Voice::Source) return kBadCall;
            outs[n] = {to, usual_gain(v->channels, to->channels)};
        }
    } else {
        for (Voice* to : g_voices)
            if (to && !n && to->kind == Voice::Master && to->engine == v->engine) outs[n++] = {to, usual_gain(v->channels, to->channels)};
        if (!n) return kBadCall;
    }
    memcpy(v->outs, outs, sizeof outs), v->out_count = n;
    apply_gain_locked();
    return kOk;
}
int32_t SetOutputVoices(Voice* v, const Sends* sends) {
    const Guard g;
    return set_output_voices_locked(v, sends);
}
int32_t set_effect_chain_locked(Voice* v, const EffectChain* chain) {
    static bool told;
    if (chain && chain->count && !chain->list) return kBadCall;
    if (chain && chain->count) once(told, "efectos");
    if (!v) return kOk;
    v->has_effect = chain && chain->count > 0;
    v->effect_count = chain ? (chain->count < kSends ? chain->count : static_cast<uint32_t>(kSends)) : 0u;
    memset(v->effect_on, 0, sizeof v->effect_on);
    v->effect_param_size = 0;
    for (uint32_t i = 0; i < v->effect_count; i++)
        v->effect_on[i] = chain->list[i].initial_state != 0;
    apply_gain_locked();
    return kOk;
}
int32_t SetEffectChain(Voice* v, const EffectChain* chain) {
    const Guard g;
    return set_effect_chain_locked(v, chain);
}
int32_t EnableEffect(Voice* v, uint32_t idx, uint32_t) {
    const Guard g;
    if (!v || idx >= v->effect_count) return kBadCall;
    v->effect_on[idx] = true;
    return kOk;
}
int32_t DisableEffect(Voice* v, uint32_t idx, uint32_t) {
    const Guard g;
    if (!v || idx >= v->effect_count) return kBadCall;
    v->effect_on[idx] = false;
    return kOk;
}
void GetEffectState(Voice* v, uint32_t idx, int* on) {
    const Guard g;
    if (!on) return;
    *on = v && idx < v->effect_count && v->effect_on[idx] ? 1 : 0;
}
int32_t SetEffectParameters(Voice* v, uint32_t idx, const void* params, uint32_t size, uint32_t) {
    const Guard g;
    if (!v || !params || idx >= v->effect_count) return kBadCall;
    const uint32_t copy = size < sizeof v->effect_params ? size : static_cast<uint32_t>(sizeof v->effect_params);
    memcpy(v->effect_params, params, copy);
    v->effect_param_size = copy;
    return kOk;
}
int32_t GetEffectParameters(Voice* v, uint32_t idx, void* out, uint32_t size) {
    const Guard g;
    if (!out) return kBadCall;
    memset(out, 0, size);
    if (!v || idx >= v->effect_count) return kBadCall;
    const uint32_t copy = size < v->effect_param_size ? size : v->effect_param_size;
    if (copy) memcpy(out, v->effect_params, copy);
    return kOk;
}
int32_t SetFilterParameters(Voice* v, const Filter* f, uint32_t) {
    static bool told;
    if (!v || !f) return kBadCall;
    const Guard g;
    if (!(v->flags & kUseFilter)) return kOk;
    v->filter = *f;
    if (v->voice) sound_filter(v->voice, {static_cast<int>(f->kind), f->cut, f->width});
    else if (f->kind || f->cut < 1.f) once(told, "un filtro en una mezcla");
    return kOk;
}
void GetFilterParameters(Voice* v, Filter* f) {
    const Guard g;
    if (v && f) *f = v->filter;
}
int32_t SetOutputFilterParameters(Voice*, Voice*, const Filter* f, uint32_t) {
    static bool told;
    if (f && (f->kind || f->cut < 1.f)) once(told, "un filtro en una salida");
    return kOk;
}
void GetOutputFilterParameters(Voice*, Voice*, Filter* f) { if (f) *f = {0, 1.f, 1.f}; }
bool number(float v) { return v > -16777216.f && v < 16777216.f; }
int32_t SetVolume(Voice* v, float volume, uint32_t) {
    if (!v || !number(volume)) return kBadCall;
    const Guard g;
    v->volume = volume;
    apply_gain_locked();
    return kOk;
}
void GetVolume(Voice* v, float* volume) {
    const Guard g;
    if (v && volume) *volume = v->volume;
}
int32_t SetChannelVolumes(Voice* v, uint32_t channels, const float* volumes, uint32_t) {
    if (!v || !volumes || channels != v->channels || channels > 8) return kBadCall;
    const Guard g;
    memcpy(v->every, volumes, channels * sizeof(float));
    v->sides[0] = volumes[0], v->sides[1] = volumes[channels > 1];
    apply_gain_locked();
    return kOk;
}
void GetChannelVolumes(Voice* v, uint32_t channels, float* volumes) {
    const Guard g;
    if (v && volumes) memcpy(volumes, v->every, (channels < 8 ? channels : 8) * sizeof(float));
}
Out* out_to(Voice* v, const Voice* to) {
    for (int i = 0; i < v->out_count; i++)
        if (v->outs[i].to == to || (!to && v->out_count == 1)) return &v->outs[i];
    return nullptr;
}
int32_t SetOutputMatrix(Voice* v, Voice* to, uint32_t from_count, uint32_t to_count, const float* m, uint32_t) {
    if (!v || !m) return kBadCall;
    const Guard g;
    Out* const o = out_to(v, to);
    if (!o || from_count != v->channels || to_count != o->to->channels) return kBadCall;
    const float* const right = to_count > 1 ? m + from_count : m;
    if (from_count == 1) o->gain = {{m[0], 0.f}, {0.f, right[0]}};
    else o->gain = {{m[0], m[1]}, {right[0], right[1]}};
    apply_gain_locked();
    return kOk;
}
void GetOutputMatrix(Voice* v, Voice* to, uint32_t from_count, uint32_t to_count, float* m) {
    if (!v || !m) return;
    const Guard g;
    const Out* const o = out_to(v, to);
    if (!o) return;
    memset(m, 0, sizeof(float) * from_count * to_count);
    for (uint32_t side = 0; side < to_count && side < 2; side++) {
        const float* const g_side = side ? o->gain.to_right : o->gain.to_left;
        if (from_count == 1) m[side] = g_side[side];
        else m[side * from_count] = g_side[0], m[side * from_count + 1] = g_side[1];
    }
}
void destroy_voice_locked(Voice* v) {
    for (Voice*& slot : g_voices) {
        if (slot != v || !v) continue;
        slot = nullptr;
        if (v->voice) sound_close(v->voice);
        free(v);
        apply_gain_locked();
        return;
    }
}
void DestroyVoice(Voice* v) {
    const Guard g;
    destroy_voice_locked(v);
}

int32_t Start(Voice* v, uint32_t, uint32_t) {
    if (!v) return kBadCall;
    const Guard g;
    v->on = true;
    apply_run_locked();
    return kOk;
}
int32_t Stop(Voice* v, uint32_t, uint32_t) {
    if (!v) return kBadCall;
    const Guard g;
    v->on = false;
    apply_run_locked();
    return kOk;
}
int32_t SubmitSourceBuffer(Voice* v, const Buffer* b, const void*) {
    if (!v || !b || !b->data) return kBadCall;
    const Guard g;
    const uint32_t all = b->bytes / v->frame_size;
    if (b->play_first >= all || b->play_length > all - b->play_first) return kBadCall;
    drop_done(*v);
    SoundPart part = {};
    part.data = b->data, part.first = b->play_first, part.frames = b->play_length ? b->play_length : all - b->play_first;
    part.last = b->flags & kEndOfStream, part.tag = v->next_record;
    if (b->loops) {
        const uint32_t from = b->loop_first > b->play_first ? b->loop_first - b->play_first : 0;
        part.loops = b->loops >= kLoopForever ? kSoundForever : b->loops, part.loop_first = from;
        if (from >= part.frames) return kBadCall;
        part.loop_frames = b->loop_length < part.frames - from ? b->loop_length : 0;
    }
    record_of(*v, part.tag) = {b->context, part.last, false};
    return sound_queue(v->voice, part) ? v->next_record++, kOk : kBadCall;
}
int32_t FlushSourceBuffers(Voice* v) {
    if (!v) return kBadCall;
    const Guard g;
    sound_flush(v->voice);
    drop_done(*v);
    return kOk;
}
int32_t Discontinuity(Voice*) { return kOk; }
int32_t ExitLoop(Voice* v, uint32_t) {
    if (!v) return kBadCall;
    const Guard g;
    sound_exit_loop(v->voice);
    return kOk;
}
void GetState(Voice* v, State* s, uint32_t flags) {
    if (!v || !s) return;
    const Guard g;
    SoundNow now = {};
    drop_done(*v), sound_now(v->voice, &now);
    *s = {now.queued ? record_of(*v, now.tag).context : nullptr, static_cast<uint32_t>(now.queued), flags & kNoSamples ? 0 : now.played};
}
int32_t SetFrequencyRatio(Voice* v, float times, uint32_t) {
    if (!v || !number(times)) return kBadCall;
    const Guard g;
    v->times = times;
    sound_speed(v->voice, times);
    return kOk;
}
void GetFrequencyRatio(Voice* v, float* times) {
    const Guard g;
    if (v && times) *times = v->times;
}
int32_t SetSourceSampleRate(Voice* v, uint32_t rate) {
    if (!v) return kBadCall;
    const Guard g;
    sound_speed(v->voice, v->times * static_cast<float>(rate) / static_cast<float>(v->rate));
    return kOk;
}

int32_t GetChannelMask(Voice*, uint32_t* mask) { return mask ? (*mask = 3, kOk) : kBadCall; }

#define VP_ENTRY(f) reinterpret_cast<void*>(&Ms<&f>::call)
#define VP_VOICE                                                                                                                             \
    VP_ENTRY(GetVoiceDetails), VP_ENTRY(SetOutputVoices), VP_ENTRY(SetEffectChain), VP_ENTRY(EnableEffect), VP_ENTRY(DisableEffect),         \
        VP_ENTRY(GetEffectState), VP_ENTRY(SetEffectParameters), VP_ENTRY(GetEffectParameters), VP_ENTRY(SetFilterParameters),               \
        VP_ENTRY(GetFilterParameters), VP_ENTRY(SetOutputFilterParameters), VP_ENTRY(GetOutputFilterParameters), VP_ENTRY(SetVolume),        \
        VP_ENTRY(GetVolume), VP_ENTRY(SetChannelVolumes), VP_ENTRY(GetChannelVolumes), VP_ENTRY(SetOutputMatrix), VP_ENTRY(GetOutputMatrix), \
        VP_ENTRY(DestroyVoice)
const Entry kSubmixTable[] = {VP_VOICE}, kMasterTable[] = {VP_VOICE, VP_ENTRY(GetChannelMask)};
const Entry kSourceTable[] = {VP_VOICE, VP_ENTRY(Start), VP_ENTRY(Stop), VP_ENTRY(SubmitSourceBuffer), VP_ENTRY(FlushSourceBuffers), VP_ENTRY(Discontinuity),
                              VP_ENTRY(ExitLoop), VP_ENTRY(GetState), VP_ENTRY(SetFrequencyRatio), VP_ENTRY(GetFrequencyRatio), VP_ENTRY(SetSourceSampleRate)};
static_assert(sizeof kSubmixTable == 19 * 8 && sizeof kSourceTable == 29 * 8 && sizeof kMasterTable == 20 * 8, "xaudio2.h");

int32_t add_voice_locked(Engine* e, Voice::Kind kind, const Entry* table, uint32_t channels, uint32_t rate, uint32_t flags, const Sends* sends, Voice** out) {
    for (Voice*& slot : g_voices) {
        if (slot) continue;
        Voice* const v = static_cast<Voice*>(malloc(sizeof(Voice)));
        if (!v) return kNoMemory;
        memset(static_cast<void*>(v), 0, sizeof *v);
        v->table = table, v->kind = kind, v->engine = e, v->serial = ++g_serial, v->flags = flags, v->channels = channels, v->rate = rate;
        v->volume = v->times = v->sides[0] = v->sides[1] = 1.f, v->filter = {0, 1.f, 1.f};
        for (float& one : v->every) one = 1.f;
        slot = v;
        const int32_t result = kind == Voice::Master ? kOk : set_output_voices_locked(v, sends);
        if (result) return destroy_voice_locked(v), result;
        return *out = v, kOk;
    }
    return kNoMemory;
}
int32_t QueryInterface(Engine* e, const uint32_t* id, void** out) {
    if (!out) return kBadPointer;
    const bool unknown = id && !id[0] && !id[1] && id[2] == 0xC0 && id[3] == 0x46000000, ours = id && (id[0] == 0x2B02E3CF || id[0] == 0x60D8DAC8);
    return unknown || ours ? *out = e, e->refs++, kOk : (*out = nullptr, kNoInterface);
}
uint32_t AddRef(Engine* e) { return ++e->refs; }
uint32_t Release(Engine* e) {
    if (--e->refs) return e->refs;
    {
        const Guard g;
        for (Voice* v : g_voices)
            if (v && v->engine == e) destroy_voice_locked(v);
    }
    return free(e), 0;
}
int32_t RegisterForCallbacks(Engine*, void*) { return kOk; }
void UnregisterForCallbacks(Engine*, void*) {}
int32_t CreateSourceVoice(Engine* e, Voice** out, const WaveFormat* format, uint32_t flags, float, const Callback* told, const Sends* sends, const EffectChain* effects) {
    SoundFormat f;
    if (!out || !format) return kBadCall;
    if (!wave_format(format, &f)) return logf("[pe] XAudio2: formato %u, %u bits, %u canales: no se entiende", format->tag, format->bits, format->channels), kUnsupported;
    Voice* v = nullptr;
    {
        const Guard g;
        if (const int32_t result = add_voice_locked(e, Voice::Source, kSourceTable, f.channels, f.rate, flags, sends, &v)) return result;
        v->frame_size = f.channels * (f.bits / 8u), v->told = told, v->voice = sound_open(f);
        if (!v->voice) return destroy_voice_locked(v), logf("[pe] XAudio2: no caben mas sonidos"), kNoMemory;
        set_effect_chain_locked(v, effects);
    }
    if (told) sound_pump(&kPump);
    return *out = v, kOk;
}
int32_t CreateSubmixVoice(Engine* e, Voice** out, uint32_t channels, uint32_t rate, uint32_t flags, uint32_t, const Sends* sends, const EffectChain* effects) {
    if (!out || !channels || channels > 8) return kBadCall;
    const Guard g;
    Voice* v = nullptr;
    if (const int32_t result = add_voice_locked(e, Voice::Submix, kSubmixTable, channels, rate, flags, sends, &v)) return result;
    set_effect_chain_locked(v, effects);
    return *out = v, kOk;
}
int32_t CreateMasteringVoice(Engine* e, Voice** out, uint32_t, uint32_t rate, uint32_t flags, const wchar_t*, const EffectChain* effects, uint32_t) {
    if (!out) return kBadCall;
    if (!host_sound()) return kNoDevice;
    const Guard g;
    Voice* v = nullptr;
    if (const int32_t result = add_voice_locked(e, Voice::Master, kMasterTable, kOutChannels, rate ? rate : kSoundRate, flags, nullptr, &v)) return result;
    set_effect_chain_locked(v, effects);
    return *out = v, kOk;
}
int32_t StartEngine(Engine* e) {
    const Guard g;
    e->running = true;
    apply_run_locked();
    return kOk;
}
void StopEngine(Engine* e) {
    const Guard g;
    e->running = false;
    apply_run_locked();
}
int32_t CommitChanges(Engine*, uint32_t) { return kOk; }
void GetPerformanceData(Engine*, void* out) { if (out) memset(out, 0, 14 * sizeof(uint32_t)); }
void SetDebugConfiguration(Engine*, const void*, void*) {}
const Entry kEngineTable[] = {VP_ENTRY(QueryInterface), VP_ENTRY(AddRef), VP_ENTRY(Release), VP_ENTRY(RegisterForCallbacks), VP_ENTRY(UnregisterForCallbacks),
                              VP_ENTRY(CreateSourceVoice), VP_ENTRY(CreateSubmixVoice), VP_ENTRY(CreateMasteringVoice), VP_ENTRY(StartEngine), VP_ENTRY(StopEngine),
                              VP_ENTRY(CommitChanges), VP_ENTRY(GetPerformanceData), VP_ENTRY(SetDebugConfiguration)};

int32_t XAudio2Create(Engine** out, uint32_t, uint32_t) {
    if (!out) return kBadPointer;
    Engine* const e = static_cast<Engine*>(malloc(sizeof(Engine)));
    if (!e) return *out = nullptr, kNoMemory;
    *e = {kEngineTable, 1, true};
    return *out = e, kOk;
}
int32_t XAudio2CreateWithVersionInfo(Engine** out, uint32_t flags, uint32_t cores, uint32_t) { return XAudio2Create(out, flags, cores); }

const Row kRows[] = {VP_ROW(XAudio2Create), VP_ROW(XAudio2CreateWithVersionInfo)};
const Table kTable = table_of(kRows);

}

const Table* xaudio_table() { return &kTable; }
void xaudio_forget(const Gone& g) {
    const Guard guard;
    for (Voice* const v : g_voices)
        if (v && v->told && (g.holds(v->told) || g.holds(v->told->table))) destroy_voice_locked(v);
}

}
}
