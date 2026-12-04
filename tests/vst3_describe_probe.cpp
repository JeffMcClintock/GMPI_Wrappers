/* vst3_describe_probe -- everything a host can see of a VST3 plug-in, as stable text.
 *
 * Run it on two builds of the same plug-in and diff the output: class IDs, buses,
 * parameters (ids, flags, steps, text), MIDI mapping, note expression, the saved
 * chunk and the rendered audio. Written to compare a SynthEdit export built on the
 * monolithic se_vst3 against the same export on the GMPI wrapper, but nothing here
 * knows about either.
 *
 *   vst3_describe_probe <bundle.vst3 | module> [options]
 *
 *   --load-state <file>   feed this raw state stream to component->setState and
 *                         controller->setComponentState before anything is described.
 *   --save-state <file>   write the raw stream component->getState produced, after the audio.
 *   --set-params[=N]      on the first block (or block N), move every automatable parameter the
 *                         host would list to a fixed value that depends only on its ID.
 *   --param <id>=<value>  on the second block, move this one parameter to this normalized value
 *                         (a MIDI controller's parameter too). May be given more than once.
 *   --sample-rate <hz>    the rate to run at (default 44100).
 *   --note-on <N>         the block the test note starts in (default 2). It ends half way through the run.
 *   --reactivate <N>[=hz] before block N, deactivate and activate again (at a new rate if given),
 *                         as a host does when its audio settings change.
 *   --stop-processing <N> before block N, stop and start processing, as a host does when its
 *                         transport stops. The plug-in is expected to drop its tails.
 *   --cycle <a>=<b>       the host loops from quarter note a to b: the position wraps there.
 *   --start-beat <b>      the quarter note the run starts at (default 0): a long way into a song.
 *   --pause <N>=<ms>      before block N, pump messages this long with no audio running, so the
 *                         controller's timers can act.
 *   --editor              (Windows) open the editor in a window that is never shown, and report its
 *                         size at each stage and what it asks of the host.
 *   --blocks <N>          blocks of audio to run (default 64, 512 samples at 44100 Hz;
 *                         0 skips activation). A note is held from block 2 to N/2 when
 *                         the plug-in has an event input; audio inputs get a 220 Hz sine.
 *   --render <file.f32>   write the output, all channels interleaved, raw float32.
 *   --settle-ms <n>       pump messages this long before saving (default 200), so a
 *                         controller fed by timers has heard from its processor.
 *   --all-params          list the parameters MIDI controllers are mapped to as well
 *                         (otherwise they are counted, not listed).
 *
 *   vst3_describe_probe --null <a.f32> <b.f32>
 *                         compare two renders: peak of each and of their difference.
 *
 * Lines start with a section name, and nothing in them depends on the run (no pointers,
 * no times), so `diff` of two outputs is the comparison. Exit code 1 only when the probe
 * itself could not do its job.
 *
 * Build (headers only; nothing from the VST3 SDK is compiled):
 *   win32:  cl /std:c++17 /EHsc /I <VST3_SDK> vst3_describe_probe.cpp /link ole32.lib user32.lib
 *   linux:  g++ -std=c++17 -O1 -I <VST3_SDK> vst3_describe_probe.cpp -o vst3_describe_probe -ldl
 *
 * Host stubs follow se_gmpi_state_probe.cpp. */

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#if defined(_WIN32)
  #include <windows.h>
#elif defined(__linux__)
  #include <dlfcn.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstnoteexpression.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/ivstunits.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

static int failures = 0;

static bool need(const char* what, bool ok)
{
    if (!ok) { printf("PROBE    FAILED: %s\n", what); ++failures; }
    return ok;
}

#define PROBE_REFCOUNT                                          \
    uint32 PLUGIN_API addRef() SMTG_OVERRIDE { return 1; }      \
    uint32 PLUGIN_API release() SMTG_OVERRIDE { return 1; }

static bool iidIs(const TUID a, const TUID b) { return FUnknownPrivate::iidEqual(a, b); }

/* ---- text helpers ---------------------------------------------------------- */

static std::string utf8(const TChar* s, size_t maxLen = 128)
{
    std::string out;
    for (size_t i = 0; i < maxLen && s[i]; ++i)
    {
        const unsigned c = (unsigned)(uint16)s[i];
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
        else { out += (char)(0xE0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
    }
    return out;
}

static std::string fixed(const char* s, size_t maxLen)
{
    size_t n = 0;
    while (n < maxLen && s[n]) ++n;
    return std::string(s, n);
}

static std::string hexId(const TUID id)
{
    static const char digits[] = "0123456789ABCDEF";
    std::string out;
    for (int i = 0; i < 16; ++i) { out += digits[((unsigned char)id[i]) >> 4]; out += digits[((unsigned char)id[i]) & 15]; }
    return out;
}

static uint64_t fnv1a(const void* data, size_t size)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) { h ^= ((const unsigned char*)data)[i]; h *= 1099511628211ull; }
    return h;
}

/* One line, control characters shown as '.', for a peek at a chunk. */
static std::string printable(const std::string& s, size_t maxLen)
{
    std::string out;
    for (size_t i = 0; i < s.size() && out.size() < maxLen; ++i)
        out += ((unsigned char)s[i] >= 32 && (unsigned char)s[i] < 127) ? s[i] : '.';
    return out;
}

static bool slurp(const char* path, std::string& out)
{
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

static void pumpMessages(int ms)
{
#if defined(_WIN32)
    const DWORD until = GetTickCount() + (DWORD)ms;
    do
    {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        if (ms > 0) Sleep(1);
    } while (ms > 0 && (int)(until - GetTickCount()) > 0);
#else
    if (ms > 0) usleep((useconds_t)ms * 1000);
#endif
}

/* ---- host objects ---------------------------------------------------------- */

class MemStream : public IBStream
{
public:
    std::string buf;
    int64 pos = 0;

    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IBStream_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IBStream*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT

    tresult PLUGIN_API read(void* buffer, int32 numBytes, int32* numBytesRead) SMTG_OVERRIDE
    {
        const int64 left = (int64)buf.size() - pos;
        int64 n = numBytes < left ? (int64)numBytes : left;
        if (n < 0) n = 0;
        memcpy(buffer, buf.data() + pos, (size_t)n);
        pos += n;
        if (numBytesRead) *numBytesRead = (int32)n;
        return kResultOk;
    }
    tresult PLUGIN_API write(void* buffer, int32 numBytes, int32* numBytesWritten) SMTG_OVERRIDE
    {
        if (pos != (int64)buf.size()) buf.resize((size_t)pos);
        buf.append((const char*)buffer, (size_t)numBytes);
        pos = (int64)buf.size();
        if (numBytesWritten) *numBytesWritten = numBytes;
        return kResultOk;
    }
    tresult PLUGIN_API seek(int64 p, int32 mode, int64* result) SMTG_OVERRIDE
    {
        if (mode == kIBSeekSet) pos = p; else if (mode == kIBSeekCur) pos += p; else pos = (int64)buf.size() + p;
        if (pos < 0) pos = 0;
        if (pos > (int64)buf.size()) pos = (int64)buf.size();
        if (result) *result = pos;
        return kResultOk;
    }
    tresult PLUGIN_API tell(int64* p) SMTG_OVERRIDE { if (p) *p = pos; return kResultOk; }
};

class AttrList : public IAttributeList
{
    std::map<std::string, int64> ints;
    std::map<std::string, double> floats;
    std::map<std::string, std::string> bins;
public:
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IAttributeList_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IAttributeList*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT
    tresult PLUGIN_API setInt(AttrID id, int64 value) SMTG_OVERRIDE { ints[id] = value; return kResultOk; }
    tresult PLUGIN_API getInt(AttrID id, int64& value) SMTG_OVERRIDE
    {
        auto it = ints.find(id); if (it == ints.end()) return kResultFalse; value = it->second; return kResultOk;
    }
    tresult PLUGIN_API setFloat(AttrID id, double value) SMTG_OVERRIDE { floats[id] = value; return kResultOk; }
    tresult PLUGIN_API getFloat(AttrID id, double& value) SMTG_OVERRIDE
    {
        auto it = floats.find(id); if (it == floats.end()) return kResultFalse; value = it->second; return kResultOk;
    }
    tresult PLUGIN_API setString(AttrID, const TChar*) SMTG_OVERRIDE { return kNotImplemented; }
    tresult PLUGIN_API getString(AttrID, TChar*, uint32) SMTG_OVERRIDE { return kNotImplemented; }
    tresult PLUGIN_API setBinary(AttrID id, const void* data, uint32 size) SMTG_OVERRIDE
    {
        bins[id].assign((const char*)data, size); return kResultOk;
    }
    tresult PLUGIN_API getBinary(AttrID id, const void*& data, uint32& size) SMTG_OVERRIDE
    {
        auto it = bins.find(id); if (it == bins.end()) return kResultFalse;
        data = it->second.data(); size = (uint32)it->second.size(); return kResultOk;
    }
};

class HostMessage : public IMessage
{
    std::string id;
    AttrList attrs;
    int32 rc = 1;
public:
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IMessage_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IMessage*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 PLUGIN_API addRef() SMTG_OVERRIDE { return ++rc; }
    uint32 PLUGIN_API release() SMTG_OVERRIDE { if (--rc == 0) { delete this; return 0; } return rc; }
    FIDString PLUGIN_API getMessageID() SMTG_OVERRIDE { return id.c_str(); }
    void PLUGIN_API setMessageID(FIDString mid) SMTG_OVERRIDE { id = mid ? mid : ""; }
    IAttributeList* PLUGIN_API getAttributes() SMTG_OVERRIDE { return &attrs; }
};

class HostApp : public IHostApplication
{
public:
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IHostApplication_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IHostApplication*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT
    tresult PLUGIN_API getName(String128 name) SMTG_OVERRIDE
    {
        static const char16_t n[] = u"vst3-describe-probe";
        memcpy(name, n, sizeof(n));
        return kResultOk;
    }
    tresult PLUGIN_API createInstance(TUID cid, TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(cid, IMessage_iid) && iidIs(_iid, IMessage_iid)) { *obj = static_cast<IMessage*>(new HostMessage()); return kResultOk; }
        if (iidIs(cid, IAttributeList_iid) && iidIs(_iid, IAttributeList_iid)) { *obj = static_cast<IAttributeList*>(new AttrList()); return kResultOk; }
        *obj = nullptr;
        return kResultFalse;
    }
};

class ParamValueQueue : public IParamValueQueue
{
public:
    ParamID id = 0;
    ParamValue value = 0.0;
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IParamValueQueue_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IParamValueQueue*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT
    ParamID PLUGIN_API getParameterId() SMTG_OVERRIDE { return id; }
    int32 PLUGIN_API getPointCount() SMTG_OVERRIDE { return 1; }
    tresult PLUGIN_API getPoint(int32 index, int32& sampleOffset, ParamValue& v) SMTG_OVERRIDE
    {
        if (index != 0) return kResultFalse;
        sampleOffset = 0;
        v = value;
        return kResultOk;
    }
    tresult PLUGIN_API addPoint(int32, ParamValue, int32&) SMTG_OVERRIDE { return kNotImplemented; }
};

class ParameterChanges : public IParameterChanges
{
public:
    std::vector<ParamValueQueue> queues;
    void add(ParamID id, ParamValue value)
    {
        for (auto& q : queues) if (q.id == id) { q.value = value; return; }
        ParamValueQueue q; q.id = id; q.value = value; queues.push_back(q);
    }
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IParameterChanges_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IParameterChanges*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT
    int32 PLUGIN_API getParameterCount() SMTG_OVERRIDE { return static_cast<int32>(queues.size()); }
    IParamValueQueue* PLUGIN_API getParameterData(int32 index) SMTG_OVERRIDE { return index >= 0 && (size_t)index < queues.size() ? &queues[(size_t)index] : nullptr; }
    IParamValueQueue* PLUGIN_API addParameterData(const ParamID&, int32&) SMTG_OVERRIDE { return nullptr; }
};

class EventList : public IEventList
{
public:
    std::vector<Event> events;
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IEventList_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IEventList*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT
    int32 PLUGIN_API getEventCount() SMTG_OVERRIDE { return (int32)events.size(); }
    tresult PLUGIN_API getEvent(int32 index, Event& e) SMTG_OVERRIDE
    {
        if (index < 0 || (size_t)index >= events.size()) return kResultFalse;
        e = events[(size_t)index];
        return kResultOk;
    }
    tresult PLUGIN_API addEvent(Event& e) SMTG_OVERRIDE { events.push_back(e); return kResultOk; }
};

class ComponentHandler : public IComponentHandler
{
public:
    int edits = 0, restarts = 0;
    std::vector<std::pair<ParamID, ParamValue>> pending; // edits the plug-in made itself, on their way to the processor
    int32 restartFlags = 0;
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IComponentHandler_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IComponentHandler*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT
    tresult PLUGIN_API beginEdit(ParamID) SMTG_OVERRIDE { return kResultOk; }
    tresult PLUGIN_API performEdit(ParamID id, ParamValue v) SMTG_OVERRIDE
    {
        ++edits;
        pending.emplace_back(id, v);
        printf("EDIT     id %u = %.6f\n", (unsigned)id, v);
        return kResultOk;
    }
    tresult PLUGIN_API endEdit(ParamID) SMTG_OVERRIDE { return kResultOk; }
    tresult PLUGIN_API restartComponent(int32 flags) SMTG_OVERRIDE { ++restarts; restartFlags |= flags; return kResultOk; }
};

class PlugFrame : public IPlugFrame
{
public:
#if defined(_WIN32)
    HWND parent = nullptr;
#endif
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        if (iidIs(_iid, IPlugFrame_iid) || iidIs(_iid, FUnknown_iid)) { *obj = static_cast<IPlugFrame*>(this); return kResultOk; }
        *obj = nullptr;
        return kNoInterface;
    }
    PROBE_REFCOUNT
    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* r) SMTG_OVERRIDE
    {
        printf("EDITOR   asked the host for %d x %d\n", (int)(r->right - r->left), (int)(r->bottom - r->top));
#if defined(_WIN32)
        if (parent) SetWindowPos(parent, nullptr, 0, 0, r->right - r->left, r->bottom - r->top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
        return view->onSize(r); // as a host does once it has resized its window
    }
};

static void printEditorSize(IPlugView* view, const char* when, const PlugFrame& frame)
{
    ViewRect r{};
    const tresult rc = view->getSize(&r);
    printf("EDITOR   size %s = %d x %d%s", when, (int)(r.right - r.left), (int)(r.bottom - r.top), rc == kResultOk ? "" : " (getSize failed)");
#if defined(_WIN32)
    if (HWND child = frame.parent ? GetWindow(frame.parent, GW_CHILD) : nullptr)
    {
        RECT c{};
        GetClientRect(child, &c);
        printf(", its window = %d x %d", (int)c.right, (int)c.bottom);
    }
#endif
    printf("\n");
}

/* ---- descriptions ---------------------------------------------------------- */

static std::string paramFlags(int32 f)
{
    std::string s;
    auto add = [&s](const char* n) { if (!s.empty()) s += '|'; s += n; };
    if (f & ParameterInfo::kCanAutomate) add("automate");
    if (f & ParameterInfo::kIsReadOnly) add("readonly");
    if (f & ParameterInfo::kIsWrapAround) add("wrap");
    if (f & ParameterInfo::kIsList) add("list");
    if (f & ParameterInfo::kIsHidden) add("hidden");
    if (f & ParameterInfo::kIsProgramChange) add("program");
    if (f & ParameterInfo::kIsBypass) add("bypass");
    return s.empty() ? "none" : s;
}

static std::string paramText(IEditController* controller, ParamID id, ParamValue v)
{
    String128 text{};
    if (controller->getParamStringByValue(id, v, text) != kResultOk) return "<none>";
    return utf8(text);
}

static const char* mediaName(MediaType t) { return t == kAudio ? "audio" : "event"; }
static const char* dirName(BusDirection d) { return d == kInput ? "in" : "out"; }

static void describeBuses(IComponent* component, IAudioProcessor* processor)
{
    for (MediaType media : { (MediaType)kAudio, (MediaType)kEvent })
        for (BusDirection dir : { (BusDirection)kInput, (BusDirection)kOutput })
        {
            const int32 n = component->getBusCount(media, dir);
            printf("BUS      %s %s count = %d\n", mediaName(media), dirName(dir), (int)n);
            for (int32 i = 0; i < n; ++i)
            {
                BusInfo info{};
                if (component->getBusInfo(media, dir, i, info) != kResultOk) { printf("BUS      %s %s [%d] getBusInfo failed\n", mediaName(media), dirName(dir), (int)i); continue; }
                SpeakerArrangement arr = 0;
                if (media == kAudio) processor->getBusArrangement(dir, i, arr);
                printf("BUS      %s %s [%d] name = \"%s\" channels = %d type = %s flags = %u arrangement = 0x%llx\n",
                       mediaName(media), dirName(dir), (int)i, utf8(info.name).c_str(), (int)info.channelCount,
                       info.busType == kMain ? "main" : "aux", (unsigned)info.flags, (unsigned long long)arr);
            }
        }
}

template <class T> static bool offers(FUnknown* obj, const TUID iid)
{
    T* p = nullptr;
    if (!obj || obj->queryInterface(iid, (void**)&p) != kResultOk || !p) return false;
    p->release();
    return true;
}

/* The value --set-params gives a parameter: fixed, away from both ends, and a function of the ID
 * alone so two builds with the same IDs get the same patch. */
static ParamValue testValue(ParamID id)
{
    const double x = (double)(id + 1) * 0.6180339887498949;
    return 0.25 + 0.5 * (x - floor(x));
}

static int nullCompare(const char* pathA, const char* pathB)
{
    std::string a, b;
    if (!slurp(pathA, a) || !slurp(pathB, b)) { printf("NULL     cannot read both files\n"); return 1; }
    const size_t na = a.size() / sizeof(float), nb = b.size() / sizeof(float);
    const size_t n = na < nb ? na : nb;
    const float* fa = (const float*)a.data();
    const float* fb = (const float*)b.data();
    double peakA = 0, peakB = 0, peakD = 0;
    for (size_t i = 0; i < n; ++i)
    {
        peakA = fmax(peakA, fabs((double)fa[i]));
        peakB = fmax(peakB, fabs((double)fb[i]));
        peakD = fmax(peakD, fabs((double)fa[i] - (double)fb[i]));
    }
    auto db = [](double v) { return v > 0 ? 20.0 * log10(v) : -999.0; };
    printf("NULL     samples a = %zu b = %zu\n", na, nb);
    printf("NULL     peak a = %.1f dBFS, b = %.1f dBFS, difference = %.1f dBFS\n", db(peakA), db(peakB), db(peakD));
    printf("NULL     difference relative to a = %.1f dB\n", peakA > 0 ? db(peakD) - db(peakA) : 0.0);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 4 && !strcmp(argv[1], "--null"))
        return nullCompare(argv[2], argv[3]);

    const char* bundle = nullptr;
    const char* loadStatePath = nullptr;
    const char* saveStatePath = nullptr;
    const char* renderPath = nullptr;
    bool setParams = false, allParams = false;
    int blocks = 64;
    int settleMs = 200;
    double sampleRate = 44100.0;
    std::vector<std::pair<ParamID, ParamValue>> paramMoves;
    int reactivateBlock = -1;
    int noteOnBlock = 2;
    double reactivateRate = 0.0;
    int pauseBlock = -1, pauseMs = 0;
    int stopProcessingBlock = -1;
    double cycleStart = 0.0, cycleEnd = 0.0, startBeat = 0.0;
    bool openEditor = false;
    int setParamsBlock = 0;

    for (int i = 1; i < argc; ++i)
    {
        if (!strcmp(argv[i], "--load-state") && i + 1 < argc) loadStatePath = argv[++i];
        else if (!strcmp(argv[i], "--save-state") && i + 1 < argc) saveStatePath = argv[++i];
        else if (!strcmp(argv[i], "--render") && i + 1 < argc) renderPath = argv[++i];
        else if (!strcmp(argv[i], "--blocks") && i + 1 < argc) blocks = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--settle-ms") && i + 1 < argc) settleMs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sample-rate") && i + 1 < argc) sampleRate = atof(argv[++i]);
        else if (!strcmp(argv[i], "--param") && i + 1 < argc)
        {
            const char* arg = argv[++i];
            const char* eq = strchr(arg, '=');
            if (!eq) { fprintf(stderr, "--param wants id=value\n"); return 2; }
            paramMoves.push_back({ (ParamID)strtoul(arg, nullptr, 10), atof(eq + 1) });
        }
        else if (!strcmp(argv[i], "--note-on") && i + 1 < argc) noteOnBlock = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reactivate") && i + 1 < argc)
        {
            const char* arg = argv[++i];
            reactivateBlock = atoi(arg);
            if (const char* eq = strchr(arg, '=')) reactivateRate = atof(eq + 1);
        }
        else if (!strcmp(argv[i], "--stop-processing") && i + 1 < argc) stopProcessingBlock = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cycle") && i + 1 < argc)
        {
            const char* arg = argv[++i];
            const char* eq = strchr(arg, '=');
            if (!eq) { fprintf(stderr, "--cycle wants start=end\n"); return 2; }
            cycleStart = atof(arg);
            cycleEnd = atof(eq + 1);
        }
        else if (!strcmp(argv[i], "--start-beat") && i + 1 < argc) startBeat = atof(argv[++i]);
        else if (!strcmp(argv[i], "--pause") && i + 1 < argc)
        {
            const char* arg = argv[++i];
            pauseBlock = atoi(arg);
            if (const char* eq = strchr(arg, '=')) pauseMs = atoi(eq + 1);
        }
        else if (!strncmp(argv[i], "--set-params", 12) && (argv[i][12] == 0 || argv[i][12] == '='))
        {
            setParams = true;
            if (argv[i][12] == '=') setParamsBlock = atoi(argv[i] + 13);
        }
        else if (!strcmp(argv[i], "--all-params")) allParams = true;
        else if (!strcmp(argv[i], "--editor")) openEditor = true;
        else if (argv[i][0] == '-') { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
        else bundle = argv[i];
    }
    if (!bundle)
    {
        fprintf(stderr, "usage: vst3_describe_probe <bundle.vst3|module> [--load-state f] [--save-state f] [--set-params[=N]] [--param id=v] [--sample-rate hz] [--note-on N] [--reactivate N[=hz]] [--stop-processing N] [--cycle a=b] [--start-beat b] [--pause N=ms] [--editor] [--blocks N] [--render f.f32] [--settle-ms n] [--all-params]\n"
                        "       vst3_describe_probe --null a.f32 b.f32\n");
        return 2;
    }

    /* ---- load ---------------------------------------------------------------- */
    std::string dir(bundle);
    while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
    std::string leaf = dir;
    {
        const size_t slash = leaf.find_last_of("/\\");
        if (slash != std::string::npos) leaf = leaf.substr(slash + 1);
        const size_t dot = leaf.find_last_of('.');
        if (dot != std::string::npos) leaf = leaf.substr(0, dot);
    }
    std::string modulePath(bundle);

    typedef IPluginFactory* (PLUGIN_API *GetFactoryProc)();
    GetFactoryProc getFactory = nullptr;

#if defined(_WIN32)
    {
        const DWORD a = GetFileAttributesA(bundle);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY))
            modulePath = dir + "\\Contents\\x86_64-win\\" + leaf + ".vst3";
    }
    HMODULE lib = LoadLibraryA(modulePath.c_str());
    if (!need("the plug-in binary loads", lib != nullptr)) return 1;
    if (auto initDll = (bool (*)())GetProcAddress(lib, "InitDll")) initDll();
    auto exitDll = (bool (*)())GetProcAddress(lib, "ExitDll");
    getFactory = (GetFactoryProc)GetProcAddress(lib, "GetPluginFactory");
#elif defined(__linux__)
    {
        struct stat st;
        if (stat(bundle, &st) == 0 && S_ISDIR(st.st_mode))
        {
#if defined(__x86_64__)
            const char* arch = "x86_64-linux";
#elif defined(__aarch64__)
            const char* arch = "aarch64-linux";
#else
            const char* arch = "unknown-linux";
#endif
            modulePath = dir + "/Contents/" + arch + "/" + leaf + ".so";
        }
    }
    void* lib = dlopen(modulePath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!need("the plug-in binary loads", lib != nullptr)) return 1;
    if (auto moduleEntry = (bool (*)(void*))dlsym(lib, "ModuleEntry")) moduleEntry(lib);
    auto moduleExit = (bool (*)())dlsym(lib, "ModuleExit");
    getFactory = (GetFactoryProc)dlsym(lib, "GetPluginFactory");
#else
    fprintf(stderr, "this probe runs on linux and win32\n");
    return 2;
#endif

    if (!need("GetPluginFactory is exported", getFactory != nullptr)) return 1;
    IPluginFactory* factory = getFactory();
    if (!need("GetPluginFactory returns a factory", factory != nullptr)) return 1;

    /* ---- factory ------------------------------------------------------------- */
    {
        PFactoryInfo fi{};
        factory->getFactoryInfo(&fi);
        printf("FACTORY  vendor = \"%s\" url = \"%s\" email = \"%s\" flags = %d\n",
               fixed(fi.vendor, PFactoryInfo::kNameSize).c_str(), fixed(fi.url, PFactoryInfo::kURLSize).c_str(),
               fixed(fi.email, PFactoryInfo::kEmailSize).c_str(), (int)fi.flags);
    }
    IPluginFactory2* factory2 = nullptr;
    if (factory->queryInterface(IPluginFactory2_iid, (void**)&factory2) != kResultOk) factory2 = nullptr;

    TUID componentCid{};
    bool haveCid = false;
    const int32 classCount = factory->countClasses();
    printf("FACTORY  classes = %d\n", (int)classCount);
    for (int32 i = 0; i < classCount; ++i)
    {
        PClassInfo ci{};
        if (factory->getClassInfo(i, &ci) != kResultOk) continue;
        printf("CLASS    [%d] cid = %s category = \"%s\" name = \"%s\" cardinality = %d\n", (int)i, hexId(ci.cid).c_str(),
               fixed(ci.category, PClassInfo::kCategorySize).c_str(), fixed(ci.name, PClassInfo::kNameSize).c_str(), (int)ci.cardinality);
        PClassInfo2 ci2{};
        if (factory2 && factory2->getClassInfo2(i, &ci2) == kResultOk)
            printf("CLASS    [%d] subCategories = \"%s\" vendor = \"%s\" version = \"%s\" sdkVersion = \"%s\" classFlags = %u\n", (int)i,
                   fixed(ci2.subCategories, PClassInfo2::kSubCategoriesSize).c_str(), fixed(ci2.vendor, PClassInfo2::kVendorSize).c_str(),
                   fixed(ci2.version, PClassInfo2::kVersionSize).c_str(), fixed(ci2.sdkVersion, PClassInfo2::kVersionSize).c_str(), (unsigned)ci2.classFlags);
        if (!haveCid && !strcmp(ci.category, kVstAudioEffectClass)) { memcpy(componentCid, ci.cid, sizeof(TUID)); haveCid = true; }
    }
    if (!need("an Audio Module Class is advertised", haveCid)) return 1;

    /* ---- instantiate --------------------------------------------------------- */
    HostApp hostApp;
    IComponent* component = nullptr;
    if (!need("createInstance(IComponent)", factory->createInstance(componentCid, IComponent_iid, (void**)&component) == kResultOk && component)) return 1;
    need("component->initialize", component->initialize(static_cast<IHostApplication*>(&hostApp)) == kResultOk);

    IAudioProcessor* processor = nullptr;
    if (!need("the component offers IAudioProcessor", component->queryInterface(IAudioProcessor_iid, (void**)&processor) == kResultOk && processor)) return 1;

    TUID controllerCid{};
    need("the component names a controller class", component->getControllerClassId(controllerCid) == kResultOk);
    printf("COMPONENT controller class = %s\n", hexId(controllerCid).c_str());

    IEditController* controller = nullptr;
    ComponentHandler handler;
    IConnectionPoint* cpComponent = nullptr;
    IConnectionPoint* cpController = nullptr;
    if (need("createInstance(IEditController)", factory->createInstance(controllerCid, IEditController_iid, (void**)&controller) == kResultOk && controller))
    {
        need("controller->initialize", controller->initialize(static_cast<IHostApplication*>(&hostApp)) == kResultOk);
        controller->setComponentHandler(&handler);
        if (component->queryInterface(IConnectionPoint_iid, (void**)&cpComponent) != kResultOk) cpComponent = nullptr;
        if (controller->queryInterface(IConnectionPoint_iid, (void**)&cpController) != kResultOk) cpController = nullptr;
        if (cpComponent && cpController) { cpComponent->connect(cpController); cpController->connect(cpComponent); }
        printf("COMPONENT connection points = %s\n", cpComponent && cpController ? "both" : "missing");
    }

    /* ---- restore ------------------------------------------------------------- */
    if (loadStatePath)
    {
        MemStream in;
        if (need("the --load-state file reads", slurp(loadStatePath, in.buf)))
        {
            in.pos = 0;
            const tresult rc = component->setState(&in);
            printf("RESTORE  component->setState = %s (%zu bytes offered, %lld read)\n", rc == kResultOk ? "ok" : "refused", in.buf.size(), (long long)in.pos);
            if (controller)
            {
                in.pos = 0;
                const tresult rc2 = controller->setComponentState(&in);
                printf("RESTORE  controller->setComponentState = %s (%lld read)\n", rc2 == kResultOk ? "ok" : "refused", (long long)in.pos);
            }
        }
    }

    /* ---- what the host sees --------------------------------------------------- */
    describeBuses(component, processor);
    printf("PROCESS  sample32 = %s sample64 = %s\n",
           processor->canProcessSampleSize(kSample32) == kResultOk ? "yes" : "no", processor->canProcessSampleSize(kSample64) == kResultOk ? "yes" : "no");
    printf("PROCESS  tail = %u\n", (unsigned)processor->getTailSamples());

    printf("OFFERS   component: IProcessContextRequirements = %s\n", offers<IProcessContextRequirements>(component, IProcessContextRequirements_iid) ? "yes" : "no");
    {
        IProcessContextRequirements* req = nullptr;
        if (component->queryInterface(IProcessContextRequirements_iid, (void**)&req) == kResultOk && req)
        {
            printf("OFFERS   component: process context requirements = 0x%x\n", (unsigned)req->getProcessContextRequirements());
            req->release();
        }
    }
    printf("OFFERS   controller: IMidiMapping = %s INoteExpressionController = %s IUnitInfo = %s IEditController2 = %s\n",
           offers<IMidiMapping>(controller, IMidiMapping_iid) ? "yes" : "no",
           offers<INoteExpressionController>(controller, INoteExpressionController_iid) ? "yes" : "no",
           offers<IUnitInfo>(controller, IUnitInfo_iid) ? "yes" : "no",
           offers<IEditController2>(controller, IEditController2_iid) ? "yes" : "no");

    /* MIDI mapping first: the parameters it names are host plumbing, counted rather than listed. */
    std::set<ParamID> midiParams;
    if (controller)
    {
        IMidiMapping* mapping = nullptr;
        if (controller->queryInterface(IMidiMapping_iid, (void**)&mapping) == kResultOk && mapping)
        {
            int assigned = 0;
            for (int16 ch = 0; ch < 16; ++ch)
                for (CtrlNumber cc = 0; cc < kCountCtrlNumber; ++cc)
                {
                    ParamID id = 0;
                    if (mapping->getMidiControllerAssignment(0, ch, cc, id) == kResultOk) { ++assigned; midiParams.insert(id); }
                }
            printf("MIDIMAP  assignments = %d over 16 channels x %d controllers, distinct parameters = %zu\n", assigned, (int)kCountCtrlNumber, midiParams.size());
            const struct { int16 ch; CtrlNumber cc; const char* what; } samples[] = {
                {0, 1, "ch1 cc1"}, {0, 74, "ch1 cc74"}, {0, kAfterTouch, "ch1 aftertouch"}, {0, kPitchBend, "ch1 pitchbend"}, {1, 1, "ch2 cc1"}, {15, 1, "ch16 cc1"} };
            for (auto& s : samples)
            {
                ParamID id = 0;
                if (mapping->getMidiControllerAssignment(0, s.ch, s.cc, id) == kResultOk) printf("MIDIMAP  %s -> parameter %u\n", s.what, (unsigned)id);
                else printf("MIDIMAP  %s -> none\n", s.what);
            }
            mapping->release();
        }
    }

    /* Parameters, by ID so a reordering is not reported as a change of every line. */
    struct P { ParameterInfo info; int32 index; };
    std::map<ParamID, P> params;
    if (controller)
    {
        const int32 n = controller->getParameterCount();
        int midiCount = 0, midiAutomatable = 0, midiHidden = 0;
        for (int32 i = 0; i < n; ++i)
        {
            ParameterInfo info{};
            if (controller->getParameterInfo(i, info) != kResultOk) { printf("PARAM    index %d getParameterInfo failed\n", (int)i); continue; }
            if (midiParams.count(info.id))
            {
                ++midiCount;
                if (info.flags & ParameterInfo::kCanAutomate) ++midiAutomatable;
                if (info.flags & ParameterInfo::kIsHidden) ++midiHidden;
                if (!allParams) continue;
            }
            params[info.id] = P{ info, i };
        }
        printf("PARAMS   count = %d, of which MIDI-mapped = %d (automatable %d, hidden %d)\n", (int)n, midiCount, midiAutomatable, midiHidden);
        for (auto& [id, p] : params)
        {
            const auto& info = p.info;
            printf("PARAM    id %u index = %d title = \"%s\" short = \"%s\" units = \"%s\" steps = %d default = %.6f unit = %d flags = %s\n",
                   (unsigned)id, (int)p.index, utf8(info.title).c_str(), utf8(info.shortTitle).c_str(), utf8(info.units).c_str(),
                   (int)info.stepCount, info.defaultNormalizedValue, (int)info.unitId, paramFlags(info.flags).c_str());
            printf("PARAM    id %u text at 0 = \"%s\" at 0.5 = \"%s\" at 1 = \"%s\" plain at 0 = %g at 0.5 = %g at 1 = %g\n", (unsigned)id,
                   paramText(controller, id, 0.0).c_str(), paramText(controller, id, 0.5).c_str(), paramText(controller, id, 1.0).c_str(),
                   controller->normalizedParamToPlain(id, 0.0), controller->normalizedParamToPlain(id, 0.5), controller->normalizedParamToPlain(id, 1.0));
        }
        for (auto& [id, p] : params)
            printf("VALUE    %s id %u = %.6f\n", loadStatePath ? "after-load" : "initial", (unsigned)id, controller->getParamNormalized(id));
    }

    if (controller)
    {
        INoteExpressionController* nx = nullptr;
        if (controller->queryInterface(INoteExpressionController_iid, (void**)&nx) == kResultOk && nx)
        {
            const int32 n = nx->getNoteExpressionCount(0, 0);
            printf("NOTEEXP  count = %d\n", (int)n);
            for (int32 i = 0; i < n; ++i)
            {
                NoteExpressionTypeInfo info{};
                if (nx->getNoteExpressionInfo(0, 0, i, info) != kResultOk) continue;
                printf("NOTEEXP  type %u title = \"%s\" units = \"%s\" min = %g max = %g default = %g steps = %d flags = %d parameter = %d\n",
                       (unsigned)info.typeId, utf8(info.title).c_str(), utf8(info.units).c_str(), info.valueDesc.minimum, info.valueDesc.maximum,
                       info.valueDesc.defaultValue, (int)info.valueDesc.stepCount, (int)info.flags, (int)info.associatedParameterId);
            }
            nx->release();
        }
        IUnitInfo* units = nullptr;
        if (controller->queryInterface(IUnitInfo_iid, (void**)&units) == kResultOk && units)
        {
            printf("UNITS    units = %d program lists = %d\n", (int)units->getUnitCount(), (int)units->getProgramListCount());
            units->release();
        }
    }

    /* ---- editor --------------------------------------------------------------- */
    PlugFrame plugFrame;
    IPlugView* view = nullptr;
#if defined(_WIN32)
    HWND editorParent = nullptr;
    if (openEditor) OleInitialize(nullptr); // as a host's UI thread has
    if (openEditor && controller && need("createView(editor)", (view = controller->createView("editor")) != nullptr))
    {
        view->setFrame(&plugFrame);
        printf("EDITOR   canResize = %s\n", view->canResize() == kResultTrue ? "yes" : "no");
        printEditorSize(view, "before attach", plugFrame);
        ViewRect r{};
        view->getSize(&r);
        editorParent = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, r.right - r.left, r.bottom - r.top, nullptr, nullptr, nullptr, nullptr);
        plugFrame.parent = editorParent;
        if (need("the editor attaches", editorParent && view->attached(editorParent, kPlatformTypeHWND) == kResultOk))
        {
            pumpMessages(settleMs);
            printEditorSize(view, "attached", plugFrame);
        }
    }
#endif

    /* ---- audio ---------------------------------------------------------------- */
    const int32 blockSize = 512;
    if (blocks > 0)
    {
        struct BusSet
        {
            std::vector<AudioBusBuffers> buses;
            std::vector<std::vector<float>> store;
            std::vector<std::vector<float*>> ptrs;
            int channels = 0;
        };
        auto makeBuses = [&](BusDirection dir, BusSet& set)
        {
            const int32 n = component->getBusCount(kAudio, dir);
            set.buses.resize((size_t)n);
            set.ptrs.resize((size_t)n);
            for (int32 b = 0; b < n; ++b)
            {
                BusInfo info{};
                component->getBusInfo(kAudio, dir, b, info);
                component->activateBus(kAudio, dir, b, true);
                for (int32 c = 0; c < info.channelCount; ++c) set.store.emplace_back((size_t)blockSize, 0.0f);
                set.channels += info.channelCount;
                set.ptrs[(size_t)b].resize((size_t)info.channelCount);
                set.buses[(size_t)b].numChannels = info.channelCount;
                set.buses[(size_t)b].silenceFlags = 0;
            }
            size_t k = 0;
            for (int32 b = 0; b < n; ++b)
            {
                for (auto& p : set.ptrs[(size_t)b]) p = set.store[k++].data();
                set.buses[(size_t)b].channelBuffers32 = set.ptrs[(size_t)b].data();
            }
        };
        BusSet ins, outs;
        makeBuses(kInput, ins);
        makeBuses(kOutput, outs);
        const bool eventIn = component->getBusCount(kEvent, kInput) > 0;
        if (eventIn) component->activateBus(kEvent, kInput, 0, true);
        for (int32 b = 0; b < component->getBusCount(kEvent, kOutput); ++b) component->activateBus(kEvent, kOutput, b, true);

        ProcessSetup setup{};
        setup.processMode = kRealtime;
        setup.symbolicSampleSize = kSample32;
        setup.maxSamplesPerBlock = blockSize;
        setup.sampleRate = sampleRate;
        need("setupProcessing", processor->setupProcessing(setup) == kResultOk);
        need("setActive(true)", component->setActive(true) == kResultOk);
        processor->setProcessing(true);
        printf("PROCESS  latency = %u\n", (unsigned)processor->getLatencySamples());

        std::vector<float> render;
        double peak = 0.0, sumSquares = 0.0;
        int processFailures = 0, eventsOut = 0;
        const int noteOffBlock = blocks / 2;
        double phase = 0.0;
        for (int b = 0; b < blocks; ++b)
        {
            pumpMessages(b == pauseBlock ? pauseMs : 0);

            if (b == reactivateBlock)
            {
                pumpMessages(settleMs); // let what the processor reported reach the controller first
                processor->setProcessing(false);
                component->setActive(false);
                if (reactivateRate > 0.0) sampleRate = reactivateRate;
                setup.sampleRate = sampleRate;
                need("setupProcessing again", processor->setupProcessing(setup) == kResultOk);
                need("setActive(true) again", component->setActive(true) == kResultOk);
                processor->setProcessing(true);
            }

            if (b == stopProcessingBlock)
            {
                processor->setProcessing(false);
                processor->setProcessing(true);
            }

            ParameterChanges changes;
            for (const auto& [id, v] : handler.pending) changes.add(id, v); // as a host passes on performEdit
            handler.pending.clear();

            if (setParams && b == setParamsBlock)
                for (auto& [id, p] : params)
                    if ((p.info.flags & ParameterInfo::kCanAutomate) && !(p.info.flags & ParameterInfo::kIsReadOnly) && !midiParams.count(id))
                    {
                        const ParamValue v = testValue(id);
                        if (controller) controller->setParamNormalized(id, v);
                        changes.add(id, v);
                    }

            if (b == 1)
                for (const auto& [id, v] : paramMoves)
                {
                    if (controller) controller->setParamNormalized(id, v);
                    changes.add(id, v);
                }

            EventList eventsIn, eventsOutList;
            if (eventIn && b == noteOnBlock)
            {
                Event e{};
                e.type = Event::kNoteOnEvent;
                e.noteOn.channel = 0; e.noteOn.pitch = 60; e.noteOn.velocity = 0.8f; e.noteOn.noteId = -1;
                eventsIn.events.push_back(e);
            }
            if (eventIn && b == noteOffBlock && noteOffBlock > noteOnBlock)
            {
                Event e{};
                e.type = Event::kNoteOffEvent;
                e.noteOff.channel = 0; e.noteOff.pitch = 60; e.noteOff.velocity = 0.0f; e.noteOff.noteId = -1;
                eventsIn.events.push_back(e);
            }

            for (int32 i = 0; i < blockSize; ++i)
            {
                const float s = (float)(0.25 * sin(phase));
                phase += 2.0 * 3.141592653589793 * 220.0 / sampleRate;
                for (auto& ch : ins.store) ch[(size_t)i] = s;
            }

            ProcessContext ctx{};
            ctx.state = ProcessContext::kPlaying | ProcessContext::kTempoValid | ProcessContext::kTimeSigValid | ProcessContext::kProjectTimeMusicValid
                      | ProcessContext::kBarPositionValid | ProcessContext::kContTimeValid;
            ctx.sampleRate = sampleRate;
            ctx.projectTimeSamples = (TSamples)b * blockSize;
            ctx.continousTimeSamples = ctx.projectTimeSamples;
            ctx.tempo = 120.0;
            ctx.timeSigNumerator = 4;
            ctx.timeSigDenominator = 4;
            ctx.projectTimeMusic = startBeat + (double)ctx.projectTimeSamples / sampleRate * 2.0;
            ctx.projectTimeSamples += (TSamples)(startBeat * sampleRate / 2.0);
            if (cycleEnd > cycleStart)
            {
                ctx.state |= ProcessContext::kCycleValid | ProcessContext::kCycleActive;
                ctx.cycleStartMusic = cycleStart;
                ctx.cycleEndMusic = cycleEnd;
                if (ctx.projectTimeMusic >= cycleEnd)
                    ctx.projectTimeMusic = cycleStart + fmod(ctx.projectTimeMusic - cycleStart, cycleEnd - cycleStart);
            }
            ctx.barPositionMusic = floor(ctx.projectTimeMusic / 4.0) * 4.0;

            ProcessData data{};
            data.processMode = kRealtime;
            data.symbolicSampleSize = kSample32;
            data.numSamples = blockSize;
            data.numInputs = (int32)ins.buses.size();
            data.inputs = ins.buses.empty() ? nullptr : ins.buses.data();
            data.numOutputs = (int32)outs.buses.size();
            data.outputs = outs.buses.empty() ? nullptr : outs.buses.data();
            data.inputParameterChanges = changes.queues.empty() ? nullptr : static_cast<IParameterChanges*>(&changes);
            data.inputEvents = &eventsIn;
            data.outputEvents = &eventsOutList;
            data.processContext = &ctx;
            if (processor->process(data) != kResultOk) ++processFailures;
            eventsOut += (int)eventsOutList.events.size();

            for (int32 i = 0; i < blockSize; ++i)
                for (auto& ch : outs.store)
                {
                    const float s = ch[(size_t)i];
                    render.push_back(s);
                    peak = fmax(peak, fabs((double)s));
                    sumSquares += (double)s * (double)s;
                }
        }
        need("no block returned an error", processFailures == 0);
        const double rms = render.empty() ? 0.0 : sqrt(sumSquares / (double)render.size());
        printf("RENDER   blocks = %d of %d at %.0f Hz, input channels = %d, output channels = %d, event input = %s\n",
               blocks, (int)blockSize, sampleRate, ins.channels, outs.channels, eventIn ? "note 60 held" : "none");
        printf("RENDER   peak = %.6f rms = %.6f hash = %016llx events out = %d\n", peak, rms,
               (unsigned long long)fnv1a(render.data(), render.size() * sizeof(float)), eventsOut);
        if (renderPath)
        {
            if (FILE* f = fopen(renderPath, "wb")) { fwrite(render.data(), sizeof(float), render.size(), f); fclose(f); }
            else need("the --render path is writable", false);
        }

        pumpMessages(settleMs);
        if (setParams && controller)
            for (auto& [id, p] : params)
                printf("VALUE    after-set id %u = %.6f (asked %.6f)\n", (unsigned)id, controller->getParamNormalized(id),
                       (p.info.flags & ParameterInfo::kCanAutomate) && !(p.info.flags & ParameterInfo::kIsReadOnly) && !midiParams.count(id) ? testValue(id) : -1.0);

        processor->setProcessing(false);
        component->setActive(false);
    }

    /* ---- save ----------------------------------------------------------------- */
    {
        MemStream out;
        const tresult rc = component->getState(&out);
        std::string body = out.buf;
        if (body.size() >= sizeof(int32))
        {
            int32 chunkSize = 0;
            memcpy(&chunkSize, body.data(), sizeof chunkSize);
            if (chunkSize >= 0 && (size_t)chunkSize + sizeof(int32) == body.size()) body.erase(0, sizeof(int32));
        }
        printf("STATE    component->getState = %s, stream = %zu bytes, body = %zu bytes, hash = %016llx\n", rc == kResultOk ? "ok" : "failed",
               out.buf.size(), body.size(), (unsigned long long)fnv1a(body.data(), body.size()));
        printf("STATE    body starts: %s\n", printable(body, 300).c_str());
        if (controller)
        {
            MemStream cs;
            controller->getState(&cs);
            printf("STATE    controller->getState stream = %zu bytes\n", cs.buf.size());
        }
        if (saveStatePath)
        {
            if (FILE* f = fopen(saveStatePath, "wb")) { fwrite(out.buf.data(), 1, out.buf.size(), f); fclose(f); }
            else need("the --save-state path is writable", false);
        }
    }
    printf("HOST     performEdit = %d restartComponent = %d flags = 0x%x\n", handler.edits, handler.restarts, (unsigned)handler.restartFlags);

    /* ---- teardown --------------------------------------------------------------- */
    if (view)
    {
        printEditorSize(view, "at the end", plugFrame);
        view->removed();
        view->setFrame(nullptr);
        view->release();
#if defined(_WIN32)
        if (editorParent) DestroyWindow(editorParent);
#endif
    }
    if (cpComponent && cpController) { cpComponent->disconnect(cpController); cpController->disconnect(cpComponent); }
    if (cpComponent) cpComponent->release();
    if (cpController) cpController->release();
    if (controller) { controller->terminate(); controller->release(); }
    processor->release();
    component->terminate();
    component->release();
    if (factory2) factory2->release();
    factory->release();
#if defined(_WIN32)
    if (exitDll) exitDll();
    FreeLibrary(lib);
#elif defined(__linux__)
    if (moduleExit) moduleExit();
    dlclose(lib);
#endif

    printf("PROBE    %s\n", failures ? "SOME STEPS FAILED" : "completed");
    return failures ? 1 : 0;
}
