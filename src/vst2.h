// Clean-room VST2 ABI (only what winplug uses). Shared by the native shim (sysv ABI)
// and the Wine-side host (ms_abi), the struct layouts are identical on x86_64.
#pragma once
#include <cstdint>

#ifdef __WINE__
#define VSTCALL __attribute__((ms_abi))
#else
#define VSTCALL
#endif

struct AEffect;
typedef intptr_t (VSTCALL *AudioMasterCb)(AEffect*, int32_t op, int32_t idx, intptr_t val, void* ptr, float opt);

struct AEffect {
    int32_t magic; // 'VstP'
    intptr_t (VSTCALL *dispatcher)(AEffect*, int32_t op, int32_t idx, intptr_t val, void* ptr, float opt);
    void (VSTCALL *process)(AEffect*, float** in, float** out, int32_t n);
    void (VSTCALL *setParameter)(AEffect*, int32_t idx, float v);
    float (VSTCALL *getParameter)(AEffect*, int32_t idx);
    int32_t numPrograms, numParams, numInputs, numOutputs, flags;
    intptr_t resvd1, resvd2;
    int32_t initialDelay, realQualities, offQualities;
    float ioRatio;
    void* object;
    void* user;
    int32_t uniqueID, version;
    void (VSTCALL *processReplacing)(AEffect*, float** in, float** out, int32_t n);
    void (VSTCALL *processDoubleReplacing)(AEffect*, double** in, double** out, int32_t n);
    char future[56];
};

constexpr int32_t kVstMagic = 0x56737450; // 'VstP'

enum { effFlagsHasEditor = 1, effFlagsCanReplacing = 1 << 4, effFlagsProgramChunks = 1 << 5, effFlagsIsSynth = 1 << 8 };

enum {
    effOpen = 0, effClose, effSetProgram, effGetProgram, effSetProgramName, effGetProgramName,
    effGetParamLabel, effGetParamDisplay, effGetParamName,
    effSetSampleRate = 10, effSetBlockSize, effMainsChanged, effEditGetRect, effEditOpen, effEditClose,
    effEditIdle = 19, effGetChunk = 23, effSetChunk, effProcessEvents, effCanBeAutomated,
    effGetProgramNameIndexed = 29, effGetPlugCategory = 35, effGetEffectName = 45,
    effGetVendorString = 47, effGetProductString, effGetVendorVersion, effVendorSpecific, effCanDo,
    effGetTailSize, effIdle, effGetVstVersion = 58, effStartProcess = 71, effStopProcess,
};

enum {
    audioMasterAutomate = 0, audioMasterVersion, audioMasterCurrentId, audioMasterIdle,
    audioMasterWantMidi = 6, audioMasterGetTime, audioMasterProcessEvents,
    audioMasterIOChanged = 13, audioMasterSizeWindow = 15, audioMasterGetSampleRate, audioMasterGetBlockSize,
    audioMasterGetCurrentProcessLevel = 23, audioMasterGetAutomationState,
    audioMasterGetVendorString = 32, audioMasterGetProductString, audioMasterGetVendorVersion,
    audioMasterCanDo = 37, audioMasterGetLanguage, audioMasterUpdateDisplay = 42,
    audioMasterBeginEdit, audioMasterEndEdit,
};

struct ERect { int16_t top, left, bottom, right; };

struct VstTimeInfo {
    double samplePos, sampleRate, nanoSeconds, ppqPos, tempo, barStartPos, cycleStartPos, cycleEndPos;
    int32_t timeSigNumerator, timeSigDenominator, smpteOffset, smpteFrameRate, samplesToNextClock, flags;
};
enum {
    kVstTransportChanged = 1, kVstTransportPlaying = 1 << 1, kVstTransportCycleActive = 1 << 2,
    kVstTransportRecording = 1 << 3, kVstNanosValid = 1 << 8, kVstPpqPosValid = 1 << 9,
    kVstTempoValid = 1 << 10, kVstBarsValid = 1 << 11, kVstCyclePosValid = 1 << 12, kVstTimeSigValid = 1 << 13,
};

struct VstEvent { int32_t type, byteSize, deltaFrames, flags; char data[16]; };
struct VstMidiEvent {
    int32_t type, byteSize, deltaFrames, flags, noteLength, noteOffset;
    char midiData[4];
    char detune, noteOffVelocity, reserved1, reserved2;
};
struct VstEvents { int32_t numEvents; intptr_t reserved; VstEvent* events[2]; };
enum { kVstMidiType = 1 };
