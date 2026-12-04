/* clap_describe_probe -- loads a CLAP in a bare host and prints what a DAW would learn from
 * it: its descriptor, parameters and audio ports, the audio it renders, and (Windows) the
 * size of its editor. The CLAP twin of vst3_describe_probe.cpp: the two render the same test
 * (a 120 bpm transport, note 60 from --note-on to half way), so their .f32 files compare.
 *
 *   clap_describe_probe <plugin.clap> [options]
 *
 *   --sample-rate <hz>    the rate to run at (default 44100).
 *   --blocks <N>          blocks of 512 samples to run (default 64).
 *   --note-on <N>         the block the test note starts in (default 2).
 *   --reset <N>           before block N, call the plug-in's reset().
 *   --pause <N>=<ms>      before block N, pump messages this long with no audio running.
 *   --render <file.f32>   write the output, all channels interleaved, raw float32.
 *   --editor              (Windows) open the editor in a window that is never shown, and report
 *                         its size at each stage and what it asks of the host.
 *   --host-sets-size      with --editor: the host calls set_size after get_size, as some do.
 *
 * Build (Windows): cl /std:c++17 /EHsc /I <clap-include> clap_describe_probe.cpp /link user32.lib ole32.lib
 */

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <clap/clap.h>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#include <ole2.h>
#else
#include <dlfcn.h>
#endif

static int failures = 0;
static bool need(const char* what, bool ok)
{
    if (!ok) { printf("FAILED   %s\n", what); ++failures; }
    return ok;
}

static void pumpMessages(int ms)
{
#if defined(_WIN32)
    const DWORD end = GetTickCount() + (DWORD)ms;
    do
    {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        if (ms > 0) Sleep(1);
    } while ((int)(end - GetTickCount()) > 0);
#else
    (void)ms;
#endif
}

/* ---- the host ------------------------------------------------------------------------------ */
static const clap_plugin_t* thePlugin = nullptr;
static bool hostSetsSize = false;
#if defined(_WIN32)
static HWND editorParent = nullptr;
#endif

static void host_noop(const clap_host_t*) {}
static void host_resize_hints_changed(const clap_host_t*) {}
static bool host_request_resize(const clap_host_t*, uint32_t width, uint32_t height)
{
    printf("EDITOR   asked the host for %u x %u\n", width, height);
#if defined(_WIN32)
    if (editorParent) SetWindowPos(editorParent, nullptr, 0, 0, (int)width, (int)height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
    if (hostSetsSize && thePlugin)
        if (auto* gui = static_cast<const clap_plugin_gui_t*>(thePlugin->get_extension(thePlugin, CLAP_EXT_GUI)))
            gui->set_size(thePlugin, width, height);
    return true;
}
static bool host_request_show(const clap_host_t*) { return false; }
static bool host_request_hide(const clap_host_t*) { return false; }
static void host_closed(const clap_host_t*, bool) {}
static const clap_host_gui_t hostGui = { host_resize_hints_changed, host_request_resize, host_request_show, host_request_hide, host_closed };

static void host_params_rescan(const clap_host_t*, clap_param_rescan_flags) {}
static void host_params_clear(const clap_host_t*, clap_id, clap_param_clear_flags) {}
static void host_params_request_flush(const clap_host_t*) {}
static const clap_host_params_t hostParams = { host_params_rescan, host_params_clear, host_params_request_flush };

static void host_state_mark_dirty(const clap_host_t*) {}
static const clap_host_state_t hostState = { host_state_mark_dirty };

static const void* host_get_extension(const clap_host_t*, const char* id)
{
    if (!strcmp(id, CLAP_EXT_GUI)) return &hostGui;
    if (!strcmp(id, CLAP_EXT_PARAMS)) return &hostParams;
    if (!strcmp(id, CLAP_EXT_STATE)) return &hostState;
    return nullptr;
}

static clap_host_t host = {
    CLAP_VERSION_INIT, nullptr, "clap-describe-probe", "GMPI", "", "1.0",
    host_get_extension, host_noop, host_noop, host_noop,
};

/* ---- events --------------------------------------------------------------------------------- */
static std::vector<clap_event_midi2_t> inEvents;
static uint32_t in_size(const clap_input_events_t*) { return (uint32_t)inEvents.size(); }
static const clap_event_header_t* in_get(const clap_input_events_t*, uint32_t i) { return &inEvents[i].header; }
static int eventsOut = 0;
static bool out_try_push(const clap_output_events_t*, const clap_event_header_t*) { ++eventsOut; return true; }

static void printEditorSize(const clap_plugin_t* plug, const clap_plugin_gui_t* gui, const char* when)
{
    uint32_t w = 0, h = 0;
    const bool ok = gui->get_size(plug, &w, &h);
    printf("EDITOR   size %s = %u x %u%s", when, w, h, ok ? "" : " (get_size failed)");
#if defined(_WIN32)
    if (HWND child = editorParent ? GetWindow(editorParent, GW_CHILD) : nullptr)
    {
        RECT c{};
        GetClientRect(child, &c);
        printf(", its window = %d x %d", (int)c.right, (int)c.bottom);
    }
#endif
    printf("\n");
}

int main(int argc, char** argv)
{
    const char* modulePath = nullptr;
    const char* renderPath = nullptr;
    int blocks = 64, noteOnBlock = 2, resetBlock = -1, pauseBlock = -1, pauseMs = 0;
    double sampleRate = 44100.0;
    bool openEditor = false;

    for (int i = 1; i < argc; ++i)
    {
        if (!strcmp(argv[i], "--render") && i + 1 < argc) renderPath = argv[++i];
        else if (!strcmp(argv[i], "--blocks") && i + 1 < argc) blocks = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sample-rate") && i + 1 < argc) sampleRate = atof(argv[++i]);
        else if (!strcmp(argv[i], "--note-on") && i + 1 < argc) noteOnBlock = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reset") && i + 1 < argc) resetBlock = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pause") && i + 1 < argc)
        {
            const char* arg = argv[++i];
            pauseBlock = atoi(arg);
            if (const char* eq = strchr(arg, '=')) pauseMs = atoi(eq + 1);
        }
        else if (!strcmp(argv[i], "--editor")) openEditor = true;
        else if (!strcmp(argv[i], "--host-sets-size")) hostSetsSize = true;
        else if (argv[i][0] == '-') { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
        else modulePath = argv[i];
    }
    if (!modulePath)
    {
        fprintf(stderr, "usage: clap_describe_probe <plugin.clap> [--sample-rate hz] [--blocks N] [--note-on N] [--reset N] [--pause N=ms] [--render f.f32] [--editor] [--host-sets-size]\n");
        return 2;
    }

#if defined(_WIN32)
    OleInitialize(nullptr); // as a DAW's main thread has
    HMODULE lib = LoadLibraryA(modulePath);
    if (!need("the plug-in binary loads", lib != nullptr)) { printf("         error %lu\n", GetLastError()); return 1; }
    auto* entry = reinterpret_cast<const clap_plugin_entry_t*>(GetProcAddress(lib, "clap_entry"));
#else
    void* lib = dlopen(modulePath, RTLD_LOCAL | RTLD_NOW);
    if (!need("the plug-in binary loads", lib != nullptr)) return 1;
    auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(lib, "clap_entry"));
#endif
    if (!need("clap_entry is exported", entry != nullptr)) return 1;
    if (!need("clap_entry->init", entry->init(modulePath))) return 1;

    auto* factory = static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    if (!need("the plugin factory is offered", factory != nullptr)) return 1;
    printf("FACTORY  plugins = %u\n", factory->get_plugin_count(factory));
    const clap_plugin_descriptor_t* desc = factory->get_plugin_descriptor(factory, 0);
    if (!need("descriptor 0 exists", desc != nullptr)) return 1;
    printf("CLASS    id = %s, name = %s, vendor = %s, version = %s\n", desc->id, desc->name, desc->vendor ? desc->vendor : "", desc->version ? desc->version : "");
    for (const char* const* f = desc->features; f && *f; ++f) printf("CLASS    feature %s\n", *f);

    const clap_plugin_t* plug = factory->create_plugin(factory, &host, desc->id);
    if (!need("create_plugin returns an instance", plug != nullptr)) return 1;
    thePlugin = plug;
    if (!need("plugin->init", plug->init(plug))) return 1;

    if (auto* params = static_cast<const clap_plugin_params_t*>(plug->get_extension(plug, CLAP_EXT_PARAMS)))
    {
        const uint32_t n = params->count(plug);
        printf("PARAMS   count = %u\n", n);
        for (uint32_t i = 0; i < n; ++i)
        {
            clap_param_info_t info{};
            double v = 0.0;
            if (params->get_info(plug, i, &info) && params->get_value(plug, info.id, &v))
                printf("PARAM    id %u \"%s\" min %g max %g default %g value %g flags 0x%x\n", info.id, info.name, info.min_value, info.max_value, info.default_value, v, (unsigned)info.flags);
        }
    }

    uint32_t inChannels = 0, outChannels = 0;
    std::vector<uint32_t> inPorts, outPorts;
    if (auto* ports = static_cast<const clap_plugin_audio_ports_t*>(plug->get_extension(plug, CLAP_EXT_AUDIO_PORTS)))
    {
        for (int isInput = 1; isInput >= 0; --isInput)
            for (uint32_t i = 0; i < ports->count(plug, isInput != 0); ++i)
            {
                clap_audio_port_info_t info{};
                if (!ports->get(plug, i, isInput != 0, &info)) continue;
                printf("BUS      audio %s %u \"%s\" channels = %u\n", isInput ? "in" : "out", i, info.name, info.channel_count);
                (isInput ? inPorts : outPorts).push_back(info.channel_count);
                (isInput ? inChannels : outChannels) += info.channel_count;
            }
    }
    bool noteIn = false;
    if (auto* notes = static_cast<const clap_plugin_note_ports_t*>(plug->get_extension(plug, CLAP_EXT_NOTE_PORTS)))
    {
        noteIn = notes->count(plug, true) > 0;
        printf("BUS      note in = %u, note out = %u\n", notes->count(plug, true), notes->count(plug, false));
    }

    /* ---- editor ----------------------------------------------------------------------------- */
    const clap_plugin_gui_t* gui = nullptr;
#if defined(_WIN32)
    if (openEditor)
    {
        gui = static_cast<const clap_plugin_gui_t*>(plug->get_extension(plug, CLAP_EXT_GUI));
        if (need("the plugin offers clap.gui", gui != nullptr)
            && need("clap.gui supports embedded win32", gui->is_api_supported(plug, CLAP_WINDOW_API_WIN32, false))
            && need("gui->create", gui->create(plug, CLAP_WINDOW_API_WIN32, false)))
        {
            uint32_t w = 0, h = 0;
            gui->get_size(plug, &w, &h);
            printf("EDITOR   size before the window = %u x %u, can resize = %s\n", w, h, gui->can_resize(plug) ? "yes" : "no");
            editorParent = CreateWindowExA(0, "STATIC", "clap_describe_probe", WS_POPUP, 0, 0, (int)w, (int)h, nullptr, nullptr, GetModuleHandle(nullptr), nullptr); // never shown
            if (hostSetsSize) gui->set_size(plug, w, h);
            clap_window_t cw{};
            cw.api = CLAP_WINDOW_API_WIN32;
            cw.win32 = editorParent;
            if (need("gui->set_parent", editorParent && gui->set_parent(plug, &cw)))
            {
                gui->show(plug);
                pumpMessages(200);
                printEditorSize(plug, gui, "attached");
            }
        }
        else
            gui = nullptr;
    }
#endif

    /* ---- audio -------------------------------------------------------------------------------- */
    const uint32_t blockSize = 512;
    if (blocks > 0)
    {
        need("activate", plug->activate(plug, sampleRate, blockSize, blockSize));
        need("start_processing", plug->start_processing(plug));

        std::vector<std::vector<float>> inStore(inChannels, std::vector<float>(blockSize)), outStore(outChannels, std::vector<float>(blockSize));
        std::vector<float*> inPtrs, outPtrs;
        for (auto& c : inStore) inPtrs.push_back(c.data());
        for (auto& c : outStore) outPtrs.push_back(c.data());
        std::vector<clap_audio_buffer_t> inBuses(inPorts.size()), outBuses(outPorts.size());
        uint32_t at = 0;
        for (size_t i = 0; i < inPorts.size(); ++i) { inBuses[i].data32 = inPtrs.data() + at; inBuses[i].channel_count = inPorts[i]; at += inPorts[i]; }
        at = 0;
        for (size_t i = 0; i < outPorts.size(); ++i) { outBuses[i].data32 = outPtrs.data() + at; outBuses[i].channel_count = outPorts[i]; at += outPorts[i]; }

        clap_input_events_t inEv{ nullptr, in_size, in_get };
        clap_output_events_t outEv{ nullptr, out_try_push };

        std::vector<float> render;
        double peak = 0.0, sumSquares = 0.0, phase = 0.0;
        int processFailures = 0;
        const int noteOffBlock = blocks / 2;
        for (int b = 0; b < blocks; ++b)
        {
            pumpMessages(b == pauseBlock ? pauseMs : 0);
            if (b == resetBlock) plug->reset(plug);

            inEvents.clear();
            if (noteIn && (b == noteOnBlock || (b == noteOffBlock && noteOffBlock > noteOnBlock)))
            {
                // MIDI 2.0 (UMP), so the velocity is the VST3 probe's 0.8 exactly
                clap_event_midi2_t e{};
                e.header.size = sizeof(e);
                e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                e.header.type = CLAP_EVENT_MIDI2;
                const uint32_t status = b == noteOnBlock ? 0x9 : 0x8;
                e.data[0] = (0x4u << 28) | (status << 20) | (60u << 8);
                e.data[1] = b == noteOnBlock ? (uint32_t)(0.8f * 65535.0f) << 16 : 0u;
                inEvents.push_back(e);
            }

            for (uint32_t i = 0; i < blockSize; ++i)
            {
                const float s = (float)(0.25 * sin(phase));
                phase += 2.0 * 3.141592653589793 * 220.0 / sampleRate;
                for (auto& ch : inStore) ch[i] = s;
            }
            for (auto& ch : outStore) memset(ch.data(), 0, blockSize * sizeof(float));

            const double beats = (double)b * blockSize / sampleRate * 2.0; // 120 bpm
            clap_event_transport_t transport{};
            transport.header.size = sizeof(transport);
            transport.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            transport.header.type = CLAP_EVENT_TRANSPORT;
            transport.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_TIME_SIGNATURE | CLAP_TRANSPORT_IS_PLAYING;
            transport.tempo = 120.0;
            transport.tsig_num = 4;
            transport.tsig_denom = 4;
            transport.song_pos_beats = (clap_beattime)llround(beats * CLAP_BEATTIME_FACTOR);
            transport.bar_start = (clap_beattime)llround(floor(beats / 4.0) * 4.0 * CLAP_BEATTIME_FACTOR);

            clap_process_t p{};
            p.steady_time = (int64_t)b * blockSize;
            p.frames_count = blockSize;
            p.transport = &transport;
            p.audio_inputs = inBuses.empty() ? nullptr : inBuses.data();
            p.audio_inputs_count = (uint32_t)inBuses.size();
            p.audio_outputs = outBuses.empty() ? nullptr : outBuses.data();
            p.audio_outputs_count = (uint32_t)outBuses.size();
            p.in_events = &inEv;
            p.out_events = &outEv;
            if (plug->process(plug, &p) == CLAP_PROCESS_ERROR) ++processFailures;

            for (uint32_t i = 0; i < blockSize; ++i)
                for (auto& ch : outStore)
                {
                    const float s = ch[i];
                    render.push_back(s);
                    peak = fmax(peak, fabs((double)s));
                    sumSquares += (double)s * (double)s;
                }
        }
        need("no block returned an error", processFailures == 0);
        const double rms = render.empty() ? 0.0 : sqrt(sumSquares / (double)render.size());
        printf("RENDER   blocks = %d of %u at %.0f Hz, input channels = %u, output channels = %u, note input = %s\n", blocks, blockSize, sampleRate, inChannels, outChannels, noteIn ? "note 60 held" : "none");
        printf("RENDER   peak = %.6f rms = %.6f events out = %d\n", peak, rms, eventsOut);
        if (renderPath)
        {
            if (FILE* f = fopen(renderPath, "wb")) { fwrite(render.data(), sizeof(float), render.size(), f); fclose(f); }
            else need("the --render path is writable", false);
        }

        plug->stop_processing(plug);
        plug->deactivate(plug);
    }

    if (gui)
    {
        pumpMessages(200);
        printEditorSize(plug, gui, "at the end");
        gui->hide(plug);
        gui->destroy(plug);
#if defined(_WIN32)
        if (editorParent) DestroyWindow(editorParent);
#endif
    }

    plug->destroy(plug);
    entry->deinit();
    printf("PROBE    %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
