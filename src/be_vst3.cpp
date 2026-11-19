// VST3 plugins. This file is a small VST3 host: the context/handler object, streams, messages,
// parameter queues and event lists a plugin expects, then the mapping onto winplug's flat model
// (all buses concatenated into one channel list, MIDI CCs routed through IMidiMapping).
#define INIT_CLASS_IID // define the interface ids in this translation unit
#include "host.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstattributes.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/ivstunits.h"
#include <cstdio>
#include <map>
#include <unordered_map>

using namespace Steinberg;
using namespace Steinberg::Vst;

// queryInterface boilerplate. FIRST is the interface FUnknown is reached through.
#define QI_BEGIN(FIRST) \
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override { \
        if (FUnknownPrivate::iidEqual(iid, FUnknown::iid)) { *obj = static_cast<FIRST*>(this); addRef(); return kResultOk; }
#define QI(I) if (FUnknownPrivate::iidEqual(iid, I::iid)) { *obj = static_cast<I*>(this); addRef(); return kResultOk; }
#define QI_END *obj = nullptr; return kNoInterface; }
#define REFCOUNTED \
    std::atomic<uint32> rc{1}; \
    uint32 PLUGIN_API addRef() override { return ++rc; } \
    uint32 PLUGIN_API release() override { uint32 r = --rc; if (!r) delete this; return r; }
#define STATIC_LIFETIME \
    uint32 PLUGIN_API addRef() override { return 1000; } \
    uint32 PLUGIN_API release() override { return 1000; }

static std::string u8(const TChar* s) { return utf8(reinterpret_cast<const wchar_t*>(s)); }

struct Stream : IBStream {
    std::vector<uint8_t> d;
    int64 pos = 0;
    virtual ~Stream() {}
    REFCOUNTED
    QI_BEGIN(IBStream) QI(IBStream) QI_END
    tresult PLUGIN_API read(void* b, int32 n, int32* got) override {
        int64 k = std::max<int64>(0, std::min<int64>(n, (int64)d.size() - pos));
        memcpy(b, d.data() + pos, (size_t)k);
        pos += k;
        if (got) *got = (int32)k;
        return kResultOk;
    }
    tresult PLUGIN_API write(void* b, int32 n, int32* put) override {
        if (n < 0) return kInvalidArgument;
        if (pos + n > (int64)d.size()) d.resize((size_t)(pos + n));
        memcpy(d.data() + pos, b, n);
        pos += n;
        if (put) *put = n;
        return kResultOk;
    }
    tresult PLUGIN_API seek(int64 p, int32 mode, int64* res) override {
        int64 np = mode == kIBSeekSet ? p : mode == kIBSeekCur ? pos + p : (int64)d.size() + p;
        pos = std::max<int64>(0, std::min<int64>(np, (int64)d.size()));
        if (res) *res = pos;
        return kResultOk;
    }
    tresult PLUGIN_API tell(int64* p) override { if (p) *p = pos; return kResultOk; }
};

struct AttrList : IAttributeList {
    std::map<std::string, int64> ints;
    std::map<std::string, double> floats;
    std::map<std::string, std::u16string> strs;
    std::map<std::string, std::vector<char>> bins;
    virtual ~AttrList() {}
    REFCOUNTED
    QI_BEGIN(IAttributeList) QI(IAttributeList) QI_END
    tresult PLUGIN_API setInt(AttrID id, int64 v) override { ints[id] = v; return kResultOk; }
    tresult PLUGIN_API getInt(AttrID id, int64& v) override { auto i = ints.find(id); if (i == ints.end()) return kResultFalse; v = i->second; return kResultOk; }
    tresult PLUGIN_API setFloat(AttrID id, double v) override { floats[id] = v; return kResultOk; }
    tresult PLUGIN_API getFloat(AttrID id, double& v) override { auto i = floats.find(id); if (i == floats.end()) return kResultFalse; v = i->second; return kResultOk; }
    tresult PLUGIN_API setString(AttrID id, const TChar* s) override { strs[id] = s ? s : u""; return kResultOk; }
    tresult PLUGIN_API getString(AttrID id, TChar* s, uint32 bytes) override {
        auto i = strs.find(id);
        if (i == strs.end() || bytes < sizeof(TChar)) return kResultFalse;
        size_t n = std::min<size_t>(i->second.size(), bytes / sizeof(TChar) - 1);
        memcpy(s, i->second.data(), n * sizeof(TChar));
        s[n] = 0;
        return kResultOk;
    }
    tresult PLUGIN_API setBinary(AttrID id, const void* d, uint32 n) override { bins[id].assign((const char*)d, (const char*)d + n); return kResultOk; }
    tresult PLUGIN_API getBinary(AttrID id, const void*& d, uint32& n) override {
        auto i = bins.find(id);
        if (i == bins.end()) return kResultFalse;
        d = i->second.data();
        n = (uint32)i->second.size();
        return kResultOk;
    }
};

struct Message : IMessage {
    std::string id;
    AttrList* attrs = new AttrList;
    virtual ~Message() { attrs->release(); }
    REFCOUNTED
    QI_BEGIN(IMessage) QI(IMessage) QI_END
    FIDString PLUGIN_API getMessageID() override { return id.c_str(); }
    void PLUGIN_API setMessageID(FIDString s) override { id = s ? s : ""; }
    IAttributeList* PLUGIN_API getAttributes() override { return attrs; }
};

struct Queue : IParamValueQueue {
    enum { CAP = 16 };
    ParamID id = 0;
    int32 n = 0, off[CAP];
    ParamValue val[CAP];
    STATIC_LIFETIME
    QI_BEGIN(IParamValueQueue) QI(IParamValueQueue) QI_END
    ParamID PLUGIN_API getParameterId() override { return id; }
    int32 PLUGIN_API getPointCount() override { return n; }
    tresult PLUGIN_API getPoint(int32 i, int32& o, ParamValue& v) override {
        if (i < 0 || i >= n) return kResultFalse;
        o = off[i]; v = val[i];
        return kResultOk;
    }
    tresult PLUGIN_API addPoint(int32 o, ParamValue v, int32& i) override {
        i = n < CAP ? n++ : CAP - 1; // full: overwrite the last point, the newest value wins
        off[i] = o; val[i] = v;
        return kResultOk;
    }
};

struct Changes : IParameterChanges { // preallocated, the audio thread never allocates
    std::vector<Queue> q;
    int32 used = 0;
    STATIC_LIFETIME
    QI_BEGIN(IParameterChanges) QI(IParameterChanges) QI_END
    int32 PLUGIN_API getParameterCount() override { return used; }
    IParamValueQueue* PLUGIN_API getParameterData(int32 i) override { return i >= 0 && i < used ? &q[i] : nullptr; }
    IParamValueQueue* PLUGIN_API addParameterData(const ParamID& id, int32& index) override {
        for (int32 i = 0; i < used; i++) if (q[i].id == id) { index = i; return &q[i]; }
        return fresh(id, index);
    }
    Queue* fresh(ParamID id, int32& index) { // caller knows the id isn't queued yet
        if (used >= (int32)q.size()) return nullptr;
        q[used].id = id; q[used].n = 0;
        index = used;
        return &q[used++];
    }
};

struct Events : IEventList {
    Event ev[MAX_EV];
    int32 n = 0;
    STATIC_LIFETIME
    QI_BEGIN(IEventList) QI(IEventList) QI_END
    int32 PLUGIN_API getEventCount() override { return n; }
    tresult PLUGIN_API getEvent(int32 i, Event& e) override { if (i < 0 || i >= n) return kResultFalse; e = ev[i]; return kResultOk; }
    tresult PLUGIN_API addEvent(Event& e) override { if (n >= MAX_EV) return kResultFalse; ev[n++] = e; return kResultOk; }
};

struct Vst3;
// What the plugin sees of the host: context for initialize(), component handler, editor frame.
struct Ctx : IHostApplication, IComponentHandler, IComponentHandler2, IPlugFrame, IUnitHandler {
    Vst3* s = nullptr;
    STATIC_LIFETIME
    QI_BEGIN(IHostApplication) QI(IHostApplication) QI(IComponentHandler) QI(IComponentHandler2) QI(IPlugFrame) QI(IUnitHandler) QI_END
    tresult PLUGIN_API getName(String128 name) override {
        MultiByteToWideChar(CP_UTF8, 0, g_daw, -1, reinterpret_cast<wchar_t*>(name), 128);
        name[127] = 0;
        return kResultOk;
    }
    tresult PLUGIN_API createInstance(TUID cid, TUID iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(cid, IMessage::iid) && FUnknownPrivate::iidEqual(iid, IMessage::iid)) { *obj = static_cast<IMessage*>(new Message); return kResultOk; }
        if (FUnknownPrivate::iidEqual(cid, IAttributeList::iid) && FUnknownPrivate::iidEqual(iid, IAttributeList::iid)) { *obj = static_cast<IAttributeList*>(new AttrList); return kResultOk; }
        *obj = nullptr;
        return kResultFalse;
    }
    tresult PLUGIN_API beginEdit(ParamID id) override;
    tresult PLUGIN_API performEdit(ParamID id, ParamValue v) override;
    tresult PLUGIN_API endEdit(ParamID id) override;
    tresult PLUGIN_API restartComponent(int32 flags) override;
    tresult PLUGIN_API setDirty(TBool) override { return kResultOk; }
    tresult PLUGIN_API requestOpenEditor(FIDString) override { return kResultFalse; }
    tresult PLUGIN_API startGroupEdit() override { return kResultOk; }
    tresult PLUGIN_API finishGroupEdit() override { return kResultOk; }
    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* r) override;
    tresult PLUGIN_API notifyUnitSelection(UnitID) override { return kResultOk; }
    tresult PLUGIN_API notifyProgramListChange(ProgramListID, int32) override { return kResultOk; }
};

struct Vst3 : Backend {
    Ctx ctx;
    IPluginFactory* factory = nullptr;
    IComponent* comp = nullptr;
    IEditController* ctrl = nullptr;
    IAudioProcessor* proc = nullptr;
    IPlugView* view = nullptr;
    IConnectionPoint *cp_comp = nullptr, *cp_ctrl = nullptr;
    bool separate = false; // controller is its own object (the usual case)
    std::vector<ParameterInfo> pinfo;
    std::unordered_map<ParamID, int> pidx;
    std::vector<ParamID> midi_map; // [channel * 130 + controller], kNoParamId when unmapped
    std::vector<AudioBusBuffers> ibus, obus;
    Changes pin, pout;
    Events ein, eout;
    ProcessContext pc{};
    std::atomic<int32> restart{0};
    std::vector<std::pair<ParamID, float>> parked; // DAW parameter writes made while inactive
    int resync_in = 0, resyncs_left = 0;           // idle() ticks until the controller is re-synced after a load

    Vst3() { ctx.s = this; }
    ~Vst3() override {
        if (cp_comp && cp_ctrl) { cp_comp->disconnect(cp_ctrl); cp_ctrl->disconnect(cp_comp); }
        if (ctrl) ctrl->setComponentHandler(nullptr);
        if (ctrl && separate) ctrl->terminate();
        if (comp) comp->terminate();
    }

    int index_of(ParamID id) { auto i = pidx.find(id); return i == pidx.end() ? -1 : i->second; }

    void map_midi() {
        IMidiMapping* mm = nullptr;
        midi_map.assign(16 * 130, kNoParamId);
        if (!ctrl || ctrl->queryInterface(IMidiMapping::iid, (void**)&mm) != kResultOk || !mm) return;
        for (int ch = 0; ch < 16; ch++)
            for (int cc = 0; cc < 130; cc++) {
                ParamID id = kNoParamId;
                if (mm->getMidiControllerAssignment(0, (int16)ch, (CtrlNumber)cc, id) == kResultOk) midi_map[ch * 130 + cc] = id;
            }
        mm->release();
    }

    bool activate(double sr, int block) override {
        ProcessSetup ps{kRealtime, kSample32, block, sr};
        proc->setupProcessing(ps);
        if (comp->setActive(true) != kResultOk) return false;
        proc->setProcessing(true);
        info.latency = (int32_t)proc->getLatencySamples();
        return true;
    }
    void deactivate() override {
        proc->setProcessing(false);
        comp->setActive(false);
    }

    void cc(const MidiEv& m, int ctrl_no, double v) {
        ParamID id = midi_map[(m.data[0] & 15) * 130 + ctrl_no];
        int32 i;
        if (id == kNoParamId) return;
        if (IParamValueQueue* q = pin.addParameterData(id, i)) q->addPoint(m.frame, v, i);
    }

    void process(Shm& shm, float** in, float** out, int n) override {
        int32 qi;
        for (auto& [id, v] : parked) // a VST3 processor only takes parameters through process()
            if (IParamValueQueue* q = pin.addParameterData(id, qi)) q->addPoint(0, v, qi);
        parked.clear();
        ein.n = 0;
        for (int k = 0; k < shm.n_in; k++) {
            const MidiEv& m = shm.ev_in[k];
            int16 ch = m.data[0] & 15;
            Event e{};
            e.sampleOffset = m.frame;
            e.flags = Event::kIsLive;
            switch (m.data[0] & 0xf0) {
            case 0x90:
                if (m.data[2]) {
                    e.type = Event::kNoteOnEvent;
                    e.noteOn = {ch, (int16)m.data[1], 0, m.data[2] / 127.f, 0, -1};
                    ein.addEvent(e);
                    break;
                }
                [[fallthrough]];
            case 0x80:
                e.type = Event::kNoteOffEvent;
                e.noteOff = {ch, (int16)m.data[1], m.data[2] / 127.f, -1, 0};
                ein.addEvent(e);
                break;
            case 0xa0:
                e.type = Event::kPolyPressureEvent;
                e.polyPressure = {ch, (int16)m.data[1], m.data[2] / 127.f, -1};
                ein.addEvent(e);
                break;
            case 0xb0: if (m.data[1] < 128) cc(m, m.data[1], m.data[2] / 127.0); break;
            case 0xd0: cc(m, kAfterTouch, m.data[1] / 127.0); break;
            case 0xe0: cc(m, kPitchBend, ((m.data[2] << 7) | m.data[1]) / 16383.0); break;
            }
        }

        // VstTimeInfo and ProcessContext share their flag bits for everything we forward.
        const VstTimeInfo& t = shm.time;
        pc.state = t.flags & (kVstTransportPlaying | kVstTransportCycleActive | kVstTransportRecording | kVstNanosValid
                              | kVstPpqPosValid | kVstTempoValid | kVstBarsValid | kVstCyclePosValid | kVstTimeSigValid);
        pc.sampleRate = t.sampleRate > 0 ? t.sampleRate : g_sr;
        pc.projectTimeSamples = pc.continousTimeSamples = (TSamples)t.samplePos;
        pc.systemTime = (int64)t.nanoSeconds;
        pc.projectTimeMusic = t.ppqPos;
        pc.barPositionMusic = t.barStartPos;
        pc.cycleStartMusic = t.cycleStartPos;
        pc.cycleEndMusic = t.cycleEndPos;
        pc.tempo = t.tempo;
        pc.timeSigNumerator = t.timeSigNumerator;
        pc.timeSigDenominator = t.timeSigDenominator;

        float** c = in;
        for (auto& b : ibus) { b.channelBuffers32 = c; b.silenceFlags = 0; c += b.numChannels; }
        c = out;
        for (auto& b : obus) { b.channelBuffers32 = c; b.silenceFlags = 0; c += b.numChannels; }

        ProcessData d{};
        d.processMode = kRealtime;
        d.symbolicSampleSize = kSample32;
        d.numSamples = n;
        d.numInputs = (int32)ibus.size();
        d.numOutputs = (int32)obus.size();
        d.inputs = ibus.empty() ? nullptr : ibus.data();
        d.outputs = obus.empty() ? nullptr : obus.data();
        d.inputParameterChanges = &pin;
        d.outputParameterChanges = &pout;
        d.inputEvents = &ein;
        d.outputEvents = &eout;
        d.processContext = &pc;
        proc->process(d);

        for (int32 k = 0; k < eout.n; k++) {
            const Event& e = eout.ev[k];
            if (e.type == Event::kNoteOnEvent)
                host_midi_out(shm, e.sampleOffset, 0x90 | (e.noteOn.channel & 15), e.noteOn.pitch & 127, (uint8_t)(e.noteOn.velocity * 127 + 0.5f));
            else if (e.type == Event::kNoteOffEvent)
                host_midi_out(shm, e.sampleOffset, 0x80 | (e.noteOff.channel & 15), e.noteOff.pitch & 127, (uint8_t)(e.noteOff.velocity * 127 + 0.5f));
        }
        for (int32 k = 0; k < pout.used; k++) { // output parameters (meters and such) belong to the controller
            Queue& q = pout.q[k];
            int i = index_of(q.id);
            if (i >= 0 && q.n) host_param_out(i, (float)q.val[q.n - 1]);
        }
        pin.used = pout.used = eout.n = 0;
    }

    float get_param(int i) override { return (float)ctrl->getParamNormalized(pinfo[i].id); }
    void set_param(int i, float v, ParamCtx c) override {
        int32 k;
        if (c == CTX_UI) ctrl->setParamNormalized(pinfo[i].id, v);
        else if (c == CTX_RT) { if (Queue* q = pin.fresh(pinfo[i].id, k)) q->addPoint(0, v, k); } // queue is empty here, no search needed
        else if (parked.size() < parked.capacity()) parked.emplace_back(pinfo[i].id, v); // CTX_IDLE, audio thread is parked
    }
    std::string param_str(int what, int i) override {
        if (what == STR_NAME) return u8(pinfo[i].title);
        if (what == STR_LABEL) return u8(pinfo[i].units);
        String128 s = {};
        ctrl->getParamStringByValue(pinfo[i].id, ctrl->getParamNormalized(pinfo[i].id), s);
        return u8(s);
    }

    // State blob: [u32 component size][component state][controller state]
    std::vector<uint8_t> save() override {
        Stream a, b;
        comp->getState(&a);
        ctrl->getState(&b);
        uint32_t n = (uint32_t)a.d.size();
        std::vector<uint8_t> v(sizeof n);
        memcpy(v.data(), &n, sizeof n);
        v.insert(v.end(), a.d.begin(), a.d.end());
        v.insert(v.end(), b.d.begin(), b.d.end());
        return v;
    }
    bool load(const uint8_t* d, size_t size) override {
        uint32_t n;
        if (size < sizeof n) return false;
        memcpy(&n, d, sizeof n);
        if (n > size - sizeof n) return false;
        Stream a, b;
        a.d.assign(d + sizeof n, d + sizeof n + n);
        b.d.assign(d + sizeof n + n, d + size);
        comp->setState(&a);
        a.pos = 0;
        ctrl->setComponentState(&a);
        if (!b.d.empty()) ctrl->setState(&b);
        // Many plugins (JUCE ones, Korg's) finish applying a state on their audio thread a moment
        // later, after the controller was already handed the old values. Hand it the component's
        // state again once that has settled, or the DAW keeps seeing stale parameters.
        resync_in = 15; // ~0.5 s, then once more at ~2.5 s for slow loaders
        resyncs_left = 2;
        return true;
    }

    bool editor_open(HWND parent, int& w, int& h) override {
        view = ctrl->createView(ViewType::kEditor);
        if (!view) return false;
        if (view->isPlatformTypeSupported(kPlatformTypeHWND) != kResultOk) { view->release(); view = nullptr; return false; }
        view->setFrame(&ctx);
        ViewRect r{};
        if (view->getSize(&r) == kResultOk) { w = r.getWidth(); h = r.getHeight(); }
        if (view->attached(parent, kPlatformTypeHWND) != kResultOk) { view->setFrame(nullptr); view->release(); view = nullptr; return false; }
        if (view->getSize(&r) == kResultOk && r.getWidth() > 0) { w = r.getWidth(); h = r.getHeight(); }
        return true;
    }
    void editor_close() override {
        if (!view) return;
        view->setFrame(nullptr);
        view->removed();
        view->release();
        view = nullptr;
    }

    void idle() override { // restartComponent() can arrive on any thread, so it is handled here
        if (resyncs_left && --resync_in <= 0) {
            Stream st;
            if (comp->getState(&st) == kResultOk) { st.pos = 0; ctrl->setComponentState(&st); }
            host_params_changed();
            resync_in = 65;
            resyncs_left--;
        }
        int32 f = restart.exchange(0);
        if (f & kLatencyChanged) host_latency((int32_t)proc->getLatencySamples());
        if (f & kParamValuesChanged) host_params_changed();
        if (f & kMidiCCAssignmentChanged) map_midi();
    }
};

tresult PLUGIN_API Ctx::beginEdit(ParamID id) { int i = s->index_of(id); if (i >= 0) host_notify(N_BEGIN_EDIT, i); return kResultOk; }
tresult PLUGIN_API Ctx::performEdit(ParamID id, ParamValue v) { int i = s->index_of(id); if (i >= 0) host_automate(i, (float)v, true); return kResultOk; }
tresult PLUGIN_API Ctx::endEdit(ParamID id) { int i = s->index_of(id); if (i >= 0) host_notify(N_END_EDIT, i); return kResultOk; }
tresult PLUGIN_API Ctx::restartComponent(int32 flags) { s->restart.fetch_or(flags); host_wake(); return kResultOk; }
tresult PLUGIN_API Ctx::resizeView(IPlugView* view, ViewRect* r) {
    if (!r || !view || !host_on_main()) return kInvalidArgument;
    host_resize(r->getWidth(), r->getHeight());
    view->onSize(r);
    return kResultOk;
}

static IPluginFactory* load_factory(const wchar_t* path, std::string& err) {
    HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) { err = "LoadLibrary failed, error " + std::to_string(GetLastError()); return nullptr; }
    typedef bool (PLUGIN_API *Init)();
    typedef IPluginFactory* (PLUGIN_API *Get)();
    if (Init init = (Init)GetProcAddress(mod, "InitDll")) init();
    Get get = (Get)GetProcAddress(mod, "GetPluginFactory");
    IPluginFactory* f = get ? get() : nullptr;
    if (!f) err = "not a VST3 plugin (no GetPluginFactory)";
    return f;
}

// Calls fn(class info, sub-categories) for each audio effect class; returning true stops.
template <class F> static void each_class(IPluginFactory* f, F fn) {
    IPluginFactory2* f2 = nullptr;
    f->queryInterface(IPluginFactory2::iid, (void**)&f2);
    for (int32 i = 0, k = 0; i < f->countClasses(); i++) {
        PClassInfo ci{};
        PClassInfo2 ci2{};
        if (f->getClassInfo(i, &ci) != kResultOk || strcmp(ci.category, kVstAudioEffectClass)) continue;
        if (f2) f2->getClassInfo2(i, &ci2);
        if (fn(k++, ci, std::string(ci2.subCategories, strnlen(ci2.subCategories, sizeof ci2.subCategories)))) break;
    }
}

Backend* make_vst3(const wchar_t* path, int index, std::string& err) {
    IPluginFactory* f = load_factory(path, err);
    if (!f) return nullptr;
    PClassInfo ci{};
    std::string cats;
    bool found = false;
    each_class(f, [&](int k, const PClassInfo& c, const std::string& sub) { if (k == index) { ci = c; cats = sub; found = true; } return found; });
    if (!found) { err = "no audio effect class at index " + std::to_string(index); return nullptr; }

    Vst3* s = new Vst3;
    s->factory = f;
    IPluginFactory3* f3 = nullptr;
    if (f->queryInterface(IPluginFactory3::iid, (void**)&f3) == kResultOk && f3) f3->setHostContext(static_cast<IHostApplication*>(&s->ctx));
    FUnknown* host = static_cast<IHostApplication*>(&s->ctx);

    if (f->createInstance(ci.cid, IComponent::iid, (void**)&s->comp) != kResultOk || !s->comp) { err = "could not create the component"; return nullptr; }
    if (s->comp->initialize(host) != kResultOk) { err = "component failed to initialise"; s->comp = nullptr; return nullptr; }
    if (s->comp->queryInterface(IAudioProcessor::iid, (void**)&s->proc) != kResultOk || !s->proc) { err = "component has no audio processor"; return nullptr; }

    if (s->comp->queryInterface(IEditController::iid, (void**)&s->ctrl) != kResultOk || !s->ctrl) {
        TUID cid;
        if (s->comp->getControllerClassId(cid) == kResultOk && f->createInstance(cid, IEditController::iid, (void**)&s->ctrl) == kResultOk && s->ctrl) {
            s->separate = true;
            if (s->ctrl->initialize(host) != kResultOk) { err = "edit controller failed to initialise"; s->ctrl = nullptr; return nullptr; }
        }
    }
    if (!s->ctrl) { err = "plugin has no edit controller"; return nullptr; }
    s->ctrl->setComponentHandler(&s->ctx);

    s->comp->queryInterface(IConnectionPoint::iid, (void**)&s->cp_comp);
    s->ctrl->queryInterface(IConnectionPoint::iid, (void**)&s->cp_ctrl);
    if (s->separate && s->cp_comp && s->cp_ctrl) { s->cp_comp->connect(s->cp_ctrl); s->cp_ctrl->connect(s->cp_comp); }
    else s->cp_comp = s->cp_ctrl = nullptr;

    Stream st;
    if (s->comp->getState(&st) == kResultOk) { st.pos = 0; s->ctrl->setComponentState(&st); }

    for (int dir = 0; dir < 2; dir++) { // kInput = 0, kOutput = 1
        for (int32 i = 0; i < s->comp->getBusCount(kAudio, dir); i++) {
            BusInfo bi{};
            s->comp->getBusInfo(kAudio, dir, i, bi);
            s->comp->activateBus(kAudio, dir, i, true);
            AudioBusBuffers b{};
            b.numChannels = bi.channelCount;
            (dir ? s->obus : s->ibus).push_back(b);
            (dir ? s->info.num_out : s->info.num_in) += bi.channelCount;
        }
        for (int32 i = 0; i < s->comp->getBusCount(kEvent, dir); i++) s->comp->activateBus(kEvent, dir, i, true);
    }

    int32 np = s->ctrl->getParameterCount();
    for (int32 i = 0; i < np; i++) {
        ParameterInfo pi{};
        s->ctrl->getParameterInfo(i, pi);
        s->pidx[pi.id] = (int)s->pinfo.size();
        s->pinfo.push_back(pi);
    }
    s->pin.q.resize(np + 512);
    s->parked.reserve(np + 512);
    s->pout.q.resize(np + 64);
    s->map_midi();

    IPlugView* v = s->ctrl->createView(ViewType::kEditor);
    if (v) v->release();

    bool synth = cats.find("Instrument") != std::string::npos;
    PFactoryInfo fi{};
    f->getFactoryInfo(&fi);
    copy_str(s->info.name, sizeof s->info.name, std::string(ci.name, strnlen(ci.name, sizeof ci.name)));
    copy_str(s->info.vendor, sizeof s->info.vendor, std::string(fi.vendor, strnlen(fi.vendor, sizeof fi.vendor)));
    s->info.uid = fnv(ci.cid, sizeof ci.cid);
    s->info.version = 1;
    s->info.num_params = np;
    s->info.latency = (int32_t)s->proc->getLatencySamples();
    s->info.flags = (synth ? F_SYNTH : 0) | (v ? F_EDITOR : 0) | (s->comp->getBusCount(kEvent, kInput) > 0 ? F_MIDI_IN : 0);
    return s;
}

void probe_vst3(const wchar_t* path) {
    std::string err;
    IPluginFactory* f = load_factory(path, err);
    if (!f) return;
    PFactoryInfo fi{};
    f->getFactoryInfo(&fi);
    each_class(f, [&](int k, const PClassInfo& c, const std::string&) {
        json_line(k, std::string(c.name, strnlen(c.name, sizeof c.name)), std::string(fi.vendor, strnlen(fi.vendor, sizeof fi.vendor)));
        return false;
    });
}
