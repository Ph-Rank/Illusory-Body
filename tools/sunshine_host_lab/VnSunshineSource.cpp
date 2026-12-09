// SPDX-License-Identifier: GPL-3.0-only
#include "../../src/Magpie.Core/VnSharedTexture.h"

#include <Windows.h>
#include <windowsx.h>
#include <dxgi1_4.h>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>

namespace {
using Microsoft::WRL::ComPtr;
using Magpie::VnSharedTextureConsumer;
using Magpie::VnSharedTextureInfo;
using Magpie::VnTextureTransfer;

constexpr wchar_t WindowClass[] = L"VnSunshineLabSource";
constexpr wchar_t WindowTitle[] = L"VN Sunshine Lab Source";
constexpr UINT_PTR UpdateTimer = 1;

constexpr std::array FixtureColors{
	RGB(219, 47, 47), RGB(47, 219, 47), RGB(47, 47, 219)
};

class TextureView {
public:
	explicit TextureView(std::filesystem::path path) : _manifest(std::move(path)) {}

	bool IsConnected() const { return bool(_consumer); }

	void Tick(HWND target) {
		VnSharedTextureInfo info;
		DWORD producerPid = 0;
		if (FAILED(Magpie::VnReadSharedTextureManifest(_manifest.c_str(), info, producerPid)) ||
			info.width != 640 || info.height != 480) {
			Disconnect();
			return;
		}
		if (_producerHandle && WaitForSingleObject(_producerHandle, 0) == WAIT_OBJECT_0) {
			Disconnect();
			return;
		}
		if (!_consumer || _name != info.name || _producerPid != producerPid) {
			Disconnect();
			if (!Connect(target, info, producerPid)) {
				Disconnect();
				return;
			}
		}
		ComPtr<ID3D11Texture2D> backBuffer;
		if (FAILED(_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf())))) {
			Disconnect();
			return;
		}
		switch (_consumer->Read(_context.Get(), backBuffer.Get())) {
		case VnTextureTransfer::Copied:
			if (FAILED(_swapChain->Present(1, 0))) {
				Disconnect();
			}
			else if (!_presented) {
				_presented = true;
				std::puts("VN_SUNSHINE_SOURCE:presented-shared-frame");
				std::fflush(stdout);
			}
			break;
		case VnTextureTransfer::Failed:
			Disconnect();
			break;
		default:
			break;
		}
	}

	~TextureView() { Disconnect(); }

private:
	bool Connect(HWND target, const VnSharedTextureInfo& info, DWORD producerPid) {
		_producerHandle = OpenProcess(SYNCHRONIZE, FALSE, producerPid);
		if (!_producerHandle || WaitForSingleObject(_producerHandle, 0) != WAIT_TIMEOUT) {
			return false;
		}
		ComPtr<IDXGIFactory4> factory;
		ComPtr<IDXGIAdapter1> adapter;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))) ||
			FAILED(factory->EnumAdapterByLuid(info.adapter, IID_PPV_ARGS(adapter.GetAddressOf())))) {
			return false;
		}
		ComPtr<ID3D11Device> device;
		if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
			device.GetAddressOf(), nullptr, _context.GetAddressOf()))) {
			return false;
		}
		ComPtr<ID3D11Device1> device1;
		if (FAILED(device.As(&device1))) {
			return false;
		}
		auto consumer = std::make_unique<VnSharedTextureConsumer>();
		if (FAILED(consumer->Open(device1.Get(), info))) {
			return false;
		}
		DXGI_SWAP_CHAIN_DESC1 desc{};
		desc.Width = info.width;
		desc.Height = info.height;
		desc.Format = info.format;
		desc.SampleDesc.Count = 1;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.BufferCount = 2;
		desc.Scaling = DXGI_SCALING_NONE;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
		if (FAILED(factory->CreateSwapChainForHwnd(device.Get(), target, &desc, nullptr, nullptr, _swapChain.GetAddressOf()))) {
			return false;
		}
		_consumer = std::move(consumer);
		_name = info.name;
		_producerPid = producerPid;
		return true;
	}

	void Disconnect() {
		_consumer.reset();
		_swapChain.Reset();
		_context.Reset();
		if (_producerHandle) {
			CloseHandle(_producerHandle);
			_producerHandle = nullptr;
		}
		_presented = false;
	}

	std::filesystem::path _manifest;
	std::unique_ptr<VnSharedTextureConsumer> _consumer;
	ComPtr<ID3D11DeviceContext> _context;
	ComPtr<IDXGISwapChain1> _swapChain;
	HANDLE _producerHandle = nullptr;
	DWORD _producerPid = 0;
	std::wstring _name;
	bool _presented = false;
};

std::unique_ptr<TextureView> view;
size_t colorIndex = 0;
bool pointerScene = false;
unsigned pressedTarget = 0;
unsigned selectionCount = 0;

unsigned hit_target(int x, int y) {
	for (unsigned row = 1; row <= 3; ++row) {
		for (unsigned column = 1; column <= 3; ++column) {
			const int centerX = int(column * 80);
			const int centerY = int(row * 60);
			if (x >= centerX - 20 && x <= centerX + 20 && y >= centerY - 15 && y <= centerY + 15) {
				return (row - 1) * 3 + column;
			}
		}
	}
	return 0;
}

bool pointer_input(HWND window, UINT message, WPARAM state, LPARAM position) {
	POINT point{GET_X_LPARAM(position), GET_Y_LPARAM(position)};
	switch (message) {
	case WM_LBUTTONDOWN:
		pressedTarget = hit_target(point.x, point.y);
		std::printf("VN_SUNSHINE_SOURCE:mouse-down:%u:%ld:%ld:%u\n",
			pressedTarget, point.x, point.y, unsigned(state));
		break;
	case WM_LBUTTONUP: {
		const unsigned hit = hit_target(point.x, point.y);
		std::printf("VN_SUNSHINE_SOURCE:mouse-up:%u:%ld:%ld:%u\n", hit, point.x, point.y, unsigned(state));
		if (hit && hit == pressedTarget) {
			++selectionCount;
			colorIndex = selectionCount % FixtureColors.size();
			std::printf("VN_SUNSHINE_SOURCE:mouse-selected:%u:%u\n", selectionCount, hit);
			InvalidateRect(window, nullptr, FALSE);
			UpdateWindow(window);
		}
		pressedTarget = 0;
		break;
	}
	case WM_MOUSEMOVE:
		if ((state & MK_LBUTTON) == 0) {
			return false;
		}
		std::printf("VN_SUNSHINE_SOURCE:mouse-drag:%ld:%ld\n", point.x, point.y);
		break;
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL:
		if (ScreenToClient(window, &point)) {
			std::printf("VN_SUNSHINE_SOURCE:mouse-wheel:%d:%ld:%ld:%d\n",
				GET_WHEEL_DELTA_WPARAM(state), point.x, point.y, message == WM_MOUSEHWHEEL);
		}
		break;
	case WM_CANCELMODE:
		pressedTarget = 0;
		std::puts("VN_SUNSHINE_SOURCE:mouse-cancel");
		break;
	default:
		return false;
	}
	std::fflush(stdout);
	return true;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
	if (pointerScene && pointer_input(window, message, wparam, lparam)) {
		return 0;
	}
	switch (message) {
	case WM_TIMER:
		if (view) {
			const bool wasConnected = view->IsConnected();
			view->Tick(window);
			if (wasConnected && !view->IsConnected()) {
				InvalidateRect(window, nullptr, FALSE);
			}
		}
		else if (!pointerScene) {
			std::ifstream command("source-color.txt");
			char next = 0;
			if (command >> next) {
				const size_t index = std::string_view("RGB").find(next);
				if (index < FixtureColors.size() && colorIndex != index) {
					colorIndex = index;
					InvalidateRect(window, nullptr, FALSE);
					UpdateWindow(window);
				}
			}
		}
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT paint{};
		const HDC dc = BeginPaint(window, &paint);
		if (!view || !view->IsConnected()) {
			const HBRUSH brush = CreateSolidBrush(view ? RGB(0, 0, 0) : FixtureColors[colorIndex]);
			FillRect(dc, &paint.rcPaint, brush);
			DeleteObject(brush);
		}
		EndPaint(window, &paint);
		return 0;
	}
	case WM_DESTROY:
		KillTimer(window, UpdateTimer);
		view.reset();
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(window, message, wparam, lparam);
}
}

int wmain(int argc, wchar_t** argv) {
	const auto folder = std::filesystem::current_path();
	if (folder.root_name() != L"E:" ||
		!folder.filename().native().starts_with(L"sunshine-windows-host-") ||
		!std::filesystem::is_regular_file(folder / "vn-sunshine-source.dat")) {
		return 2;
	}
	bool half = false;
	if (argc == 2 && argv[1] == std::wstring_view(L"--half")) {
		half = true;
	}
	else if (argc == 2 && argv[1] == std::wstring_view(L"--mouse")) {
		half = true;
		pointerScene = true;
	}
	else if (argc == 3 && argv[1] == std::wstring_view(L"--bridge")) {
		const auto path = std::filesystem::path(argv[2]).lexically_normal();
		if (path.parent_path() != folder || path.extension() != L".vns") {
			return 2;
		}
		view = std::make_unique<TextureView>(path);
	}
	else if (argc != 1) {
		return 2;
	}
	if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
		return 3;
	}
	WNDCLASSW cls{};
	cls.lpfnWndProc = WindowProc;
	cls.hInstance = GetModuleHandleW(nullptr);
	cls.lpszClassName = WindowClass;
	if (!RegisterClassW(&cls)) {
		return 3;
	}
	const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WindowClass, WindowTitle, WS_POPUP,
		72, 72, half ? 320 : 640, half ? 240 : 480, nullptr, nullptr, cls.hInstance, nullptr);
	if (!window || !SetTimer(window, UpdateTimer, view ? 15 : 35, nullptr)) {
		return 3;
	}
	ShowWindow(window, SW_SHOWNOACTIVATE);
	UpdateWindow(window);
	std::printf("VN_SUNSHINE_SOURCE:ready:%llu:%lu\n",
		static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(window)), GetCurrentProcessId());
	std::fflush(stdout);
	MSG msg{};
	int running = 0;
	while ((running = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
		DispatchMessageW(&msg);
	}
	return running == 0 ? 0 : 3;
}
