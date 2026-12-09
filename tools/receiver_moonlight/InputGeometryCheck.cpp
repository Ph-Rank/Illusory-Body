// SPDX-License-Identifier: GPL-3.0-only
#include "streaming/input/input.h"
#include "streaming/streamutils.h"

#include <QAtomicInt>
#include <QCoreApplication>
#include <QDir>
#include <QSettings>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

QAtomicInt g_AsyncLoggingEnabled;

namespace WMUtils {
bool isRunningWayland() { return false; }
bool isGpuSlow() { return false; }
}

// Initialize only the mouse-session state used by the real Moonlight mouse.cpp.
// Use SDL's dummy window driver and retain the LiSend ABI using memory sinks below.
SdlInputHandler::SdlInputHandler(StreamingPreferences&, int streamWidth, int streamHeight)
	: m_Window(nullptr),
	  m_SwapMouseButtons(false),
	  m_ReverseScrollDirection(false),
	  m_NeedsManualCaptureOnLeave(false),
	  m_MouseWasInVideoRegion(false),
	  m_PendingMouseButtonsAllUpOnVideoRegionLeave(false),
	  m_PointerRegionLockActive(false),
	  m_PointerRegionLockToggledByUser(false),
	  m_FakeMouseCaptureActive(true),
	  m_MouseCursorCapturedVisibilityState(SDL_DISABLE),
	  m_StreamWidth(streamWidth),
	  m_StreamHeight(streamHeight),
	  m_AbsoluteMouseMode(true) {
}

SdlInputHandler::~SdlInputHandler() = default;

void SdlInputHandler::setWindow(SDL_Window* window) { m_Window = window; }
bool SdlInputHandler::isCaptureActive() { return m_FakeMouseCaptureActive; }
void SdlInputHandler::setCaptureActive(bool active) { m_FakeMouseCaptureActive = active; }

namespace {

struct AbsolutePosition {
	short x, y, width, height;
};

struct Click {
	char action;
	int button;
};

std::vector<AbsolutePosition> positions;
std::vector<Click> clicks;

#ifdef INPUT_GEOMETRY_SIMULATED_BUTTONS
Uint32 fixtureButtons = 0;
SDL_Point fixturePointer{};
#endif

}

#ifdef INPUT_GEOMETRY_SIMULATED_BUTTONS
Uint32 ReceiverProbeGetMouseState(int* x, int* y) {
	if (x) { *x = fixturePointer.x; }
	if (y) { *y = fixturePointer.y; }
	return fixtureButtons;
}
#endif

extern "C" int LiSendMousePositionEvent(short x, short y, short width, short height) {
	positions.push_back({ x, y, width, height });
	return 0;
}

extern "C" int LiSendMouseButtonEvent(char action, int button) {
	clicks.push_back({ action, button });
	return 0;
}

extern "C" int LiSendMouseMoveEvent(short, short) { return 0; }
extern "C" int LiSendHighResScrollEvent(short) { return 0; }
extern "C" int LiSendHighResHScrollEvent(short) { return 0; }

namespace {

void Check(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

SDL_Rect Viewport(int videoWidth, int videoHeight, int windowWidth, int windowHeight) {
	SDL_Rect source{ 0, 0, videoWidth, videoHeight };
	SDL_Rect destination{ 0, 0, windowWidth, windowHeight };
	StreamUtils::scaleSourceToDestinationSurface(&source, &destination);
	return destination;
}

void ClickAt(SdlInputHandler& input, int x, int y, Uint8 state = SDL_PRESSED, Uint8 button = SDL_BUTTON_LEFT) {
	SDL_MouseButtonEvent event{};
	event.x = x;
	event.y = y;
	event.button = button;
	event.state = state;
	event.type = state == SDL_PRESSED ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
	input.handleMouseButtonEvent(&event);
}

void MoveTo(SdlInputHandler& input, int x, int y) {
#ifdef INPUT_GEOMETRY_SIMULATED_BUTTONS
	fixturePointer = { x, y };
#endif
	SDL_MouseMotionEvent event{};
	event.type = SDL_MOUSEMOTION;
	event.x = x;
	event.y = y;
	input.handleMouseMotionEvent(&event);
}

struct Geometry {
	int videoWidth, videoHeight;
	int logicalWidth, logicalHeight;
	int scalePercent;
};

struct Results {
	int mappedPositions = 0;
	int interiorClicks = 0;
	int rejectedBarPresses = 0;
	int acceptedTrailingBarPresses = 0;
	int trailingBarMovesPastReference = 0;
	int hoverLeaveTransitions = 0;
	int dragLeaveReleaseTransitions = 0;
	double maxRenderPixelError = 0;
};

void CheckGeometry(SDL_Window* window, const Geometry& frame, bool halfOpen, Results& result) {
	SDL_SetWindowSize(window, frame.logicalWidth, frame.logicalHeight);
	int width = 0, height = 0;
	SDL_GetWindowSize(window, &width, &height);
	Check(width == frame.logicalWidth && height == frame.logicalHeight, "SDL window did not resize");

	const SDL_Rect logical = Viewport(frame.videoWidth, frame.videoHeight, width, height);
	const int drawableWidth = (width * frame.scalePercent + 50) / 100;
	const int drawableHeight = (height * frame.scalePercent + 50) / 100;
	const SDL_Rect drawable = Viewport(frame.videoWidth, frame.videoHeight, drawableWidth, drawableHeight);

	SdlInputHandler input(*StreamingPreferences::get(), frame.videoWidth, frame.videoHeight);
	input.setWindow(window);
	for (int col : { 1, 2, 3 }) {
		for (int row : { 1, 2, 3 }) {
			const int physicalX = drawable.x + (drawable.w - 1) * col / 4;
			const int physicalY = drawable.y + (drawable.h - 1) * row / 4;
			const int logicalX = (physicalX * width + drawableWidth / 2) / drawableWidth;
			const int logicalY = (physicalY * height + drawableHeight / 2) / drawableHeight;
			const auto oldPositions = positions.size();
			const auto oldClicks = clicks.size();
			MoveTo(input, logicalX, logicalY);
			ClickAt(input, logicalX, logicalY);
			Check(positions.size() == oldPositions + 1 && clicks.size() == oldClicks + 1,
				  "inside video did not deliver position and click");
			const auto& pos = positions.back();
			Check(pos.x == logicalX - logical.x && pos.y == logicalY - logical.y &&
				  pos.width == logical.w && pos.height == logical.h, "Moonlight absolute input payload differs from viewport");
			Check(clicks.back().action == BUTTON_ACTION_PRESS && clicks.back().button == BUTTON_LEFT,
				  "unexpected inside button action");
			const double mappedX = drawable.x + double(pos.x) * (drawable.w - 1) / (pos.width - 1);
			const double mappedY = drawable.y + double(pos.y) * (drawable.h - 1) / (pos.height - 1);
			result.maxRenderPixelError = (std::max)({ result.maxRenderPixelError,
				std::abs(mappedX - physicalX), std::abs(mappedY - physicalY) });
			++result.mappedPositions;
			++result.interiorClicks;
		}
	}

	const int midX = logical.x + logical.w / 2;
	const int midY = logical.y + logical.h / 2;
	const bool verticalBars = logical.x > 2 && logical.x + logical.w + 1 < width;
	const bool horizontalBars = logical.y > 2 && logical.y + logical.h + 1 < height;
	Check(verticalBars != horizontalBars, "geometry case should exercise exactly one direction of letterbox");
	auto oldClicks = clicks.size();
	ClickAt(input, verticalBars ? logical.x - 1 : midX, verticalBars ? midY : logical.y - 1);
	ClickAt(input, verticalBars ? logical.x + logical.w + 1 : midX,
			verticalBars ? midY : logical.y + logical.h + 1);
	Check(clicks.size() == oldClicks, "far video bars accepted a mouse press");
	result.rejectedBarPresses += 2;

	const int edgeX = verticalBars ? logical.x + logical.w : midX;
	const int edgeY = verticalBars ? midY : logical.y + logical.h;
	const int lastX = verticalBars ? edgeX - 1 : midX;
	const int lastY = verticalBars ? midY : edgeY - 1;
	ClickAt(input, lastX, lastY);
	Check(clicks.size() == oldClicks + 1, "last video pixel rejected a mouse press");
	oldClicks = clicks.size();
	ClickAt(input, edgeX, edgeY);
	const bool accepted = clicks.size() > oldClicks;
	Check(accepted != halfOpen, "trailing-bar click disagrees with the selected boundary policy");
	result.acceptedTrailingBarPresses += accepted;

	const auto oldPositions = positions.size();
	MoveTo(input, edgeX, edgeY);
	Check(positions.size() == oldPositions + 1, "first motion leaving video did not send one update");
	const auto& edge = positions.back();
	const int reported = verticalBars ? edge.x : edge.y;
	const int reference = verticalBars ? edge.width : edge.height;
	Check(reported == reference - int(halfOpen), "unexpected trailing-edge reference");
	result.trailingBarMovesPastReference += reported == reference;

	oldClicks = clicks.size();
	ClickAt(input, verticalBars ? 0 : midX, verticalBars ? midY : 0, SDL_RELEASED);
	Check(clicks.size() == oldClicks + 1 && clicks.back().action == BUTTON_ACTION_RELEASE,
		  "outside release must survive a drag");

#ifdef INPUT_GEOMETRY_SIMULATED_BUTTONS
	const int fartherX = verticalBars ? edgeX + 2 : midX;
	const int fartherY = verticalBars ? midY : edgeY + 2;
	MoveTo(input, midX, midY);
	auto motionStart = positions.size();
	MoveTo(input, fartherX, fartherY);
	MoveTo(input, fartherX, fartherY);
	Check(positions.size() == motionStart + 1, "hover leave should send one final clamped position");
	++result.hoverLeaveTransitions;

	MoveTo(input, midX, midY);
	ClickAt(input, midX, midY);
	fixtureButtons = SDL_BUTTON_LMASK;
	motionStart = positions.size();
	MoveTo(input, fartherX, fartherY);
	MoveTo(input, fartherX, fartherY);
	Check(positions.size() == motionStart + 2, "active drag did not keep sending motion outside the video");
	fixtureButtons = 0;
	oldClicks = clicks.size();
	ClickAt(input, fartherX, fartherY, SDL_RELEASED);
	Check(clicks.size() == oldClicks + 1 && clicks.back().action == BUTTON_ACTION_RELEASE,
		  "drag did not release outside the video");
	motionStart = positions.size();
	MoveTo(input, fartherX, fartherY);
	Check(positions.size() == motionStart, "motion continued outside after the drag was released");
	++result.dragLeaveReleaseTransitions;
#endif
}

#ifdef INPUT_GEOMETRY_DYNAMIC_VIEWPORT
int CheckDynamicViewport(SDL_Window* window, SdlInputHandler& input, SDL_Rect configured, SDL_Rect actual, double& maxError) {
	MouseVideoSizePublication publication;
	input.setMouseVideoSizePublication(&publication);
	MoveTo(input, 500, 350);
	Check(positions.back().width == configured.w, "configured viewport missing before a first render");
	ClickAt(input, 500, 350);
	ClickAt(input, 500, 350, SDL_PRESSED, SDL_BUTTON_RIGHT);
#ifdef INPUT_GEOMETRY_SIMULATED_BUTTONS
	fixtureButtons = SDL_BUTTON_LMASK | SDL_BUTTON_RMASK;
#endif
	Check(!publication.publish(0, 480), "invalid publishing dimensions were accepted");
	bool shouldWake = false;
	bool duplicateWake = true;
	std::thread renderWorker([&] {
		shouldWake = publication.publish(640, 480);
		duplicateWake = publication.publish(640, 480);
	});
	renderWorker.join();
	Check(shouldWake && !duplicateWake, "actual dimensions should wake SDL exactly once");
	input.refreshMouseVideoSize();
	MoveTo(input, 500, 350);
	Check(positions.back().width == configured.w, "viewport changed while two buttons were held");

	const auto beforeRelease = clicks.size();
	ClickAt(input, 0, 0, SDL_RELEASED, SDL_BUTTON_RIGHT);
#ifdef INPUT_GEOMETRY_SIMULATED_BUTTONS
	fixtureButtons = SDL_BUTTON_LMASK;
#endif
	MoveTo(input, 500, 350);
	Check(clicks.size() == beforeRelease + 1 && clicks.back().action == BUTTON_ACTION_RELEASE &&
		  positions.back().width == configured.w, "released one button must not end the other button's viewport");
	ClickAt(input, 0, 0, SDL_RELEASED);
#ifdef INPUT_GEOMETRY_SIMULATED_BUTTONS
	fixtureButtons = 0;
#endif
	MoveTo(input, 500, 350);
	Check(clicks.size() == beforeRelease + 2 && clicks.back().action == BUTTON_ACTION_RELEASE &&
		  positions.back().width == actual.w && positions.back().height == actual.h,
		  "releasing the last button did not adopt current video geometry");

	const auto oldClicks = clicks.size();
	ClickAt(input, 0, 100);
	ClickAt(input, actual.x + actual.w, 100);
	Check(clicks.size() == oldClicks, "new decoded frame's letterbox admitted a click");
	ClickAt(input, actual.x, 100);
	ClickAt(input, actual.x, 100, SDL_RELEASED);
	Check(clicks.size() == oldClicks + 2, "new decoded frame's visible edge should accept a click");

	int width = 0, height = 0;
	SDL_GetWindowSize(window, &width, &height);
	for (const int percent : { 100, 150, 200 }) {
		const int drawableWidth = width * percent / 100;
		const int drawableHeight = height * percent / 100;
		const auto draw = Viewport(640, 480, drawableWidth, drawableHeight);
		const int x = draw.x + (draw.w - 1) * 2 / 3;
		const int y = draw.y + (draw.h - 1) / 3;
		const int lx = (x * width + drawableWidth / 2) / drawableWidth;
		const int ly = (y * height + drawableHeight / 2) / drawableHeight;
		MoveTo(input, lx, ly);
		const auto& pos = positions.back();
		Check(pos.width == actual.w && pos.height == actual.h && pos.x == lx - actual.x && pos.y == ly - actual.y,
			  "updated viewport did not retain logical input geometry");
		const double mappedX = draw.x + double(pos.x) * (draw.w - 1) / (pos.width - 1);
		const double mappedY = draw.y + double(pos.y) * (draw.h - 1) / (pos.height - 1);
		maxError = (std::max)({ maxError, std::abs(mappedX - x), std::abs(mappedY - y) });
	}

	// A later format (square), then clearing after renderer replacement.
	Check(publication.publish(800, 800), "second decoded aspect should publish");
	input.refreshMouseVideoSize();
	MoveTo(input, 500, 350);
	Check(positions.back().width == 700, "second decoded aspect did not reach input");
	publication.clear();
	input.refreshMouseVideoSize();
	MoveTo(input, 500, 350);
	Check(positions.back().width == configured.w, "renderer replacement did not restore configured geometry");
	input.setMouseVideoSizePublication(nullptr);
	return 3;
}
#endif

void Run(const QString& path, bool halfOpen) {
	QDir dir(path);
	Check(dir.exists(), "test directory does not exist");
	QTemporaryDir settings(dir.filePath("input-geometry-profile-XXXXXX"));
	Check(settings.isValid(), "could not create the E-drive temporary profile");
	QSettings::setDefaultFormat(QSettings::IniFormat);
	QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
	QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());

	SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
	SDL_SetMainReady();
	Check(SDL_Init(SDL_INIT_VIDEO) == 0, SDL_GetError());
	const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
		SDL_CreateWindow("Receiver geometry fixture", 0, 0, 1280, 720, SDL_WINDOW_HIDDEN), SDL_DestroyWindow
	);
	Check(bool(window), SDL_GetError());
	Check(SDL_GetCurrentVideoDriver() && QString::fromLatin1(SDL_GetCurrentVideoDriver()) == "dummy",
		  "SDL did not select the dummy video driver");
	constexpr std::array tests{
		Geometry{ 640, 480, 1280, 720, 100 },
		Geometry{ 1920, 1080, 804, 603, 150 },
		Geometry{ 640, 480, 1011, 601, 150 },
		Geometry{ 1920, 1080, 801, 601, 200 },
		Geometry{ 640, 480, 721, 1103, 200 }
	};
	Results result;
	for (const auto& frame : tests) {
		CheckGeometry(window.get(), frame, halfOpen, result);
	}
	// The renderer fits the current decoded frame. The pinned input handler
	// retains the negotiated stream dimensions until a new handler is created.
	SDL_SetWindowSize(window.get(), 1000, 700);
	const SDL_Rect negotiated = Viewport(1920, 1080, 1000, 700);
	const SDL_Rect changedStream = Viewport(640, 480, 1000, 700);
	Check(negotiated.x != changedStream.x && negotiated.y != changedStream.y,
		  "test should expose divergence when decoded aspect changes without renegotiation");
	SdlInputHandler originalInput(*StreamingPreferences::get(), 1920, 1080);
	originalInput.setWindow(window.get());
	bool staleAspect = true;
	int dynamicTransitions = 0;
#ifdef INPUT_GEOMETRY_DYNAMIC_VIEWPORT
	dynamicTransitions = CheckDynamicViewport(window.get(), originalInput, negotiated, changedStream, result.maxRenderPixelError);
	staleAspect = false;
#else
	const auto oldClicks = clicks.size();
	ClickAt(originalInput, 0, 100);
	Check(changedStream.x > 0 && clicks.size() == oldClicks + 1,
		  "unchanged mouse aspect should admit a point excluded by the changed video");
#endif
	Check(result.maxRenderPixelError < 3.0, "DPI geometry exceeded three drawable pixel error budget");
	std::printf(
		R"json({"status":"pass","sdl_video_driver":"dummy","edges":"%s","geometry_cases":%zu,"mapped_positions":%d,"interior_clicks":%d,"rejected_bar_presses":%d,"accepted_first_trailing_bar_presses":%d,"first_trailing_bar_motion_arg_beyond_last_interior":%d,"hover_leave_transitions":%d,"drag_leave_release_transitions":%d,"max_drawable_pixel_error_simulated_dpi":%.3f,"unrenegotiated_aspect_drift_detected":%s,"dynamic_viewport_transitions":%d,"network_services_started":false})json"
		"\n", halfOpen ? "half-open" : "upstream", tests.size(), result.mappedPositions, result.interiorClicks,
		result.rejectedBarPresses, result.acceptedTrailingBarPresses, result.trailingBarMovesPastReference,
		result.hoverLeaveTransitions, result.dragLeaveReleaseTransitions, result.maxRenderPixelError,
		staleAspect ? "true" : "false", dynamicTransitions
	);
}

}

int main(int argc, char* argv[]) {
	QCoreApplication app(argc, argv);
	QCoreApplication::setOrganizationName("VN Upscaler Input Test");
	QCoreApplication::setApplicationName("Moonlight Receiver Geometry Probe");
	const auto args = app.arguments();
	int code = 1;
	try {
		const bool halfOpen = args.size() == 3 && args[2] == "--half-open";
		Check((args.size() == 2 || halfOpen) && args[1].startsWith("E:/", Qt::CaseInsensitive),
			  "usage: InputGeometryCheck <E:/test-directory> [--half-open]");
		Run(args[1], halfOpen);
		code = 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAIL: %s\n", error.what());
	}
	SDL_Quit();
	return code;
}
