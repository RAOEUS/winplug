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
static int midi_out;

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
    case audioMasterProcessEvents: midi_out += ((VstEvents*)ptr)->numEvents; return 1;
    }
    return 0;
}

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); return 1; } } while (0)

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: testhost <plugin.so> [--gui SECONDS] [--at X,Y] [--managed] [--param N] [--list]\n"); return 2; }
    int gui = 0, wx = 60, wy = 60, sp = 0, settle = 20;
    bool list = false, managed = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--gui") && i + 1 < argc) gui = atoi(argv[++i]);
        if (!strcmp(argv[i], "--param") && i + 1 < argc) sp = atoi(argv[++i]);
        if (!strcmp(argv[i], "--list")) list = true;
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

    const int block = 512, sr = 48000;
    timeinfo.sampleRate = sr; timeinfo.tempo = 120; timeinfo.flags = kVstTempoValid | kVstTransportPlaying;
    disp(effSetSampleRate, 0, 0, nullptr, sr);
    disp(effSetBlockSize, 0, block);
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
            for (auto& ch : ob) for (float s : ch) { CHECK(std::isfinite(s), "non-finite output"); peak = std::fmax(peak, std::fabs(s)); }
        }
        printf("processed %d blocks%s, peak %.4f, %.0f us/block avg, %.0f us worst (bridge + plugin DSP)\n", blocks,
               note ? " with a note" : "", peak, total / blocks, worst);
        return peak > 1e-4f ? 0 : 2;
    };
    int r = run(40, true);
    CHECK(r != 1, "bad output");
    printf("MIDI events out: %d\n", midi_out);
    CHECK(r == 0 || midi_out > 0 || !(fx->flags & effFlagsIsSynth), "synth stayed silent after a note-on"); // MIDI generators emit notes instead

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
        CHECK(disp(effEditOpen, 0, 0, (void*)win), "effEditOpen failed");
        disp(effEditGetRect, 0, 0, &rc);
        printf("editor open, window %#lx at %d,%d\n", win, wx, wy);
        fflush(stdout);
        for (int i = 0; i < gui * 20; i++) {
            disp(effEditIdle);
            fx->processReplacing(fx, ip.data(), op.data(), block);
            usleep(50000);
        }
        disp(effEditClose);
        XDestroyWindow(dpy, win);
        XCloseDisplay(dpy);
    }

    disp(effMainsChanged, 0, 0);
    disp(effClose);
    printf("OK\n");
    return 0;
}
