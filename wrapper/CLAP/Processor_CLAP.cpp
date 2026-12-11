/*
 * ClapSawDemo is Free and Open Source released under the MIT license
 *
 * Copright (c) 2021, Paul Walker
 */

#include "Processor_CLAP.h"
#include <iostream>
#include <cmath>
#include <cstring>
#include <algorithm>

// Eject the core symbols for the plugin
#include <clap/helpers/plugin.hh>
#include <clap/helpers/plugin.hxx>
#include <clap/helpers/host-proxy.hh>
#include <clap/helpers/host-proxy.hxx>
#include "Hosting/gmpi_factory.h"   // factory::getInstance (S43(ii))
#include <iomanip>
#include <locale>

namespace gmpi { namespace hosting
{

namespace
{
// Sets a flag for a scope, restoring it on any exit (including an exception).
struct TransferScope
{
    bool& flag;
    const bool was;
    explicit TransferScope(bool& f) : flag(f), was(f) { flag = true; }
    ~TransferScope() { flag = was; }
};
}

Processor_CLAP::Processor_CLAP(const clap_plugin_descriptor* desc, gmpi::hosting::pluginInfo& pinfo, const clap_host *host)
    : clap::helpers::Plugin<clap::helpers::MisbehaviourHandler::Terminate,
                            clap::helpers::CheckingLevel::Maximal>(desc, host)
    , info(pinfo)
    , midiConverter([this](const gmpi::midi2::message_view msg, int sampleOffset)
        {
            if (plugin.MidiInputPinIdx < 0) // no MIDI input pin.
                return;
			
            gmpi::api::Event ge
            {
                {},									// next (populated later)
                sampleOffset,						// timeDelta
                gmpi::api::EventType::Midi,
                plugin.MidiInputPinIdx,				// pinIdx
                static_cast<int32_t>(msg.size()),	// size_
                {}									// data_/oversizeData_
            };

            auto dst = reinterpret_cast<uint8_t*>(&ge.data_);
            auto data = msg.begin();
            std::copy(data, data + msg.size(), dst);

            plugin.events.push(ge);
        })
{
    sysexOut_.assign(0x10000, 0);
    plugin.midiOutputSink = this;

    controller.gmpiController.init(pinfo);

    // Blobs the controller sets can't ride CLAP's parameter path; frame them straight into the ui->dsp queue, as AU3 does.
    controller.gmpiController.sendNonNativeParameterToProcessor = [this](gmpi::hosting::GmpiParameter* param)
        {
            sendParameterToProcessorQueue(param);
        };

    // A saved change the host can't see (a plug-in edit to a non-DAW parameter): ask it to mark the project modified.
    controller.gmpiController.notifyDawStateChanged = [this]()
        {
            if (!hostStateTransfer_ && _host.canUseState())
                _host.stateMarkDirty();
        };

    // Controller_CLAP's notifyDaw only feeds the DSP. A GUI edit of a DAW parameter must also reach the host, as CLAP events.
    controller.gmpiController.notifyDaw = [this](gmpi::hosting::GmpiParameter* param)
        {
            controller.pendingQueueClients.AddWaiter(param);
            reportToHost(ToHostEvent::Type::Value, static_cast<clap_id>(param->info->dawTag), param->valueReal());
        };
    controller.gmpiController.notifyDawGrab = [this](gmpi::hosting::GmpiParameter* param, bool grabbed)
        {
            reportToHost(grabbed ? ToHostEvent::Type::GestureBegin : ToHostEvent::Type::GestureEnd, static_cast<clap_id>(param->info->dawTag));
        };

    // CREATE AND INITIALISE THE PLUG-IN'S OWN CONTROLLER. TIDE BACKLOG S43(ii),
    // and it is M4's defect on a third wrapper -- this wrapper never created one
    // at all (`PluginSubtype::Controller` appeared nowhere in wrapper/CLAP).
    //
    // The chain, quoting AU3_Wrapper.mm which fixed the same thing: with no
    // initialize() the plug-in controller never publishes its "seApp" pointer
    // through parameter 0, so the editor's notifyPin(0) arrives with a ZERO byte
    // payload instead of 8, so the editor's guard on that size fails, so its
    // whole GUI is never constructed.
    //
    // Measured here before the fix: the X11 editor embedded correctly at
    // 1100x600, the frame called client->render, and the client wrote a
    // SURFACE OF ENTIRELY ZERO PIXELS -- nonzero-samples=0 over the whole
    // 1100x600. Windowing was never the problem.
    if (auto* pi = gmpi::hosting::factory::getInstance().getPluginInfo(); pi)
    {
        auto controllerUnknown = gmpi::hosting::factory::getInstance().createInstance(
            pi->id.c_str(), gmpi::api::PluginSubtype::Controller);

        if (controllerUnknown)
        {
            pluginController = controllerUnknown.as<gmpi::api::IController>();
            if (pluginController)
            {
                pluginController->initialize(
                    static_cast<gmpi::api::IControllerHost*>(&controller.gmpiController), 0);

                // Its IParameterObserver side: the holder tells it of processor-originated changes.
                controller.gmpiController.pluginController = pluginController.as<gmpi::api::IParameterObserver>().get();
            }
        }
    }

    plugin.init(info);
}

Processor_CLAP::~Processor_CLAP()
{
#if HAS_GUI
    // I *think* this is a bitwig bug that they won't call guiDestroy if destroying a plugin
    // with an open window but
    if (editor)
        guiDestroy();
#endif
}

/*
 * PARAMETER SETUP SECTION
 */
bool Processor_CLAP::isValidParamId(clap_id paramId) const noexcept
{
    return gmpi::hosting::findNativeParam(plugin.nativeParams, static_cast<int32_t>(paramId)) != nullptr;
}

bool Processor_CLAP::paramsInfo(uint32_t paramIndex, clap_param_info *clap_info) const noexcept
{
    if (paramIndex < 0 || paramIndex >= plugin.nativeParams.size())
        return false;

	const auto& param_info = *plugin.nativeParams[paramIndex]->info;

    *clap_info = {};

    /*
     * Our job is to populate the clap_param_info. We set each of our parameters as AUTOMATABLE
     * and then begin setting per-parameter features.
     */
    clap_info->flags = CLAP_PARAM_IS_AUTOMATABLE;

    /*
     * These constants activate polyphonic modulatability on a parameter. Not all the params here
     * support that
     */
   // TODO auto mod = CLAP_PARAM_IS_MODULATABLE; // | CLAP_PARAM_IS_MODULATABLE_PER_NOTE_ID | CLAP_PARAM_IS_MODULATABLE_PER_KEY;

    strncpy(clap_info->name, param_info.name.c_str(), CLAP_NAME_SIZE);
    strncpy(clap_info->module, "", CLAP_NAME_SIZE);
    clap_info->id            = param_info.dawTag;
    clap_info->min_value     = param_info.minimum;
    clap_info->max_value     = param_info.maximum;
    clap_info->default_value = gmpi::parseDouble(param_info.default_value_s.c_str());

    if (param_info.is_bypass)
        clap_info->flags |= CLAP_PARAM_IS_BYPASS;

    if ((param_info.datatype == gmpi::PinDatatype::Int32 || param_info.datatype == gmpi::PinDatatype::Int64) && !param_info.enum_entries.empty())
    {
        clap_info->flags |= CLAP_PARAM_IS_STEPPED;
        //clap_info->stepCount = (std::max)(0, static_cast<int>(p.info->enum_entries.size()) - 1);
    }

    return true;
}

bool Processor_CLAP::paramsValue(clap_id paramId, double* value) noexcept
{
    const auto p = gmpi::hosting::findNativeParam(plugin.nativeParams, static_cast<int32_t>(paramId));
    if (!p)
        return false;

    *value = p->valueReal();

    return true;
}

bool Processor_CLAP::paramsValueToText(clap_id paramId, double value, char *display,
                                    uint32_t size) noexcept
{
    const auto native = gmpi::hosting::findNativeParam(plugin.nativeParams, static_cast<int32_t>(paramId));
    if (!native)
        return false;

    const auto& param = *native;

    std::string valueString;

    // enums
    if ((param.info->datatype == gmpi::PinDatatype::Int32 || param.info->datatype == gmpi::PinDatatype::Int64) && !param.info->enum_entries.empty())
    {
        const int index = std::clamp(static_cast<int>(std::round(value)), 0, static_cast<int>(param.info->enum_entries.size()) - 1);
		valueString = param.info->enum_entries[index].name;
    }
    else
    {
        valueString = std::to_string(value);
	}

    strncpy(display, valueString.c_str(), size);
    display[size - 1] = '\0';

#if 0
    auto pid = (paramIds)paramId;
    std::string sValue{"ERROR"};
    auto n2s = [](auto n)
    {
        std::ostringstream oss;
        oss << std::setprecision(6) << n;
        return oss.str();
    };
    switch (pid)
    {
    case pmResonance:
    case pmPreFilterVCA:
        sValue = n2s(value);
        break;
    case pmAmpRelease:
    case pmAmpAttack:
        sValue = n2s(scaleTimeParamToSeconds(value)) + " s";
        break;
    case pmUnisonCount:
    {
        int vc = static_cast<int>(value);
        sValue = n2s(vc) + (vc == 1 ? " voice" : " voices");
        break;
    }
    case pmUnisonSpread:
    case pmOscDetune:
        sValue = n2s(value) + " cents";
        break;
    case pmAmpIsGate:
        sValue = value > 0.5 ? "AEG Bypassed" : "AEG On";
        break;
    case pmCutoff:
    {
        auto co = 440 * pow(2.0, (value - 69) / 12);
        sValue = n2s(co) + " Hz";
        break;
    }
    case pmFilterMode:
    {
        auto fm = (SawDemoVoice::StereoSimperSVF::Mode) static_cast<int>(value);
        switch (fm)
        {
        case SawDemoVoice::StereoSimperSVF::LP:
            sValue = "LowPass";
            break;
        case SawDemoVoice::StereoSimperSVF::BP:
            sValue = "BandPass";
            break;
        case SawDemoVoice::StereoSimperSVF::HP:
            sValue = "HighPass";
            break;
        case SawDemoVoice::StereoSimperSVF::NOTCH:
            sValue = "Notch";
            break;
        case SawDemoVoice::StereoSimperSVF::PEAK:
            sValue = "Peak";
            break;
        case SawDemoVoice::StereoSimperSVF::ALL:
            sValue = "AllPass";
            break;
        }
        break;
    }
    }

    strncpy(display, sValue.c_str(), size);
    display[size - 1] = '\0';
#endif

    return true;
}

bool Processor_CLAP::paramsTextToValue(clap_id paramId, const char *display, double *value) noexcept
{
    const auto native = gmpi::hosting::findNativeParam(plugin.nativeParams, static_cast<int32_t>(paramId));
    if (!native)
        return false;

    const auto& param = *native;

    *value = std::clamp(std::atof(display), param.info->minimum, param.info->maximum);

    // todo enums

    return true;
#if 0
    switch (paramId)
    {
    case pmResonance:
    case pmPreFilterVCA:
        *value = std::clamp(std::atof(display), 0., 1.);
        return true;
        break;
    case pmAmpRelease:
    case pmAmpAttack:
        *value = scaleSecondsToTimeParam(std::atof(display));
        return true;
        break;
    case pmUnisonCount:
    {
        *value = std::clamp(std::atoi(display), 1, 7);
        return true;
        break;
    }
    case pmUnisonSpread:
        *value = std::clamp(std::atof(display), 0., 100.);
        return true;
        break;

    case pmOscDetune:
        *value = std::clamp(std::atof(display), -200.0, 200.0);
        return true;
        break;
    case pmCutoff:
    {
        // auto co = 440 * pow(2.0, (value - 69) / 12);
        // log2(co/440) = (value - 69)/12
        // value = log2(co/440) * 12 + 69

        auto cohz = std::clamp(std::atof(display), 1.0, 25000.0);
        *value = log2(cohz / 440.0) * 12 + 69;
        return true;
        break;
    }
        // Skip these two. You get the idea
    case pmFilterMode:
    case pmAmpIsGate:
        return false;
        break;
    }
#endif
    return false;
}

bool Processor_CLAP::implementsAudioPorts() const noexcept 
{
    return countPins(info, gmpi::PinDirection::In, gmpi::PinDatatype::Audio) > 0
        || countPins(info, gmpi::PinDirection::Out, gmpi::PinDatatype::Audio) > 0;
}

// Ports as Processor_VST3's buses: stereo pairs, then one mono port for an odd pin. Audio pin k is port k/2, channel k%2.
uint32_t Processor_CLAP::audioPortsCount(bool isInput) const noexcept
{
    const auto count = countPins(info, isInput ? gmpi::PinDirection::In : gmpi::PinDirection::Out, gmpi::PinDatatype::Audio);
    return static_cast<uint32_t>((count + 1) / 2);
}

bool Processor_CLAP::audioPortsInfo(uint32_t index, bool isInput,
                                 clap_audio_port_info *ret_info) const noexcept
{
    const auto direction = isInput ? gmpi::PinDirection::In : gmpi::PinDirection::Out;
    const auto count = countPins(info, direction, gmpi::PinDatatype::Audio);

    if (index >= audioPortsCount(isInput))
        return false;

    const auto channels = (std::min)(2, count - static_cast<int>(index) * 2);

    ret_info->id = index;
    ret_info->in_place_pair = CLAP_INVALID_ID;
    auto name = getPinName(info, direction, static_cast<int>(index) * 2);
    if (name.empty())
        name = index == 0 ? "main" : "aux " + std::to_string(index);
    strncpy(ret_info->name, name.c_str(), sizeof(ret_info->name) - 1);
    ret_info->name[sizeof(ret_info->name) - 1] = 0;
    ret_info->flags = index == 0 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
    ret_info->channel_count = channels;
    ret_info->port_type = channels == 2 ? CLAP_PORT_STEREO : CLAP_PORT_MONO;
    return true;
}

bool Processor_CLAP::notePortsInfo(uint32_t index, bool isInput,
                                clap_note_port_info *ret_info) const noexcept
{
    const auto count = countPins(info, isInput ? gmpi::PinDirection::In : gmpi::PinDirection::Out, gmpi::PinDatatype::Midi);

    if (count > index)
    {
        ret_info->id = index + 1;
        ret_info->supported_dialects = CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI2;
        ret_info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI2;
        strncpy(ret_info->name, isInput ? "NoteInput" : "MIDI Out", CLAP_NAME_SIZE);
        return true;
    }
    return false;
}

bool Processor_CLAP::activate(double psampleRate, uint32_t minFrameCount,
    uint32_t pmaxFrameCount) noexcept
{
    sampleRate = psampleRate;
    maxFrameCount = pmaxFrameCount;
    silentInput_.assign(maxFrameCount, 0.0f);
    discardedOutput_.assign(maxFrameCount, 0.0f);

    plugin.start_processor(&plugin, info, maxFrameCount, sampleRate);

    // The one moment CLAP allows latency.changed(): the rebuilt plugin has just reported it.
    if (_host.canUseLatency() && plugin.getLatency() != latencyReadByHost_.load(std::memory_order_relaxed))
        _host.latencyChanged();

    return true;
}

uint32_t Processor_CLAP::latencyGet() const noexcept
{
    const auto latency = plugin.getLatency();
    latencyReadByHost_.store(latency, std::memory_order_relaxed);
    auto requested = latency;
    latencyRestartRequested_.compare_exchange_strong(requested, -1); // the host has caught up with our request.
    return static_cast<uint32_t>(latency);
}

/*
 * The process function is the heart of any CLAP. It reads inbound events,
 * generates audio if appropriate, writes outbound events, and informs the host
 * to continue operating.
 *
 * In the ClapSawDemo, our process loop has 3 basic stages
 *
 * 1. See if the UI has sent us any events on the thread-safe UI Queue (
 *    see the discussion in the clap header file for this structure), apply them
 *    to my internal state, and generate CLAP changed messages
 *
 * 2. Iterate over samples rendering the voices, and if an inbound event is coincident
 *    with a sample, process that event for note on, modulation, parameter automation, and so on
 *
 * 3. Detect any voices which have terminated in the block (their state has become 'NEWLY_OFF'),
 *    update them to 'OFF' and send a CLAP NOTE_END event to terminate any polyphonic modulators.
 */
clap_process_status Processor_CLAP::process(const clap_process *process) noexcept
{
    // If I have no outputs, do nothing
    if (process->audio_outputs_count <= 0)
        return CLAP_PROCESS_SLEEP;

    auto& plugin_ = plugin.processor;
    auto& events = plugin.events;


    /*
     * Stage 1:
     *
     * The UI can send us gesture begin/end events which translate in to a
     * `clap_event_param_gesture` or value adjustments. Handle those.
     */
//    handleEventsFromUIQueue(process->out_events);
    controller.message_que_ui_to_dsp.pollMessage(&plugin);

    {
        auto ev = process->in_events;
        auto sz = ev->size(ev);

        for (int i = 0; i < sz; ++i)
        {
            if (auto evt = ev->get(ev, i); evt)
            {
                switch (evt->type)
                {
                case CLAP_EVENT_MIDI:
                {
                    auto mevt = reinterpret_cast<const clap_event_midi*>(evt);
					const int size = gmpi::midi1::status_type::ChannelPressure == (mevt->data[0] & 0xF0) ? 2 : 3;
                    midiConverter.processMidi({ mevt->data, static_cast<size_t>(size) }, evt->time);
                }
                break;

                case CLAP_EVENT_MIDI2:
                {
                    static const int midi_message_size[16] = // in 32-bit words
                    {
                        1,
                        1,
                        1,
                        2,
                        2,
                        4,
                        1,
                        1,
                        2,
                        2,
                        2,
                        3,
                        3,
                        4,
                        4,
                        4
                    };

                    auto mevt = reinterpret_cast<const clap_event_midi2*>(evt);
                    const auto src = reinterpret_cast<const uint8_t*>(mevt->data);

                    const auto message_type = src[3] >> 4;
                    const auto message_length = midi_message_size[message_type];

                    if (message_length < 3)
                    {
                        uint8_t reversebuffer[8];

                        int bufferIndex = 0;
                        // 32-bit messages.
                        reversebuffer[bufferIndex++] = src[3];
                        reversebuffer[bufferIndex++] = src[2];
                        reversebuffer[bufferIndex++] = src[1];
                        reversebuffer[bufferIndex++] = src[0];

                        if (message_length == 2)
                        {
                            // 64-bit messages
                            reversebuffer[bufferIndex++] = src[7];
                            reversebuffer[bufferIndex++] = src[6];
                            reversebuffer[bufferIndex++] = src[5];
                            reversebuffer[bufferIndex++] = src[4];
                        }

                        midiConverter.processMidi(
                            { reversebuffer, static_cast<size_t>(message_length * 4) }
                            , static_cast<int>(evt->time)
                        );
                    }
                }
                break;

                case CLAP_EVENT_PARAM_VALUE:
                {
                    auto v = reinterpret_cast<const clap_event_param_value*>(evt);
                    applyParamValue(v, evt->time);

#if HAS_GUI
                    if (editor)
                    {
                        auto r = ToUI();
                        r.type = ToUI::PARAM_VALUE;
                        r.id = v->param_id;
                        r.value = (double)v->value;

                        toUiQ.try_enqueue(r);
                    }
#endif
                }

                default:
                    break;
                }
            }
        }
    }

    /*
     * and then update transport information for the display on our
     * shared state object
     */
    if (const auto* transport = process->transport; transport)
    {
        using gmpi::hosting::HostControls;

        // A field whose flag the host clears is left out, so the plugin keeps its last good value.
        if ((transport->flags & CLAP_TRANSPORT_HAS_TEMPO) != 0)
            plugin.setHostControlFromDaw(HostControls::TimeBpm, transport->tempo);

        if ((transport->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE) != 0)
        {
            plugin.setHostControlFromDaw(HostControls::TimeNumerator, transport->tsig_num);
            plugin.setHostControlFromDaw(HostControls::TimeDenominator, transport->tsig_denom);
        }

        if ((transport->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) != 0)
        {
            plugin.setHostControlFromDaw(HostControls::TimeQuarterNotePosition, 1.0 * transport->song_pos_beats / CLAP_BEATTIME_FACTOR);
            plugin.setHostControlFromDaw(HostControls::TimeBarStart, 1.0 * transport->bar_start / CLAP_BEATTIME_FACTOR);
        }

        plugin.setHostControlFromDaw(HostControls::TimeTransportPlaying, (transport->flags & CLAP_TRANSPORT_IS_PLAYING) != 0 ? 1.0 : 0.0);

        const bool hasBeats = (transport->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) != 0;
        if (hasBeats)
        {
            plugin.setHostControlFromDaw(HostControls::TimeCycleStart, 1.0 * transport->loop_start_beats / CLAP_BEATTIME_FACTOR);
            plugin.setHostControlFromDaw(HostControls::TimeCycleEnd, 1.0 * transport->loop_end_beats / CLAP_BEATTIME_FACTOR);
        }
        plugin.setHostControlFromDaw(HostControls::TimeCycleActive, hasBeats && (transport->flags & CLAP_TRANSPORT_IS_LOOP_ACTIVE) != 0 ? 1.0 : 0.0);
    }

    plugin.setHostControlFromDaw(gmpi::hosting::HostControls::ProcessClearTails, clearTailsCount_);

    /*
     * Stage 2: Create the AUDIO output and process events
     *
     * CLAP has a single inbound event loop where every event is time stamped with
     * a sample id. This means the process loop can easily interleave note and parameter
     * and other events with audio generation. Here we do everything completely sample accurately
     * by maintaining a pointer to the 'nextEvent' which we check at every sample.
     */
    // pass buffer pointers to plugin. A channel the host did not supply gets silence in, or is discarded out.
    {
        auto channelBuffer = [](const clap_audio_buffer* ports, uint32_t portCount, int pinIndex) -> float*
        {
            const auto port = static_cast<uint32_t>(pinIndex / 2);
            const auto channel = static_cast<uint32_t>(pinIndex % 2);
            if (!ports || port >= portCount || channel >= ports[port].channel_count || !ports[port].data32)
                return nullptr;
            return ports[port].data32[channel];
        };

        int inIdx = 0;
        int outIdx = 0;
        bool usedSilence = false;
        for (auto& pin : info.dspPins)
        {
            if (pin.datatype != gmpi::PinDatatype::Audio)
                continue;

            if (pin.direction == gmpi::PinDirection::In)
            {
                auto buffer = channelBuffer(process->audio_inputs, process->audio_inputs_count, inIdx++);
                if (!buffer)
                {
                    buffer = silentInput_.data();
                    usedSilence = true;
                }
                plugin_->setBuffer(pin.id, buffer);
            }
            else
            {
                auto buffer = channelBuffer(process->audio_outputs, process->audio_outputs_count, outIdx++);
                plugin_->setBuffer(pin.id, buffer ? buffer : discardedOutput_.data());
            }
        }

        if (usedSilence)
            std::fill(silentInput_.begin(), silentInput_.end(), 0.0f);
    }

    // GUI edits first, at time 0, ahead of any MIDI the plugin sends below.
    sendEventsToHost(process->out_events);

    // Process audio. MIDI the plugin sends arrives meanwhile via onMidiOut().
    midiOutEvents_ = process->out_events;
    midiOutFrames_ = process->frames_count;
    midiOutLastTime_ = 0;
    sysexOutUsed_ = 0;
    plugin_->process(process->frames_count, events.head());
    midiOutEvents_ = {};
    events.clear();

    // Latency changed while active: only a restart (thread-safe to request) lets activate() report it.
    if (const auto latency = plugin.getLatency(); _host.canUseLatency()
        && latency != latencyReadByHost_.load(std::memory_order_relaxed)
        && latency != latencyRestartRequested_.load(std::memory_order_relaxed))
    {
        latencyRestartRequested_.store(latency, std::memory_order_relaxed);
        _host.requestRestart();
    }

    // messages from Processor -> Editor
    plugin.pendingControllerQueueClients.ServiceWaitersIncremental(
          &controller.gmpiController.message_que_dsp_to_ui
        , process->frames_count
    );

    return CLAP_PROCESS_CONTINUE;

#if 0
    // This pointer is the sentinel to our next event which we advance once an event is processed
    const clap_event_header_t *nextEvent{nullptr};
    uint32_t nextEventIndex{0};
    if (sz != 0)
    {
        nextEvent = ev->get(ev, nextEventIndex);
    }

    for (int i = 0; i < process->frames_count; ++i)
    {
        // Do I have an event to process. Note that multiple events
        // can occur on the same sample, hence 'while' not 'if'
        while (nextEvent && nextEvent->time == i)
        {
            // handleInboundEvent is a separate function which adjusts the state based
            // on event type. We segregate it for clarity but you really should read it!
            handleInboundEvent(nextEvent);
            nextEventIndex++;
            if (nextEventIndex >= sz)
                nextEvent = nullptr;
            else
                nextEvent = ev->get(ev, nextEventIndex);
        }

        // This is a simple accumulator of output across our active voices.
        // See saw-voice.h for information on the individual voice.
        for (int ch = 0; ch < chansOut; ++ch)
        {
            out[ch][i] = 0.f;
        }
        for (auto &v : voices)
        {
            if (v.isPlaying())
            {
                v.step();
                if (chansOut >= 2)
                {
                    out[0][i] += v.L;
                    out[1][i] += v.R;
                }
                else if (chansOut == 1)
                {
                    out[0][i] += (v.L + v.R) * 0.5;
                }
            }
        }
    }

    /*
     * Stage 3 is to inform the host of our terminated voices.
     *
     * This allows hosts which support polyphonic modulation to terminate those
     * modulators, and it is also the reason we have the NEWLY_OFF state in addition
     * to the OFF state.
     *
     * Note that there are two ways to enter the terminatedVoices array. The first
     * is here through natural state transition to NEWLY_OFF and the second is in
     * handleNoteOn when we steal a voice.
     */
    for (auto &v : voices)
    {
        if (v.state == SawDemoVoice::NEWLY_OFF)
        {
            terminatedVoices.emplace_back(v.portid, v.channel, v.key, v.note_id);
            v.state = SawDemoVoice::OFF;
        }
    }

    for (const auto &[portid, channel, key, note_id] : terminatedVoices)
    {
        auto ov = process->out_events;
        auto evt = clap_event_note();
        evt.header.size = sizeof(clap_event_note);
        evt.header.type = (uint16_t)CLAP_EVENT_NOTE_END;
        evt.header.time = process->frames_count - 1;
        evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        evt.header.flags = 0;

        evt.port_index = portid;
        evt.channel = channel;
        evt.key = key;
        evt.note_id = note_id;
        evt.velocity = 0.0;

        ov->try_push(ov, &(evt.header));

#if HAS_GUI
        dataCopyForUI.updateCount++;
        dataCopyForUI.polyphony--;
#endif
    }
    terminatedVoices.clear();

    // We should have gotten all the events
    assert(!nextEvent);

    // A little optimization - if we have any active voices continue
    for (const auto &v : voices)
    {
        if (v.state != SawDemoVoice::OFF)
        {
            return CLAP_PROCESS_CONTINUE;
        }
    }

    // Otherwise we have no voices - we can return CLAP_PROCESS_SLEEP until we get the next event
    // And our host can optionally skip processing
    return CLAP_PROCESS_SLEEP;
#endif
}

// MIDI from the plugin's MIDI output pins, during process().
void Processor_CLAP::onMidiOut(int32_t port, int32_t timestamp, std::span<const uint8_t> bytes)
{
    if (!midiOutEvents_ || midiOutFrames_ == 0 || bytes.empty())
        return;

    // CLAP requires output events in time order.
    const auto time = (std::clamp)(static_cast<uint32_t>((std::max)(timestamp, 0)), midiOutLastTime_, midiOutFrames_ - 1);
    midiOutLastTime_ = time;

    const clap_event_header header{ 0, time, CLAP_CORE_EVENT_SPACE_ID, 0, 0 };

    if (gmpi::midi2::isMidi2Message(bytes))
    {
        // GMPI holds UMP as big-endian bytes, CLAP as native 32-bit words.
        clap_event_midi2 evt{ header, static_cast<uint16_t>(port), {} };
        evt.header.size = sizeof(evt);
        evt.header.type = CLAP_EVENT_MIDI2;
        for (size_t w = 0; w < (std::min)(bytes.size() / 4, std::size(evt.data)); ++w)
        {
            const auto b = bytes.data() + w * 4;
            evt.data[w] = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
        }
        midiOutEvents_->try_push(midiOutEvents_, &evt.header);
    }
    else if (bytes[0] == 0xF0)
    {
        // The event only points at the bytes, so keep a copy until the host has read it.
        if (sysexOutUsed_ + bytes.size() > sysexOut_.size())
            return;

        auto dest = sysexOut_.data() + sysexOutUsed_;
        std::copy(bytes.begin(), bytes.end(), dest);
        sysexOutUsed_ += bytes.size();

        clap_event_midi_sysex evt{ header, static_cast<uint16_t>(port), dest, static_cast<uint32_t>(bytes.size()) };
        evt.header.size = sizeof(evt);
        evt.header.type = CLAP_EVENT_MIDI_SYSEX;
        midiOutEvents_->try_push(midiOutEvents_, &evt.header);
    }
    else
    {
        clap_event_midi evt{ header, static_cast<uint16_t>(port), {} };
        evt.header.size = sizeof(evt);
        evt.header.type = CLAP_EVENT_MIDI;
        std::copy(bytes.begin(), bytes.begin() + (std::min)(bytes.size(), std::size(evt.data)), evt.data);
        midiOutEvents_->try_push(midiOutEvents_, &evt.header);
    }
}

void Processor_CLAP::handleEventsFromUIQueue(const clap_output_events_t *ov)
{
#if HAS_GUI
    bool uiAdjustedValues{false};
    ClapSawDemo::FromUI r;
    while (fromUiQ.try_dequeue(r))
    {
        switch (r.type)
        {
        case FromUI::BEGIN_EDIT:
        case FromUI::END_EDIT:
        {
            auto evt = clap_event_param_gesture();
            evt.header.size = sizeof(clap_event_param_gesture);
            evt.header.type = (r.type == FromUI::BEGIN_EDIT ? CLAP_EVENT_PARAM_GESTURE_BEGIN
                                                            : CLAP_EVENT_PARAM_GESTURE_END);
            evt.header.time = 0;
            evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            evt.header.flags = 0;
            evt.param_id = r.id;
            ov->try_push(ov, &evt.header);

            break;
        }
        case FromUI::ADJUST_VALUE:
        {
            // So set my value
            *paramToValue[r.id] = r.value;

            // But we also need to generate outbound message to the host
            auto evt = clap_event_param_value();
            evt.header.size = sizeof(clap_event_param_value);
            evt.header.type = (uint16_t)CLAP_EVENT_PARAM_VALUE;
            evt.header.time = 0; // for now
            evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            evt.header.flags = 0;
            evt.param_id = r.id;
            evt.value = r.value;

            ov->try_push(ov, &(evt.header));

            uiAdjustedValues = true;
        }
        }
    }

    // Similarly we need to push values to a UI on startup
    if (refreshUIValues && editor)
    {
        _DBGCOUT << "Pushing a refresh of UI values to the editor" << std::endl;
        refreshUIValues = false;

        for (const auto &[k, v] : paramToValue)
        {
            auto r = ToUI();
            r.type = ToUI::PARAM_VALUE;
            r.id = k;
            r.value = *v;
            toUiQ.try_enqueue(r);
        }
    }

    if (uiAdjustedValues)
        pushParamsToVoices();
#endif
}


/*
 * If the processing loop isn't running, the call to requestParamFlush from the UI will
 * result in this being called on the main thread, and generating all the appropriate
 * param updates.
 */
// A host parameter change (a plain value, under its dawTag) into the store, the DSP's next block and the editor.
void Processor_CLAP::applyParamValue(const clap_event_param_value* v, uint32_t time)
{
    const auto* p = gmpi::hosting::findNativeParam(plugin.nativeParams, static_cast<int32_t>(v->param_id));
    if (!p)
        return;
    // info, not plugin.info: that is only set once start_processor runs, and flush can arrive before the first activation.
    plugin.setParameterNormalizedFromDaw(info, time, p->info->id, p->real2Normalized(v->value), true /* send to editor */);
}

void Processor_CLAP::paramsFlush(const clap_input_events *in, const clap_output_events *out) noexcept
{
    auto sz = in->size(in);

    // This pointer is the sentinel to our next event which we advance once an event is processed
    // Host parameter changes while we're not processing: handled as process() handles them, at the start of the next block.
    // Safe either way: flush runs on the audio thread while active, and while inactive nothing is processing.
    for (auto e = 0U; e < sz; ++e)
    {
        auto evt = in->get(in, e);
        if (evt && evt->space_id == CLAP_CORE_EVENT_SPACE_ID && evt->type == CLAP_EVENT_PARAM_VALUE)
            applyParamValue(reinterpret_cast<const clap_event_param_value*>(evt), 0);
    }

    handleEventsFromUIQueue(out);
    sendEventsToHost(out);

    // We will never generate a note end event with processing active, and we have no midi
    // output, so we are done.
}

void Processor_CLAP::reportToHost(ToHostEvent::Type type, clap_id paramId, double value)
{
    const ToHostEvent e{ type, paramId, value };
    if (toHostEvents.freeSpace() < static_cast<int>(sizeof(e)))
        return; // the host isn't draining (no process() or flush()): drop rather than block the GUI

    toHostEvents.pushString(sizeof(e), reinterpret_cast<const unsigned char*>(&e));
    toHostEvents.Send();

    if (_host.canUseParams())
        _host.paramsRequestFlush(); // while inactive the host calls paramsFlush(); while active, process() sends them
}

void Processor_CLAP::sendEventsToHost(const clap_output_events_t* out)
{
    ToHostEvent e{};
    while (toHostEvents.readyBytes() >= static_cast<int>(sizeof(e)))
    {
        toHostEvents.popString(sizeof(e), &e);
        if (!out)
            continue;

        if (e.type == ToHostEvent::Type::Value)
        {
            clap_event_param_value evt{};
            evt.header.size = sizeof(evt);
            evt.header.time = 0;
            evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            evt.header.type = CLAP_EVENT_PARAM_VALUE;
            evt.header.flags = 0;
            evt.param_id = e.paramId;
            evt.note_id = -1;
            evt.port_index = -1;
            evt.channel = -1;
            evt.key = -1;
            evt.value = e.value;
            out->try_push(out, &evt.header);
        }
        else
        {
            clap_event_param_gesture evt{};
            evt.header.size = sizeof(evt);
            evt.header.time = 0;
            evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            evt.header.type = e.type == ToHostEvent::Type::GestureBegin ? CLAP_EVENT_PARAM_GESTURE_BEGIN : CLAP_EVENT_PARAM_GESTURE_END;
            evt.header.flags = 0;
            evt.param_id = e.paramId;
            out->try_push(out, &evt.header);
        }
    }
}

void Processor_CLAP::sendParameterToProcessorQueue(gmpi::hosting::GmpiParameter* param)
{
    auto& que = controller.message_que_ui_to_dsp;
    const auto messageLength = param->queryQueMessageLength(0);

    // No room while process() isn't draining: the waiting list throttles, and sends the latest value when it does.
    // Once one is waiting, later ones wait behind it, so none overtakes it.
    std::erase_if(waitingForRoom, [](const gmpi::hosting::GmpiParameter* p) { return !(p->inQue_ && p->dirty_); });
    constexpr int headerAndSlack = 1024;
    if (!waitingForRoom.empty() || messageLength + headerAndSlack > que.freeSpace())
    {
        if (std::find(waitingForRoom.begin(), waitingForRoom.end(), param) == waitingForRoom.end())
            waitingForRoom.push_back(param);
        controller.pendingQueueClients.AddWaiter(param);
        return;
    }

    gmpi::hosting::my_msg_que_output_stream strm(&que); // getQueMessage writes the whole frame
    param->getQueMessage(strm, messageLength);
    strm.Send();
}

bool Processor_CLAP::stateSave(const clap_ostream *stream) noexcept
{
    // TIDE BACKLOG E68 -- serialise the CONTROLLER's store, freshly synced,
    // never an echo of the processor's. The processor's store is only as
    // fresh as the last message the audio thread applied, and lazily-
    // maintained controller state (TIDE's document chunk) is not in it at
    // all until syncState() mints it. Same discipline as the VST3 wrapper's
    // paired-controller pull and the standalone's save -- and simpler here,
    // because this one object owns both halves: no handshake, just members.
    // Fallback to the processor's store only when no <Controller/> was
    // instantiated, where nothing can have edited anything.
    TransferScope transfer(hostStateTransfer_);
    std::string st;
    if (pluginController)
    {
        // Feedback the processor has sent and no timer has read yet (none ticks on a Linux host
        // with no editor): a save must see it, as Controller_VST3::drainProcessorFeedback.
        controller.gmpiController.message_que_dsp_to_ui.pollMessage(&controller.gmpiController);
        pluginController->syncState();
        st = controller.gmpiController.getPresetXml();
    }
    else
    {
        st = plugin.getPresetUnsafe();
    }

    auto c = st.c_str();
    auto s = st.length() + 1; // write the null terminator
    while (s > 0)
    {
        auto r = stream->write(stream, c, s);
        if (r < 0)
            return false;
        s -= r;
        c += r;
    }

    return true;
}

bool Processor_CLAP::stateLoad(const clap_istream *stream) noexcept
{
    // GROW A std::string RATHER THAN FILL A FIXED STACK BUFFER. TIDE BACKLOG
    // E60. This used to read into `char buffer[4096 * 8]` and `return false` as
    // soon as the total passed 32,511 bytes, with a comment reasoning about a
    // "700 byte string" -- true of the demo synth this wrapper was grown from,
    // and false of any plug-in whose state is a document.
    //
    // A TIDE rack is a serialised patch, so it passes 32 KB as soon as the user
    // builds anything: measured on linux 2026-08-28, the repo's own host
    // fixtures are 18,893 / 29,117 / 32,025 bytes -- the last of those within
    // 486 bytes of the old cliff -- and tests/fixtures/e53-vcv-rack-segv.xml is
    // 51,690 and was refused outright. The VST3 wrapper's setState has never had
    // a limit; it reads a length-prefixed chunk into a std::string, and this is
    // now the same shape. A user's patch must not be silently discarded because
    // it grew.
    //
    // The old bound also could not do the job it was written for: it protected
    // the stack buffer, not the process, and there is nothing to protect once
    // the buffer is gone. A host that streams unbounded garbage now costs
    // memory instead of a lost patch, which is the better failure of the two.
    std::string dat;
    static constexpr size_t chunkSize = 4096;
    char buffer[chunkSize];
    int64_t rd{0};

    while ((rd = stream->read(stream, buffer, chunkSize)) > 0)
        dat.append(buffer, static_cast<size_t>(rd));

    if (rd < 0)
        return false; // a stream error is a failed restore, not an empty one

    // stateSave writes the terminating NUL, so a state we wrote ourselves ends
    // with one. Drop it: setPresetUnsafe parses `dat` as XML, and a trailing NUL
    // inside the string is not part of the document. Anything after the first
    // NUL goes too, which is what the old `std::string(buffer)` did implicitly
    // and is preserved here deliberately rather than by accident.
    if (const auto nul = dat.find('\0'); nul != std::string::npos)
        dat.resize(nul);

    // Fail safe, as in the VST3 wrapper's setState. Doubly so here: stateLoad
    // is noexcept, so an escaping exception does not even unwind - it calls
    // std::terminate directly and takes the host with it. A preset we cannot
    // read leaves the plugin in its default state and reports failure.
    try
    {
        // TIDE BACKLOG E69 -- FEED THE CONTROLLER'S STORE TOO, and do it first.
        //
        // This wrapper used to write only the processor's store, which was
        // self-consistent while stateSave echoed that same store. #36 moved the
        // save to the CONTROLLER's store (correctly - it is the one a save must
        // read), and that turned a harmless asymmetry into total data loss: load
        // wrote one store, save read the other, and the other was never written.
        //
        // MEASURED with tests/e69_clap_state_probe.c (TideSynth), driving the
        // CLAP C ABI with no host GUI: load an 18,893-byte four-cable rack, save
        // immediately.
        //
        //   #35 (save echoes the processor)   18,933 bytes out, 4 cables
        //   #36 (save reads the controller)      85 bytes out, 0 cables -
        //                                     <Param id="1" val=""/>, empty
        //   this commit                       18,9xx bytes out, 4 cables
        //
        // No async hop explains the 85: setPresetXmlFromDaw is simply never
        // called on this path, so nothing can arrive later. TIDE's controller
        // then declines to publish (E59's refusal, which is correct - it has
        // nothing to say) and the save writes an empty document.
        //
        // The two calls are the standalone's restoreState verbatim
        // (StandaloneHost.cpp) and the VST3 controller's setComponentState
        // (Controller_VST3.cpp): the store, then the plug-in's own
        // <Controller/>, which is not one of the editors and would otherwise
        // never hear that its state had been restored. For a plug-in whose
        // state IS a parameter - TIDE builds its whole application object in
        // its controller - that second call is the entire restore.
        //
        // Order matters and matches both references: controller store first,
        // then the plug-in controller, then the DSP's copy. A failed parse
        // leaves every store untouched, which is what setPresetXmlFromDaw's
        // false return means.
        TransferScope transfer(hostStateTransfer_);
        dat = gmpi::hosting::factory::getInstance().importState(info.id.c_str(), dat);
        controller.gmpiController.setPresetXmlFromDaw(dat);
        controller.gmpiController.notifyControllerOfPreset(pluginController.get());

        // Only while inactive: no process() can be touching the processor's store then.
        if (!isActive())
            plugin.setPresetUnsafe(dat);
    }
    catch (...)
    {
        return false;
    }

    // Also queue the restore, behind anything already queued, so an older queued blob can't override it (as AU3 does).
    for (auto& [handle, param] : controller.gmpiController.patchManager.parameters)
    {
        if (gmpi::hosting::HostControls::None != param.info->hostConnect || !param.info->is_stateful)
            continue;

        sendParameterToProcessorQueue(&param);
    }

    // TIDE BACKLOG E79 -- DELIVER A RESTORE THAT ARRIVES AFTER activate().
    //
    // Everything above writes STORES and nothing above reaches a processor that
    // is already running. `setPresetXmlFromDaw` writes the controller's store,
    // `setPresetUnsafe` writes the processor's (gmpi_processor::patchManager).
    // The document reaches a LIVE DSP graph by exactly one route:
    //
    //     activate() -> plugin.start_processor() -> "initialise pins", which
    //     seeds every input pin from the parameter store, blobs included
    //     ("Seed the pin with the parameter's CURRENT bytes, not a default",
    //     GMPI Hosting/processor_holder.cpp).
    //
    // So a load that happens BEFORE activate works, and a load that happens
    // AFTER activate is dropped on the floor. The CLAP spec permits the latter:
    // `clap_plugin_state.load` is [main-thread] and carries no ordering
    // requirement relative to activate, and restoring a preset onto a running
    // plug-in is simply what a preset change IS.
    //
    // MEASURED with tests/e79_clap_headless_probe.c (TideSynth), a bare CLAP
    // host with no DAW, no window and no editor ever created, restoring the
    // repo's own 18,893-byte v1-rack fixture:
    //
    //   load then activate   `instance #1 building rack from 14136 byte
    //                        document`, peak -6.3 dBFS
    //   activate then load   `controller #1 restore of a 14136 byte document ->
    //                        imported`, then NO `building rack` line at all and
    //                        `TIDE: unprepared - writing silence`, -inf dBFS
    //
    // That second line pair is E79's REAPER 7.43 symptom verbatim, and a user
    // meets it by loading a project and pressing play without opening the
    // plug-in window.
    //
    // WHAT THIS IS NOT, because the row said otherwise and it cost a wrong fix
    // first. E79 blamed the Linux host timer -- registered in `guiSetParent`,
    // so absent with no editor -- on the reasoning that
    // `Controller_CLAP::onTimer` carries the document. It does not, on any
    // platform: `notifyDaw` is what enqueues a parameter for the processor, and
    // `gmpi_controller_holder::setPresetXmlFromDaw` never calls it. There is
    // nothing in that queue after a restore to carry. A timer whose lifetime is
    // the plug-in's rather than the editor's -- the fix the row proposed -- would
    // have changed nothing here.
    //
    // Nor is it Linux-specific. Every line above is `#ifdef`-free and shared by
    // all three platforms; Linux was only where it was met first.
    //
    // THE FIX IS CLAP'S OWN MECHANISM FOR EXACTLY THIS. `request_restart` asks
    // the host to deactivate and reactivate us, and that reactivation re-runs
    // `start_processor` -- the same route, and the only route, that already
    // works. The host performs it with no `process()` call in flight, which is
    // what makes this safe where re-seeding the pins from this thread would be
    // a data race against the audio thread.
    //
    // While active the restore reaches the processor's store only through the
    // queue above, so a restart that beats the next process() seeds the old
    // values and the queued restore replaces them in its first block. The
    // restart is still needed for a processor that reads its state only when
    // it starts.
    //
    // Guarded on isActive(): in the load-then-activate order the seeding is
    // still to come and a restart would be a pointless deactivate/reactivate
    // cycle on every project load.
    if (isActive())
        _host.requestRestart();

#if 0 // TODO
//    _DBGCOUT << dat << std::endl;

    std::vector<std::string> items;
    size_t spos{0};
    while ((spos = dat.find(';')) != std::string::npos)
    {
        auto l = dat.substr(0, spos);
        dat = dat.substr(spos + 1);
        items.push_back(l);
    }

    if (items[0] != "STREAM-VERSION-1")
    {
//        _DBGCOUT << "Invalid stream" << std::endl;
        return false;
    }
    for (auto i : items)
    {
        auto epos = i.find('=');
        if (epos == std::string::npos)
            continue; // oh well
        auto id = std::atoi(i.substr(0, epos).c_str());
        double val = 0.0;
        std::istringstream istr(i.substr(epos + 1));
        istr.imbue(std::locale("C"));
        istr >> val;

        *(paramToValue[(paramIds)id]) = val;
    }

    pushParamsToVoices();
#endif

    return true;
}

/*
 * A simple passthrough. Put it here to allow the template mechanics to see the impl.
 */
void Processor_CLAP::editorParamsFlush()
{
    if (_host.canUseParams())
        _host.paramsRequestFlush();
}

#if IS_LINUX && HAS_GUI
bool ClapSawDemo::registerTimer(uint32_t interv, clap_id *id)
{
    auto res = _host.timerSupportRegister(interv, id);
    return res;
}
bool ClapSawDemo::unregisterTimer(clap_id id) { return _host.timerSupportUnregister(id); }
bool ClapSawDemo::registerPosixFd(int fd)
{
    return _host.posixFdSupportRegister(fd, CLAP_POSIX_FD_READ | CLAP_POSIX_FD_WRITE |
                                                CLAP_POSIX_FD_ERROR);
}
bool ClapSawDemo::unregisterPosixFD(int fd) { return _host.posixFdSupportUnregister(fd); }
#endif

}} // namespace
