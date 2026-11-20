// Minimal native VST2 host, the bridge's runnable check:
//   testhost <plugin.so> [--gui SECONDS] [--at X,Y] [--managed] [--param N] [--list]
// Loads the plugin, checks params/state round-trip, plays a note and expects sound. With --gui it
// also opens the editor in an X11 window and reports what the plugin sends back.
#include "../src/vst2.h"
#include <X11/Xlib.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <string>
#include <unistd.h>
#include <vector>

static Display* dpy;
static Window win;
static VstTimeInfo timeinfo;
static int midi_out, cur_block;
struct Got { int block, delta; unsigned char d[3]; };
static std::vector<Got> got; // MIDI the plugin sent back

static intptr_t master(AEffect*, int32_t op, int32_t idx, intptr_t val, void* ptr, float opt) {
    switch (op) {
    case audioMasterVersion: return 2400;
    case audioMasterGetTime: return (intptr_t)&timeinfo;
    case audioMasterGetProductString: strcpy((char*)ptr, "testhost"); return 1;
    case audioMasterAutomate: printf("automate param=%d value=%.4f\n", idx, opt); fflush(stdout); return 0;
    case audioMasterSizeWindow:
        printf("resize %dx%ld\n", idx, (long)val);
        if (dpy) { XResizeWindow(dpy, win, idx, (unsigned)val); XFlush(dpy); }
        return 1;
    case audioMasterProcessEvents: {
        VstEvents* e = (VstEvents*)ptr;
        midi_out += e->numEvents;
        for (int i = 0; i < e->numEvents; i++) {
            VstMidiEvent* m = (VstMidiEvent*)e->events[i];
            if (m->type == kVstMidiType) got.push_back({cur_block, m->deltaFrames, {(unsigned char)m->midiData[0], (unsigned char)m->midiData[1], (unsigned char)m->midiData[2]}});
        }
        return 1;
    }
    }
    return 0;
}

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); return 1; } } while (0)

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: testhost <plugin.so> [--gui SECONDS] [--at X,Y] [--managed] [--param N] [--list]\n"); return 2; }
    int gui = 0, wx = 60, wy = 60, sp = 0, settle = 20, block = 512, announce = 0, hold = 0, reopen = 1, warmup = 0, note_at = -1;
    bool twice = false, echo = false, quiet_ok = false;
    bool list = false, managed = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--gui") && i + 1 < argc) gui = atoi(argv[++i]);
        if (!strcmp(argv[i], "--param") && i + 1 < argc) sp = atoi(argv[++i]);
        if (!strcmp(argv[i], "--list")) list = true;
        // robustness knobs
        if (!strcmp(argv[i], "--block") && i + 1 < argc) block = atoi(argv[++i]);       // frames per process call
        if (!strcmp(argv[i], "--announce") && i + 1 < argc) announce = atoi(argv[++i]); // effSetBlockSize value, if it should differ
        if (!strcmp(argv[i], "--hold") && i + 1 < argc) hold = atoi(argv[++i]);         // keep processing this many seconds at the end
        if (!strcmp(argv[i], "--reopen") && i + 1 < argc) reopen = atoi(argv[++i]);     // open/close the editor this many times
        if (!strcmp(argv[i], "--midi-echo")) echo = true; // plugin must return each note an octave up (test/plugins)
        if (!strcmp(argv[i], "--warmup") && i + 1 < argc) warmup = atoi(argv[++i]);     // seconds of silence first (sample loading)
        if (!strcmp(argv[i], "--note-at") && i + 1 < argc) note_at = atoi(argv[++i]);   // with --gui: play a note this many seconds in
        if (!strcmp(argv[i], "--quiet-ok")) quiet_ok = true; // don't insist on sound or MIDI after the note-on
        if (!strcmp(argv[i], "--twice")) twice = true;                                  // run a second instance alongside
        if (!strcmp(argv[i], "--managed")) managed = true; // let the window manager frame the window, like a DAW's
        if (!strcmp(argv[i], "--settle") && i + 1 < argc) settle = atoi(argv[++i]); // x50 ms to wait after a state load
        if (!strcmp(argv[i], "--at") && i + 1 < argc) sscanf(argv[++i], "%d,%d", &wx, &wy);
    }
    void* lib = dlopen(argv[1], RTLD_NOW);
    CHECK(lib, "dlopen: %s", dlerror());
    auto entry = (AEffect* (*)(AudioMasterCb))dlsym(lib, "VSTPluginMain");
    CHECK(entry, "no VSTPluginMain");
    AEffect* fx = entry(master);
    CHECK(fx && fx->magic == kVstMagic, "plugin did not load");
    auto disp = [&](int32_t op, int32_t idx = 0, intptr_t val = 0, void* ptr = nullptr, float opt = 0) { return fx->dispatcher(fx, op, idx, val, ptr, opt); };

    char name[256] = {}, vendor[256] = {};
    disp(effOpen);
    disp(effGetEffectName, 0, 0, name);
    disp(effGetVendorString, 0, 0, vendor);
    printf("loaded '%s' by '%s': %d in, %d out, %d params, flags %#x, id %#x, latency %d\n", name, vendor,
           fx->numInputs, fx->numOutputs, fx->numParams, fx->flags, fx->uniqueID, fx->initialDelay);
    for (int i = 0; i < fx->numParams && (list || i < 3); i++) {
        char pn[256] = {}, pd[256] = {}, pl[256] = {};
        disp(effGetParamName, i, 0, pn); disp(effGetParamDisplay, i, 0, pd); disp(effGetParamLabel, i, 0, pl);
        printf("  param %d: %s = %s %s (%.3f)\n", i, pn, pd, pl, fx->getParameter(fx, i));
    }

    const int sr = 48000;
    // A rolling 4/4 transport at 120 bpm, like a DAW in playback; arpeggiators and sequencers need it.
    timeinfo.sampleRate = sr; timeinfo.tempo = 120; timeinfo.timeSigNumerator = timeinfo.timeSigDenominator = 4;
    timeinfo.flags = kVstTempoValid | kVstTransportPlaying | kVstPpqPosValid | kVstBarsValid | kVstTimeSigValid;
    disp(effSetSampleRate, 0, 0, nullptr, sr);
    disp(effSetBlockSize, 0, announce ? announce : block);
    disp(effMainsChanged, 0, 1);

    std::vector<std::vector<float>> ib(fx->numInputs, std::vector<float>(block, 0.25f)), ob(fx->numOutputs, std::vector<float>(block));
    std::vector<float*> ip, op;
    for (auto& b : ib) ip.push_back(b.data());
    for (auto& b : ob) op.push_back(b.data());
    auto run = [&](int blocks, bool note) {
        float peak = 0;
        double worst = 0, total = 0;
        for (int b = 0; b < blocks; b++) {
            if (note && b == 0) {
                VstMidiEvent m{kVstMidiType, sizeof m, 0, 0, 0, 0, {(char)0x90, 60, 100, 0}, 0, 0, 0, 0};
                VstEvents ev{1, 0, {(VstEvent*)&m, nullptr}};
                disp(effProcessEvents, 0, 0, &ev);
            }
            timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            fx->processReplacing(fx, ip.data(), op.data(), block);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            double us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
            total += us;
            if (b) worst = std::fmax(worst, us); // the first block pays for the plugin's own warm-up
            timeinfo.samplePos += block;
            timeinfo.ppqPos = timeinfo.samplePos / sr * timeinfo.tempo / 60;
            timeinfo.barStartPos = std::floor(timeinfo.ppqPos / 4) * 4;
            for (auto& ch : ob) for (float s : ch) { CHECK(std::isfinite(s), "non-finite output"); peak = std::fmax(peak, std::fabs(s)); }
        }
        printf("processed %d blocks%s, peak %.4f, %.0f us/block avg, %.0f us worst (bridge + plugin DSP)\n", blocks,
               note ? " with a note" : "", peak, total / blocks, worst);
        return peak > 1e-4f ? 0 : 2;
    };
    if (echo) { // notes in on channel 3, expected back +12 in the same block at the same offset
        auto send = [&](unsigned char status, unsigned char vel, int delta) {
            VstMidiEvent m{kVstMidiType, sizeof m, delta, 0, 0, 0, {(char)status, 60, (char)vel, 0}, 0, 0, 0, 0};
            VstEvents ev{1, 0, {(VstEvent*)&m, nullptr}};
            disp(effProcessEvents, 0, 0, &ev);
        };
        for (cur_block = 0; cur_block < 6; cur_block++) {
            if (cur_block == 1) send(0x92, 100, 37);
            if (cur_block == 4) send(0x82, 64, 5);
            fx->processReplacing(fx, ip.data(), op.data(), block);
        }
        for (auto& g : got) printf("  got %02x %d %d in block %d at frame %d\n", g.d[0], g.d[1], g.d[2], g.block, g.delta);
        CHECK(got.size() == 2, "expected 2 MIDI events back, got %zu", got.size());
        CHECK(got[0].block == 1 && got[0].delta == 37 && got[0].d[0] == 0x92 && got[0].d[1] == 72 && got[0].d[2] == 100, "note-on came back wrong");
        CHECK(got[1].block == 4 && got[1].delta == 5 && got[1].d[0] == 0x82 && got[1].d[1] == 72 && got[1].d[2] == 64, "note-off came back wrong");
        printf("MIDI echo: both notes came back in the right block, at the right frame, channel and velocity intact\n");
    }
    if (twice) {
        AEffect* fx2 = entry(master);
        CHECK(fx2 && fx2->magic == kVstMagic && fx2 != fx, "second instance did not load");
        fx2->dispatcher(fx2, effOpen, 0, 0, nullptr, 0);
        fx2->dispatcher(fx2, effSetSampleRate, 0, 0, nullptr, sr);
        fx2->dispatcher(fx2, effSetBlockSize, 0, block, nullptr, 0);
        fx2->dispatcher(fx2, effMainsChanged, 0, 1, nullptr, 0);
        std::vector<std::vector<float>> ob2(fx2->numOutputs, std::vector<float>(block));
        std::vector<float*> op2;
        for (auto& b : ob2) op2.push_back(b.data());
        for (int b = 0; b < 20; b++) {
            fx->processReplacing(fx, ip.data(), op.data(), block);
            fx2->processReplacing(fx2, ip.data(), op2.data(), block);
        }
        fx2->setParameter(fx2, 0, 0.25f);
        fx2->dispatcher(fx2, effMainsChanged, 0, 0, nullptr, 0);
        fx2->dispatcher(fx2, effClose, 0, 0, nullptr, 0);
        printf("second instance ran alongside and closed\n");
    }
    for (int i = 0; i < warmup * 100; i++) { fx->processReplacing(fx, ip.data(), op.data(), block); usleep(10000); }
    int r = run(40, true);
    CHECK(r != 1, "bad output");
    printf("MIDI events out: %d\n", midi_out);
    CHECK(r == 0 || midi_out > 0 || !(fx->flags & effFlagsIsSynth) || quiet_ok, "synth stayed silent after a note-on"); // MIDI generators emit notes instead

    // State must survive a save / scramble / restore cycle.
    if (sp < fx->numParams) {
        float before = fx->getParameter(fx, sp);
        void* data = nullptr;
        intptr_t size = disp(effGetChunk, 0, 0, &data);
        CHECK(size > 0 && data, "no state");
        std::vector<char> saved((char*)data, (char*)data + size);
        float other = before > 0.5f ? 0.1f : 0.9f;
        fx->setParameter(fx, sp, other);
        run(2, false); // lets the host apply it
        usleep(100000);
        auto differing = [&] { // bytes of the current state that differ from the saved one
            void* d2 = nullptr;
            intptr_t n2 = disp(effGetChunk, 0, 0, &d2);
            size_t diff = n2 == size ? 0 : 1;
            for (intptr_t k = 0; k < n2 && k < size; k++) diff += ((char*)d2)[k] != saved[k];
            return diff;
        };
        size_t changed = differing();
        disp(effSetChunk, 0, saved.size(), saved.data());
        run(4, false); // some plugins (Surge) apply a state load on the audio thread, then report back
        for (int k = 0; k < settle; k++) { run(1, false); usleep(50000); }
        size_t left = differing();
        float after = fx->getParameter(fx, sp);
        printf("state: %ld bytes, param %d %.4f -> %.4f (%zu bytes changed) -> restored %.4f (%zu bytes differ)\n",
               (long)size, sp, before, other, changed, after, left);
        // Either proof will do: some plugins restore fine but report the old value for a while (Surge VST3).
        CHECK(std::fabs(after - before) < 1e-3f || (changed && !left), "state did not restore param %d", sp);
    }

    if (gui && (fx->flags & effFlagsHasEditor)) {
        dpy = XOpenDisplay(nullptr);
        CHECK(dpy, "no X display");
        XSetWindowAttributes at{};
        at.override_redirect = !managed; // by default keep the window manager out of the test
        at.background_pixel = 0x303030;
        win = XCreateWindow(dpy, DefaultRootWindow(dpy), wx, wy, 640, 480, 0, CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel, &at);
        if (managed) { // a dialog-type window: tiling WMs float it instead of rearranging the desktop
            Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), dialog = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
            XChangeProperty(dpy, win, type, 4 /* XA_ATOM */, 32, PropModeReplace, (unsigned char*)&dialog, 1);
            XStoreName(dpy, win, "winplug test");
        }
        XMapRaised(dpy, win);
        XSync(dpy, False);
        ERect* rc = nullptr;
        for (int k = 1; k < reopen; k++) { // extra open/close cycles first
            CHECK(disp(effEditOpen, 0, 0, (void*)win), "effEditOpen failed on cycle %d", k);
            for (int i = 0; i < 10; i++) { disp(effEditIdle); usleep(50000); }
            disp(effEditClose);
        }
        CHECK(disp(effEditOpen, 0, 0, (void*)win), "effEditOpen failed");
        disp(effEditGetRect, 0, 0, &rc);
        printf("editor open, window %#lx at %d,%d\n", win, wx, wy);
        fflush(stdout);
        float gui_peak = 0;
        for (int i = 0; i < gui * 100; i++) { // audio keeps running while the editor is open, like in a DAW
            if (i % 5 == 0) disp(effEditIdle);
            if (note_at >= 0 && i == note_at * 100) {
                VstMidiEvent m{kVstMidiType, sizeof m, 0, 0, 0, 0, {(char)0x90, 60, 100, 0}, 0, 0, 0, 0};
                VstEvents ev{1, 0, {(VstEvent*)&m, nullptr}};
                disp(effProcessEvents, 0, 0, &ev);
            }
            fx->processReplacing(fx, ip.data(), op.data(), block);
            if (note_at >= 0 && i >= note_at * 100) for (auto& ch : ob) for (float v : ch) gui_peak = std::fmax(gui_peak, std::fabs(v));
            usleep(10000);
        }
        if (note_at >= 0) printf("note played with the editor open: peak %.4f\n", gui_peak);
        disp(effEditClose);
        XDestroyWindow(dpy, win);
        XCloseDisplay(dpy);
    }

    if (hold) { // keeps the audio running, for killing one side or the other from outside
        printf("holding for %d s\n", hold);
        fflush(stdout);
        for (int i = 0; i < hold * 100; i++) { fx->processReplacing(fx, ip.data(), op.data(), block); usleep(10000); }
        char pn[256] = {};
        disp(effGetParamName, 0, 0, pn);
        printf("after hold: host %s\n", pn[0] ? "still answering" : "gone, plugin went quiet without hanging");
    }
    disp(effMainsChanged, 0, 0);
    disp(effClose);
    printf("OK\n");
    return 0;
}
