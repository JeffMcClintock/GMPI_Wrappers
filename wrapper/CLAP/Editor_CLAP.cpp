#ifdef _WIN32
#undef  WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#undef  NOMINMAX
#define NOMINMAX
#include "Windows.h"
#include "backends/DrawingFrameWin.h"
#endif

#include "./Factory_CLAP.h"
#include "Hosting/gmpi_factory.h"
#include "Editor_CLAP.h"

#if defined(__linux__)
// The host-proxy template bodies. Processor_CLAP.cpp includes these too, but
// implicit instantiation only emits the methods used in THAT translation unit
// -- and canUsePosixFdSupport / posixFdSupportRegister are called from here.
// Without this the module dlopens with an undefined symbol, which is how it
// first showed up. They are weak symbols, so compiling them twice is free.
#include <clap/helpers/host-proxy.hh>
#include <clap/helpers/host-proxy.hxx>

#include "helpers/CpuTextEngine.h"
#include "helpers/Timer.h"
#include "helpers/DecodeImage.h"
#include "helpers/FontProvider.h"

namespace
{
// Copied from wrapper/VST3/SEVSTGUIEditorLinux.cpp rather than shared or
// improved: that wrapper has shipped a working Linux editor for longer, and
// this project's own lesson is that copying a fiddly block verbatim beats
// rewriting it in passing. If the two ever need to diverge, that is the moment
// to lift them into gmpi_ui, not before.
//
// The CPU backend contains no font, shaping or image-decode code, so every host
// of it must supply them. One engine for the whole module: it caches rasterised
// glyphs, and several plugin windows in one DAW should share that cache.
void wireTextStack(gmpi::cpugfx::Factory& factory)
{
    static gmpi::drawing::CpuTextEngine textEngine{ gmpi::drawing::findFont };
    static bool once = [&]
    {
        textEngine.imageDecoder = gmpi::drawing::decodeImageMemory;
        return true;
    }();
    (void)once;
    factory.textEngine   = &textEngine;
    factory.imageDecoder = gmpi::drawing::decodeImageFile;
}

// Menus draw their own labels -- X11 supplies a grabbing window and nothing
// else -- so the frame needs a text format of its own. Built once per module,
// after the text engine is in place.
gmpi::drawing::api::ITextFormat* menuFont(gmpi::cpugfx::Factory& factory)
{
    static gmpi::drawing::TextFormat format = [&factory]
    {
        gmpi::drawing::Factory facade;
        *gmpi::drawing::AccessPtr::put(facade) = &factory;
        const std::string_view family{ "sans-serif" };
        return facade.createTextFormat(14.0f, std::span{ &family, 1 });
    }();
    return gmpi::drawing::AccessPtr::get(format);
}
} // anonymous namespace
#endif
#include "Processor_CLAP.h"

#if __APPLE__

// without including objective-C headers, we need to create an NSView.
// forward declare function here to return the view, using void* as return type.
void* createNativeView(void* parent, class IUnknown* paramHost, class IUnknown* client, int width, int height);
void gmpi_onCloseNativeView(void* ptr);

#endif

namespace gmpi {
namespace hosting
{

/*
 * Part one of this implementation is the plugin adapters which allow a GUI to attach.
 * These are the Processor_CLAP methods. First up: Which windowing API do we support.
 * Pretty obviously, mac supports cocoa, windows supports win32, and linux supports
 * X11.
 */
bool Processor_CLAP::guiIsApiSupported(const char* api, bool isFloating) noexcept
{
    if (isFloating)
        return false;

#if __APPLE__
    if (strcmp(api, CLAP_WINDOW_API_COCOA) == 0)
        return true;
#endif

#ifdef _WIN32
    if (strcmp(api, CLAP_WINDOW_API_WIN32) == 0)
        return true;
#endif

#if defined(__linux__)
    // BACKLOG S43(ii). Live again, and on __linux__ rather than this file's
    // IS_LINUX -- which is defined NOWHERE in the repo, so every IS_LINUX and
    // HAS_GUI block here has always compiled to nothing. The Windows and macOS
    // editors work because they are guarded by _WIN32 and __APPLE__ instead.
    // Reviving the dead macros would be a change to those platforms too; using
    // the compiler's own is what the working arms already do.
    //
    // The two host extensions are not a nicety. X11DrawingFrame runs no event
    // loop of its own by design -- the host polls connectionFd() and calls
    // processEvents(), and ticks onTimer(). Without both we cannot drive it,
    // so answering yes would be the same lie option (i) just removed.
    if (_host.canUseTimerSupport() && _host.canUsePosixFdSupport() &&
        strcmp(api, CLAP_WINDOW_API_X11) == 0)
        return true;
#endif

    return false;
}

/*
 * GUICreate gets called when the host requests the plugin create its editor with
 * a given API.
 *
 * IT NOW REFUSES AN API guiIsApiSupported() SAID NO TO, rather than assuming the
 * host asked politely (TIDE BACKLOG S43).
 *
 * The assumption was documented right here -- "we ignore the API and isFloating,
 * because we handled them above and assume our host follows the protocol that it
 * only calls us with values which are supported" -- and it was never enforced.
 * On Linux that combination is live rather than theoretical: guiIsApiSupported()
 * has no X11 arm (see above), so it answers false to EVERY api, and this function
 * then answered true and reported a 1100x600 editor. Measured on the built
 * TIDE Rack .clap: is_api_supported false for x11/wayland/win32/cocoa in both
 * floating modes, get_preferred_api declines, guiCreate true. There is genuinely
 * nothing to attach -- ldd on that binary links no X11, xcb or Wayland library at
 * all -- so a host that skipped the query was being handed an editor that cannot
 * exist, and would then pass guiSetParent a window nothing can use.
 *
 * A conformant host is unaffected: it asks first, gets the same answer it always
 * got, and never reaches this line. This only changes what a host that does NOT
 * ask is told, and "no" is the honest answer.
 *
 * The important thing from a VSTGUI perspective here is that we have to initialize
 * the VSTGUI static data structures. On Mac and Windows, this is an easy call and
 * we can use the VSTGUI::finally mechanism to clean up. On Linux there is a more
 * complicated global event loop to merge which, thanks to the way VSTGUI structures
 * their event loops, is a touch more awkward. As such the linux code is all in a different
 * cpp file for individual documentation (Please see the README for any linux disclaimers
 * and most recent status).
 */
bool Processor_CLAP::guiCreate(const char* api, bool isFloating) noexcept
{
    // One source of truth for "can we host a GUI over this api", so the two
    // entry points cannot drift apart again.
    if (!guiIsApiSupported(api, isFloating))
        return false;

    static bool everInit{ false };
    if (!everInit)
    {
#if IS_MAC
        VSTGUI::init(CFBundleGetMainBundle());
#endif
#if IS_WIN
        VSTGUI::init(GetModuleHandle(nullptr));
#endif

        // This proves unreliable
        //static auto cleanup = VSTGUI::finally(
        //    []()
        //    {
        //        //_DBGCOUT << "Exiting VSTGUI" << std::endl;
        //        //VSTGUI::exit();
        //        //_DBGCOUT << "VSTGUI Exit done" << std::endl;
        //    });

        everInit = true;
    }

    editor = new Editor_CLAP(&controller.gmpiController); // toUiQ, fromUiQ, dataCopyForUI, [this]() { editorParamsFlush(); });
    editor->requestResize = [this](uint32_t width, uint32_t height)
        {
            const auto* host = _host.host();
            const auto* hostGui = host ? static_cast<const clap_host_gui_t*>(host->get_extension(host, CLAP_EXT_GUI)) : nullptr;
            return hostGui && hostGui->request_resize(host, width, height);
        };

    return editor != nullptr;
}

/*
 * guiDestroy destroys the editor object and returns it to the
 * nullptr sentinel, to stop ::process sending events to the ui.
 */
void Processor_CLAP::guiDestroy() noexcept
{
    // We need to split this because of linux
//    editor->haltIdleTimer();

#if !IS_LINUX
    // Oh linux is still giving me lifecycle problems... get back to this
//    editor->getFrame()->close();
#endif

#if defined(__linux__)
    // UNREGISTER BEFORE CLOSING, and this ordering is not cosmetic: the host's
    // loop holds our X connection fd, and closing the display first leaves it
    // polling a descriptor the process may already have reused for something
    // else. wrapper/VST3/SEVSTGUIEditorLinux::removed() carries the same note
    // for the same reason.
    if (editor)
    {
        if (editor->hasTimer)
        {
            _host.timerSupportUnregister(editor->timerId);
            editor->hasTimer = false;
        }
        if (editor->registeredFd >= 0)
        {
            _host.posixFdSupportUnregister(editor->registeredFd);
            editor->registeredFd = -1;
        }
        editor->drawingframe.close();
    }
#endif

    if (editor)
        delete editor;
    editor = nullptr;
}

/*
 * guiSetParent is the core API for a clap HOST which has a window to
 * reparent the editor to that host managed window. It sends a
 * `const clap_window *window` data structure which contains a union of
 * platform specific window pointers.
 *
 * VSTGUI handles reparenting through `VSTGUI::CFrame::open` which consumes
 * a pointer to a native window. This makes adapting easy. Our editor object
 * owns a `CFrame` as its base window, and setParent opens it with the new
 * parent platform specific item handed to it.
 */
bool Processor_CLAP::guiSetParent(const clap_window* window) noexcept
{
#if __APPLE__
    editor->open(window->cocoa);
#endif
#if defined(__linux__)
    // window->x11 is an X11 Window (XID) widened by CLAP to uint64. Round-trip
    // it through uintptr_t rather than casting the field straight to a pointer:
    // it is an id, not an address, and on a 32-bit build the widths differ.
    editor->open(reinterpret_cast<void*>(static_cast<uintptr_t>(window->x11)));

    if (!editor->drawingframe.isOpen())
        return false;

    // Hand the frame to the host's run loop. This is the half guiIsApiSupported
    // promised the host we could do, so a failure here is worth refusing on:
    // an editor nothing pumps is a window that never paints and never responds.
    editor->registeredFd = editor->drawingframe.connectionFd();
    if (editor->registeredFd < 0 ||
        !_host.posixFdSupportRegister(editor->registeredFd, CLAP_POSIX_FD_READ))
    {
        editor->registeredFd = -1;
        return false;
    }

    // 16 ms: display rate. The timer only repaints when something actually
    // invalidated, and it also covers hosts that register our fd but poll it
    // lazily -- the same two jobs SEVSTGUIEditorLinux::onTimer documents.
    editor->hasTimer = _host.timerSupportRegister(16, &editor->timerId);
#endif
#ifdef _WIN32
    editor->open(window->win32);
#endif


    // Once we are reparented, we can set up our UI
    //editor->setupUI();

    //if (dataCopyForUI.isProcessing)
    //{
    //    // and ask the engine to refresh from the processing thread
    //    refreshUIValues = true;
    //}
    //else
    //{
    //    // Pull the parameters on the main thread
    //    for (const auto& [k, v] : paramToValue)
    //    {
    //        auto r = ToUI();
    //        r.type = ToUI::PARAM_VALUE;
    //        r.id = k;
    //        r.value = *v;
    //        toUiQ.try_enqueue(r);
    //    }
    //}
    // And we are done!
    return true;
}

/*
 * guiShow / guiHide. Without these the clap::helpers defaults answer false, so
 * the host is told the editor failed to show even though it is open and
 * drawing (TIDE BACKLOG E85, measured by a bare host).
 *
 * guiIsApiSupported() refuses floating windows, so the editor is always
 * embedded in a window the host owns, and showing or hiding it is the host's
 * job (it shows or hides its own parent). Report success whenever an editor
 * exists, as the CLAP spec expects of an embedded GUI.
 */
bool Processor_CLAP::guiShow() noexcept
{
    return editor != nullptr;
}

bool Processor_CLAP::guiHide() noexcept
{
    return editor != nullptr;
}

#ifdef _WIN32
LRESULT CALLBACK Editor_CLAPWindowProc(
    HWND hwnd,
    UINT message,
    WPARAM wParam,
    LPARAM lParam)
{
    auto drawingFrame = (gmpi::hosting::DxDrawingFrameHwnd*)(LONG_PTR)GetWindowLongPtr(hwnd, GWLP_USERDATA);
    if (drawingFrame)
    {
        return drawingFrame->WindowProc(hwnd, message, wParam, lParam);
    }

    return DefWindowProc(hwnd, message, wParam, lParam);
}
#endif

Editor_CLAP::Editor_CLAP(
    gmpi_controller_holder* pgmpiController

    /*Processor_CLAP::SynthToUI_Queue_t& i,
    Processor_CLAP::UIToSynth_Queue_t& o,
    const Processor_CLAP::DataCopyForUI& d, std::function<void()> pf)
    : inbound(i), outbound(o), synthData(d), paramRequestFlush(std::move(pf)) */)
    : gmpiController(pgmpiController)
{
    
#ifdef _WIN32
    drawingframe.setFallbackHost(static_cast<gmpi::api::IEditorHost*>(gmpiController));
#endif

#if defined(__linux__)
    wireTextStack(drawingframe.drawingFactory());
    drawingframe.setMenuFont(menuFont(drawingframe.drawingFactory()));

    // Before any setHost call: the plugin resolves IEditorHost during setHost,
    // and the frame can only forward that once it knows where to. Without it
    // the parameter pins are left null and the first knob drag dereferences one.
    drawingframe.setFallbackHost(static_cast<gmpi::api::IEditorHost*>(gmpiController));
#endif
    
    // instansiate client now, so it can be measured.
    if (auto info = gmpi::hosting::factory::getInstance().getPluginInfo(); info)
    {
        auto pluginUnknown = gmpi::hosting::factory::getInstance().createInstance(info->id.c_str(), gmpi::api::PluginSubtype::Editor);
        pluginGraphics_GMPI = pluginUnknown.as<gmpi::api::IDrawingClient>();
        pluginParameters_GMPI = pluginUnknown.as<gmpi::api::IEditor>();
    }
    
#ifdef _WIN32
    if (pluginParameters_GMPI)
    {
        pluginParameters_GMPI->setHost(static_cast<gmpi::api::IDrawingHost*>(&drawingframe));
    }
    drawingframe.onInvalidateMeasure = [this] { clientWantsResize(); };
#endif

#if defined(__linux__)
    if (pluginParameters_GMPI)
    {
        pluginParameters_GMPI->setHost(static_cast<gmpi::api::IDrawingHost*>(&drawingframe));
    }
#endif
    
#if __APPLE__
#endif
}

Editor_CLAP::~Editor_CLAP()
{
	if (pluginParameters_GMPI)
		gmpiController->unRegisterGui(pluginParameters_GMPI.get());
    
#if __APPLE__
    gmpi_onCloseNativeView(nsView);
#endif
}

void Editor_CLAP::getSize(uint32_t& width, uint32_t& height)
{
    
#ifdef _WIN32
    // DPI of system. only a GUESS at this point of DPI we will be using. (until we know DAW window handle).
    if (!hasParent)
    {
        HDC hdc = ::GetDC(NULL);
        Dpi = GetDeviceCaps(hdc, LOGPIXELSX) / 96.f;
        ::ReleaseDC(NULL, hdc);
    }
#endif
    
    if (pluginGraphics_GMPI)
    {
        constexpr float defaultSize = 100.0f;

        gmpi::drawing::Size minimumSize{ 0.f, 0.f };
        gmpi::drawing::Size maximumSize{ 0.f, 0.f };
        gmpi::drawing::Size availableSizeMin{ 0.f, 0.f };
        gmpi::drawing::Size availableSizeMax{ 99999.f, 99999.f };

        pluginGraphics_GMPI->measure(&availableSizeMin, &minimumSize);
        pluginGraphics_GMPI->measure(&availableSizeMax, &maximumSize);

        gmpi::drawing::Size finalSize{ defaultSize, defaultSize };

		finalSize.width = std::clamp(finalSize.width, minimumSize.width, maximumSize.width);
		finalSize.height = std::clamp(finalSize.height, minimumSize.height, maximumSize.height);

        finalSize.width = (std::max)(1.0f, finalSize.width);
        finalSize.height = (std::max)(1.0f, finalSize.height);

        width = static_cast<uint32_t>(Dpi * finalSize.width);
        height = static_cast<uint32_t>(Dpi * finalSize.height);
    }
    else
    {
        width = 32;
        height = 32;
    }

#if 0


    if (!drawingClient)
    {
        width = 0;
        height = 0;
        return;
    }

    gmpi::drawing::Size desiredSize{ 100.f, 100.f };
    gmpi::drawing::Size availableSize{ 99999.f, 99999.f };
    drawingClient->measure(&availableSize, &desiredSize);

    // DPI of system. only a GUESS at this point of DPI we will be using. (until we know DAW window handle).
    {
        HDC hdc = ::GetDC(NULL);
        Dpi = GetDeviceCaps(hdc, LOGPIXELSX) / 96.f;
        ::ReleaseDC(NULL, hdc);
    }

    width = static_cast<uint32_t>(Dpi * desiredSize.width);
    height = static_cast<uint32_t>(Dpi * desiredSize.height);
#endif
}

#ifdef _WIN32
// IDrawingHost::invalidateMeasure from the client: it wants another size, e.g. the user changed its UI scale.
void Editor_CLAP::clientWantsResize()
{
    uint32_t w{}, h{};
    getSize(w, h);
    if (w == width && h == height)
        return;

    // Until the window is open the host has yet to ask what size it is to be.
    if (isOpen && requestResize && requestResize(w, h))
        setSize(w, h); // a host that agrees need not call set_size
}
#endif

void Editor_CLAP::setSize(uint32_t pwidth, uint32_t pheight)
{
    width = pwidth;
    height = pheight;
    sizeSetByHost = true;   // see the note on the flag (S43(ii))

    gmpi::drawing::Rect r{ 0.f, 0.f, width / Dpi, height / Dpi };

    if (pluginGraphics_GMPI)
        pluginGraphics_GMPI->arrange(&r);

#ifdef _WIN32
    if (isOpen)
        drawingframe.reSize(0, 0, static_cast<int>(width), static_cast<int>(height));
#endif
}

void Editor_CLAP::open(void* parentWindow)
{
#if 0 // TODO
    clientInvalidated = [this]()
        {
            detachAndRecreate();

            auto info = gmpi::hosting::factory::getInstance().getPluginInfo();

            if (!info)
                return;

            auto pluginUnknown = gmpi::hosting::factory::getInstance().createInstance(info->id.c_str(), gmpi::api::PluginSubtype::Editor);

            if (!pluginUnknown)
                return;

            auto editor = pluginUnknown.as<gmpi::api::IEditor>();

            if (!editor)
                return;

            attachClient(editor.get());

            gmpi::drawing::Rect r{ 0.f, 0.f, width / Dpi, height / Dpi };
            drawingClient->arrange(&r);
        };
#endif

#ifdef _WIN32

    // now that we know which monitor we're on, update Dpi.
    Dpi = GetDpiForWindow((HWND)parentWindow) / 96.f;
    hasParent = true;

    // A host that accepts get_size()'s answer need not call set_size: measure again, at this window's DPI.
    if (!sizeSetByHost)
        getSize(width, height);

    if (pluginGraphics_GMPI)
    {
        drawingframe.attachClient(pluginGraphics_GMPI.get());

        const gmpi::drawing::SizeL overrideSize{ static_cast<int32_t>(width), static_cast<int32_t>(height) };
        drawingframe.open(parentWindow, &overrideSize);

        //        controller->gmpiController.initUi(&helper);
    }

    if (pluginParameters_GMPI)
    {
        pluginParameters_GMPI->initialize();
    }
    isOpen = true;
#endif
    
#if defined(__linux__)
    // A host that accepts get_size()'s answer never calls set_size, so
    // width/height are still the {100} defaults here. getSize() MEASURES
    // the client but only returns the answer -- it does not store it -- so
    // ask it again and keep what it says. Measured symptom without this:
    // a 100x100 child embedded in an 1100x600 parent.
    if (!sizeSetByHost)
        getSize(width, height);

    // Mirrors SEVSTGUIEditorLinux::attached(). Order matters: attachClient
    // before open(), because open() measures and paints immediately.
    if (pluginGraphics_GMPI)
    {
        drawingframe.attachClient(pluginGraphics_GMPI.get());

        // CLAP sizes the X11 window in physical pixels, as VST3 does on Linux,
        // so the view size goes straight through with no DPI conversion.
        if (!drawingframe.open(reinterpret_cast<uintptr_t>(parentWindow),
                               static_cast<int>(width), static_cast<int>(height)))
            return;

        // LAY THE CLIENT OUT. Only Editor_CLAP::setSize did this, and a host
        // that accepts get_size()'s answer never calls set_size -- so without
        // this the client has no arranged rect and draws nothing at all.
        // Measured symptom: a correctly sized, IsViewable 1100x600 child
        // window containing one colour, 0x000000.
        const gmpi::drawing::Rect r{ 0.f, 0.f, width / Dpi, height / Dpi };
        pluginGraphics_GMPI->arrange(&r);
    }

    if (pluginParameters_GMPI)
        pluginParameters_GMPI->initialize();
#endif

#if __APPLE__
    nsView = createNativeView(
          parentWindow
          , (class IUnknown*) static_cast<gmpi::api::IEditorHost*>(gmpiController)
          , (class IUnknown*) pluginParameters_GMPI.get()
          , width, height
          );
#endif
    
    if (pluginParameters_GMPI)
    {
        gmpiController->initUi(pluginParameters_GMPI.get());
    }

#if  0 // def _WIN32
    // while constructing editor, JUCE main window is a small fixed size, so no point querying it. easier to just pass in required size.
    RECT r{ 0, 0, width, height };

    auto dllhandle = (HINSTANCE) gmpi::hosting::tempSharedD2DBase::getDllHandle();
    const auto windowClass = gmpi::hosting::RegisterWindowsClass(dllhandle, Editor_CLAPWindowProc);
    myhwnd = gmpi::hosting::CreateHostingWindow(dllhandle, windowClass, (HWND)parentWindow, r, (LONG_PTR)static_cast<gmpi::hosting::DxDrawingFrameBase*>(this));

    if (!myhwnd)
        return;

    CreateSwapPanel(DrawingFactory.getD2dFactory());

    initTooltip();

//    clientInvalidated();
    if (drawingClient)
    {
        attachClient(drawingClient.get());

        const auto scale = 1.0 / getRasterizationScale();

        sizeClientDips(
            static_cast<float>(width) * scale,
            static_cast<float>(height) * scale);

        //gmpi::drawing::Rect r{ 0.f, 0.f, width / Dpi, height / Dpi };
        //drawingClient->arrange(&r);
    }
#endif
}


/*
 * guiSetScale is the core API that allows the Host to set the absolute GUI
 * scaling factor, and override any OS info. This is important to allow the UI
 * to correctly reflect what has been specified by the Host and not have to
 * work out the users intentions through some sort of magic.
 *
 * Obviously, the value will depend on how the host chooses to implement it.
 * The value is normalised, with 1.0 representing 100% scaling.
 */
bool Processor_CLAP::guiSetScale(double scale) noexcept
{
    assert(editor);
 //   _DBGCOUT << _D(scale) << std::endl;
//    editor->setUIScale(scale);
    return true;
}

/*
 * Sizing is described in the gui extension, but this implementation
 * means that if the host drags to resize, we accept its size and resize our frame
 */
bool Processor_CLAP::guiSetSize(uint32_t width, uint32_t height) noexcept
{
    assert(editor);
 //   _DBGCOUT << _D(width) << _D(height) << std::endl;
    //editor->getFrame()->setSize(width, height);
    //editor->resize();
    //editor->getFrame()->invalid();

    editor->setSize(width, height);
    return true;
}

/*
 * Returns the size of the UI window, presumable so a host can better layout plugin UIs
 * if grouped together.
 */
bool Processor_CLAP::guiGetSize(uint32_t* width, uint32_t* height) noexcept
{
    assert(editor);
	editor->getSize(*width, *height);
    //*width = editor->applyUIScale(GUI_DEFAULT_W);
    //*height = editor->applyUIScale(GUI_DEFAULT_H);
    return true;
}

bool Processor_CLAP::guiAdjustSize(uint32_t* width, uint32_t* height) noexcept
{
    assert(editor);
    // If I wanted to I could apply a constraint here, but I choose not to.
    return true;
}


#if 0
// Create and add our UI objects with a callback tag. Completely standard VSTGUI
void Editor_CLAP::setupUI()
{
    auto scaleFont = [this](VSTGUI::CFontRef font)
        {
            auto res = VSTGUI::makeOwned<VSTGUI::CFontDesc>(*font);
            res->setSize(res->getSize() * uiScale);
            res->remember();
            return res;
        };
    knF = scaleFont(VSTGUI::kNormalFont);
    knFVeryBig = scaleFont(VSTGUI::kNormalFontVeryBig);
    knFSmall = scaleFont(VSTGUI::kNormalFontSmall);
    knFSmaller = scaleFont(VSTGUI::kNormalFontSmaller);

    // Resize as we should now have our scale
    frame->setSize(applyUIScale(Processor_CLAP::GUI_DEFAULT_W),
        applyUIScale(Processor_CLAP::GUI_DEFAULT_H));
    frame->invalid();

    backgroundRender = new ClapSawDemoBackground(
        VSTGUI::CRect(0, 0, getFrame()->getWidth(), getFrame()->getHeight()));
    backgroundRender->uiScale = uiScale;
    frame->addView(backgroundRender);

    auto l = new VSTGUI::CTextLabel(VSTGUI::CRect(0, 0, getFrame()->getWidth(), applyUIScale(25)),
        "Clap Saw Synth Demo");
    l->setTransparency(true);
    l->setFont(knFVeryBig);
    l->setHoriAlign(VSTGUI::CHoriTxtAlign::kCenterText);
    topLabel = l;
    frame->addView(topLabel);

    l = new VSTGUI::CTextLabel(
        VSTGUI::CRect(VSTGUI::CPoint(0, applyUIScale(40)),
            VSTGUI::CPoint(getFrame()->getWidth(), applyUIScale(20))),
        "poly=0");
    l->setTransparency(true);
    l->setFont(knFSmall);
    l->setHoriAlign(VSTGUI::CHoriTxtAlign::kCenterText);
    statusLabel = l;
    frame->addView(statusLabel);

    l = new VSTGUI::CTextLabel(
        VSTGUI::CRect(VSTGUI::CPoint(0, applyUIScale(27)),
            VSTGUI::CPoint(getFrame()->getWidth(), applyUIScale(20))),
        "transport=0");
    l->setTransparency(true);
    l->setFont(knFSmall);
    l->setHoriAlign(VSTGUI::CHoriTxtAlign::kCenterText);
    transportLabel = l;
    frame->addView(transportLabel);

    l = new VSTGUI::CTextLabel(
        VSTGUI::CRect(VSTGUI::CPoint(0, getFrame()->getHeight() - applyUIScale(40)),
            VSTGUI::CPoint(getFrame()->getWidth(), applyUIScale(20))),
        "https://github.com/surge-synthesizer/clap-saw-demo");
    l->setTransparency(true);
    l->setFont(knFSmall);
    l->setHoriAlign(VSTGUI::CHoriTxtAlign::kCenterText);
    repoLabel = l;
    frame->addView(repoLabel);

    auto sl = std::string("MIT License; CLAP v.") + std::to_string(CLAP_VERSION_MAJOR) + "." +
        std::to_string(CLAP_VERSION_MINOR) + "." + std::to_string(CLAP_VERSION_REVISION) +
        "; Built: " + __DATE__ + " @ " + __TIME__;
    l = new VSTGUI::CTextLabel(
        VSTGUI::CRect(VSTGUI::CPoint(0, getFrame()->getHeight() - applyUIScale(20)),
            VSTGUI::CPoint(getFrame()->getWidth(), applyUIScale(20))),
        sl.c_str());
    l->setTransparency(true);
    l->setFont(knFSmaller);
    l->setHoriAlign(VSTGUI::CHoriTxtAlign::kCenterText);
    bottomLabel = l;
    frame->addView(bottomLabel);

    auto mkSliderWithLabel = [this](int x, int y, int tag, const std::string& label)
        {
            auto q =
                new VSTGUI::CSlider(VSTGUI::CRect(VSTGUI::CPoint(applyUIScale(x), applyUIScale(y)),
                    VSTGUI::CPoint(applyUIScale(25), applyUIScale(150))),
                    this, tag, 0, applyUIScale(150), nullptr, nullptr);
            q->setMin(0);
            q->setMax(1);
            q->setDrawStyle(VSTGUI::CSlider::kDrawFrame | VSTGUI::CSlider::kDrawValue |
                VSTGUI::CSlider::kDrawBack);
            q->setStyle(VSTGUI::CSlider::kVertical | VSTGUI::CSlider::kBottom);
            frame->addView(q);

            auto l = new VSTGUI::CTextLabel(VSTGUI::CRect(
                VSTGUI::CPoint(applyUIScale(x) - applyUIScale(10), applyUIScale(y) + applyUIScale(155)),
                VSTGUI::CPoint(applyUIScale(45), applyUIScale(15))));
            l->setText(label.c_str());
            l->setFont(knF);

            frame->addView(l);
            return q;
        };

    auto oscRow = 70, aegRow = 70 + 150 + 80, endRow = 160;
    oscUnison = mkSliderWithLabel(10, oscRow, tags::unict, "Uni Ct");
    paramIdToCControl[Processor_CLAP::pmUnisonCount] = oscUnison;

    oscSpread = mkSliderWithLabel(70, oscRow, tags::unisp, "Spread");
    paramIdToCControl[Processor_CLAP::pmUnisonSpread] = oscSpread;

    oscDetune = mkSliderWithLabel(130, oscRow, tags::oscdetune, "Detune");
    oscDetune->setMin(-1);
    oscDetune->setDrawStyle(oscDetune->getDrawStyle() | VSTGUI::CSlider::kDrawValueFromCenter |
        VSTGUI::CSlider::kDrawInverted);
    paramIdToCControl[Processor_CLAP::pmOscDetune] = oscDetune;

    ampAttack = mkSliderWithLabel(10, aegRow, tags::env_a, "Attack");
    paramIdToCControl[Processor_CLAP::pmAmpAttack] = ampAttack;

    ampRelease = mkSliderWithLabel(70, aegRow, tags::env_r, "Release");
    paramIdToCControl[Processor_CLAP::pmAmpRelease] = ampRelease;

    preFilterVCA = mkSliderWithLabel(210, endRow, tags::vca, "VCA");
    paramIdToCControl[Processor_CLAP::pmPreFilterVCA] = preFilterVCA;

    filtCutoff = mkSliderWithLabel(290, endRow, tags::cutoff, "Cutoff");
    paramIdToCControl[Processor_CLAP::pmCutoff] = filtCutoff;

    filtRes = mkSliderWithLabel(350, endRow, tags::resonance, "Res");
    paramIdToCControl[Processor_CLAP::pmResonance] = filtRes;

    idleTimer = new VSTGUI::CVSTGUITimer([this](VSTGUI::CVSTGUITimer*) { this->idle(); }, 33);
    idleTimer->remember();
}

Editor_CLAP::~Editor_CLAP()
{
    _DBGMARK;
    frame->forget();
    frame = nullptr;
}

void Editor_CLAP::haltIdleTimer()
{
    if (idleTimer)
    {
        _DBGCOUT << "Stopping idle timer" << std::endl;
        idleTimer->stop();
        idleTimer->forget();
        idleTimer = nullptr;
    }
    else
    {
        _DBGCOUT << "No Idle Timer present; haltIdleTimer doing nothing" << std::endl;
    }
}
// We add this resize method and call it from setSize to scale the background and recenter labels
void Editor_CLAP::resize()
{
    /*
     * guiSetSize can be called before guiSetParent and guiSetParent is where we
     * create our sub-components. So be defensive here.
     */
    if (!backgroundRender)
        return;

    auto w = getFrame()->getWidth();
    auto h = getFrame()->getHeight();
    backgroundRender->setViewSize(VSTGUI::CRect(0, 0, w, h));
    backgroundRender->invalid();

    topLabel->setViewSize(VSTGUI::CRect(0, 0, w, applyUIScale(25)));
    topLabel->invalid();

    statusLabel->setViewSize(
        VSTGUI::CRect(VSTGUI::CPoint(0, applyUIScale(40)), VSTGUI::CPoint(w, applyUIScale(20))));
    statusLabel->invalid();

    transportLabel->setViewSize(
        VSTGUI::CRect(VSTGUI::CPoint(0, applyUIScale(27)), VSTGUI::CPoint(w, applyUIScale(20))));
    transportLabel->invalid();

    repoLabel->setViewSize(VSTGUI::CRect(VSTGUI::CPoint(0, h - applyUIScale(40)),
        VSTGUI::CPoint(w, applyUIScale(20))));
    repoLabel->invalid();
    bottomLabel->setViewSize(VSTGUI::CRect(VSTGUI::CPoint(0, h - applyUIScale(20)),
        VSTGUI::CPoint(w, applyUIScale(20))));
    bottomLabel->invalid();
}

/*
 * A tiny little utility mapping between our VSTGUI control tags and
 * our synth parameters. These *could* be the same but having them different
 * makes sure I don't assume they are the same.
 */
uint32_t Editor_CLAP::paramIdFromTag(int32_t tag)
{
    switch ((Editor_CLAP::tags)tag)
    {
    case tags::env_r:
        return Processor_CLAP::pmAmpRelease;
    case tags::unict:
        return Processor_CLAP::pmUnisonCount;
    case tags::unisp:
        return Processor_CLAP::pmUnisonSpread;
    case tags::env_a:
        return Processor_CLAP::pmAmpAttack;
    case tags::vca:
        return Processor_CLAP::pmPreFilterVCA;
    case tags::cutoff:
        return Processor_CLAP::pmCutoff;
    case tags::resonance:
        return Processor_CLAP::pmResonance;
    case tags::oscdetune:
        return Processor_CLAP::pmOscDetune;
    }
    assert(false);
    return 0;
}

/*
 * The primary thing valueChanged needs to do is
 *
 * 1; Scale our VSTGUI 0..1 or -1..1 values to the right scale and
 * 2: Send an outbound queue event to the lock free ui -> engine queue with
 *    the info.
 */
void Editor_CLAP::valueChanged(VSTGUI::CControl* c)
{
    auto t = (tags)c->getTag();
    auto q = Processor_CLAP::FromUI();
    q.id = paramIdFromTag(t);
    q.type = Processor_CLAP::FromUI::MType::ADJUST_VALUE;
    auto send = true;
    switch (t)
    {
        // 0..1
    case tags::resonance:
    case tags::vca:
    case tags::env_a:
    case tags::env_r:
    {
        q.value = c->getValue();
        break;
    }
    case tags::unisp:
    {
        q.value = c->getValue() * 100.0;
        break;
    }
    case tags::oscdetune:
    {
        q.value = c->getValue() * 200.0;
        break;
    }
    case tags::unict:
    {
        q.value = c->getValue() * SawDemoVoice::max_uni;
        break;
    }
    case tags::cutoff:
    {
        q.value = c->getValue() * 126 + 1;
    }
    }
    if (send)
    {
        outbound.try_enqueue(q);
        paramRequestFlush();
    }
}

/*
 * Similarly, beginEdit / endEdit need to map the gui tag to a param id and then
 * enqueue an outbound event.
 */
void Editor_CLAP::beginEdit(int32_t tag)
{
    auto q = Processor_CLAP::FromUI();
    q.id = paramIdFromTag(tag);
    q.type = Processor_CLAP::FromUI::MType::BEGIN_EDIT;
    outbound.try_enqueue(q);
    paramRequestFlush();
}
void Editor_CLAP::endEdit(int32_t tag)
{
    auto q = Processor_CLAP::FromUI();
    q.id = paramIdFromTag(tag);
    q.type = Processor_CLAP::FromUI::MType::END_EDIT;
    outbound.try_enqueue(q);
    paramRequestFlush();
}

/*
 * The ::idle method polls the inbound queue and value-based data structure,
 * responds by rescaling values and setting them on UI elements, and then invalidates
 * the appropriate UI control.
 */
void Editor_CLAP::idle()
{
    Processor_CLAP::ToUI r;
    while (inbound.try_dequeue(r))
    {
        if (r.type == Processor_CLAP::ToUI::MType::PARAM_VALUE)
        {
            auto q = paramIdToCControl.find(r.id);

            if (q != paramIdToCControl.end())
            {
                auto cc = q->second;
                auto val = r.value;

                switch (r.id)
                {
                case Processor_CLAP::pmUnisonSpread:
                    val = val / 100.0;
                    break;
                case Processor_CLAP::pmOscDetune:
                    val = val / 200.0;
                    break;
                case Processor_CLAP::pmUnisonCount:
                    val = val / SawDemoVoice::max_uni;
                    break;
                case Processor_CLAP::pmCutoff:
                    val = (val - 1) / 126.0;
                    break;

                default:
                    break;
                }
                cc->setValue(val);
                cc->invalid();
            }
        }
    }

    if (synthData.updateCount != lastDataUpdate)
    {
        lastDataUpdate = synthData.updateCount;

        auto sl = std::string("poly=") + std::to_string(synthData.polyphony);
        statusLabel->setText(sl.c_str());
        statusLabel->invalid();
        backgroundRender->polyCount = synthData.polyphony;
        backgroundRender->isProcessing = synthData.isProcessing;
        backgroundRender->invalid();
    }

    std::ostringstream oss;
    oss << "tempo=" << synthData.tempo << " ts=" << synthData.tsNum << "/" << synthData.tsDen
        << " songpos=" << std::setprecision(8) << synthData.songpos;
    transportLabel->setText(oss.str().c_str());
    transportLabel->invalid();
}
void Editor_CLAP::setUIScale(double scale)
{
    if (scale > 0)
    {
        uiScale = scale;
    }
}

// Small irrelevant detail of how we draw the background
void ClapSawDemoBackground::draw(VSTGUI::CDrawContext* dc)
{
    auto sc = [this](double i) { return double(i * uiScale); };

    auto r = VSTGUI::CRect(0, 0, getWidth(), getHeight());
    dc->setFillColor(VSTGUI::CColor(0x20, 0x20, 0x50));
    dc->drawRect(r, VSTGUI::kDrawFilled);

    auto t = VSTGUI::CRect(0, 0, getWidth(), sc(60));
    dc->setFillColor(VSTGUI::CColor(0x40, 0x40, 0x90));
    dc->drawRect(t, VSTGUI::kDrawFilled);

    auto b =
        VSTGUI::CRect(VSTGUI::CPoint(0, getHeight() - sc(40)), VSTGUI::CPoint(getWidth(), sc(40)));
    dc->setFillColor(VSTGUI::CColor(0x40, 0x40, 0x90));
    dc->drawRect(b, VSTGUI::kDrawFilled);

    if (polyCount == 0)
    {
        dc->setFrameColor(VSTGUI::CColor(0x80, 0x80, 0xA0));
        dc->setLineWidth(sc(1));
    }
    else
    {
        auto add = std::clamp(polyCount * 5, 0, 0x40);
        dc->setFrameColor(VSTGUI::CColor(0xAF + add, 0xAF + add, 0xAF + add));
        dc->setLineWidth(sc(2 + polyCount / 5.0));
    }

    dc->drawLine(VSTGUI::CPoint(sc(160), sc(90)), VSTGUI::CPoint(sc(222), sc(90)));
    dc->drawLine(VSTGUI::CPoint(sc(222), sc(90)), VSTGUI::CPoint(sc(222), sc(150)));
    dc->drawLine(VSTGUI::CPoint(sc(100), sc(400)), VSTGUI::CPoint(sc(222), sc(400)));
    dc->drawLine(VSTGUI::CPoint(sc(222), sc(400)), VSTGUI::CPoint(sc(222), sc(340)));
    dc->drawLine(VSTGUI::CPoint(sc(240), sc(235)), VSTGUI::CPoint(sc(285), sc(235)));

    if (isProcessing)
    {
        dc->setFillColor(VSTGUI::CColor(0x60, 0xA0, 0x60));
        dc->setFrameColor(VSTGUI::CColor(0xAF, 0xFF, 0xAF));
    }
    else
    {
        dc->setFillColor(VSTGUI::CColor(0xA0, 0x60, 0x60));
        dc->setFrameColor(VSTGUI::CColor(0xFF, 0xAF, 0xAF));
    }
    dc->setLineWidth(sc(1));
    dc->drawEllipse(VSTGUI::CRect(VSTGUI::CPoint(sc(10), sc(10)), VSTGUI::CPoint(sc(15), sc(15))),
        VSTGUI::kDrawFilledAndStroked);
}
#endif

#if defined(__linux__)
// The host's two callbacks, and between them they are the whole event loop
// X11DrawingFrame is designed around -- it deliberately runs none of its own.
void Processor_CLAP::onPosixFd(int /*fd*/, clap_posix_fd_flags_t /*flags*/) noexcept
{
    if (editor && editor->drawingframe.isOpen())
        editor->drawingframe.processEvents();
}

void Processor_CLAP::onTimer(clap_id /*timerId*/) noexcept
{
    // TIDE BACKLOG E78, the CLAP twin of E74 -- and this runs BEFORE the early
    // return below on purpose; see the last paragraph.
    //
    // gmpi::TimerManager has a native timer source on Windows (SetTimer) and
    // macOS (CFRunLoopTimer) and NONE on Linux (gmpi_ui/helpers/Timer.cpp), so
    // there it must be pumped from a UI-thread loop. The standalone pumps it
    // from its own loop; a plug-in has no loop of its own, and this timer is
    // the only UI-thread tick the host gives us. So no gmpi::TimerClient in
    // the process ever ran.
    //
    // Controller_CLAP is one, and it is the ONLY caller of BOTH directions of
    // the parameter channel: message_que_dsp_to_ui.pollMessage() and
    // pendingQueueClients.ServiceWaitersIncremental(&message_que_ui_to_dsp).
    //
    // Before the editor check, unlike the two drawingframe calls below: the
    // timer client served here is the CONTROLLER's, and it has no relationship
    // to whether a window happens to be open. The host only runs this timer
    // while the GUI extension is active, so this does not resurrect a tick
    // that would otherwise be absent -- it just refuses to tie the parameter
    // channel to drawingframe state that does not govern it.
    //
    // The no-argument pump() measures its own elapsed time, so several open
    // editors pumping the one process-wide manager cannot make it run fast.
    gmpi::TimerManager::instance()->pump();

    if (!editor || !editor->drawingframe.isOpen())
        return;

    // Two jobs, as on VST3: processEvents() because some hosts register the fd
    // and then poll it lazily, and onTimer() to flush invalidations that came
    // from automation rather than from input.
    editor->drawingframe.processEvents();
    editor->drawingframe.onTimer();
}
#endif

}
}
