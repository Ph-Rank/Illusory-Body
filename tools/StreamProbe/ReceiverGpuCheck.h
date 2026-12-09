// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <Windows.h>
#include <mfidl.h>

void InspectReceiverFrame(
	IMFSample& sample, IMFMediaType& mediaType, UINT width, UINT height, const wchar_t* effectFile
);
