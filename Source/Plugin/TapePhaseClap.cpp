// TapePhaseClap.cpp
// TB Tape Phase (tape phasing with two cassette decks) as a CLAP plugin.
// clap-wrapper builds the VST3 and AU versions from this same code, so all
// three formats behave identically, and the same as the Mountain Lion build.
//
// - One pair of decks for both channels (a stereo cassette: one transport, one
//   set of motors). A mono source is processed once and copied.
// - Latency: the decks' common 30 ms delay, reported through the latency extension.
// - RELEASE is momentary: a rising edge re-cues both decks. With CUE ON PLAY on,
//   the host's transport starting does the same.
// - BYPASS is the plugin's own parameter (not flagged as the host's bypass): it
//   fades to the dry input delayed by the latency, so nothing jumps, then passes
//   it bit for bit. Presets leave it, RELEASE and the deck keys alone.
//
// Threads:
//  - Audio thread: process() / flush(). Only these touch the DSP.
//  - Main thread: parameter info, state, the panel and presets.
//  Parameter values live in atomics both sides can read. Changes from the panel
//  (or a loaded state) travel to the audio thread through a lock-free FIFO and
//  are reported to the host as gesture/value events.

#include <clap/clap.h>

#include "Editor.h"
#include "Params.h"
#include "Presets.h"
#include "TapePhaseClap.h"
#include "../DSP/TapePhase.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <strings.h>
#include <cstdint>

#if defined(__SSE__) || defined(__x86_64__) || defined(_M_X64)
  #include <xmmintrin.h>
  #define TBTAPEPHASE_HAVE_SSE 1
#endif

using namespace tbtapephase;

namespace
{

const char* const kPluginId = "com.tonybuzzcock.tb-tape-phase";

const char* const kFeatures[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_FLANGER, CLAP_PLUGIN_FEATURE_PHASER,
                                  CLAP_PLUGIN_FEATURE_STEREO, nullptr };

const clap_plugin_descriptor_t kDescriptor = {
    CLAP_VERSION_INIT,
    kPluginId,
    "TB Tape Phase",
    "TB",
    "https://github.com/tonybuzzcock/TB-TAPE-PHASE-2026-MAC",
    "",
    "",
    "1.0.0",
    "Through-zero tape phasing with two cassette decks",
    kFeatures
};

// Full names for hosts that show more than 8 characters, and a group per section.
const char* const kLongNames[kNumParams] = {
    "Deck A Pause", "Deck A Speed", "Deck A Wow & Flutter", "Deck A Tape Age",
    "Offset", "Drift", "Balance", "Deck B Polarity", "Release",
    "Deck B Pause", "Deck B Speed", "Deck B Wow & Flutter", "Deck B Tape Age",
    "At End", "Cue On Play", "Input", "Output", "Bypass"
};
const char* const kModules[kNumParams] = {
    "Deck A", "Deck A", "Deck A", "Deck A",
    "Phasing", "Phasing", "Phasing", "Phasing", "Phasing",
    "Deck B", "Deck B", "Deck B", "Deck B",
    "Plugin", "Plugin", "Plugin", "Plugin", "Plugin"
};

const char* const kEndNames[3] = { "Hold", "Loop", "Bounce" };

bool isStepped (int i)
{
    const int k = kParamKind[i];
    return k == kPauseSw || k == kPolaritySw || k == kTrigger || k == kEndSel || k == kSwitch || k == kBypassSw;
}

double plainMax (int i) { return kParamKind[i] == kEndSel ? 2.0 : 1.0; }

// The host sees plain values: 0..1, switches 0 or 1, AT END 0..2.
double toPlain (int i, float internal)
{
    if (kParamKind[i] == kEndSel) return (double) endIndex (internal);
    if (isStepped (i)) return isOn (internal) ? 1.0 : 0.0;
    return internal;
}

float fromPlain (int i, double plain)
{
    if (! (plain == plain)) return kDefaults[i];
    if (kParamKind[i] == kEndSel)
    {
        const double r = plain < 0.0 ? 0.0 : (plain > 2.0 ? 2.0 : plain);
        return endValue ((int) (r + 0.5));
    }
    double v = plain < 0.0 ? 0.0 : (plain > 1.0 ? 1.0 : plain);
    if (isStepped (i)) v = v >= 0.5 ? 1.0 : 0.0;
    return (float) v;
}

// Readouts never show minus zero (it would read back as plus zero)
inline double noNegZero (double x, double step) { return std::fabs (x) < 0.5 * step ? 0.0 : x; }

// Display text. The panel's readout takes it as the 10.8.5 build shows it (it
// adds its own units); hosts get the unit too.
void formatValue (int i, float v, char* buf, size_t size, bool withUnit)
{
    switch (kParamKind[i])
    {
        case kPauseSw:    std::snprintf (buf, size, "%s", isOn (v) ? "Pause" : "Play"); break;
        case kSpeedPct:   std::snprintf (buf, size, withUnit ? "%+.2f %%" : "%+.2f", noNegZero (speedPct (v), 0.01)); break;
        case kKnob:       std::snprintf (buf, size, "%.1f", v * 10.0); break;
        case kOffsetMs:   std::snprintf (buf, size, withUnit ? "%+.1f ms" : "%+.1f", noNegZero (offsetMs (v), 0.1)); break;
        case kBalanceSel:
        {
            const int pct = (int) std::floor (std::fabs (v - 0.5) * 200.0 + 0.5);    // rounded, so the text reads back
            if (pct == 0)      std::snprintf (buf, size, "A = B");
            else if (v < 0.5f) std::snprintf (buf, size, "A %d", pct);
            else               std::snprintf (buf, size, "B %d", pct);
        }
            break;
        case kPolaritySw: std::snprintf (buf, size, "%s", isOn (v) ? "Invert" : "Normal"); break;
        case kTrigger:    std::snprintf (buf, size, "%s", isOn (v) ? "Release" : "-"); break;
        case kEndSel:     std::snprintf (buf, size, "%s", kEndNames[endIndex (v)]); break;
        case kSwitch:     std::snprintf (buf, size, "%s", isOn (v) ? "On" : "Off"); break;
        case kBypassSw:   std::snprintf (buf, size, "%s", isOn (v) ? "Bypass" : "In"); break;
        case kDb12:       std::snprintf (buf, size, withUnit ? "%+.1f dB" : "%+.1f", noNegZero ((v * 2.0 - 1.0) * kInputRangeDb, 0.1)); break;
        case kDb24:       std::snprintf (buf, size, withUnit ? "%+.1f dB" : "%+.1f", noNegZero ((v * 2.0 - 1.0) * kOutputRangeDb, 0.1)); break;
        default:          if (size) buf[0] = 0; break;
    }
}

bool matchWord (const char* text, const char* const* words)
{
    for (int w = 0; words[w]; ++w) if (! strcasecmp (text, words[w])) return true;
    return false;
}

// Single-producer (main thread) / single-consumer (audio thread) queue.
struct ParamMsg { int16_t index; uint8_t kind; float value; };
enum { kMsgValue = 0, kMsgBegin, kMsgEnd, kMsgValueQuiet };   // quiet: state load, host already knows

class MsgQueue
{
public:
    MsgQueue() : head (0), tail (0) {}
    bool push (const ParamMsg& m)
    {
        const unsigned h = head.load (std::memory_order_relaxed);
        const unsigned n = (h + 1) & (kSize - 1);
        if (n == tail.load (std::memory_order_acquire)) return false;   // full
        buf[h] = m;
        head.store (n, std::memory_order_release);
        return true;
    }
    bool pop (ParamMsg& m)
    {
        const unsigned t = tail.load (std::memory_order_relaxed);
        if (t == head.load (std::memory_order_acquire)) return false;
        m = buf[t];
        tail.store ((t + 1) & (kSize - 1), std::memory_order_release);
        return true;
    }
private:
    enum { kSize = 1024 };
    ParamMsg buf[kSize];
    std::atomic<unsigned> head, tail;
};

//==============================================================================
class Plugin : public EditorHost
{
public:
    explicit Plugin (const clap_host_t* h)
        : host (h), hostParams (nullptr), hostLatency (nullptr), active (false), sampleRate (44100.0),
          editor (nullptr), guiCreated (false)
    {
        std::memset (&plugin, 0, sizeof (plugin));
        plugin.desc = &kDescriptor;
        plugin.plugin_data = this;
        plugin.init = &sInit;
        plugin.destroy = &sDestroy;
        plugin.activate = &sActivate;
        plugin.deactivate = &sDeactivate;
        plugin.start_processing = &sStartProcessing;
        plugin.stop_processing = &sStopProcessing;
        plugin.reset = &sReset;
        plugin.process = &sProcess;
        plugin.get_extension = &sGetExtension;
        plugin.on_main_thread = &sOnMainThread;

        for (int i = 0; i < kNumParams; ++i) values[i].store (kDefaults[i]);
        reportedLatency = (uint32_t) unit.latencySamples();
    }

    ~Plugin()
    {
#if defined(__APPLE__)
        if (editor) editorClose (editor);
#endif
    }

    clap_plugin_t plugin;

    //--------------------------------------------------------------------------
    // EditorHost (main thread)
    float getParam (int index) const override
    {
        return (index >= 0 && index < kNumParams) ? values[index].load (std::memory_order_relaxed) : 0.0f;
    }
    void getParamDisplay (int index, char* text) const override
    {
        if (index < 0 || index >= kNumParams) { text[0] = 0; return; }
        formatValue (index, getParam (index), text, 9, false);
    }
    float getMeter (int which) const override
    {
        switch (which)
        {
            case kMeterOffset:  return (float) unit.currentOffsetMs();
            case kMeterLevelA:  return (float) unit.deckLevel (0);
            case kMeterLevelB:  return (float) unit.deckLevel (1);
            case kMeterRunning: return running.load (std::memory_order_relaxed) ? 1.0f : 0.0f;
            case kMeterCues:    return (float) unit.cueCount();
            case kMeterRate:    return (float) unit.relativeSpeedPct();
            case kMeterBlocks:  return (float) (blocks.load (std::memory_order_relaxed) & 0xFFFFF);
            default:            return 0.0f;
        }
    }
    void guiBeginEdit (int index) override { queue (index, kMsgBegin, 0.0f); }
    void guiEndEdit (int index) override   { queue (index, kMsgEnd, 0.0f); requestFlush(); }
    void guiSetParam (int index, float v) override
    {
        if (index < 0 || index >= kNumParams) return;
        v = fromPlain (index, toPlain (index, v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v)));
        values[index].store (v);
        queue (index, kMsgValue, v);
        requestFlush();
    }

    void refreshPresets() override { presets.load(); }
    bool presetExists (int slot) const override { return presets.has (slot); }
    bool savePreset (int slot) override
    {
        float v[kNumParams];
        for (int i = 0; i < kNumParams; ++i) v[i] = getParam (i);
        presets.load();
        presets.put (slot, v);
        return presets.save();
    }
    void presetName (int slot, char* text, int size) const override
    {
        if (! text || size <= 0) return;
        const std::string n = presets.name (slot);
        std::strncpy (text, n.c_str(), (size_t) size - 1);
        text[size - 1] = 0;
    }
    bool renamePreset (int slot, const char* name) override
    {
        presets.load();                 // keep slots saved by other instances
        if (! presets.has (slot)) return false;
        presets.setName (slot, name ? name : "");
        return presets.save();
    }
    bool loadPreset (int slot) override
    {
        float v[kNumParams];
        if (! presets.get (slot, v)) return false;
        for (int i = 0; i < kNumParams; ++i)
        {
            if (presetSkips (i)) continue;     // BYPASS, RELEASE and the deck keys stay as they are
            guiBeginEdit (i);
            guiSetParam (i, v[i]);
            guiEndEdit (i);
        }
        cueRequest.store (true);               // a recalled sweep starts from its OFFSET
        requestFlush();
        return true;
    }

private:
    static Plugin* self (const clap_plugin_t* p) { return static_cast<Plugin*> (p->plugin_data); }

    void queue (int index, uint8_t kind, float v)
    {
        ParamMsg m; m.index = (int16_t) index; m.kind = kind; m.value = v;
        if (! msgs.push (m) && kind != kMsgValue) return;   // a full queue only drops gestures
    }
    void requestFlush()
    {
        if (hostParams && hostParams->request_flush) hostParams->request_flush (host);
    }

    // Audio thread (or main thread while inactive): push a value into the DSP.
    void applyToDsp (int index)
    {
        const float f = values[index].load (std::memory_order_relaxed);
        const double v = f;
        const bool on = isOn (f);
        switch (index)
        {
            case kPauseA:    unit.setPlaying (0, ! on); break;
            case kPauseB:    unit.setPlaying (1, ! on); break;
            case kSpeedA:    unit.setSpeedPct (0, speedPct (v)); break;
            case kSpeedB:    unit.setSpeedPct (1, speedPct (v)); break;
            case kWowA:      unit.setWowFlutter (0, v); break;
            case kWowB:      unit.setWowFlutter (1, v); break;
            case kAgeA:      unit.setTapeAge (0, v); break;
            case kAgeB:      unit.setTapeAge (1, v); break;
            case kOffset:    unit.setOffsetMs (offsetMs (v)); break;
            case kDrift:     unit.setDrift (v); break;
            case kBalance:   unit.setBalance (v); break;
            case kPolarity:  unit.setPolarityInverted (on); break;
            case kRelease:
                if (on && ! releaseHeld) unit.release();       // rising edge
                releaseHeld = on;
                break;
            case kEnd:       unit.setEndMode (endIndex (f)); break;
            case kInput:     unit.setInputGainDb ((v * 2.0 - 1.0) * kInputRangeDb); break;
            case kOutput:    unit.setOutputGainDb ((v * 2.0 - 1.0) * kOutputRangeDb); break;
            default: break;
        }
    }
    void applyAll()
    {
        for (int i = 0; i < kNumParams; ++i)
            if (i != kRelease) applyToDsp (i);
        releaseHeld = isOn (getParam (kRelease));
    }

    // Apply panel/state messages to the DSP and tell the host about panel edits.
    void drainMessages (const clap_output_events_t* out)
    {
        ParamMsg m;
        while (msgs.pop (m))
        {
            if (m.index < 0 || m.index >= kNumParams) continue;
            if (m.kind == kMsgValue || m.kind == kMsgValueQuiet) applyToDsp (m.index);
            if (! out || m.kind == kMsgValueQuiet) continue;
            if (m.kind == kMsgValue)
            {
                clap_event_param_value_t e;
                std::memset (&e, 0, sizeof (e));
                e.header.size = sizeof (e);
                e.header.time = 0;
                e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                e.header.type = CLAP_EVENT_PARAM_VALUE;
                e.param_id = (clap_id) m.index;
                e.note_id = -1; e.port_index = -1; e.channel = -1; e.key = -1;
                e.value = toPlain (m.index, m.value);
                out->try_push (out, &e.header);
            }
            else
            {
                clap_event_param_gesture_t e;
                std::memset (&e, 0, sizeof (e));
                e.header.size = sizeof (e);
                e.header.time = 0;
                e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                e.header.type = (m.kind == kMsgBegin) ? CLAP_EVENT_PARAM_GESTURE_BEGIN : CLAP_EVENT_PARAM_GESTURE_END;
                e.param_id = (clap_id) m.index;
                out->try_push (out, &e.header);
            }
        }
        if (cueRequest.exchange (false)) unit.release();
    }

    void handleInputEvents (const clap_input_events_t* in)
    {
        if (! in) return;
        const uint32_t n = in->size (in);
        for (uint32_t k = 0; k < n; ++k)
        {
            const clap_event_header_t* h = in->get (in, k);
            if (! h || h->space_id != CLAP_CORE_EVENT_SPACE_ID || h->type != CLAP_EVENT_PARAM_VALUE) continue;
            const clap_event_param_value_t* e = (const clap_event_param_value_t*) h;
            if (e->param_id >= (clap_id) kNumParams) continue;
            const int i = (int) e->param_id;
            values[i].store (fromPlain (i, e->value));
            applyToDsp (i);
        }
    }

    //--------------------------------------------------------------------------
    // clap_plugin
    static bool sInit (const clap_plugin_t* p)
    {
        Plugin* s = self (p);
        s->hostParams = (const clap_host_params_t*) s->host->get_extension (s->host, CLAP_EXT_PARAMS);
        s->hostLatency = (const clap_host_latency_t*) s->host->get_extension (s->host, CLAP_EXT_LATENCY);
        s->applyAll();
        s->unit.prepare (s->sampleRate);
        s->prepareBypass();
        return true;
    }
    static void sDestroy (const clap_plugin_t* p) { delete self (p); }
    static bool sActivate (const clap_plugin_t* p, double sr, uint32_t, uint32_t)
    {
        Plugin* s = self (p);
        ParamMsg m;
        while (s->msgs.pop (m)) {}                       // values are already in the atomics
        s->applyAll();
        s->sampleRate = sr;
        s->unit.prepare (sr);
        s->prepareBypass();
        s->wasPlaying = false;
        const uint32_t lat = (uint32_t) s->unit.latencySamples();
        if (lat != s->reportedLatency)
        {
            s->reportedLatency = lat;
            if (s->hostLatency && s->hostLatency->changed) s->hostLatency->changed (s->host);
        }
        s->active = true;
        return true;
    }
    static void sDeactivate (const clap_plugin_t* p) { self (p)->active = false; }
    static bool sStartProcessing (const clap_plugin_t*) { return true; }
    static void sStopProcessing (const clap_plugin_t* p) { self (p)->running.store (false); }
    static void sReset (const clap_plugin_t* p)
    {
        Plugin* s = self (p);
        s->unit.reset();
        std::memset (s->dry, 0, sizeof (s->dry));
        s->dryPos = 0;
    }
    static void sOnMainThread (const clap_plugin_t*) {}

    static clap_process_status sProcess (const clap_plugin_t* p, const clap_process_t* proc)
    {
        Plugin* s = self (p);
        s->drainMessages (proc->out_events);
        s->handleInputEvents (proc->in_events);

        // The host's transport: re-cue when it starts (CUE ON PLAY); the panel's spools
        // turn only while it plays (or always, when the host gives no transport)
        const bool playing = proc->transport ? (proc->transport->flags & CLAP_TRANSPORT_IS_PLAYING) != 0 : true;
        if (playing && ! s->wasPlaying && isOn (s->getParam (kCueOnPlay))) s->unit.release();
        s->wasPlaying = playing;
        s->running.store (playing, std::memory_order_relaxed);
        s->blocks.fetch_add (1, std::memory_order_relaxed);

        const uint32_t n = proc->frames_count;
        if (n == 0 || proc->audio_inputs_count < 1 || proc->audio_outputs_count < 1) return CLAP_PROCESS_CONTINUE;
        const clap_audio_buffer_t& ib = proc->audio_inputs[0];
        const clap_audio_buffer_t& ob = proc->audio_outputs[0];
        if (! ib.data32 || ! ob.data32 || ob.channel_count < 1 || ib.channel_count < 1) return CLAP_PROCESS_CONTINUE;

        const float* inL = ib.data32[0];
        const float* inR = ib.channel_count > 1 ? ib.data32[1] : ib.data32[0];
        float* outL = ob.data32[0];
        float* outR = ob.channel_count > 1 ? ob.data32[1] : nullptr;

#if TBTAPEPHASE_HAVE_SSE
        const unsigned int oldCsr = _mm_getcsr();
        _mm_setcsr (oldCsr | 0x8040);   // flush denormals to zero
#endif
#if defined(__aarch64__)
        uint64_t oldFpcr;
        __asm__ __volatile__ ("mrs %0, fpcr" : "=r" (oldFpcr));
        __asm__ __volatile__ ("msr fpcr, %0" : : "r" (oldFpcr | (1ull << 24)));   // FZ: flush denormals to zero
#endif
        const int lat = s->unit.latencySamples();
        // Inputs may alias the outputs, so go through scratch.
        uint32_t done = 0;
        while (done < n)
        {
            const uint32_t chunk = (n - done) < (uint32_t) kScratch ? (n - done) : (uint32_t) kScratch;
            std::memcpy (s->inBuf[0], inL + done, chunk * sizeof (float));
            std::memcpy (s->inBuf[1], inR + done, chunk * sizeof (float));
            const bool mono = ! outR || inL == inR
                || std::memcmp (s->inBuf[0], s->inBuf[1], chunk * sizeof (float)) == 0;
            if (mono)
            {
                s->unit.processMono (s->inBuf[0], outL + done, (int) chunk);
                if (outR && outR != outL) std::memcpy (outR + done, outL + done, chunk * sizeof (float));
            }
            else
                s->unit.process (s->inBuf[0], s->inBuf[1], outL + done, outR + done, (int) chunk);

            // the dry input, delayed by the latency so BYPASS lines up
            for (uint32_t i = 0; i < chunk; ++i)
            {
                for (int c = 0; c < 2; ++c)
                {
                    s->dry[c][s->dryPos] = s->inBuf[c][i];
                    s->dryOut[c][i] = s->dry[c][(s->dryPos - lat) & kDryMask];
                }
                s->dryPos = (s->dryPos + 1) & kDryMask;
            }
            const float target = isOn (s->getParam (kBypass)) ? 1.0f : 0.0f;
            if (target != s->byp || s->byp != 0.0f)
            {
                const float start = s->byp;
                s->byp = s->applyBypass (outL + done, s->dryOut[0], chunk, start, target);
                if (outR && outR != outL) s->applyBypass (outR + done, s->dryOut[1], chunk, start, target);
            }
            done += chunk;
        }
        // No subnormal numbers leave the plugin, whatever the CPU
        for (uint32_t i = 0; i < n; ++i)
        {
            if (std::fabs (outL[i]) < 1.0e-30f) outL[i] = 0.0f;
            if (outR && std::fabs (outR[i]) < 1.0e-30f) outR[i] = 0.0f;
        }
#if defined(__aarch64__)
        __asm__ __volatile__ ("msr fpcr, %0" : : "r" (oldFpcr));
#endif
#if TBTAPEPHASE_HAVE_SSE
        _mm_setcsr (oldCsr);
#endif
        return CLAP_PROCESS_CONTINUE;
    }

    //--------------------------------------------------------------------------
    // Extensions
    static const void* sGetExtension (const clap_plugin_t*, const char* id)
    {
        if (! std::strcmp (id, CLAP_EXT_AUDIO_PORTS)) return &audioPortsExt;
        if (! std::strcmp (id, CLAP_EXT_PARAMS))      return &paramsExt;
        if (! std::strcmp (id, CLAP_EXT_STATE))       return &stateExt;
        if (! std::strcmp (id, CLAP_EXT_LATENCY))     return &latencyExt;
        if (! std::strcmp (id, CLAP_EXT_TAIL))        return &tailExt;
#if defined(__APPLE__)
        if (! std::strcmp (id, CLAP_EXT_GUI))         return &guiExt;
#endif
        return nullptr;
    }

    // Audio ports: one stereo in, one stereo out
    static uint32_t apCount (const clap_plugin_t*, bool) { return 1; }
    static bool apGet (const clap_plugin_t*, uint32_t index, bool isInput, clap_audio_port_info_t* info)
    {
        if (index != 0) return false;
        info->id = isInput ? 0 : 1;
        std::snprintf (info->name, sizeof (info->name), "%s", isInput ? "In" : "Out");
        info->flags = CLAP_AUDIO_PORT_IS_MAIN;
        info->channel_count = 2;
        info->port_type = CLAP_PORT_STEREO;
        info->in_place_pair = isInput ? 1 : 0;
        return true;
    }
    static const clap_plugin_audio_ports_t audioPortsExt;

    // Parameters
    static uint32_t pCount (const clap_plugin_t*) { return kNumParams; }
    static bool pInfo (const clap_plugin_t*, uint32_t index, clap_param_info_t* info)
    {
        if (index >= (uint32_t) kNumParams) return false;
        const int i = (int) index;
        std::memset (info, 0, sizeof (*info));
        info->id = (clap_id) i;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE | (isStepped (i) ? CLAP_PARAM_IS_STEPPED : 0);
        std::snprintf (info->name, sizeof (info->name), "%s", kLongNames[i]);
        std::snprintf (info->module, sizeof (info->module), "%s", kModules[i]);
        info->min_value = 0.0;
        info->max_value = plainMax (i);
        info->default_value = toPlain (i, kDefaults[i]);
        return true;
    }
    static bool pValue (const clap_plugin_t* p, clap_id id, double* out)
    {
        if (id >= (clap_id) kNumParams) return false;
        *out = toPlain ((int) id, self (p)->getParam ((int) id));
        return true;
    }
    static bool pToText (const clap_plugin_t*, clap_id id, double value, char* out, uint32_t size)
    {
        if (id >= (clap_id) kNumParams || size == 0) return false;
        formatValue ((int) id, fromPlain ((int) id, value), out, size, true);
        return true;
    }
    static bool pFromText (const clap_plugin_t*, clap_id id, const char* text, double* out)
    {
        if (id >= (clap_id) kNumParams || ! text) return false;
        const int i = (int) id;
        const int k = kParamKind[i];
        while (*text == ' ') ++text;     // skip leading spaces; words compare without case
        static const char* const yes[] = { "on", "1", "yes", nullptr };
        static const char* const no[]  = { "off", "0", "no", nullptr };
        switch (k)
        {
            case kPauseSw:
            {
                static const char* const on[]  = { "pause", "paused", "on", "1", nullptr };
                static const char* const off[] = { "play", "playing", "off", "0", nullptr };
                if (matchWord (text, on))  { *out = 1.0; return true; }
                if (matchWord (text, off)) { *out = 0.0; return true; }
                return false;
            }
            case kPolaritySw:
            {
                static const char* const on[]  = { "invert", "inverted", "-", "1", nullptr };
                static const char* const off[] = { "normal", "+", "0", nullptr };
                if (matchWord (text, on))  { *out = 1.0; return true; }
                if (matchWord (text, off)) { *out = 0.0; return true; }
                return false;
            }
            case kTrigger:
            {
                static const char* const on[]  = { "release", "1", "on", nullptr };
                static const char* const off[] = { "-", "0", "off", nullptr };
                if (matchWord (text, on))  { *out = 1.0; return true; }
                if (matchWord (text, off)) { *out = 0.0; return true; }
                return false;
            }
            case kSwitch:
                if (matchWord (text, yes)) { *out = 1.0; return true; }
                if (matchWord (text, no))  { *out = 0.0; return true; }
                return false;
            case kBypassSw:
            {
                static const char* const on[]  = { "bypass", "bypassed", "on", "1", "yes", nullptr };
                static const char* const off[] = { "in", "off", "0", "no", nullptr };
                if (matchWord (text, on))  { *out = 1.0; return true; }
                if (matchWord (text, off)) { *out = 0.0; return true; }
                return false;
            }
            case kEndSel:
            {
                for (int r = 0; r < 3; ++r) if (! strcasecmp (text, kEndNames[r])) { *out = (double) r; return true; }
                char* e = nullptr;
                const double d = std::strtod (text, &e);
                if (e == text || d < 0.0 || d > 2.0) return false;
                *out = (double) (int) (d + 0.5);
                return true;
            }
            case kBalanceSel:
            {
                if (! strcasecmp (text, "A = B") || ! strcasecmp (text, "A=B") || ! strcasecmp (text, "equal")) { *out = 0.5; return true; }
                const char side = (char) (text[0] | 0x20);
                if (side == 'a' || side == 'b')
                {
                    const char* q = text + 1;
                    while (*q == ' ') ++q;
                    double d = 100.0;
                    if (*q)
                    {
                        char* e = nullptr;
                        d = std::strtod (q, &e);
                        if (e == q) return false;
                    }
                    d = d < 0.0 ? 0.0 : (d > 100.0 ? 100.0 : d);
                    *out = side == 'a' ? 0.5 - d / 200.0 : 0.5 + d / 200.0;
                    return true;
                }
                return false;
            }
            default: break;
        }
        char* end = nullptr;
        const double d = std::strtod (text, &end);
        if (end == text) return false;
        double v;
        if (k == kKnob)          v = d / 10.0;
        else if (k == kSpeedPct) v = speedValue (d);
        else if (k == kOffsetMs) v = (d / kOffsetRangeMs + 1.0) * 0.5;
        else if (k == kDb12)     v = (d / kInputRangeDb + 1.0) * 0.5;
        else                     v = (d / kOutputRangeDb + 1.0) * 0.5;
        *out = v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
        return true;
    }
    static void pFlush (const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t* out)
    {
        Plugin* s = self (p);
        s->drainMessages (out);
        s->handleInputEvents (in);
    }
    static const clap_plugin_params_t paramsExt;

    // State: every parameter as text, so it survives future versions
    static bool sSave (const clap_plugin_t* p, const clap_ostream_t* stream)
    {
        Plugin* s = self (p);
        std::string text = "TBTAPEPHASE-STATE 1\n";
        char line[96];
        for (int i = 0; i < kNumParams; ++i)
        {
            const float v = s->getParam (i);
            std::snprintf (line, sizeof (line), "%d %.7f\n", i, (double) v);
            text += line;
        }
        const char* data = text.c_str();
        int64_t left = (int64_t) text.size();
        while (left > 0)
        {
            const int64_t w = stream->write (stream, data, (uint64_t) left);
            if (w <= 0) return false;
            data += w; left -= w;
        }
        return true;
    }
    static bool sLoad (const clap_plugin_t* p, const clap_istream_t* stream)
    {
        Plugin* s = self (p);
        std::string text;
        char buf[512];
        for (int guard = 0; guard < 64; ++guard)
        {
            const int64_t r = stream->read (stream, buf, sizeof (buf));
            if (r < 0) return false;
            if (r == 0) break;
            text.append (buf, (size_t) r);
        }
        static const char kHeader[] = "TBTAPEPHASE-STATE 1";
        const size_t hl = sizeof (kHeader) - 1;
        if (text.compare (0, hl, kHeader) != 0) return false;
        const char* q = text.c_str() + hl;
        while (*q)
        {
            char* end = nullptr;
            const long idx = std::strtol (q, &end, 10);
            if (end == q) break;
            q = end;
            const double v = std::strtod (q, &end);
            if (end == q) break;
            q = end;
            if (idx < 0 || idx >= kNumParams || ! (v == v)) continue;
            const float f = fromPlain ((int) idx, toPlain ((int) idx, (float) (v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v))));   // state holds internal 0..1 values
            s->values[idx].store (f);
            if (s->active) s->queue ((int) idx, kMsgValueQuiet, f);
            else s->applyToDsp ((int) idx);
        }
        if (s->hostParams)
        {
            if (s->hostParams->rescan) s->hostParams->rescan (s->host, CLAP_PARAM_RESCAN_VALUES);
            s->requestFlush();
        }
        return true;
    }
    static const clap_plugin_state_t stateExt;

    static uint32_t latGet (const clap_plugin_t* p) { return (uint32_t) self (p)->unit.latencySamples(); }
    static const clap_plugin_latency_t latencyExt;

    static uint32_t tailGet (const clap_plugin_t* p)
    {
        const Plugin* s = self (p);
        return (uint32_t) (s->unit.latencySamples() + s->sampleRate * 0.1);
    }
    static const clap_plugin_tail_t tailExt;

#if defined(__APPLE__)
    // GUI: the Cocoa panel, fixed size
    static bool gSupported (const clap_plugin_t*, const char* api, bool floating)
    {
        return ! floating && api && ! std::strcmp (api, CLAP_WINDOW_API_COCOA);
    }
    static bool gPreferred (const clap_plugin_t*, const char** api, bool* floating)
    {
        *api = CLAP_WINDOW_API_COCOA; *floating = false; return true;
    }
    static bool gCreate (const clap_plugin_t* p, const char* api, bool floating)
    {
        if (! gSupported (p, api, floating)) return false;
        self (p)->guiCreated = true;
        return true;
    }
    static void gDestroy (const clap_plugin_t* p)
    {
        Plugin* s = self (p);
        if (s->editor) { editorClose (s->editor); s->editor = nullptr; }
        s->guiCreated = false;
    }
    static bool gSetScale (const clap_plugin_t*, double) { return false; }   // Cocoa scales by itself
    static bool gGetSize (const clap_plugin_t*, uint32_t* w, uint32_t* h)
    {
        *w = kEditorWidth; *h = kEditorHeight; return true;
    }
    static bool gCanResize (const clap_plugin_t*) { return false; }
    static bool gHints (const clap_plugin_t*, clap_gui_resize_hints_t*) { return false; }
    static bool gAdjust (const clap_plugin_t*, uint32_t* w, uint32_t* h)
    {
        *w = kEditorWidth; *h = kEditorHeight; return true;
    }
    static bool gSetSize (const clap_plugin_t*, uint32_t w, uint32_t h)
    {
        return w == (uint32_t) kEditorWidth && h == (uint32_t) kEditorHeight;
    }
    static bool gSetParent (const clap_plugin_t* p, const clap_window_t* win)
    {
        Plugin* s = self (p);
        if (! s->guiCreated || ! win || ! win->cocoa) return false;
        if (s->editor) { editorClose (s->editor); s->editor = nullptr; }
        s->editor = editorOpen (win->cocoa, s);
        return s->editor != nullptr;
    }
    static bool gTransient (const clap_plugin_t*, const clap_window_t*) { return false; }
    static void gTitle (const clap_plugin_t*, const char*) {}
    static bool gShow (const clap_plugin_t*) { return true; }
    static bool gHide (const clap_plugin_t*) { return true; }
    static const clap_plugin_gui_t guiExt;
#endif

    //--------------------------------------------------------------------------
    const clap_host_t* host;
    const clap_host_params_t* hostParams;
    const clap_host_latency_t* hostLatency;
    std::atomic<float> values[kNumParams];
    MsgQueue msgs;
    bool active;
    double sampleRate;
    enum { kScratch = 512, kDrySize = 16384, kDryMask = kDrySize - 1 };   // 30 ms up to 384 kHz
    TapePhase unit;
    uint32_t reportedLatency = 0;
    bool releaseHeld = false;
    bool wasPlaying = false;
    std::atomic<bool> running { false };
    std::atomic<bool> cueRequest { false };
    std::atomic<uint32_t> blocks { 0 };
    float byp = 0.0f, bypK = 0.01f;        // BYPASS crossfade (1 = dry)
    void prepareBypass()
    {
        bypK = (float) (1.0 - std::exp (-1.0 / (0.003 * sampleRate)));   // about 10 ms to settle
        byp = isOn (getParam (kBypass)) ? 1.0f : 0.0f;
        std::memset (dry, 0, sizeof (dry));
        dryPos = 0;
    }
    float applyBypass (float* out, const float* dryIn, uint32_t n, float start, float target) const
    {
        float b = start;
        for (uint32_t i = 0; i < n; ++i)
        {
            b += (target - b) * bypK;
            if (std::fabs (target - b) < 1e-5f) b = target;
            if (b >= 1.0f) out[i] = dryIn[i];
            else           out[i] += (dryIn[i] - out[i]) * b;
        }
        return b;
    }
    float inBuf[2][kScratch];
    float dryOut[2][kScratch];
    float dry[2][kDrySize];
    int dryPos = 0;
    void* editor;
    bool guiCreated;
    PresetStore presets;
};

const clap_plugin_audio_ports_t Plugin::audioPortsExt = { &Plugin::apCount, &Plugin::apGet };
const clap_plugin_params_t Plugin::paramsExt = { &Plugin::pCount, &Plugin::pInfo, &Plugin::pValue,
                                                 &Plugin::pToText, &Plugin::pFromText, &Plugin::pFlush };
const clap_plugin_state_t Plugin::stateExt = { &Plugin::sSave, &Plugin::sLoad };
const clap_plugin_latency_t Plugin::latencyExt = { &Plugin::latGet };
const clap_plugin_tail_t Plugin::tailExt = { &Plugin::tailGet };
#if defined(__APPLE__)
const clap_plugin_gui_t Plugin::guiExt = { &Plugin::gSupported, &Plugin::gPreferred, &Plugin::gCreate,
                                           &Plugin::gDestroy, &Plugin::gSetScale, &Plugin::gGetSize,
                                           &Plugin::gCanResize, &Plugin::gHints, &Plugin::gAdjust,
                                           &Plugin::gSetSize, &Plugin::gSetParent, &Plugin::gTransient,
                                           &Plugin::gTitle, &Plugin::gShow, &Plugin::gHide };
#endif

//==============================================================================
// Factory

uint32_t fCount (const clap_plugin_factory_t*) { return 1; }
const clap_plugin_descriptor_t* fDescriptor (const clap_plugin_factory_t*, uint32_t index)
{
    return index == 0 ? &kDescriptor : nullptr;
}
const clap_plugin_t* fCreate (const clap_plugin_factory_t*, const clap_host_t* host, const char* id)
{
    if (! host || ! id || std::strcmp (id, kPluginId) != 0) return nullptr;
    if (! clap_version_is_compatible (host->clap_version)) return nullptr;
    Plugin* p = new (std::nothrow) Plugin (host);
    return p ? &p->plugin : nullptr;
}
const clap_plugin_factory_t kFactory = { &fCount, &fDescriptor, &fCreate };

} // namespace

bool tbtapephase_entry_init (const char*) { return true; }
void tbtapephase_entry_deinit() {}
const void* tbtapephase_entry_get_factory (const char* factoryId)
{
    if (factoryId && ! std::strcmp (factoryId, CLAP_PLUGIN_FACTORY_ID)) return &kFactory;
    return nullptr;
}
