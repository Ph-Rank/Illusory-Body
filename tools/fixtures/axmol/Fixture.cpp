// SPDX-License-Identifier: GPL-3.0-only
#include "axmol.h"
#include "platform/RenderViewImpl.h"

#include <Windows.h>
#include <windowsx.h>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace {

constexpr int Width = 800;
constexpr int Height = 600;
constexpr int ButtonWidth = 150;
constexpr int ButtonHeight = 55;
constexpr auto Caption = "VN Engine Fixture [Axmol]";

WNDPROC gameWindowProc = nullptr;

LRESULT CALLBACK TraceGameWindow(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_MOUSEMOVE || message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ||
		message == WM_CAPTURECHANGED || message == WM_POINTERUPDATE || message == WM_POINTERENTER ||
		message == WM_POINTERLEAVE) {
		POINT cursor{};
		GetCursorPos(&cursor);
		ScreenToClient(window, &cursor);
		std::ofstream trace("native-pointer.jsonl", std::ios::app);
		trace << "{\"message\":" << message << ",\"time\":" << static_cast<DWORD>(GetMessageTime())
			<< ",\"x\":" << GET_X_LPARAM(lParam) << ",\"y\":" << GET_Y_LPARAM(lParam)
			<< ",\"cursorX\":" << cursor.x << ",\"cursorY\":" << cursor.y
			<< ",\"extra\":" << GetMessageExtraInfo() << ",\"captured\":" << (GetCapture() == window) << "}\n";
	}
	return CallWindowProcW(gameWindowProc, window, message, wParam, lParam);
}

struct Choice {
	int id;
	int x;
	int y;
	std::string_view name;
	std::string_view response;
	ax::Color3B background;
};

const std::array Choices{
	Choice{ 1, 160, 120, "Read the ledger", "A blue cask left the dock before dawn.", { 88, 68, 99 } },
	Choice{ 5, 400, 300, "Check the current", "The water runs inland under a west wind.", { 61, 99, 91 } },
	Choice{ 9, 640, 480, "Ring the bell", "Two distant lamps blink in reply.", { 103, 78, 64 } }
};

void Event(std::string_view kind, int x, int y, int target = 0) {
	std::ofstream events("events.jsonl", std::ios::app);
	events << "{\"event\":\"" << kind << "\",\"x\":" << x << ",\"y\":" << y << ",\"target\":" << target << "}\n";
}

ax::Label* Text(ax::Scene& scene, std::string_view value, int x, int y, float size) {
	auto* label = ax::Label::createWithSystemFont(value, "Segoe UI", size);
	label->setPosition(float(x), float(Height - y));
	label->setTextColor(ax::Color4B(250, 233, 198, 255));
	scene.addChild(label, 2);
	return label;
}

void Box(ax::Scene& scene, int centerX, int centerY, int width, int height, ax::Color4B color) {
	auto* box = ax::LayerColor::create(color, float(width), float(height));
	box->setPosition(float(centerX - width / 2), float(Height - centerY - height / 2));
	scene.addChild(box, 1);
}

class Application final : public ax::Application {
public:
	explicit Application(bool background) : _background(background) {}

	void initGfxContextAttrs() override {
		GfxContextAttrs attrs{ 8, 8, 8, 8, 24, 8, 0 };
		attrs.visible = false;
		ax::RenderView::setGfxContextAttrs(attrs);
	}

	bool applicationDidFinishLaunching() override {
		auto* director = ax::Director::getInstance();
		auto* view = ax::RenderViewImpl::createWithRect(Caption, ax::Rect(0, 0, Width, Height));
		if (!view) {
			return false;
		}
		director->setRenderView(view);
		view->setDesignResolutionSize(Width, Height, ResolutionPolicy::SHOW_ALL);

		auto* scene = ax::Scene::create();
		auto* background = ax::LayerColor::create(ax::Color4B(46, 68, 85, 255), Width, Height);
		scene->addChild(background);
		Text(*scene, "THE TIDE LOGGER", 400, 50, 32);
		Box(*scene, 400, 555, 730, 62, ax::Color4B(24, 38, 49, 255));
		auto* dialogue = Text(*scene, "The watch changes at low tide.", 400, 555, 22);
		for (const auto& choice : Choices) {
			Box(*scene, choice.x, choice.y, ButtonWidth, ButtonHeight, ax::Color4B(51, 78, 94, 255));
			Text(*scene, choice.name, choice.x, choice.y, 18);
		}

		auto* listener = ax::EventListenerMouse::create();
		listener->onMouseMove = [](ax::EventMouse* event) {
			const auto position = event->getLocation();
			Event("move", int(std::lround(position.x)), Height - int(std::lround(position.y)));
			return false;
		};
		listener->onMouseUp = [background, dialogue](ax::EventMouse* mouse) {
			if (mouse->getMouseButton() != ax::EventMouse::MouseButton::BUTTON_LEFT) {
				return false;
			}
			const auto position = mouse->getLocation();
			const int x = int(std::lround(position.x));
			const int y = Height - int(std::lround(position.y));
			Event("left-up", x, y);
			for (const auto& choice : Choices) {
				if (std::abs(choice.x - x) < ButtonWidth / 2 && std::abs(choice.y - y) < ButtonHeight / 2) {
					background->setColor(choice.background);
					dialogue->setString(choice.response);
					Event("target", x, y, choice.id);
					return true;
				}
			}
			return false;
		};
		director->getEventDispatcher()->addEventListenerWithSceneGraphPriority(listener, scene);
		director->runWithScene(scene);

		const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
		const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
		if (!renderer || !version) {
			return false;
		}
		std::ofstream("render-backend.txt") << renderer << '\n' << version << '\n';
		wchar_t trace[2]{};
		if (GetEnvironmentVariableW(L"VN_AXMOL_NATIVE_TRACE", trace, ARRAYSIZE(trace)) == 1 && trace[0] == L'1') {
			gameWindowProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(view->getWin32Window(), GWLP_WNDPROC,
				reinterpret_cast<LONG_PTR>(TraceGameWindow)));
		}
		const HWND window = view->getWin32Window();
		if (GetEnvironmentVariableW(L"VN_AXMOL_TRACE", nullptr, 0)) {
			gameWindowProc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC));
			if (!gameWindowProc || !SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TraceGameWindow))) return false;
		}
		ShowWindow(window, _background ? SW_SHOWNOACTIVATE : SW_SHOW);
		Event("ready", 0, 0);
		return true;
	}

	void applicationDidEnterBackground() override {}
	void applicationWillEnterForeground() override {}

private:
	bool _background;
};

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmd, int) {
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	const auto work = std::filesystem::current_path();
	if (_wcsicmp(work.root_name().c_str(), L"E:") != 0) {
		return 2;
	}
	ax::FileUtils::getInstance()->setWritablePath(work.generic_string() + "/");
	Application fixture(std::wstring_view(cmd) == L"--background");
	return fixture.run();
}
