// Wine-side host: one process per plugin instance. Each plugin format is a Backend that
// normalises the plugin into the same small model (flat channels, 0..1 params, MIDI, a state blob,
// an editor HWND), which is all the native shim needs to know about.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "proto.h"

enum ParamCtx { CTX_RT, CTX_IDLE, CTX_UI }; // audio thread before process / main thread while inactive / main thread
enum { STR_NAME, STR_TEXT, STR_LABEL };

struct Backend {
    Info info{};
    virtual ~Backend() {}
    virtual bool activate(double sr, int block) = 0;
    virtual void deactivate() = 0;
    virtual void process(Shm& shm, float** in, float** out, int n) = 0; // audio thread
    virtual float get_param(int i) = 0;                                 // normalised
    virtual void set_param(int i, float v, ParamCtx ctx) = 0;           // a change coming from the DAW
    virtual std::string param_str(int what, int i) = 0;
    virtual std::vector<uint8_t> save() = 0;
    virtual bool load(const uint8_t* data, size_t size) = 0;
    virtual bool editor_open(HWND parent, int& w, int& h) = 0;
    virtual void editor_close() = 0;
    virtual void idle() {} // main thread, ~30 ms and after host_wake()
};

// A file can hold several plugins (VST3 classes, CLAP factory entries); index picks one.
Backend* make_vst2(const wchar_t* path, int index, std::string& err);
Backend* make_vst3(const wchar_t* path, int index, std::string& err);
Backend* make_clap(const wchar_t* path, int index, std::string& err);
// Print one JSON line per plugin in the file, without instantiating anything.
void probe_vst2(const wchar_t* path);
void probe_vst3(const wchar_t* path);
void probe_clap(const wchar_t* path);

// Services for backends (host.cpp).
extern const char* g_daw;  // name of the real DAW, some plugins care
extern double g_sr;
extern int g_block;
void host_notify(uint32_t op, int a = 0, int b = 0, float f = 0); // any thread
// The plugin itself changed a parameter (GUI, MIDI learn). to_processor: also hand the value to the
// audio thread via set_param(CTX_RT), for formats where the GUI and the DSP are separate (VST3).
void host_automate(int idx, float v, bool to_processor = false);
void host_param_out(int idx, float v); // audio thread: processor output parameter (meters), goes to the UI side
void host_resize(int w, int h);        // main thread: plugin wants a different editor size
void host_latency(int samples);
void host_params_changed();            // main thread: re-read every parameter value
void host_reactivate();                // main thread: deactivate + activate, safely against the audio thread
void host_wake();                      // any thread: run Backend::idle() soon
bool host_on_main();
void host_midi_out(Shm& shm, int frame, uint8_t a, uint8_t b, uint8_t c);

std::string utf8(const wchar_t* w);
void json_line(int index, const std::string& name, const std::string& vendor);

inline void copy_str(char* dst, size_t cap, const std::string& s) {
    size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    memcpy(dst, s.data(), n);
    dst[n] = 0;
}
inline int32_t fnv(const void* p, size_t n) { // stable id for formats without a 4-byte VST2 id
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t*)p)[i]) * 16777619u;
    return (int32_t)(h & 0x7fffffff);
}
