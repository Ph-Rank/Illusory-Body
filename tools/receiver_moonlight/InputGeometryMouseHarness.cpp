// SPDX-License-Identifier: GPL-3.0-only
#include "SDL_compat.h"

// SDL's dummy video driver cannot receive real OS button state. Only substitute
// that query. The mouse handling and geometry stay in the pinned source.
Uint32 ReceiverProbeGetMouseState(int* x, int* y);
#define SDL_GetMouseState ReceiverProbeGetMouseState
#include "streaming/input/mouse.cpp"
#undef SDL_GetMouseState
