// panel_test.mm  (macOS only)
// Loads the built CLAP, opens its panel through the CLAP GUI extension in an
// offscreen window, renders screenshots, drives every control with synthetic
// mouse events, checks edits reach the host as gesture/value events, checks the
// spools turn while audio runs (and stop on PAUSE), tests presets, and closes.
//
//   panel_test <path to the .clap binary> <output dir for PNGs>

#import <Cocoa/Cocoa.h>

#include <clap/clap.h>

#include "Params.h"
#include "Editor.h"
#include "PanelLayout.h"

#include <dlfcn.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

static int failures = 0;
static void check (bool ok, const char* what)
{
    std::printf ("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (! ok) ++failures;
}

static int flushRequests = 0;
static void hpRescan (const clap_host_t*, clap_param_rescan_flags) {}
static void hpClear (const clap_host_t*, clap_id, clap_param_clear_flags) {}
static void hpRequestFlush (const clap_host_t*) { ++flushRequests; }
static const clap_host_params_t hostParams = { hpRescan, hpClear, hpRequestFlush };
static const void* hGetExt (const clap_host_t*, const char* id) { return ! std::strcmp (id, CLAP_EXT_PARAMS) ? &hostParams : nullptr; }
static void hNoop (const clap_host_t*) {}
static const clap_host_t host = { CLAP_VERSION_INIT, nullptr, "panel_test", "TB", "", "1.0", hGetExt, hNoop, hNoop, hNoop };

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
static uint32_t noEvents (const clap_input_events_t*) { return 0; }
static const clap_event_header_t* noGet (const clap_input_events_t*, uint32_t) { return nullptr; }

static NSData* renderPNG (NSView* v, const std::string& path)
{
    const NSRect b = [v bounds];
    NSBitmapImageRep* rep = [v bitmapImageRepForCachingDisplayInRect: b];
    [v cacheDisplayInRect: b toBitmapImageRep: rep];
    NSData* png = [rep representationUsingType: NSBitmapImageFileTypePNG properties: [NSDictionary dictionary]];
    [png writeToFile: [NSString stringWithUTF8String: path.c_str()] atomically: YES];
    std::printf ("  wrote %s (%lu bytes)\n", path.c_str(), (unsigned long) [png length]);
    return png;
}

static void mouse (NSWindow* w, NSView* v, NSEventType type, NSPoint panelPt, int clicks = 1)
{
    const NSPoint wp = [v convertPoint: panelPt toView: nil];
    NSEvent* e = [NSEvent mouseEventWithType: type location: wp modifierFlags: 0 timestamp: 0
                                windowNumber: [w windowNumber] context: nil eventNumber: 0
                                  clickCount: clicks pressure: 1.0f];
    if (type == NSEventTypeLeftMouseDown) [v mouseDown: e];
    else if (type == NSEventTypeLeftMouseDragged) [v mouseDragged: e];
    else [v mouseUp: e];
}
static void click (NSWindow* w, NSView* v, NSPoint pt, int clicks = 1)
{
    mouse (w, v, NSEventTypeLeftMouseDown, pt, clicks);
    mouse (w, v, NSEventTypeLeftMouseUp, pt, clicks);
}
static void pump (double secs) { [[NSRunLoop currentRunLoop] runUntilDate: [NSDate dateWithTimeIntervalSinceNow: secs]]; }

static double val (const clap_plugin_t* p, const clap_plugin_params_t* pp, int id)
{
    double v = -1; pp->get_value (p, (clap_id) id, &v); return v;
}

// One processing block, so queued panel edits reach the "host".
static void processBlock (const clap_plugin_t* p, OutEvents& out)
{
    std::vector<float> l (256, 0.0f), r (256, 0.0f), ol (256), orr (256);
    float* ins[2] = { &l[0], &r[0] };
    float* outs[2] = { &ol[0], &orr[0] };
    clap_audio_buffer_t ib; std::memset (&ib, 0, sizeof (ib)); ib.data32 = ins; ib.channel_count = 2;
    clap_audio_buffer_t ob; std::memset (&ob, 0, sizeof (ob)); ob.data32 = outs; ob.channel_count = 2;
    clap_input_events_t in = { nullptr, noEvents, noGet };
    clap_process_t pr; std::memset (&pr, 0, sizeof (pr));
    pr.steady_time = -1; pr.frames_count = 256;
    pr.audio_inputs = &ib; pr.audio_inputs_count = 1; pr.audio_outputs = &ob; pr.audio_outputs_count = 1;
    pr.in_events = &in; pr.out_events = &out.list;
    p->process (p, &pr);
}

static void setParam (const clap_plugin_t* p, const clap_plugin_params_t* pp, int id, double v)
{
    clap_event_param_value_t ev; std::memset (&ev, 0, sizeof (ev));
    ev.header.size = sizeof (ev); ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID; ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.param_id = (clap_id) id; ev.value = v; ev.note_id = -1; ev.port_index = -1; ev.channel = -1; ev.key = -1;
    struct L { static uint32_t size (const clap_input_events_t*) { return 1; }
               static const clap_event_header_t* get (const clap_input_events_t* l, uint32_t) { return (const clap_event_header_t*) l->ctx; } };
    clap_input_events_t in = { &ev, L::size, L::get };
    OutEvents o; pp->flush (p, &in, &o.list);
}

// Play audio through the plugin while the panel's timer runs, like a host playing
static void playFor (const clap_plugin_t* p, double secs)
{
    static double ph = 0.0;
    std::vector<float> l (512), r (512), ol (512), orr (512);
    const int steps = (int) (secs / 0.02);
    for (int s = 0; s < steps; ++s)
    {
        for (int i = 0; i < 512; ++i)
        {
            ph += 220.0 / 44100.0;
            l[i] = r[i] = (float) (0.4 * std::sin (6.283185307 * ph) + 0.15 * std::sin (6.283185307 * ph * 3.01));
        }
        float* ins[2] = { &l[0], &r[0] };
        float* outs[2] = { &ol[0], &orr[0] };
        clap_audio_buffer_t ib; std::memset (&ib, 0, sizeof (ib)); ib.data32 = ins; ib.channel_count = 2;
        clap_audio_buffer_t ob; std::memset (&ob, 0, sizeof (ob)); ob.data32 = outs; ob.channel_count = 2;
        clap_input_events_t in = { nullptr, noEvents, noGet };
        OutEvents out;
        clap_process_t pr; std::memset (&pr, 0, sizeof (pr));
        pr.steady_time = -1; pr.frames_count = 512;
        pr.audio_inputs = &ib; pr.audio_inputs_count = 1; pr.audio_outputs = &ob; pr.audio_outputs_count = 1;
        pr.in_events = &in; pr.out_events = &out.list;
        p->process (p, &pr);
        pump (0.02);
    }
}

static NSBitmapImageRep* grab (NSView* v)
{
    const NSRect b = [v bounds];
    NSBitmapImageRep* rep = [v bitmapImageRepForCachingDisplayInRect: b];
    [v cacheDisplayInRect: b toBitmapImageRep: rep];
    return rep;
}

// Pixels that differ between two grabs inside a panel rectangle (y down)
static int regionDiff (NSBitmapImageRep* a, NSBitmapImageRep* b, NSRect r, NSView* v)
{
    const double sx = (double) [a pixelsWide] / [v bounds].size.width;
    const double sy = (double) [a pixelsHigh] / [v bounds].size.height;
    int n = 0;
    for (int y = (int) (r.origin.y * sy); y < (int) (NSMaxY (r) * sy); y += 2)
        for (int x = (int) (r.origin.x * sx); x < (int) (NSMaxX (r) * sx); x += 2)
            if (! [[a colorAtX: x y: y] isEqual: [b colorAtX: x y: y]]) ++n;
    return n;
}

using namespace tbtapephase;
using namespace tbtapephase::layout;

static int findCtl (int param, int type, float value = -1.0f)
{
    for (int i = 0; i < kNumCtls; ++i)
        if (kCtls[i].param == param && kCtls[i].type == type && (value < 0.0f || kCtls[i].value == value)) return i;
    return -1;
}
static NSPoint at (int ctl) { return NSMakePoint (kCtls[ctl].cx, kCtls[ctl].cy); }
static double plainDefault (int i) { return kParamKind[i] == kEndSel ? (double) endIndex (kDefaults[i]) : (double) kDefaults[i]; }

int main (int argc, char** argv)
{
    if (argc < 3) { std::printf ("usage: %s <clap binary> <png dir>\n", argv[0]); return 2; }
    setvbuf (stdout, 0, _IONBF, 0);
    NSAutoreleasePool* pool = [[NSAutoreleasePool alloc] init];
    [NSApplication sharedApplication];
    const std::string dir = argv[2];

    const std::string presetFile = dir + "/test_presets/Presets.txt";
    setenv ("TBTAPEPHASE_PRESET_FILE", presetFile.c_str(), 1);
    std::remove (presetFile.c_str());

    void* lib = dlopen (argv[1], RTLD_NOW | RTLD_LOCAL);
    if (! lib) { std::printf ("dlopen failed: %s\n", dlerror()); return 1; }
    const clap_plugin_entry_t* entry = (const clap_plugin_entry_t*) dlsym (lib, "clap_entry");
    entry->init (argv[1]);
    const clap_plugin_factory_t* f = (const clap_plugin_factory_t*) entry->get_factory (CLAP_PLUGIN_FACTORY_ID);
    const clap_plugin_t* p = f->create_plugin (f, &host, f->get_plugin_descriptor (f, 0)->id);
    p->init (p);
    p->activate (p, 44100.0, 1, 4096);
    p->start_processing (p);
    const clap_plugin_params_t* pp = (const clap_plugin_params_t*) p->get_extension (p, CLAP_EXT_PARAMS);

    std::printf ("Panel\n");
    const clap_plugin_gui_t* gui = (const clap_plugin_gui_t*) p->get_extension (p, CLAP_EXT_GUI);
    check (gui && gui->is_api_supported (p, CLAP_WINDOW_API_COCOA, false), "supports an embedded Cocoa panel");
    uint32_t w = 0, h = 0;
    check (gui->create (p, CLAP_WINDOW_API_COCOA, false) && gui->get_size (p, &w, &h) && w == (uint32_t) kEditorWidth && h == (uint32_t) kEditorHeight,
           "panel size as declared (1300 x 470)");

    NSWindow* win = [[NSWindow alloc] initWithContentRect: NSMakeRect (0, 0, w, h) styleMask: NSWindowStyleMaskBorderless
                                                  backing: NSBackingStoreBuffered defer: NO];
    NSView* parent = [win contentView];
    clap_window_t cw; cw.api = CLAP_WINDOW_API_COCOA; cw.cocoa = parent;
    check (gui->set_parent (p, &cw) && gui->show (p), "panel attaches to the host's view");
    check ([[parent subviews] count] == 1, "panel view added");
    NSView* panel = [[parent subviews] count] ? [[parent subviews] objectAtIndex: 0] : nil;
    if (! panel) return 1;
    NSData* pngDefault = renderPNG (panel, dir + "/panel_default.png");
    check ([pngDefault length] > 20000, "panel renders");

    std::printf ("\nKnobs\n");
    OutEvents out;
    {
        const int iOff = findCtl (kOffset, kCtlKnob);
        setParam (p, pp, kOffset, 0.5);
        flushRequests = 0;
        const NSPoint q = at (iOff);
        mouse (win, panel, NSEventTypeLeftMouseDown,    q);
        mouse (win, panel, NSEventTypeLeftMouseDragged, NSMakePoint (q.x, q.y + 25));
        mouse (win, panel, NSEventTypeLeftMouseDragged, NSMakePoint (q.x, q.y + 50));
        mouse (win, panel, NSEventTypeLeftMouseUp,      NSMakePoint (q.x, q.y + 50));
        const double g1 = val (p, pp, kOffset);
        std::printf ("  OFFSET 0.50 -> %.2f\n", g1);
        check (std::fabs (g1 - 0.25) < 0.02, "dragging a knob down turns it down");
        check (flushRequests > 0, "the host is asked to collect the edit");
        processBlock (p, out);
        check (out.begins == 1 && out.ends == 1 && out.values >= 1, "edit reaches the host as begin / value / end");
        click (win, panel, q, 2);
        check (std::fabs (val (p, pp, kOffset) - kDefaults[kOffset]) < 1e-6, "double-click resets a knob");

        std::vector<int> knobs;
        for (int i = 0; i < kNumCtls; ++i) if (kCtls[i].type == kCtlKnob || kCtls[i].type == kCtlSmallKnob) knobs.push_back (i);
        bool all = true;
        for (size_t k = 0; k < knobs.size(); ++k)
        {
            for (size_t j = 0; j < knobs.size(); ++j) setParam (p, pp, kCtls[knobs[j]].param, 0.5);
            const NSPoint c = at (knobs[k]);
            mouse (win, panel, NSEventTypeLeftMouseDown,    c);
            mouse (win, panel, NSEventTypeLeftMouseDragged, NSMakePoint (c.x, c.y - 20));
            mouse (win, panel, NSEventTypeLeftMouseUp,      NSMakePoint (c.x, c.y - 20));
            bool others = true;
            for (size_t j = 0; j < knobs.size(); ++j)
                if (j != k && val (p, pp, kCtls[knobs[j]].param) != 0.5) others = false;
            if (! (val (p, pp, kCtls[knobs[k]].param) > 0.55) || ! others)
            { all = false; std::printf ("  knob %s did not turn alone\n", kParamNames[kCtls[knobs[k]].param]); }
        }
        for (size_t j = 0; j < knobs.size(); ++j) setParam (p, pp, kCtls[knobs[j]].param, kDefaults[kCtls[knobs[j]].param]);
        check (all && knobs.size() == 11, "all eleven knobs turn, each on its own");
    }

    std::printf ("\nKeys\n");
    {
        const int pauseB = findCtl (kPauseB, kCtlPause), playB = findCtl (kPauseB, kCtlPlay);
        click (win, panel, at (pauseB));
        check (val (p, pp, kPauseB) == 1.0 && val (p, pp, kPauseA) == 0.0, "deck B PAUSE goes in, deck A keeps playing");
        pump (0.1);
        renderPNG (panel, dir + "/panel_deck_b_paused.png");
        click (win, panel, at (playB));
        check (val (p, pp, kPauseB) == 0.0, "deck B PLAY lets go of PAUSE");

        const int rel = findCtl (kRelease, kCtlRelease);
        OutEvents drained, o2;
        processBlock (p, drained);                 // earlier clicks' events out of the way
        mouse (win, panel, NSEventTypeLeftMouseDown, at (rel));
        check (val (p, pp, kRelease) == 1.0, "RELEASE held: in");
        pump (0.05);
        renderPNG (panel, dir + "/panel_release_held.png");
        mouse (win, panel, NSEventTypeLeftMouseUp, at (rel));
        processBlock (p, o2);
        check (val (p, pp, kRelease) == 0.0 && o2.begins == 1 && o2.ends == 1, "RELEASE let go: out, one gesture for the host");

        click (win, panel, at (findCtl (kEnd, kCtlSelect, 0.0f)));
        const double m0 = val (p, pp, kEnd);
        click (win, panel, at (findCtl (kEnd, kCtlSelect, 0.5f)));
        const double m1 = val (p, pp, kEnd);
        click (win, panel, at (findCtl (kEnd, kCtlSelect, 1.0f)));
        const double m2 = val (p, pp, kEnd);
        check (m0 == 0.0 && m1 == 1.0 && m2 == 2.0, "AT END: HOLD, LOOP, BOUNCE keys");

        click (win, panel, at (findCtl (kPolarity, kCtlSelect, 1.0f)));
        check (val (p, pp, kPolarity) == 1.0, "POLARITY INVERT");
        pump (0.05);
        renderPNG (panel, dir + "/panel_inverted.png");
        click (win, panel, at (findCtl (kPolarity, kCtlSelect, 0.0f)));
        check (val (p, pp, kPolarity) == 0.0, "POLARITY NORMAL");

        const int cue = findCtl (kCueOnPlay, kCtlToggle);
        click (win, panel, at (cue));
        check (val (p, pp, kCueOnPlay) == 0.0, "CUE ON PLAY off");
        click (win, panel, at (cue));
        check (val (p, pp, kCueOnPlay) == 1.0, "and on again");

        const int byp = findCtl (kBypass, kCtlToggle);
        click (win, panel, at (byp));
        check (val (p, pp, kBypass) == 1.0, "BYPASS key latches in");
        pump (0.1);
        renderPNG (panel, dir + "/panel_bypassed.png");
        click (win, panel, at (byp));
        check (val (p, pp, kBypass) == 0.0, "and out again");
    }

    std::printf ("\nSpools\n");
    {
        const NSRect doorA = NSMakeRect (kDeckX[0] + kDoorX + 20, kDoorY + 30, kDoorW - 40, kDoorH - 60);
        const NSRect doorB = NSMakeRect (kDeckX[1] + kDoorX + 20, kDoorY + 30, kDoorW - 40, kDoorH - 60);
        pump (0.5);
        NSBitmapImageRep* s0 = [grab (panel) retain];
        pump (0.4);
        NSBitmapImageRep* s1 = [grab (panel) retain];
        const int still = regionDiff (s0, s1, doorA, panel);
        std::printf ("  no audio: %d pixels changed in deck A's door\n", still);
        check (still == 0, "no audio running: the spools stand still");
        playFor (p, 0.2);
        NSBitmapImageRep* p0 = [grab (panel) retain];
        playFor (p, 0.4);
        NSBitmapImageRep* p1 = [grab (panel) retain];
        const int movA = regionDiff (p0, p1, doorA, panel), movB = regionDiff (p0, p1, doorB, panel);
        std::printf ("  playing: %d / %d pixels changed in the doors\n", movA, movB);
        check (movA > 30 && movB > 30, "audio running: both decks' spools turn");
        renderPNG (panel, dir + "/panel_playing.png");
        setParam (p, pp, kPauseB, 1.0);
        playFor (p, 0.2);
        NSBitmapImageRep* q0 = [grab (panel) retain];
        playFor (p, 0.4);
        NSBitmapImageRep* q1 = [grab (panel) retain];
        const int qa = regionDiff (q0, q1, doorA, panel), qb = regionDiff (q0, q1, doorB, panel);
        std::printf ("  deck B paused: %d / %d pixels changed\n", qa, qb);
        check (qa > 30 && qb == 0, "PAUSE on deck B: its spools stop, deck A's keep turning");
        setParam (p, pp, kPauseB, 0.0);
        [s0 release]; [s1 release]; [p0 release]; [p1 release]; [q0 release]; [q1 release];
    }

    std::printf ("\nPresets\n");
    #define SLOT(k) NSMakePoint (slotCx (k), slotCy())
    const NSPoint savePt = NSMakePoint (kSaveX + kSaveW * 0.5, kSaveY + kSaveH * 0.5);
    const NSPoint readPt = NSMakePoint (kReadX + kReadW * 0.5, kReadY + kReadH * 0.5);
    setParam (p, pp, kDrift, 0.3);
    setParam (p, pp, kPolarity, 1.0);
    pump (0.1);
    click (win, panel, savePt);
    click (win, panel, SLOT (2));
    FILE* pf = std::fopen (presetFile.c_str(), "r");
    check (pf != 0, "SAVE then a slot writes the preset file");
    if (pf) std::fclose (pf);
    NSTextField* field = nil;
    for (NSView* sv in [panel subviews]) if ([sv isKindOfClass: [NSTextField class]]) field = (NSTextField*) sv;
    check (field != nil, "saving opens a box to name the preset");
    renderPNG (panel, dir + "/panel_naming.png");
    if (field)
    {
        [field setStringValue: @"Itchycoo jet, negative"];
        [field sendAction: [field action] to: [field target]];
        pump (0.2);
    }
    bool named = false;
    pf = std::fopen (presetFile.c_str(), "r");
    if (pf) { char ln[256]; while (std::fgets (ln, sizeof (ln), pf)) if (std::strstr (ln, "name 3: Itchycoo jet, negative")) named = true; std::fclose (pf); }
    check (named, "Return saves the name with the preset");
    renderPNG (panel, dir + "/panel_preset_saved.png");

    setParam (p, pp, kDrift, 0.9);
    setParam (p, pp, kPolarity, 0.0);
    setParam (p, pp, kBypass, 1.0);
    setParam (p, pp, kPauseB, 1.0);
    pump (0.1);
    click (win, panel, SLOT (2));
    check (std::fabs (val (p, pp, kDrift) - 0.3) < 1e-5 && val (p, pp, kPolarity) == 1.0, "clicking the slot recalls the saved settings");
    check (val (p, pp, kBypass) == 1.0 && val (p, pp, kPauseB) == 1.0, "recalling a preset leaves BYPASS and the deck keys alone");
    setParam (p, pp, kBypass, 0.0);
    setParam (p, pp, kPauseB, 0.0);
    renderPNG (panel, dir + "/panel_preset_loaded.png");

    click (win, panel, readPt);
    field = nil;
    for (NSView* sv in [panel subviews]) if ([sv isKindOfClass: [NSTextField class]]) field = (NSTextField*) sv;
    check (field != nil && [[field stringValue] isEqualToString: @"Itchycoo jet, negative"], "clicking the readout opens the name to edit");
    if (field)
    {
        [field setStringValue: @"Something else"];
        [(id) panel control: field textView: nil doCommandBySelector: @selector (cancelOperation:)];
        pump (0.2);
    }
    named = false;
    pf = std::fopen (presetFile.c_str(), "r");
    if (pf) { char ln[256]; while (std::fgets (ln, sizeof (ln), pf)) if (std::strstr (ln, "name 3: Itchycoo jet, negative")) named = true; std::fclose (pf); }
    check (named, "Esc keeps the old name");

    click (win, panel, savePt);
    click (win, panel, SLOT (4));
    field = nil;
    for (NSView* sv in [panel subviews]) if ([sv isKindOfClass: [NSTextField class]]) field = (NSTextField*) sv;
    if (field)
    {
        [field setStringValue: @"Forty characters of name, all of them!!"];
        [field sendAction: [field action] to: [field target]];
        pump (0.2);
    }
    renderPNG (panel, dir + "/panel_long_name.png");
    const double before = val (p, pp, kDrift);
    click (win, panel, SLOT (5));
    check (val (p, pp, kDrift) == before, "an empty slot changes nothing");
    setParam (p, pp, kPolarity, 0.0);
    setParam (p, pp, kDrift, kDefaults[kDrift]);

    std::printf ("\nHost automation shows on the panel\n");
    NSData* pngBefore = renderPNG (panel, dir + "/panel_before_host.png");
    setParam (p, pp, kSpeedA, 0.9);
    setParam (p, pp, kEnd, 0.0);
    pump (0.3);
    NSData* pngAfter = renderPNG (panel, dir + "/panel_changed.png");
    check (! [pngAfter isEqualToData: pngBefore], "panel redraws after host changes");

    std::printf ("\nShowcase\n");
    for (int i = 0; i < kNumParams; ++i) if (i != kRelease) setParam (p, pp, i, plainDefault (i));
    setParam (p, pp, kRelease, 1.0);
    setParam (p, pp, kRelease, 0.0);
    playFor (p, 3.0);
    renderPNG (panel, dir + "/panel_showcase.png");

    std::printf ("\nClose\n");
    gui->destroy (p);
    check ([[parent subviews] count] == 0, "destroying the GUI removes the panel");
    check (gui->create (p, CLAP_WINDOW_API_COCOA, false) && gui->set_parent (p, &cw) && [[parent subviews] count] == 1, "reopens");
    gui->destroy (p);
    p->stop_processing (p);
    p->deactivate (p);
    p->destroy (p);
    entry->deinit();
    [win release];
    [pool release];
    dlclose (lib);

    std::printf ("\n%s (%d failure%s)\n", failures ? "FAILED" : "ALL PANEL CHECKS PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
