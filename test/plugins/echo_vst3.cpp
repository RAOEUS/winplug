// Test plugin (VST3, built as a winelib DLL): sends back every note it receives, one octave up,
// at the same sample offset. One object is component, processor and controller at once.
#define INIT_CLASS_IID
#include <windows.h>
#include <cstring>
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

static const TUID kEchoCid = INLINE_UID(0x77706C67, 0x6563686F, 0x74657374, 0x00000001);
#define IID_IS(I) FUnknownPrivate::iidEqual(iid, I::iid)

struct Echo : IComponent, IAudioProcessor, IEditController {
    virtual ~Echo() {}
    uint32 PLUGIN_API addRef() override { return 1000; }
    uint32 PLUGIN_API release() override { return 1000; } // leaked: it is a test
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (IID_IS(FUnknown) || IID_IS(IPluginBase) || IID_IS(IComponent)) *obj = static_cast<IComponent*>(this);
        else if (IID_IS(IAudioProcessor)) *obj = static_cast<IAudioProcessor*>(this);
        else if (IID_IS(IEditController)) *obj = static_cast<IEditController*>(this);
        else { *obj = nullptr; return kNoInterface; }
        return kResultOk;
    }
    // IPluginBase (shared by the component and controller sides)
    tresult PLUGIN_API initialize(FUnknown*) override { return kResultOk; }
    tresult PLUGIN_API terminate() override { return kResultOk; }
    // IComponent
    tresult PLUGIN_API getControllerClassId(TUID) override { return kNotImplemented; }
    tresult PLUGIN_API setIoMode(IoMode) override { return kNotImplemented; }
    int32 PLUGIN_API getBusCount(MediaType type, BusDirection dir) override { return type == kEvent ? 1 : dir == kOutput ? 1 : 0; }
    tresult PLUGIN_API getBusInfo(MediaType type, BusDirection dir, int32 i, BusInfo& info) override {
        if (i || (type == kAudio && dir == kInput)) return kInvalidArgument;
        info = BusInfo{};
        info.mediaType = type;
        info.direction = dir;
        info.channelCount = type == kAudio ? 2 : 16;
        info.busType = kMain;
        info.flags = BusInfo::kDefaultActive;
        return kResultOk;
    }
    tresult PLUGIN_API getRoutingInfo(RoutingInfo&, RoutingInfo&) override { return kNotImplemented; }
    tresult PLUGIN_API activateBus(MediaType, BusDirection, int32, TBool) override { return kResultOk; }
    tresult PLUGIN_API setActive(TBool) override { return kResultOk; }
    tresult PLUGIN_API setState(IBStream*) override { return kResultOk; }
    tresult PLUGIN_API getState(IBStream*) override { return kResultOk; }
    // IAudioProcessor
    tresult PLUGIN_API setBusArrangements(SpeakerArrangement*, int32, SpeakerArrangement*, int32) override { return kResultFalse; }
    tresult PLUGIN_API getBusArrangement(BusDirection, int32, SpeakerArrangement& arr) override { arr = SpeakerArr::kStereo; return kResultOk; }
    tresult PLUGIN_API canProcessSampleSize(int32 size) override { return size == kSample32 ? kResultOk : kResultFalse; }
    uint32 PLUGIN_API getLatencySamples() override { return 0; }
    tresult PLUGIN_API setupProcessing(ProcessSetup&) override { return kResultOk; }
    tresult PLUGIN_API setProcessing(TBool) override { return kResultOk; }
    uint32 PLUGIN_API getTailSamples() override { return 0; }
    tresult PLUGIN_API process(ProcessData& d) override {
        for (int32 c = 0; d.numOutputs && c < d.outputs[0].numChannels; c++)
            memset(d.outputs[0].channelBuffers32[c], 0, sizeof(float) * d.numSamples);
        for (int32 i = 0; d.inputEvents && d.outputEvents && i < d.inputEvents->getEventCount(); i++) {
            Event e;
            if (d.inputEvents->getEvent(i, e) != kResultOk) continue;
            if (e.type == Event::kNoteOnEvent) e.noteOn.pitch += 12;
            else if (e.type == Event::kNoteOffEvent) e.noteOff.pitch += 12;
            else continue;
            d.outputEvents->addEvent(e);
        }
        return kResultOk;
    }
    // IEditController: no parameters, no editor
    tresult PLUGIN_API setComponentState(IBStream*) override { return kResultOk; }
    int32 PLUGIN_API getParameterCount() override { return 0; }
    tresult PLUGIN_API getParameterInfo(int32, ParameterInfo&) override { return kResultFalse; }
    tresult PLUGIN_API getParamStringByValue(ParamID, ParamValue, String128) override { return kResultFalse; }
    tresult PLUGIN_API getParamValueByString(ParamID, TChar*, ParamValue&) override { return kResultFalse; }
    ParamValue PLUGIN_API normalizedParamToPlain(ParamID, ParamValue v) override { return v; }
    ParamValue PLUGIN_API plainParamToNormalized(ParamID, ParamValue v) override { return v; }
    ParamValue PLUGIN_API getParamNormalized(ParamID) override { return 0; }
    tresult PLUGIN_API setParamNormalized(ParamID, ParamValue) override { return kResultOk; }
    tresult PLUGIN_API setComponentHandler(IComponentHandler*) override { return kResultOk; }
    IPlugView* PLUGIN_API createView(FIDString) override { return nullptr; }
};

struct Factory : IPluginFactory {
    uint32 PLUGIN_API addRef() override { return 1000; }
    uint32 PLUGIN_API release() override { return 1000; }
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (IID_IS(FUnknown) || IID_IS(IPluginFactory)) { *obj = this; return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    tresult PLUGIN_API getFactoryInfo(PFactoryInfo* info) override {
        *info = PFactoryInfo{};
        strcpy(info->vendor, "winplug tests");
        return kResultOk;
    }
    int32 PLUGIN_API countClasses() override { return 1; }
    tresult PLUGIN_API getClassInfo(int32 i, PClassInfo* info) override {
        if (i) return kInvalidArgument;
        *info = PClassInfo{};
        memcpy(info->cid, kEchoCid, sizeof(TUID));
        info->cardinality = PClassInfo::kManyInstances;
        strcpy(info->category, kVstAudioEffectClass);
        strcpy(info->name, "winplug echo");
        return kResultOk;
    }
    tresult PLUGIN_API createInstance(FIDString cid, FIDString iid, void** obj) override {
        if (memcmp(cid, kEchoCid, sizeof(TUID))) { *obj = nullptr; return kNoInterface; }
        return (new Echo)->queryInterface(iid, obj);
    }
};

extern "C" IPluginFactory* PLUGIN_API GetPluginFactory() {
    static Factory f;
    return &f;
}
