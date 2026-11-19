// Test plugin (CLAP, built as a winelib DLL): sends back every note it receives, one octave up,
// at the same sample offset. Built twice: taking raw MIDI, and (-DNOTE_DIALECT) CLAP note events,
// because the bridge converts differently for each.
#include <windows.h>
#include <cstring>
#include <clap/clap.h>

#ifdef NOTE_DIALECT
#define DIALECT CLAP_NOTE_DIALECT_CLAP
#define ID "winplug.test.echo-notes"
#else
#define DIALECT CLAP_NOTE_DIALECT_MIDI
#define ID "winplug.test.echo-midi"
#endif

static uint32_t CLAP_ABI note_count(const clap_plugin_t*, bool) { return 1; }
static bool CLAP_ABI note_get(const clap_plugin_t*, uint32_t i, bool, clap_note_port_info_t* info) {
    if (i) return false;
    *info = clap_note_port_info_t{0, DIALECT, DIALECT, "notes"};
    return true;
}
static const clap_plugin_note_ports_t note_ports = {note_count, note_get};

static uint32_t CLAP_ABI audio_count(const clap_plugin_t*, bool input) { return input ? 0 : 1; }
static bool CLAP_ABI audio_get(const clap_plugin_t*, uint32_t i, bool input, clap_audio_port_info_t* info) {
    if (i || input) return false;
    *info = clap_audio_port_info_t{0, "out", CLAP_AUDIO_PORT_IS_MAIN, 2, CLAP_PORT_STEREO, CLAP_INVALID_ID};
    return true;
}
static const clap_plugin_audio_ports_t audio_ports = {audio_count, audio_get};

static clap_process_status CLAP_ABI process(const clap_plugin_t*, const clap_process_t* p) {
    for (uint32_t c = 0; p->audio_outputs_count && c < p->audio_outputs[0].channel_count; c++)
        memset(p->audio_outputs[0].data32[c], 0, sizeof(float) * p->frames_count);
    for (uint32_t i = 0; i < p->in_events->size(p->in_events); i++) {
        const clap_event_header_t* h = p->in_events->get(p->in_events, i);
        if (h->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
        if (h->type == CLAP_EVENT_MIDI) {
            clap_event_midi_t e = *(const clap_event_midi_t*)h;
            if ((e.data[0] & 0xf0) != 0x90 && (e.data[0] & 0xf0) != 0x80) continue;
            e.data[1] += 12;
            p->out_events->try_push(p->out_events, &e.header);
        } else if (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF) {
            clap_event_note_t e = *(const clap_event_note_t*)h;
            e.key += 12;
            p->out_events->try_push(p->out_events, &e.header);
        }
    }
    return CLAP_PROCESS_CONTINUE;
}

static bool CLAP_ABI yes(const clap_plugin_t*) { return true; }
static void CLAP_ABI nop(const clap_plugin_t*) {}
static bool CLAP_ABI activate(const clap_plugin_t*, double, uint32_t, uint32_t) { return true; }
static const void* CLAP_ABI get_extension(const clap_plugin_t*, const char* id) {
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &note_ports;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audio_ports;
    return nullptr;
}

static const char* const features[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, nullptr};
static const clap_plugin_descriptor_t desc = {CLAP_VERSION_INIT, ID, "winplug echo", "winplug tests", "", "", "", "1", "", features};
static const clap_plugin_t plugin = {&desc, nullptr, yes, nop, activate, nop, yes, nop, nop, process, get_extension, nop};

static uint32_t CLAP_ABI fac_count(const clap_plugin_factory_t*) { return 1; }
static const clap_plugin_descriptor_t* CLAP_ABI fac_desc(const clap_plugin_factory_t*, uint32_t i) { return i ? nullptr : &desc; }
static const clap_plugin_t* CLAP_ABI fac_create(const clap_plugin_factory_t*, const clap_host_t*, const char* id) {
    return strcmp(id, ID) ? nullptr : &plugin; // stateless, so one shared instance will do for a test
}
static const clap_plugin_factory_t factory = {fac_count, fac_desc, fac_create};

static bool CLAP_ABI entry_init(const char*) { return true; }
static void CLAP_ABI entry_deinit() {}
static const void* CLAP_ABI entry_factory(const char* id) { return strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? nullptr : &factory; }
extern "C" const clap_plugin_entry_t clap_entry = {CLAP_VERSION_INIT, entry_init, entry_deinit, entry_factory};
