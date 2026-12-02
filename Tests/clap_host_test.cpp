// clap_host_test.cpp
// A minimal CLAP host: loads the built plugin binary, then checks the
// descriptor, parameters, text conversion, processing, automation events,
// state save/restore, latency and tail.
//
//   clap_host_test <path to the .clap binary>
// On macOS pass the binary inside the bundle:
//   "TB Tape Phase.clap/Contents/MacOS/TB Tape Phase"

#include <clap/clap.h>

#include "Params.h"
#include "TapePhase.h"

#include <dlfcn.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <string>
#include <vector>

static int failures = 0;
static void check (bool ok, const char* what)
{
    std::printf ("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (! ok) ++failures;
}

// ---- Host ----
static int flushRequests = 0, rescans = 0;
static void hpRescan (const clap_host_t*, clap_param_rescan_flags) { ++rescans; }
static void hpClear (const clap_host_t*, clap_id, clap_param_clear_flags) {}
static void hpRequestFlush (const clap_host_t*) { ++flushRequests; }
static const clap_host_params_t hostParams = { hpRescan, hpClear, hpRequestFlush };

static const void* hGetExt (const clap_host_t*, const char* id)
{
    return ! std::strcmp (id, CLAP_EXT_PARAMS) ? &hostParams : nullptr;
}
static void hNoop (const clap_host_t*) {}
static const clap_host_t host = { CLAP_VERSION_INIT, nullptr, "clap_host_test", "TB", "", "1.0",
                                  hGetExt, hNoop, hNoop, hNoop };

// ---- Event lists ----
struct InEvents
{
    std::vector<clap_event_param_value_t> ev;
    clap_input_events_t list;
    InEvents() { list.ctx = this; list.size = &sSize; list.get = &sGet; }
    static uint32_t sSize (const clap_input_events_t* l) { return (uint32_t) ((InEvents*) l->ctx)->ev.size(); }
    static const clap_event_header_t* sGet (const clap_input_events_t* l, uint32_t i) { return &((InEvents*) l->ctx)->ev[i].header; }
    void add (clap_id id, double v)
    {
        clap_event_param_value_t e;
        std::memset (&e, 0, sizeof (e));
        e.header.size = sizeof (e); e.header.space_id = CLAP_CORE_EVENT_SPACE_ID; e.header.type = CLAP_EVENT_PARAM_VALUE;
        e.param_id = id; e.note_id = -1; e.port_index = -1; e.channel = -1; e.key = -1; e.value = v;
        ev.push_back (e);
    }
};

struct OutEvents
{
    int values = 0, begins = 0, ends = 0;
    clap_output_events_t list;
    OutEvents() { list.ctx = this; list.try_push = &sPush; }
    static bool sPush (const clap_output_events_t* l, const clap_event_header_t* h)
    {
        OutEvents* o = (OutEvents*) l->ctx;
        if (h->type == CLAP_EVENT_PARAM_VALUE) ++o->values;
        if (h->type == CLAP_EVENT_PARAM_GESTURE_BEGIN) ++o->begins;
        if (h->type == CLAP_EVENT_PARAM_GESTURE_END) ++o->ends;
        return true;
    }
};

// ---- Streams ----
struct OStream { std::string data; clap_ostream_t s; OStream() { s.ctx = this; s.write = &w; }
    static int64_t w (const clap_ostream_t* st, const void* b, uint64_t n) { ((OStream*) st->ctx)->data.append ((const char*) b, (size_t) n); return (int64_t) n; } };
struct IStream { std::string data; size_t pos = 0; clap_istream_t s; IStream() { s.ctx = this; s.read = &r; }
    static int64_t r (const clap_istream_t* st, void* b, uint64_t n)
    {
        IStream* is = (IStream*) st->ctx;
        // Hand the data over a few bytes at a time to prove partial reads work
        size_t k = std::min ((size_t) n, std::min ((size_t) 37, is->data.size() - is->pos));
        std::memcpy (b, is->data.data() + is->pos, k); is->pos += k; return (int64_t) k;
    } };

static bool finite (const std::vector<float>& x, float lim)
{
    for (size_t i = 0; i < x.size(); ++i) if (! (x[i] == x[i]) || std::fabs (x[i]) > lim) return false;
    return true;
}

// Run audio through the plugin in blocks.
static const clap_event_transport_t* gTransport = nullptr;
static void run (const clap_plugin_t* p, std::vector<float>& l, std::vector<float>& r,
                 std::vector<float>& ol, std::vector<float>& orr, uint32_t block,
                 InEvents* in = nullptr, OutEvents* out = nullptr)
{
    InEvents emptyIn; OutEvents sink;
    for (size_t pos = 0; pos < l.size(); pos += block)
    {
        const uint32_t n = (uint32_t) std::min ((size_t) block, l.size() - pos);
        float* ins[2] = { &l[pos], &r[pos] };
        float* outs[2] = { &ol[pos], &orr[pos] };
        clap_audio_buffer_t ib; std::memset (&ib, 0, sizeof (ib)); ib.data32 = ins; ib.channel_count = 2;
        clap_audio_buffer_t ob; std::memset (&ob, 0, sizeof (ob)); ob.data32 = outs; ob.channel_count = 2;
        clap_process_t pr; std::memset (&pr, 0, sizeof (pr));
        pr.steady_time = -1; pr.frames_count = n;
        pr.audio_inputs = &ib; pr.audio_inputs_count = 1;
        pr.audio_outputs = &ob; pr.audio_outputs_count = 1;
        pr.in_events = (in && pos == 0) ? &in->list : &emptyIn.list;
        pr.out_events = out ? &out->list : &sink.list;
        pr.transport = gTransport;
        p->process (p, &pr);
    }
}

int main (int argc, char** argv)
{
    if (argc < 2) { std::printf ("usage: %s <plugin binary>\n", argv[0]); return 2; }
    std::printf ("Loading %s\n", argv[1]);
    void* lib = dlopen (argv[1], RTLD_NOW | RTLD_LOCAL);
    if (! lib) { std::printf ("dlopen failed: %s\n", dlerror()); return 1; }
    const clap_plugin_entry_t* entry = (const clap_plugin_entry_t*) dlsym (lib, "clap_entry");
    check (entry != nullptr, "exports clap_entry");
    if (! entry) return 1;
    check (entry->init (argv[1]), "entry init");
    const clap_plugin_factory_t* f = (const clap_plugin_factory_t*) entry->get_factory (CLAP_PLUGIN_FACTORY_ID);
    check (f && f->get_plugin_count (f) == 1, "one plugin in the factory");
    const clap_plugin_descriptor_t* d = f->get_plugin_descriptor (f, 0);
    std::printf ("  %s by %s, id %s, version %s\n", d->name, d->vendor, d->id, d->version);
    check (! std::strcmp (d->name, "TB Tape Phase"), "plugin name");

    const clap_plugin_t* p = f->create_plugin (f, &host, d->id);
    check (p && p->init (p), "create and init");
    if (! p) return 1;

    using namespace tbtapephase;
    std::printf ("\nParameters\n");
    const clap_plugin_params_t* pp = (const clap_plugin_params_t*) p->get_extension (p, CLAP_EXT_PARAMS);
    check (pp && pp->count (p) == kNumParams && kNumParams == 18, "18 parameters");
    const char* order[kNumParams] = {
        "Deck A Pause", "Deck A Speed", "Deck A Wow & Flutter", "Deck A Tape Age",
        "Offset", "Drift", "Balance", "Deck B Polarity", "Release",
        "Deck B Pause", "Deck B Speed", "Deck B Wow & Flutter", "Deck B Tape Age",
        "At End", "Cue On Play", "Input", "Output", "Bypass" };
    bool namesOk = true, defaultsOk = true;
    for (uint32_t i = 0; i < pp->count (p); ++i)
    {
        clap_param_info_t info;
        pp->get_info (p, i, &info);
        double v = -1; pp->get_value (p, info.id, &v);
        char txt[64] = { 0 }; pp->value_to_text (p, info.id, v, txt, sizeof (txt));
        std::printf ("  %-22s %-8s = %-9s (%.3f, %g..%g%s)\n", info.name, info.module, txt, v, info.min_value, info.max_value,
                     (info.flags & CLAP_PARAM_IS_STEPPED) ? ", stepped" : "");
        if (std::strcmp (info.name, order[i]) != 0) namesOk = false;
        if (std::fabs (v - info.default_value) > 1e-6) defaultsOk = false;
    }
    check (namesOk, "parameters in front-panel order");
    check (defaultsOk, "values start at their defaults");
    double tv = 0;
    check (pp->text_to_value (p, kWowA, "7.5", &tv) && std::fabs (tv - 0.75) < 1e-9, "text '7.5' -> Wow & Flutter 0.75");
    check (pp->text_to_value (p, kSpeedB, "+0.10", &tv) && std::fabs (speedPct (tv) - 0.10) < 1e-6, "text '+0.10' -> Deck B Speed +0.10 %");
    check (pp->text_to_value (p, kSpeedA, "-0.5 %", &tv) && std::fabs (speedPct (tv) + 0.5) < 1e-6, "text '-0.5 %' -> Deck A Speed -0.50 %");
    check (pp->text_to_value (p, kOffset, "-4 ms", &tv) && std::fabs (offsetMs (tv) + 4.0) < 1e-6, "text '-4 ms' -> Offset -4 ms");
    check (pp->text_to_value (p, kBalance, "A = B", &tv) && tv == 0.5, "text 'A = B' -> Balance centre");
    check (pp->text_to_value (p, kBalance, "B 50", &tv) && std::fabs (tv - 0.75) < 1e-9, "text 'B 50' -> Balance three-quarters to B");
    check (pp->text_to_value (p, kEnd, "Loop", &tv) && tv == 1.0, "text 'Loop' -> At End 1");
    check (pp->text_to_value (p, kPolarity, "Invert", &tv) && tv == 1.0, "text 'Invert' -> Polarity inverted");
    check (pp->text_to_value (p, kPauseB, "Pause", &tv) && tv == 1.0, "text 'Pause' -> Deck B paused");
    char txt[32];
    pp->value_to_text (p, kAgeA, 0.85, txt, sizeof (txt));
    check (! std::strcmp (txt, "8.5"), "Tape Age reads 0-10 like the 10.8.5 build");
    pp->value_to_text (p, kSpeedB, speedValue (0.1), txt, sizeof (txt));
    check (! std::strcmp (txt, "+0.10 %"), "Speed reads in %");
    pp->value_to_text (p, kOffset, 1.0, txt, sizeof (txt));
    check (! std::strcmp (txt, "+20.0 ms"), "Offset reads +20.0 ms at the top");
    pp->value_to_text (p, kEnd, 2.0, txt, sizeof (txt));
    check (! std::strcmp (txt, "Bounce"), "At End 2 reads Bounce");
    pp->value_to_text (p, kOutput, 1.0, txt, sizeof (txt));
    check (! std::strcmp (txt, "+24.0 dB"), "Output reads in dB");
    {
        // every value -> text -> value -> text reads the same (as clap-validator checks)
        bool rt = true;
        for (int k = 0; k < kNumParams; ++k)
        {
            clap_param_info_t inf; pp->get_info (p, (clap_id) k, &inf);
            for (int s = 0; s <= 99; ++s)
            {
                const double v0 = inf.min_value + (inf.max_value - inf.min_value) * s / 99.0;
                char t1[64], t2[64]; double v1 = -1;
                pp->value_to_text (p, (clap_id) k, v0, t1, sizeof (t1));
                if (! pp->text_to_value (p, (clap_id) k, t1, &v1)) { rt = false; std::printf ("  '%s' does not read back (%s)\n", t1, inf.name); break; }
                pp->value_to_text (p, (clap_id) k, v1, t2, sizeof (t2));
                if (std::strcmp (t1, t2)) { rt = false; std::printf ("  %s: '%s' -> '%s'\n", inf.name, t1, t2); break; }
            }
        }
        check (rt, "text round trips for every parameter");
    }
    {
        clap_param_info_t ri; pp->get_info (p, kEnd, &ri);
        check (ri.max_value == 2.0 && (ri.flags & CLAP_PARAM_IS_STEPPED), "At End is a stepped 0..2 switch");
    }

    std::printf ("\nAudio\n");
    const clap_plugin_audio_ports_t* ap = (const clap_plugin_audio_ports_t*) p->get_extension (p, CLAP_EXT_AUDIO_PORTS);
    clap_audio_port_info_t pi;
    check (ap && ap->count (p, true) == 1 && ap->count (p, false) == 1 && ap->get (p, 0, false, &pi) && pi.channel_count == 2,
           "one stereo input and output");
    const clap_plugin_latency_t* lat = (const clap_plugin_latency_t*) p->get_extension (p, CLAP_EXT_LATENCY);
    const clap_plugin_tail_t* tail = (const clap_plugin_tail_t*) p->get_extension (p, CLAP_EXT_TAIL);
    check (p->activate (p, 44100.0, 1, 4096), "activate at 44.1 kHz");
    p->start_processing (p);
    check (lat && lat->get (p) == 1323, "reports 30 ms latency (1323 samples)");
    check (tail && tail->get (p) > 1323, "reports a tail longer than the latency");

    const int sr = 44100;
    std::vector<float> l (sr * 2), r (sr * 2), ol (sr * 2), orr (sr * 2);
    for (int i = 0; i < sr * 2; ++i)
        l[i] = r[i] = (float) (0.2 * std::sin (2.0 * 3.14159265358979 * 196.0 * i / sr)
                             + 0.1 * std::sin (2.0 * 3.14159265358979 * 1234.0 * i / sr));

    // Reference: the DSP core directly, same settings as the defaults
    {
        TapePhase* ref = new TapePhase();
        for (int k = 0; k < 2; ++k)
        {
            ref->setPlaying (k, true);
            ref->setSpeedPct (k, speedPct (kDefaults[k ? kSpeedB : kSpeedA]));
            ref->setWowFlutter (k, kDefaults[k ? kWowB : kWowA]);
            ref->setTapeAge (k, kDefaults[k ? kAgeB : kAgeA]);
        }
        ref->setOffsetMs (offsetMs (kDefaults[kOffset])); ref->setDrift (kDefaults[kDrift]);
        ref->setBalance (kDefaults[kBalance]); ref->setPolarityInverted (false); ref->setEndMode (kEndBounce);
        ref->setInputGainDb (0.0); ref->setOutputGainDb (0.0);
        ref->prepare (sr);
        ref->release();      // first block: no transport = playing, CUE ON PLAY
        std::vector<float> refOut (l.size());
        for (size_t pos = 0; pos < l.size(); pos += 512)
            ref->processMono (&l[pos], &refOut[pos], (int) std::min ((size_t) 512, l.size() - pos));
        delete ref;

        const std::clock_t t0 = std::clock();
        run (p, l, r, ol, orr, 512);
        const double secs = (double) (std::clock() - t0) / CLOCKS_PER_SEC;
        float pk = 0, lr = 0; double diff = 0;
        for (size_t i = 0; i < l.size(); ++i)
        {
            pk = std::max (pk, std::fabs (ol[i]));
            lr = std::max (lr, std::fabs (ol[i] - orr[i]));
            diff = std::max (diff, (double) std::fabs (ol[i] - refOut[i]));
        }
        std::printf ("  peak %.3f, max diff vs DSP core %.2g, CPU %.1f%% of one core\n", pk, diff, 50.0 * secs);
        check (pk > 0.05 && finite (ol, 10.0f), "produces output");
        check (diff < 1e-6, "matches the DSP core sample for sample (same as the 10.8.5 build)");
        check (lr == 0.0f, "a mono source gives identical sides");
    }

    // Stereo source: sides kept apart
    {
        InEvents newTape; newTape.add (kAgeA, 0.0); newTape.add (kAgeB, 0.0);     // no hiss on the silent side
        std::vector<float> a (sr), b (sr, 0.0f), oa (sr), ob (sr);
        for (int i = 0; i < sr; ++i) a[i] = (float) (0.2 * std::sin (2.0 * 3.14159265358979 * 330.0 * i / sr));
        run (p, a, b, oa, ob, 256, &newTape);
        float pl = 0, pr = 0;
        for (int i = sr / 2; i < sr; ++i) { pl = std::max (pl, std::fabs (oa[i])); pr = std::max (pr, std::fabs (ob[i])); }
        std::printf ("  left-only input: left %.3f, right %.2g\n", pl, pr);
        check (pl > 0.02f && pr < 1e-4f * pl, "stereo sides processed separately");
        InEvents back; back.add (kAgeA, kDefaults[kAgeA]); back.add (kAgeB, kDefaults[kAgeB]);
        run (p, a, a, oa, ob, 256, &back);
    }

    {
        std::vector<float> a (l), b (r);
        run (p, a, b, a, b, 64);
        check (finite (a, 10.0f) && finite (b, 10.0f), "in-place buffers");
    }

    std::printf ("\nBypass (this plugin only)\n");
    {
        const int L = (int) lat->get (p);
        clap_param_info_t bi; pp->get_info (p, kBypass, &bi);
        check ((bi.flags & CLAP_PARAM_IS_STEPPED) && ! (bi.flags & CLAP_PARAM_IS_BYPASS), "Bypass is the plugin's own switch, not the host's bypass");
        char bt[32]; double bv = -1;
        pp->value_to_text (p, kBypass, 1.0, bt, sizeof (bt));
        check (! std::strcmp (bt, "Bypass") && pp->text_to_value (p, kBypass, "In", &bv) && bv == 0.0, "Bypass reads Bypass / In");
        InEvents on; on.add (kBypass, 1.0);
        std::vector<float> a (l), b (r), oa (l.size()), ob (l.size());
        for (size_t i = 0; i < b.size(); ++i) b[i] *= -0.5f;
        run (p, a, b, oa, ob, 512, &on);
        bool exact = true;
        for (size_t i = sr / 4; i < a.size(); ++i) if (oa[i] != a[i - L] || ob[i] != b[i - L]) exact = false;
        check (exact, "Bypass passes the input bit for bit, delayed by the reported latency");
        std::vector<float> ia (a), ib2 (b), ca (a), cb (b);
        run (p, ia, ib2, ia, ib2, 37);
        bool exact2 = true;
        for (size_t i = sr / 4; i < ia.size(); ++i) if (ia[i] != ca[i - L] || ib2[i] != cb[i - L]) exact2 = false;
        check (exact2, "and in place with odd block sizes");
        InEvents off; off.add (kBypass, 0.0); off.add (kPolarity, 1.0);
        run (p, a, b, oa, ob, 512, &off);
        double d = 0;
        for (size_t i = sr / 4; i < a.size(); ++i) d += std::fabs (oa[i] - a[i - L]);
        check (d > 1.0, "effect back in after Bypass");
        InEvents back; back.add (kPolarity, 0.0);
        run (p, a, b, oa, ob, 512, &back);
    }

    std::printf ("\nRelease, the deck keys and the host's transport\n");
    {
        std::vector<float> z (4096, 0.0f), z2 (4096, 0.0f), oa (4096), ob (4096);
        InEvents fast; fast.add (kSpeedB, speedValue (1.0)); fast.add (kEnd, 0.0);
        run (p, z, z2, oa, ob, 512, &fast);                       // the gap closes quickly
        std::vector<float> s1 (sr), s2 (sr), os1 (sr), os2 (sr);
        run (p, s1, s2, os1, os2, 512);
        // RELEASE: momentary, re-cues
        InEvents rel; rel.add (kRelease, 1.0);
        run (p, z, z2, oa, ob, 512, &rel);
        InEvents up; up.add (kRelease, 0.0);
        run (p, z, z2, oa, ob, 512, &up);
        check (finite (oa, 10.0f), "RELEASE in and out");
        // Transport stopped, then playing: CUE ON PLAY re-cues
        clap_event_transport_t tr; std::memset (&tr, 0, sizeof (tr));
        tr.header.size = sizeof (tr); tr.header.space_id = CLAP_CORE_EVENT_SPACE_ID; tr.header.type = CLAP_EVENT_TRANSPORT;
        tr.flags = 0;
        gTransport = &tr;
        run (p, z, z2, oa, ob, 512);
        tr.flags = CLAP_TRANSPORT_IS_PLAYING;
        run (p, z, z2, oa, ob, 512);
        gTransport = nullptr;
        check (finite (oa, 10.0f), "transport stop and start");
        // Deck B paused: deck A alone
        InEvents pause; pause.add (kPauseB, 1.0); pause.add (kSpeedB, 0.5); pause.add (kDrift, 0.0); pause.add (kWowA, 0.0); pause.add (kWowB, 0.0); pause.add (kOffset, 0.5 + 3.0 / 40.0);   // decks held 3 ms apart
        std::vector<float> sa (sr), sb (sr), oa2 (sr), ob2 (sr);
        for (int i = 0; i < sr; ++i) sa[i] = sb[i] = (float) (0.2 * std::sin (2.0 * 3.14159265358979 * (1000.0 / 6.0) * i / sr));
        run (p, sa, sb, oa2, ob2, 512, &pause);
        float pk = 0; for (int i = sr / 2; i < sr; ++i) pk = std::max (pk, std::fabs (oa2[i]));
        std::printf ("  deck B paused, a notch frequency of the 3 ms comb: peak %.3f (0.2 in)\n", pk);
        check (pk > 0.16f && pk < 0.25f, "PAUSE on deck B leaves deck A at about unity");
        InEvents play; play.add (kPauseB, 0.0);
        run (p, sa, sb, oa2, ob2, 512, &play);
        pk = 0; for (int i = sr / 2; i < sr; ++i) pk = std::max (pk, std::fabs (oa2[i]));
        std::printf ("  both playing again: peak %.3f\n", pk);
        check (pk < 0.06f, "both decks: the notch is back");
        InEvents back; back.add (kEnd, 1.0); back.add (kOffset, kDefaults[kOffset]); back.add (kSpeedB, kDefaults[kSpeedB]); back.add (kDrift, kDefaults[kDrift]); back.add (kWowA, kDefaults[kWowA]); back.add (kWowB, kDefaults[kWowB]);
        run (p, z, z2, oa, ob, 512, &back);
    }

    std::printf ("\nAutomation\n");
    {
        InEvents in; in.add (kDrift, 0.9); in.add (kEnd, 1.0); in.add (kPolarity, 1.0);
        std::vector<float> a (4096, 0.1f), b (4096, 0.1f), oa (4096), ob (4096);
        run (p, a, b, oa, ob, 512, &in);
        double v;
        pp->get_value (p, kDrift, &v);  check (std::fabs (v - 0.9) < 1e-6, "host automation sets Drift");
        pp->get_value (p, kEnd, &v);    check (v == 1.0, "host automation sets At End");
        check (finite (oa, 10.0f), "output stays finite while automated");
        std::vector<float> c (sr), oc (sr);
        for (int i = 0; i < sr; ++i) c[i] = (float) (0.3 * std::sin (2.0 * 3.14159265358979 * 110.0 * i / sr));
        bool ok = true;
        for (size_t pos = 0; pos < c.size(); pos += 64)
        {
            InEvents e;
            const double t = (double) pos / c.size();
            for (int k = 0; k < kNumParams; ++k)
            {
                const double x = 0.5 + 0.5 * std::sin (6.2831853 * (k + 1) * t);
                e.add ((clap_id) k, kParamKind[k] == kEndSel ? 2.0 * x : x);
            }
            std::vector<float> a1 (c.begin() + pos, c.begin() + std::min (c.size(), pos + 64));
            std::vector<float> a2 (a1), o1 (a1.size()), o2 (a1.size());
            run (p, a1, a2, o1, o2, 64, &e);
            if (! finite (o1, 100.0f)) ok = false;
        }
        check (ok, "all parameters automated together");
        InEvents reset;
        for (int k = 0; k < kNumParams; ++k) reset.add ((clap_id) k, kParamKind[k] == kEndSel ? (double) endIndex (kDefaults[k]) : (double) kDefaults[k]);
        run (p, a, b, oa, ob, 512, &reset);
    }

    std::printf ("\nState\n");
    {
        const clap_plugin_state_t* st = (const clap_plugin_state_t*) p->get_extension (p, CLAP_EXT_STATE);
        InEvents set; set.add (kDrift, 0.9); set.add (kEnd, 0.0); set.add (kPauseB, 1.0); set.add (kBypass, 1.0);
        std::vector<float> a0 (512, 0.0f), b0 (512, 0.0f), oa0 (512), ob0 (512);
        run (p, a0, b0, oa0, ob0, 512, &set);
        OStream os;
        check (st && st->save (p, &os.s) && os.data.size() > 20, "saves state");
        InEvents in; in.add (kDrift, 0.1); in.add (kEnd, 2.0); in.add (kPauseB, 0.0); in.add (kBypass, 0.0);
        std::vector<float> a (512, 0.0f), b (512, 0.0f), oa (512), ob (512);
        run (p, a, b, oa, ob, 512, &in);
        IStream is; is.data = os.data;
        rescans = 0;
        check (st->load (p, &is.s), "loads state");
        double g, t, pb, by;
        pp->get_value (p, kDrift, &g); pp->get_value (p, kEnd, &t); pp->get_value (p, kPauseB, &pb); pp->get_value (p, kBypass, &by);
        check (std::fabs (g - 0.9) < 1e-6 && t == 0.0 && pb == 1.0 && by == 1.0, "state restores every value, deck keys and Bypass included");
        check (rescans > 0, "host is told to re-read the values");
        IStream junk; junk.data = "not a state";
        check (! st->load (p, &junk.s), "rejects foreign data");
        InEvents on;
        for (int k = 0; k < kNumParams; ++k) on.add ((clap_id) k, kParamKind[k] == kEndSel ? (double) endIndex (kDefaults[k]) : (double) kDefaults[k]);
        run (p, a, b, oa, ob, 512, &on);
    }

    std::printf ("\nFlush while stopped\n");
    {
        p->stop_processing (p);
        InEvents in; in.add (kDrift, 0.4);
        OutEvents out;
        pp->flush (p, &in.list, &out.list);
        double v; pp->get_value (p, kDrift, &v);
        check (std::fabs (v - 0.4) < 1e-6, "flush applies host changes without audio running");
    }

    std::printf ("\nSample-rate change to 96 kHz\n");
    p->deactivate (p);
    check (p->activate (p, 96000.0, 1, 4096), "re-activate at 96 kHz");
    p->start_processing (p);
    check (lat->get (p) == 2880, "latency follows the sample rate (2880 samples)");
    {
        std::vector<float> a (96000), b (96000), oa (96000), ob (96000);
        for (int i = 0; i < 96000; ++i) { a[i] = (float) (0.2 * std::sin (2.0 * 3.14159265358979 * 196.0 * i / 96000)); b[i] = 0.5f * a[i]; }
        run (p, a, b, oa, ob, 1024);
        check (finite (oa, 10.0f) && finite (ob, 10.0f), "runs at 96 kHz");
    }
    // Silence settles (new tape: no hiss)
    {
        InEvents in; in.add (kAgeA, 0.0); in.add (kAgeB, 0.0); in.add (kWowA, 1.0); in.add (kDrift, 1.0);
        std::vector<float> z (96000 * 2, 0.0f), z2 (96000 * 2, 0.0f), oa (96000 * 2), ob (96000 * 2);
        run (p, z, z2, oa, ob, 1024, &in);
        float t = 0; for (size_t i = 96000; i < oa.size(); ++i) t = std::max (t, std::fabs (oa[i]));
        std::printf ("  residual after 1 s of silence: %.2g\n", t);
        check (t < 1e-6f, "silence settles to silence");
    }

    p->stop_processing (p);
    p->deactivate (p);
    p->destroy (p);
    entry->deinit();
    check (true, "destroy and deinit");
    dlclose (lib);

    std::printf ("\n%s (%d failure%s)\n", failures ? "FAILED" : "ALL CLAP HOST CHECKS PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
