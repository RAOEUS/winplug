// VST2 plugins: the easy one, the shim speaks nearly the same language.
#include "host.h"
#include <cstdio>

static struct Vst2* g_self;

struct Vst2 : Backend {
    AEffect* fx = nullptr;
    VstTimeInfo idle_time{};
    Shm* cur = nullptr; // set while inside process(), for audioMasterGetTime / MIDI out
    bool editing = false;
    struct { int32_t numEvents; intptr_t reserved; VstEvent* events[MAX_EV]; } evs;
    VstMidiEvent mev[MAX_EV];

    intptr_t disp(int32_t op, int32_t idx = 0, intptr_t val = 0, void* ptr = nullptr, float opt = 0) {
        return fx->dispatcher(fx, op, idx, val, ptr, opt);
    }

    static intptr_t VSTCALL master(AEffect*, int32_t op, int32_t idx, intptr_t val, void* ptr, float opt) {
        Vst2* s = g_self;
        switch (op) {
        case audioMasterAutomate: host_automate(idx, opt); return 0;
        case audioMasterVersion: return 2400;
        case audioMasterGetTime:
            if (s && s->cur) return (intptr_t)&s->cur->time;
            if (s) { s->idle_time.sampleRate = g_sr; s->idle_time.tempo = 120; s->idle_time.flags = kVstTempoValid; return (intptr_t)&s->idle_time; }
            return 0;
        case audioMasterProcessEvents:
            if (s && s->cur && ptr) {
                VstEvents* e = (VstEvents*)ptr;
                for (int i = 0; i < e->numEvents; i++) {
                    VstMidiEvent* m = (VstMidiEvent*)e->events[i];
                    if (m->type == kVstMidiType) host_midi_out(*s->cur, m->deltaFrames, m->midiData[0], m->midiData[1], m->midiData[2]);
                }
            }
            return 1;
        case audioMasterIOChanged: if (s && s->fx) host_latency(s->fx->initialDelay); return 1;
        case audioMasterSizeWindow: host_resize(idx, (int)val); return 1;
        case audioMasterGetSampleRate: return (intptr_t)g_sr;
        case audioMasterGetBlockSize: return g_block;
        case audioMasterGetCurrentProcessLevel: return host_on_main() ? 1 : 2;
        case audioMasterGetAutomationState: return 1;
        case audioMasterGetVendorString: strcpy((char*)ptr, "winplug"); return 1;
        case audioMasterGetProductString: copy_str((char*)ptr, 64, g_daw); return 1;
        case audioMasterGetVendorVersion: return 1000;
        case audioMasterCanDo: {
            static const char* yes[] = {"sendVstEvents", "sendVstMidiEvent", "receiveVstEvents", "receiveVstMidiEvent",
                                        "sendVstTimeInfo", "sizeWindow", "supplyIdle"};
            for (const char* y : yes) if (ptr && !strcmp((const char*)ptr, y)) return 1;
            return 0;
        }
        case audioMasterGetLanguage: return 1;
        case audioMasterUpdateDisplay: host_notify(N_UPDATE_DISPLAY); return 1;
        case audioMasterBeginEdit: host_notify(N_BEGIN_EDIT, idx); return 1;
        case audioMasterEndEdit: host_notify(N_END_EDIT, idx); return 1;
        case audioMasterWantMidi: return 1;
        }
        return 0;
    }

    ~Vst2() override { if (fx) disp(effClose); }

    bool activate(double sr, int block) override {
        disp(effSetSampleRate, 0, 0, nullptr, (float)sr);
        disp(effSetBlockSize, 0, block);
        disp(effMainsChanged, 0, 1);
        disp(effStartProcess);
        return true;
    }
    void deactivate() override {
        disp(effStopProcess);
        disp(effMainsChanged, 0, 0);
    }

    void process(Shm& shm, float** in, float** out, int n) override {
        cur = &shm;
        if (shm.n_in > 0) {
            evs.numEvents = shm.n_in;
            evs.reserved = 0;
            for (int i = 0; i < shm.n_in; i++) {
                mev[i] = VstMidiEvent{kVstMidiType, sizeof(VstMidiEvent), shm.ev_in[i].frame, 0, 0, 0, {}, 0, 0, 0, 0};
                memcpy(mev[i].midiData, shm.ev_in[i].data, 3);
                evs.events[i] = (VstEvent*)&mev[i];
            }
            disp(effProcessEvents, 0, 0, &evs);
        }
        if (fx->processReplacing) fx->processReplacing(fx, in, out, n);
        else if (fx->process) { // pre-2.4 plugins only accumulate
            for (int c = 0; c < info.num_out; c++) memset(out[c], 0, sizeof(float) * n);
            fx->process(fx, in, out, n);
        }
        cur = nullptr;
    }

    float get_param(int i) override { return fx->getParameter(fx, i); }
    void set_param(int i, float v, ParamCtx ctx) override { if (ctx != CTX_UI) fx->setParameter(fx, i, v); }
    std::string param_str(int what, int i) override {
        char buf[256] = {};
        disp(what == STR_NAME ? effGetParamName : what == STR_TEXT ? effGetParamDisplay : effGetParamLabel, i, 0, buf);
        buf[255] = 0;
        return buf;
    }

    // State: the plugin's own chunk if it has one, else the raw parameter values.
    std::vector<uint8_t> save() override {
        if (fx->flags & effFlagsProgramChunks) {
            void* p = nullptr;
            intptr_t n = disp(effGetChunk, 0, 0, &p);
            return n > 0 && p ? std::vector<uint8_t>((uint8_t*)p, (uint8_t*)p + n) : std::vector<uint8_t>();
        }
        std::vector<uint8_t> v(fx->numParams * sizeof(float));
        for (int i = 0; i < fx->numParams; i++) { float f = get_param(i); memcpy(&v[i * sizeof f], &f, sizeof f); }
        return v;
    }
    bool load(const uint8_t* d, size_t n) override {
        if (fx->flags & effFlagsProgramChunks) { disp(effSetChunk, 0, (intptr_t)n, (void*)d); return true; }
        for (int i = 0; i < fx->numParams && (i + 1) * sizeof(float) <= n; i++) {
            float f;
            memcpy(&f, d + i * sizeof f, sizeof f);
            fx->setParameter(fx, i, f);
        }
        return true;
    }

    bool editor_open(HWND parent, int& w, int& h) override {
        if (!(fx->flags & effFlagsHasEditor)) return false;
        disp(effEditOpen, 0, 0, parent);
        ERect* r = nullptr;
        disp(effEditGetRect, 0, 0, &r);
        if (r) { w = r->right - r->left; h = r->bottom - r->top; }
        return editing = true;
    }
    void editor_close() override { if (editing) disp(effEditClose); editing = false; }
    void idle() override { if (editing) disp(effEditIdle); }
};

static AEffect* (VSTCALL *entry_of(HMODULE mod))(AudioMasterCb) {
    typedef AEffect* (VSTCALL *Entry)(AudioMasterCb);
    Entry e = (Entry)GetProcAddress(mod, "VSTPluginMain");
    return e ? e : (Entry)GetProcAddress(mod, "main");
}

static std::string stem(const wchar_t* path) {
    std::string s = utf8(path);
    size_t a = s.find_last_of("\\/"), b = s.rfind('.');
    return s.substr(a == std::string::npos ? 0 : a + 1, b == std::string::npos ? b : b - (a == std::string::npos ? 0 : a + 1));
}

Backend* make_vst2(const wchar_t* path, int, std::string& err) {
    HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) { err = "LoadLibrary failed, error " + std::to_string(GetLastError()); return nullptr; }
    auto entry = entry_of(mod);
    if (!entry) { err = "not a VST2 plugin (no VSTPluginMain)"; return nullptr; }
    Vst2* s = g_self = new Vst2;
    AEffect* fx = entry(Vst2::master);
    if (!fx || fx->magic != kVstMagic) { err = "plugin refused to initialise"; g_self = nullptr; return nullptr; }
    s->fx = fx;
    s->disp(effOpen);
    char buf[256] = {};
    s->disp(effGetEffectName, 0, 0, buf);
    copy_str(s->info.name, sizeof s->info.name, buf[0] ? std::string(buf) : stem(path));
    memset(buf, 0, sizeof buf);
    s->disp(effGetVendorString, 0, 0, buf);
    copy_str(s->info.vendor, sizeof s->info.vendor, buf);
    bool synth = (fx->flags & effFlagsIsSynth) || s->disp(effGetPlugCategory) == 2;
    s->info.uid = fx->uniqueID;
    s->info.version = fx->version;
    s->info.num_in = fx->numInputs;
    s->info.num_out = fx->numOutputs;
    s->info.num_params = fx->numParams;
    s->info.latency = fx->initialDelay;
    s->info.flags = (synth ? F_SYNTH | F_MIDI_IN : 0) | (fx->flags & effFlagsHasEditor ? F_EDITOR : 0)
                  | (s->disp(effCanDo, 0, 0, (void*)"receiveVstMidiEvent") > 0 ? F_MIDI_IN : 0);
    return s;
}

// Only checks the export table: instantiating here would pop up licence dialogs during a scan.
void probe_vst2(const wchar_t* path) {
    HMODULE mod = LoadLibraryExW(path, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (mod && entry_of(mod)) json_line(0, stem(path), "");
}
