#pragma once
#include <windows.h>

namespace Magpie {

enum class OutputAlignment {
	LeftTop, Top, RightTop, Left, Center, Right, LeftBottom, Bottom, RightBottom, COUNT
};

inline RECT AlignOutput(RECT viewport, SIZE image, OutputAlignment alignment) noexcept {
	using enum OutputAlignment;
	const LONG extraX = viewport.right - viewport.left - image.cx;
	const LONG extraY = viewport.bottom - viewport.top - image.cy;
	LONG x = viewport.left, y = viewport.top;
	if (alignment == Top || alignment == Center || alignment == Bottom) x += extraX / 2;
	else if (alignment != LeftTop && alignment != Left && alignment != LeftBottom) x += extraX;
	if (alignment == Left || alignment == Center || alignment == Right) y += extraY / 2;
	else if (alignment != LeftTop && alignment != Top && alignment != RightTop) y += extraY;
	return { x, y, x + image.cx, y + image.cy };
}

}
