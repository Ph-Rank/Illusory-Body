// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <windows.h>

// Both windows have already been matched to this invocation's known images.
void WatchPlayerMarkers(HWND source, RECT gameClient, HWND output, RECT picture);
