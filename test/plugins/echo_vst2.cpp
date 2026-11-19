// Test plugin (VST2, built as a winelib DLL): sends back every note it receives, one octave up,
// at the same sample offset. Lets `make test-midi` check the bridge's MIDI output path.
#include <windows.h>
#include <cstring>
#include "../../src/vst2.h"

static AudioMasterCb master;
static AEffect fx;
static VstMidiEvent out[64];
static struct { int32_t numEvents; intptr_t reserved; VstEvent* events[64]; } evs;

static intptr_t VSTCALL dispatch(AEffect*, int32_t op, int32_t, intptr_t, void* ptr, float) {
    switch (op) {
    case effGetEffectName: strcpy((char*)ptr, "winplug echo"); return 1;
    case effGetVendorString: strcpy((char*)ptr, "winplug tests"); return 1;
    case effCanDo: return !strcmp((const char*)ptr, "receiveVstMidiEvent") || !strcmp((const char*)ptr, "sendVstMidiEvent");
    case effGetPlugCategory: return 2;
    case effProcessEvents: {
        VstEvents* in = (VstEvents*)ptr;
        for (int i = 0; i < in->numEvents && evs.numEvents < 64; i++) {
            VstMidiEvent* m = (VstMidiEvent*)in->events[i];
            int st = m->midiData[0] & 0xf0;
            if (m->type != kVstMidiType || (st != 0x90 && st != 0x80)) continue;
            VstMidiEvent& o = out[evs.numEvents];
            o = *m;
            o.midiData[1] = (char)(m->midiData[1] + 12);
            evs.events[evs.numEvents++] = (VstEvent*)&o;
        }
        return 1;
    }
    }
    return 0;
}
static void VSTCALL process(AEffect*, float**, float** o, int32_t n) {
    for (int c = 0; c < 2; c++) memset(o[c], 0, sizeof(float) * n);
    if (evs.numEvents) master(&fx, audioMasterProcessEvents, 0, 0, &evs, 0);
    evs.numEvents = 0;
}
static void VSTCALL set_param(AEffect*, int32_t, float) {}
static float VSTCALL get_param(AEffect*, int32_t) { return 0; }

extern "C" AEffect* VSTCALL VSTPluginMain(AudioMasterCb m) {
    master = m;
    fx.magic = kVstMagic;
    fx.dispatcher = dispatch;
    fx.setParameter = set_param;
    fx.getParameter = get_param;
    fx.processReplacing = process;
    fx.numPrograms = 1;
    fx.numOutputs = 2;
    fx.flags = effFlagsCanReplacing | effFlagsIsSynth;
    fx.uniqueID = 0x77704543; // 'wpEC'
    fx.version = 1;
    return &fx;
}
