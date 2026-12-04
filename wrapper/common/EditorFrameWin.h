#pragma once

#include <functional>
#include "backends/DrawingFrameWin.h"

namespace gmpi { namespace hosting
{

// The drawing frame, passing on its client's wish for another size.
struct EditorFrame : DrawingFrame
{
	std::function<void()> onInvalidateMeasure;
	void invalidateMeasure() override { if (onInvalidateMeasure) onInvalidateMeasure(); }
};

}}
