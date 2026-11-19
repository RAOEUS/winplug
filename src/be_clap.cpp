// CLAP plugins. Parameters are normalised to 0..1 for the shim, MIDI goes in raw when the plugin
// takes the MIDI dialect and as CLAP note events otherwise.
#include "host.h"
#include <clap/clap.h>
#include <cmath>
#include <cstdio>
#include <unordered_map>

union Ev { // big enough for every event type we produce
    clap_event_header_t h;
    clap_event_midi_t midi;
    clap_event_note_t note;
    clap_event_param_value_t param;
};

static struct Clap* g_self;

struct Clap : Backend {
    const clap_plugin_entry_t* entry = nullptr;
    const clap_plugin_t* p = nullptr;
    const clap_plugin_params_t* params = nullptr;
    const clap_plugin_state_t* state = nullptr;
    const clap_plugin_gui_t* gui = nullptr;
    const clap_plugin_latency_t* latency = nullptr;
    clap_host_t host{};
    std::vector<clap_param_info_t> pinfo;
    std::unordered_map<clap_id, int> pidx;
    std::vector<uint32_t> in_ch, out_ch; // channels per port
    std::vector<clap_audio_buffer_t> ibuf, obuf;
    std::vector<Ev> evin;
    clap_input_events_t in_events{};
    clap_output_events_t out_events{};
    Shm* cur = nullptr;
    bool midi_dialect = false, processing = false, gui_open = false, active = false;
    std::atomic<bool> want_cb{false}, want_flush{false}, want_restart{false}, in_audio{false};
    int64_t steady = 0;

    // ---- host side of the API ----
    static const void* CLAP_ABI get_ext(const clap_host_t*, const char* id) {
        static const clap_host_thread_check_t thread_check = {
            [](const clap_host_t*) CLAP_ABI -> bool { return host_on_main() && !g_self->in_audio; },
            [](const clap_host_t*) CLAP_ABI -> bool { return !host_on_main() || g_self->in_audio; }};
        static const clap_host_log_t log = {[](const clap_host_t*, clap_log_severity sev, const char* msg) CLAP_ABI {
            if (sev >= CLAP_LOG_WARNING) fprintf(stderr, "winplug: [clap] %s\n", msg);
        }};
        static const clap_host_params_t hparams = {
            [](const clap_host_t*, clap_param_rescan_flags) CLAP_ABI { if (host_on_main()) host_params_changed(); },
            [](const clap_host_t*, clap_id, clap_param_clear_flags) CLAP_ABI {},
            [](const clap_host_t*) CLAP_ABI { g_self->want_flush = true; host_wake(); }};
        static const clap_host_state_t hstate = {[](const clap_host_t*) CLAP_ABI {}};
        static const clap_host_latency_t hlatency = {[](const clap_host_t*) CLAP_ABI {
            if (g_self->latency) host_latency(g_self->latency->get(g_self->p));
        }};
        static const clap_host_gui_t hgui = {
            [](const clap_host_t*) CLAP_ABI {},
            [](const clap_host_t*, uint32_t w, uint32_t h) CLAP_ABI -> bool {
                if (!host_on_main()) return false;
                host_resize(w, h);
                return true;
            },
            [](const clap_host_t*) CLAP_ABI -> bool { return false; },
            [](const clap_host_t*) CLAP_ABI -> bool { return false; },
            [](const clap_host_t*, bool) CLAP_ABI {}};
        static const clap_host_audio_ports_t hports = {
            [](const clap_host_t*, uint32_t) CLAP_ABI -> bool { return false; },
            [](const clap_host_t*, uint32_t) CLAP_ABI {}};
        static const clap_host_note_ports_t hnotes = {
            [](const clap_host_t*) CLAP_ABI -> uint32_t { return CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI; },
            [](const clap_host_t*, uint32_t) CLAP_ABI {}};
        if (!strcmp(id, CLAP_EXT_THREAD_CHECK)) return &thread_check;
        if (!strcmp(id, CLAP_EXT_LOG)) return &log;
        if (!strcmp(id, CLAP_EXT_PARAMS)) return &hparams;
        if (!strcmp(id, CLAP_EXT_STATE)) return &hstate;
        if (!strcmp(id, CLAP_EXT_LATENCY)) return &hlatency;
        if (!strcmp(id, CLAP_EXT_GUI)) return &hgui;
        if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &hports;
        if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &hnotes;
        return nullptr;
    }

    Clap() {
        host.clap_version = CLAP_VERSION;
        host.name = g_daw;
        host.vendor = "winplug";
        host.url = "";
        host.version = "1";
        host.get_extension = get_ext;
        host.request_restart = [](const clap_host_t*) CLAP_ABI { g_self->want_restart = true; host_wake(); };
        host.request_process = [](const clap_host_t*) CLAP_ABI {};
        host.request_callback = [](const clap_host_t*) CLAP_ABI { g_self->want_cb = true; host_wake(); };
        in_events.ctx = out_events.ctx = this;
        in_events.size = [](const clap_input_events_t* l) CLAP_ABI -> uint32_t { return (uint32_t)((Clap*)l->ctx)->evin.size(); };
        in_events.get = [](const clap_input_events_t* l, uint32_t i) CLAP_ABI -> const clap_event_header_t* { return &((Clap*)l->ctx)->evin[i].h; };
        out_events.try_push = [](const clap_output_events_t* l, const clap_event_header_t* e) CLAP_ABI -> bool {
            ((Clap*)l->ctx)->on_out(e);
            return true;
        };
        evin.reserve(MAX_EV + 4096);
    }

    ~Clap() override {
        if (p) p->destroy(p);
        if (entry) entry->deinit();
    }

    double denorm(int i, float v) {
        const auto& pi = pinfo[i];
        double x = pi.min_value + (double)v * (pi.max_value - pi.min_value);
        return pi.flags & CLAP_PARAM_IS_STEPPED ? std::round(x) : x;
    }
    float norm(int i, double x) {
        const auto& pi = pinfo[i];
        return pi.max_value > pi.min_value ? (float)((x - pi.min_value) / (pi.max_value - pi.min_value)) : 0;
    }

    // Events coming out of the plugin: GUI parameter edits and MIDI.
    void on_out(const clap_event_header_t* e) {
        if (e->space_id != CLAP_CORE_EVENT_SPACE_ID) return;
        auto idx = [&](clap_id id) { auto it = pidx.find(id); return it == pidx.end() ? -1 : it->second; };
        switch (e->type) {
        case CLAP_EVENT_PARAM_VALUE: {
            auto* v = (const clap_event_param_value_t*)e;
            int i = idx(v->param_id);
            if (i >= 0) host_automate(i, norm(i, v->value));
            break;
        }
        case CLAP_EVENT_PARAM_GESTURE_BEGIN: case CLAP_EVENT_PARAM_GESTURE_END: {
            int i = idx(((const clap_event_param_gesture_t*)e)->param_id);
            if (i >= 0) host_notify(e->type == CLAP_EVENT_PARAM_GESTURE_BEGIN ? N_BEGIN_EDIT : N_END_EDIT, i);
            break;
        }
        case CLAP_EVENT_MIDI:
            if (cur) { auto* m = (const clap_event_midi_t*)e; host_midi_out(*cur, e->time, m->data[0], m->data[1], m->data[2]); }
            break;
        case CLAP_EVENT_NOTE_ON: case CLAP_EVENT_NOTE_OFF:
            if (cur) {
                auto* n = (const clap_event_note_t*)e;
                host_midi_out(*cur, e->time, (e->type == CLAP_EVENT_NOTE_ON ? 0x90 : 0x80) | (n->channel & 15), n->key & 127,
                              (uint8_t)(n->velocity * 127));
            }
            break;
        }
    }

    void push_param(int i, float v) {
        if (evin.size() >= evin.capacity()) return;
        Ev e{};
        e.param.header = {sizeof e.param, 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
        e.param.param_id = pinfo[i].id;
        e.param.cookie = pinfo[i].cookie;
        e.param.note_id = -1; e.param.port_index = -1; e.param.channel = -1; e.param.key = -1;
        e.param.value = denorm(i, v);
        evin.push_back(e);
    }

    bool activate(double sr, int block) override {
        active = p->activate(p, sr, 1, block);
        if (active && latency) info.latency = latency->get(p);
        return active;
    }
    void deactivate() override {
        if (processing) { // stop_processing belongs to the audio thread; it is parked, so stand in for it
            in_audio = true;
            p->stop_processing(p);
            in_audio = false;
            processing = false;
        }
        if (active) p->deactivate(p);
        active = false;
    }

    void process(Shm& shm, float** in, float** out, int n) override {
        if (!processing && !(processing = p->start_processing(p))) {
            for (int c = 0; c < info.num_out; c++) memset(out[c], 0, sizeof(float) * n);
            return;
        }
        cur = &shm;
        for (int i = 0; i < shm.n_in; i++) { // param events (time 0) are already queued by set_param(CTX_RT)
            const MidiEv& m = shm.ev_in[i];
            Ev e{};
            uint8_t st = m.data[0] & 0xf0;
            if (midi_dialect) {
                e.midi.header = {sizeof e.midi, (uint32_t)m.frame, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};
                memcpy(e.midi.data, m.data, 3);
            } else if (st == 0x90 || st == 0x80) {
                bool on = st == 0x90 && m.data[2];
                e.note.header = {sizeof e.note, (uint32_t)m.frame, CLAP_CORE_EVENT_SPACE_ID,
                                 (uint16_t)(on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF), 0};
                e.note.note_id = -1;
                e.note.channel = m.data[0] & 15;
                e.note.key = m.data[1];
                e.note.velocity = m.data[2] / 127.0;
            } else continue;
            evin.push_back(e);
        }

        const VstTimeInfo& t = shm.time;
        clap_event_transport_t tr{};
        tr.header = {sizeof tr, 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT, 0};
        tr.flags = CLAP_TRANSPORT_HAS_SECONDS_TIMELINE
                 | (t.flags & kVstTempoValid ? CLAP_TRANSPORT_HAS_TEMPO : 0)
                 | (t.flags & kVstPpqPosValid ? CLAP_TRANSPORT_HAS_BEATS_TIMELINE : 0)
                 | (t.flags & kVstTimeSigValid ? CLAP_TRANSPORT_HAS_TIME_SIGNATURE : 0)
                 | (t.flags & kVstTransportPlaying ? CLAP_TRANSPORT_IS_PLAYING : 0)
                 | (t.flags & kVstTransportRecording ? CLAP_TRANSPORT_IS_RECORDING : 0)
                 | (t.flags & kVstTransportCycleActive ? CLAP_TRANSPORT_IS_LOOP_ACTIVE : 0);
        tr.song_pos_beats = (clap_beattime)(t.ppqPos * CLAP_BEATTIME_FACTOR);
        tr.song_pos_seconds = (clap_sectime)(t.samplePos / (t.sampleRate > 0 ? t.sampleRate : g_sr) * CLAP_SECTIME_FACTOR);
        tr.tempo = t.tempo;
        tr.bar_start = (clap_beattime)(t.barStartPos * CLAP_BEATTIME_FACTOR);
        tr.loop_start_beats = (clap_beattime)(t.cycleStartPos * CLAP_BEATTIME_FACTOR);
        tr.loop_end_beats = (clap_beattime)(t.cycleEndPos * CLAP_BEATTIME_FACTOR);
        tr.tsig_num = (uint16_t)t.timeSigNumerator;
        tr.tsig_denom = (uint16_t)t.timeSigDenominator;
        if (t.timeSigNumerator > 0 && t.timeSigDenominator > 0)
            tr.bar_number = (int32_t)(t.barStartPos / (4.0 * t.timeSigNumerator / t.timeSigDenominator));

        float** c = in;
        for (size_t i = 0; i < ibuf.size(); c += in_ch[i++]) { ibuf[i].data32 = c; ibuf[i].constant_mask = 0; }
        c = out;
        for (size_t i = 0; i < obuf.size(); c += out_ch[i++]) { obuf[i].data32 = c; obuf[i].constant_mask = 0; }

        clap_process_t pr{};
        pr.steady_time = steady;
        pr.frames_count = n;
        pr.transport = &tr;
        pr.audio_inputs = ibuf.data();
        pr.audio_outputs = obuf.data();
        pr.audio_inputs_count = (uint32_t)ibuf.size();
        pr.audio_outputs_count = (uint32_t)obuf.size();
        pr.in_events = &in_events;
        pr.out_events = &out_events;
        p->process(p, &pr);
        steady += n;
        evin.clear();
        cur = nullptr;
    }

    float get_param(int i) override {
        double v = 0;
        params->get_value(p, pinfo[i].id, &v);
        return norm(i, v);
    }
    void set_param(int i, float v, ParamCtx ctx) override {
        if (ctx == CTX_UI) return;
        push_param(i, v);
        if (ctx == CTX_IDLE) flush();
    }
    void flush() { // main thread, only while the audio thread isn't processing (it owns evin then)
        if (processing) return;
        if (params) params->flush(p, &in_events, &out_events);
        evin.clear();
    }

    std::string param_str(int what, int i) override {
        if (what == STR_NAME) return pinfo[i].name;
        if (what == STR_LABEL) return "";
        char buf[256] = {};
        double v = 0;
        params->get_value(p, pinfo[i].id, &v);
        if (!params->value_to_text(p, pinfo[i].id, v, buf, sizeof buf)) snprintf(buf, sizeof buf, "%g", v);
        return buf;
    }

    std::vector<uint8_t> save() override {
        std::vector<uint8_t> v;
        if (!state) return v;
        clap_ostream_t os{&v, [](const clap_ostream_t* s, const void* b, uint64_t n) CLAP_ABI -> int64_t {
            auto* v = (std::vector<uint8_t>*)s->ctx;
            v->insert(v->end(), (const uint8_t*)b, (const uint8_t*)b + n);
            return (int64_t)n;
        }};
        state->save(p, &os);
        return v;
    }
    bool load(const uint8_t* d, size_t n) override {
        if (!state) return false;
        struct Rd { const uint8_t* d; size_t n; } rd{d, n};
        clap_istream_t is{&rd, [](const clap_istream_t* s, void* b, uint64_t n) CLAP_ABI -> int64_t {
            Rd* r = (Rd*)s->ctx;
            size_t k = n < r->n ? (size_t)n : r->n;
            memcpy(b, r->d, k);
            r->d += k; r->n -= k;
            return (int64_t)k;
        }};
        return state->load(p, &is);
    }

    bool editor_open(HWND parent, int& w, int& h) override {
        if (!gui || !gui->create(p, CLAP_WINDOW_API_WIN32, false)) return false;
        uint32_t gw = 0, gh = 0;
        gui->get_size(p, &gw, &gh);
        w = gw; h = gh;
        clap_window_t win{CLAP_WINDOW_API_WIN32, {}};
        win.win32 = parent;
        gui->set_parent(p, &win);
        gui->show(p);
        return gui_open = true;
    }
    void editor_close() override {
        if (gui_open) { gui->hide(p); gui->destroy(p); }
        gui_open = false;
    }

    void idle() override {
        if (want_cb.exchange(false)) p->on_main_thread(p);
        if (want_flush.exchange(false)) flush();
        if (want_restart.exchange(false) && active) { // e.g. a latency change; the shim re-reads it from Info
            deactivate();
            activate(g_sr, g_block);
            host_latency(info.latency);
        }
    }
};

static const clap_plugin_entry_t* load_entry(const wchar_t* path, std::string& err) {
    HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) { err = "LoadLibrary failed, error " + std::to_string(GetLastError()); return nullptr; }
    auto* entry = (const clap_plugin_entry_t*)GetProcAddress(mod, "clap_entry");
    if (!entry || !entry->init(utf8(path).c_str())) { err = "not a CLAP plugin (no clap_entry / init failed)"; return nullptr; }
    return entry;
}

Backend* make_clap(const wchar_t* path, int index, std::string& err) {
    auto* entry = load_entry(path, err);
    if (!entry) return nullptr;
    auto* fac = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    const clap_plugin_descriptor_t* d = fac ? fac->get_plugin_descriptor(fac, index) : nullptr;
    if (!d) { err = "no plugin at index " + std::to_string(index); return nullptr; }
    Clap* s = g_self = new Clap;
    s->entry = entry;
    s->p = fac->create_plugin(fac, &s->host, d->id);
    if (!s->p || !s->p->init(s->p)) { err = "plugin refused to initialise"; return nullptr; }
    const clap_plugin_t* p = s->p;
    s->params = (const clap_plugin_params_t*)p->get_extension(p, CLAP_EXT_PARAMS);
    s->state = (const clap_plugin_state_t*)p->get_extension(p, CLAP_EXT_STATE);
    s->gui = (const clap_plugin_gui_t*)p->get_extension(p, CLAP_EXT_GUI);
    s->latency = (const clap_plugin_latency_t*)p->get_extension(p, CLAP_EXT_LATENCY);
    if (s->gui && !s->gui->is_api_supported(p, CLAP_WINDOW_API_WIN32, false)) s->gui = nullptr;

    auto* ports = (const clap_plugin_audio_ports_t*)p->get_extension(p, CLAP_EXT_AUDIO_PORTS);
    for (int dir = 0; ports && dir < 2; dir++)
        for (uint32_t i = 0; i < ports->count(p, !dir); i++) {
            clap_audio_port_info_t pi{};
            ports->get(p, i, !dir, &pi);
            (dir ? s->out_ch : s->in_ch).push_back(pi.channel_count);
            clap_audio_buffer_t b{};
            b.channel_count = pi.channel_count;
            (dir ? s->obuf : s->ibuf).push_back(b);
            (dir ? s->info.num_out : s->info.num_in) += pi.channel_count;
        }
    auto* notes = (const clap_plugin_note_ports_t*)p->get_extension(p, CLAP_EXT_NOTE_PORTS);
    clap_note_port_info_t ni{};
    bool note_in = notes && notes->count(p, true) > 0 && notes->get(p, 0, true, &ni);
    s->midi_dialect = note_in && (ni.supported_dialects & CLAP_NOTE_DIALECT_MIDI);

    for (uint32_t i = 0; s->params && i < s->params->count(p); i++) {
        clap_param_info_t pi{};
        s->params->get_info(p, i, &pi);
        s->pidx[pi.id] = (int)s->pinfo.size();
        s->pinfo.push_back(pi);
    }

    bool synth = false;
    for (const char* const* f = d->features; f && *f; f++) synth |= !strcmp(*f, CLAP_PLUGIN_FEATURE_INSTRUMENT);
    copy_str(s->info.name, sizeof s->info.name, d->name ? d->name : "");
    copy_str(s->info.vendor, sizeof s->info.vendor, d->vendor ? d->vendor : "");
    s->info.uid = fnv(d->id, strlen(d->id));
    s->info.version = 1;
    s->info.num_params = (int)s->pinfo.size();
    s->info.latency = 0;
    s->info.flags = (synth ? F_SYNTH : 0) | (note_in ? F_MIDI_IN : 0) | (s->gui ? F_EDITOR : 0);
    return s;
}

void probe_clap(const wchar_t* path) {
    std::string err;
    auto* entry = load_entry(path, err);
    auto* fac = entry ? (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID) : nullptr;
    for (uint32_t i = 0; fac && i < fac->get_plugin_count(fac); i++) {
        auto* d = fac->get_plugin_descriptor(fac, i);
        if (d) json_line(i, d->name ? d->name : "", d->vendor ? d->vendor : "");
    }
}
