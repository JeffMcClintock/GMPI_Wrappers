#pragma once

#include "pluginterfaces/gui/iplugview.h"
#include "base/source/fobject.h"
#include "backends/DrawingFrameWin.h"
#include "GmpiSdkCommon.h"
#include "GmpiApiEditor.h"
#include "VST3EditorBase.h"

namespace wrapper
{

#if 0
namespace Steinberg
{
namespace Vst
{
	class VST3Controller;
}
}

class ParameterHelper : public gmpi::api::IParameterObserver, public gmpi::api::IEditorHost
{
	class SEVSTGUIEditorWin* editor_ = {};

public:
	ParameterHelper(class SEVSTGUIEditorWin* editor);

	//---IParameterObserver------
	gmpi::ReturnCode setParameter(int32_t parameterHandle, gmpi::Field fieldId, int32_t voice, int32_t size, const uint8_t* data) override;

	//---IEditorHost------
	gmpi::ReturnCode setPin(int32_t pinId, int32_t voice, int32_t size, const uint8_t* data) override;
	int32_t getHandle() override;

	gmpi::ReturnCode queryInterface(const gmpi::api::Guid* iid, void** returnInterface) override;
	GMPI_REFCOUNT;
};
#endif

// The drawing frame, passing on its client's wish for another size.
struct EditorFrame : gmpi::hosting::DrawingFrame
{
	std::function<void()> onInvalidateMeasure;
	void invalidateMeasure() override { if (onInvalidateMeasure) onInvalidateMeasure(); }
};

class SEVSTGUIEditorWin : public VST3EditorBase
{
	EditorFrame drawingframe;
	float Dpi{ 1.0f };
	Steinberg::IPlugFrame* plugFrame{};
	bool isOpen{};
	int hostWidth{}, hostHeight{}; // the size the host last had from us

	void clientWantsResize();
	void tellHostSize();

public:
    SEVSTGUIEditorWin(gmpi::hosting::pluginInfo const& info, gmpi::shared_ptr<gmpi::api::IEditor>& peditor, wrapper::Controller_VST3* controller, int width, int height);
	~SEVSTGUIEditorWin();

//	void onParameterUpdate(int32_t parameterHandle, gmpi::Field fieldId, int32_t voice, const uint8_t* data, int32_t size);

	//---from IPlugView-------
	Steinberg::tresult PLUGIN_API isPlatformTypeSupported (Steinberg::FIDString type) SMTG_OVERRIDE { return Steinberg::kResultTrue; }
	Steinberg::tresult PLUGIN_API attached (void* parent, Steinberg::FIDString type) SMTG_OVERRIDE;
	Steinberg::tresult PLUGIN_API removed () SMTG_OVERRIDE;

	Steinberg::tresult PLUGIN_API onWheel (float /*distance*/) SMTG_OVERRIDE { return Steinberg::kResultFalse; }
	Steinberg::tresult PLUGIN_API onKeyDown (Steinberg::char16 /*key*/, Steinberg::int16 /*keyMsg*/,
	                              Steinberg::int16 /*modifiers*/) SMTG_OVERRIDE {return Steinberg::kResultFalse;}
	Steinberg::tresult PLUGIN_API onKeyUp (Steinberg::char16 /*key*/, Steinberg::int16 /*keyMsg*/, Steinberg::int16 /*modifiers*/) SMTG_OVERRIDE { return Steinberg::kResultFalse; }
	Steinberg::tresult PLUGIN_API getSize (Steinberg::ViewRect* size) SMTG_OVERRIDE;
	Steinberg::tresult PLUGIN_API onSize(Steinberg::ViewRect* newSize) SMTG_OVERRIDE;

	Steinberg::tresult PLUGIN_API onFocus (Steinberg::TBool /*state*/) SMTG_OVERRIDE { return Steinberg::kResultFalse; }
	Steinberg::tresult PLUGIN_API setFrame (Steinberg::IPlugFrame* frame) SMTG_OVERRIDE	{ plugFrame = frame; return Steinberg::kResultTrue;	}

	Steinberg::tresult PLUGIN_API canResize() SMTG_OVERRIDE;
	Steinberg::tresult PLUGIN_API checkSizeConstraint(Steinberg::ViewRect* /*rect*/) SMTG_OVERRIDE;

#if 0
	//---Interface------
	OBJ_METHODS (SEVSTGUIEditorWin, Steinberg::FObject)
	DEFINE_INTERFACES
	DEF_INTERFACE (IPlugView)
	END_DEFINE_INTERFACES (Steinberg::FObject)
	REFCOUNT_METHODS (Steinberg::FObject)
#endif
};
}