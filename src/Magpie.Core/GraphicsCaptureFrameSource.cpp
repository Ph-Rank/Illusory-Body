#include "pch.h"
#include "GraphicsCaptureFrameSource.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include "ScalingWindow.h"
#include "StrHelper.h"
#include "VnCaptureClock.h"
#include "Win32Helper.h"
#include "shaders/VnOpeningPictureCS.h"
#include "shaders/VnScRgbToSdrCS.h"
#include <dwmapi.h>
#include <ShellScalingApi.h>
#include <windows.ui.interop.h>
#pragma comment(lib, "OneCoreUAP.lib")
#include <Windows.Graphics.DirectX.Direct3D11.interop.h>
#include <cmath>

// NOLINTBEGIN(clang-analyzer-core.CallAndMessage)

namespace winrt {
using namespace Windows::Graphics;
using namespace Windows::Graphics::Capture;
using namespace Windows::Graphics::DirectX;
using namespace Windows::Graphics::DirectX::Direct3D11;
}

namespace Magpie {

static constexpr int CapturePoolDepth = 4;

std::optional<POINT> GraphicsCaptureFrameSource::BitmapGridCropOrigin() const noexcept {
	const auto& window = ScalingWindow::Get();
	const HWND source = window.SrcTracker().Handle();
	if (!_output || _linearInput || !IsWindow(source) || window.Options().captureSecondaryWindows
		|| (GetWindowExStyle(source) & WS_EX_LAYERED)) {
		return std::nullopt;
	}
	return POINT{LONG(_frameBox.left), LONG(_frameBox.top)};
}

bool GraphicsCaptureFrameSource::_Initialize() noexcept {
	ID3D11Device5* d3dDevice = _deviceResources->GetD3DDevice();
	const auto& window = ScalingWindow::Get();
	const auto& scRgb = window.Options().scRgbMapping;
	if (scRgb && (GetWindowExStyle(window.SrcTracker().Handle()) & WS_EX_LAYERED)) {
		Logger::Get().Error("Explicit scRGB mapping needs an opaque source; layered windows use ordinary WGC");
		return false;
	}

	HRESULT hr;

	winrt::com_ptr<IGraphicsCaptureItemInterop> interop;
	try {
		if (!winrt::GraphicsCaptureSession::IsSupported()) {
			Logger::Get().Error("当前不支持 WinRT 捕获");
			return false;
		}

		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		d3dDevice->QueryInterface<IDXGIDevice>(dxgiDevice.put());

		hr = CreateDirect3D11DeviceFromDXGIDevice(
			dxgiDevice.get(),
			reinterpret_cast<::IInspectable**>(winrt::put_abi(_wrappedD3DDevice))
		);
		if (FAILED(hr)) {
			Logger::Get().ComError("创建 IDirect3DDevice 失败", hr);
			return false;
		}

		// 从窗口句柄获取 GraphicsCaptureItem
		interop = winrt::get_activation_factory<winrt::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
		if (!interop) {
			Logger::Get().Error("获取 IGraphicsCaptureItemInterop 失败");
			return false;
		}
	} catch (const winrt::hresult_error& e) {
		Logger::Get().Error(StrHelper::Concat("初始化 WinRT 失败: ", StrHelper::UTF16ToUTF8(e.message())));
		return false;
	}

	if (!_CaptureWindow(interop.get())) {
		Logger::Get().Error("窗口捕获失败");
		return false;
	}

	_output = DirectXHelper::CreateTexture2D(
		d3dDevice,
		scRgb ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM,
		_frameBox.right - _frameBox.left,
		_frameBox.bottom - _frameBox.top,
		D3D11_BIND_SHADER_RESOURCE | (scRgb ? D3D11_BIND_UNORDERED_ACCESS : 0)
	);
	if (!_output) {
		Logger::Get().Error("创建纹理失败");
		return false;
	}
	if (scRgb && !_InitializeScRgbMapping(scRgb->referenceWhiteNits, scRgb->keepHighlights)) {
		return false;
	}
	if (window.Options().waitForOpeningPicture && !_InitializeOpeningPicture()) return false;

	Logger::Get().Info("GraphicsCaptureFrameSource 初始化完成");
	return true;
}

bool GraphicsCaptureFrameSource::_InitializeOpeningPicture() noexcept {
	if (!_InitFrameFlag()) return false;
	const auto& source = ScalingWindow::Get().SrcTracker();
	const HWND hwnd = source.Handle();
	LONG radius = 0;
	if (Win32Helper::GetOSVersion().IsWin11() && !source.IsZoomed() && source.WindowKind() != SrcWindowKind::NoNativeFrame &&
		!(GetWindowExStyle(hwnd) & WS_EX_LAYERED)) {
		DWM_WINDOW_CORNER_PREFERENCE preference = DWMWCP_DEFAULT;
		DwmGetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &preference, sizeof(preference));
		if (preference != DWMWCP_DONOTROUND) {
			UINT dx = USER_DEFAULT_SCREEN_DPI, dy = USER_DEFAULT_SCREEN_DPI;
			GetDpiForMonitor(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI, &dx, &dy);
			radius = MulDiv(preference == DWMWCP_ROUNDSMALL ? 4 : 8, dx, USER_DEFAULT_SCREEN_DPI) + 1;
		}
	}
	const RECT& frame = source.WindowFrameRect();
	const RECT corners{ radius - LONG(_frameBox.left), radius - LONG(_frameBox.top),
		frame.right - frame.left - radius - LONG(_frameBox.left), frame.bottom - frame.top - radius - LONG(_frameBox.top) };
	const D3D11_BUFFER_DESC desc{ .ByteWidth = sizeof(corners), .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_CONSTANT_BUFFER };
	const D3D11_SUBRESOURCE_DATA data{ .pSysMem = &corners };
	auto* device = _deviceResources->GetD3DDevice();
	HRESULT hr = device->CreateBuffer(&desc, &data, _openingCornerBounds.put());
	if (SUCCEEDED(hr)) hr = device->CreateComputeShader(VnOpeningPictureCS, sizeof(VnOpeningPictureCS), nullptr, _openingPictureShader.put());
	if (FAILED(hr)) Logger::Get().ComError("Create opening picture detection resources", hr);
	return SUCCEEDED(hr);
}

bool GraphicsCaptureFrameSource::_InitializeScRgbMapping(float white, bool keepHighlights) noexcept {
	if (!std::isfinite(white) || white < 40.0f || white > 1000.0f) {
		return false;
	}
	struct ColorConstants {
		UINT width;
		UINT height;
		float whiteScale;
		float knee;
		UINT keepHighlights;
		UINT padding[3]{};
	};
	static_assert(sizeof(ColorConstants) == 32);
	const ColorConstants constants{ _frameBox.right - _frameBox.left, _frameBox.bottom - _frameBox.top,
		80.0f / white, 0.75f, keepHighlights ? 1u : 0u };
	ID3D11Device5* device = _deviceResources->GetD3DDevice();
	_linearInput = DirectXHelper::CreateTexture2D(device, DXGI_FORMAT_R16G16B16A16_FLOAT,
		constants.width, constants.height, D3D11_BIND_SHADER_RESOURCE);
	if (!_linearInput) {
		return false;
	}
	const auto check = [](HRESULT result, const char* message) {
		if (FAILED(result)) {
			Logger::Get().ComError(message, result);
			return false;
		}
		return true;
	};
	const D3D11_BUFFER_DESC buffer{ .ByteWidth = sizeof(ColorConstants), .Usage = D3D11_USAGE_IMMUTABLE,
		.BindFlags = D3D11_BIND_CONSTANT_BUFFER };
	const D3D11_SUBRESOURCE_DATA initial{ .pSysMem = &constants };
	if (!check(device->CreateShaderResourceView(_linearInput.get(), nullptr, _linearView.put()), "Create scRGB input view") ||
		!check(device->CreateUnorderedAccessView(_output.get(), nullptr, _sdrView.put()), "Create mapped SDR output view") ||
		!check(device->CreateBuffer(&buffer, &initial, _colorMappingConstants.put()), "Create scRGB mapping constants") ||
		!check(device->CreateComputeShader(VnScRgbToSdrCS, sizeof(VnScRgbToSdrCS), nullptr, _scRgbShader.put()),
			"Create scRGB-to-SDR shader")) {
		return false;
	}
	Logger::Get().Info(fmt::format("Explicit scRGB window capture maps reference white {} nits to SDR ({})", white,
		keepHighlights ? "highlight shoulder" : "clip"));
	return true;
}

void GraphicsCaptureFrameSource::_CopyCapturedFrame(ID3D11Texture2D* texture) const noexcept {
	auto* context = _deviceResources->GetD3DDC();
	context->CopySubresourceRegion(_linearInput ? _linearInput.get() : _output.get(), 0, 0, 0, 0, texture, 0, &_frameBox);
	if (_linearInput) {
		context->CSSetShader(_scRgbShader.get(), nullptr, 0);
		ID3D11Buffer* constants = _colorMappingConstants.get();
		ID3D11ShaderResourceView* view = _linearView.get();
		ID3D11UnorderedAccessView* output = _sdrView.get();
		context->CSSetConstantBuffers(0, 1, &constants);
		context->CSSetShaderResources(0, 1, &view);
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->Dispatch((_frameBox.right - _frameBox.left + 15) / 16, (_frameBox.bottom - _frameBox.top + 15) / 16, 1);
		ID3D11ShaderResourceView* noInput = nullptr;
		ID3D11UnorderedAccessView* noOutput = nullptr;
		context->CSSetShaderResources(0, 1, &noInput);
		context->CSSetUnorderedAccessViews(0, 1, &noOutput, nullptr);
	}
}

bool GraphicsCaptureFrameSource::Start() noexcept {
	_DisableRoundCornerInWin11();
	return _StartCapture();
}

FrameSourceState GraphicsCaptureFrameSource::_Update() noexcept {
	if (!_captureSession) {
		return FrameSourceState::Waiting;
	}

	try {
		winrt::Direct3D11CaptureFrame frame = _captureFramePool.TryGetNextFrame();
		if (!frame) {
			return FrameSourceState::Waiting;
		}
		// Bound the drain by the pool depth. A busy producer must not
		// monopolize the worker when a stop or a resize is pending.
		for (int i = 1; i < CapturePoolDepth; ++i) {
			auto newer = _captureFramePool.TryGetNextFrame();
			if (!newer) break;
			frame = std::move(newer);
		}
		const auto visible = frame.ContentSize();
		if (visible.Width < int(_frameBox.right) || visible.Height < int(_frameBox.bottom)) {
			// During resize, valid content can be smaller than the pool's allocation.
			if (!_reportedFrameExtentMismatch) {
				_reportedFrameExtentMismatch = true;
				Logger::Get().Info(fmt::format("Ignoring WGC content {}x{} smaller than crop edge {},{}",
					visible.Width, visible.Height, _frameBox.right, _frameBox.bottom));
			}
			return FrameSourceState::Waiting;
		}

		if (_measureCaptureAge) {
			_captureTimestamps.dequeued = VnQpc100nsNow();
			try {
				_captureTimestamps.compositor = frame.SystemRelativeTime().count();
			} catch (const winrt::hresult_error&) {
				_captureTimestamps.compositor = 0;
			}
		}
		auto access = frame.Surface().try_as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		if (!access) {
			Logger::Get().Error("The WGC frame surface has no DXGI texture interface");
			return FrameSourceState::Error;
		}
		winrt::com_ptr<ID3D11Texture2D> texture;
		const HRESULT hr = access->GetInterface(IID_PPV_ARGS(texture.put()));
		if (FAILED(hr) || !texture) {
			Logger::Get().ComError("Could not obtain the WGC D3D11 texture", FAILED(hr) ? hr : E_POINTER);
			return FrameSourceState::Error;
		}
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		const auto format = _linearInput ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
		if (desc.Format != format || desc.Width < _frameBox.right || desc.Height < _frameBox.bottom) {
			Logger::Get().Error("The WGC texture dimensions or format do not cover the configured crop");
			return FrameSourceState::Error;
		}
		_CopyCapturedFrame(texture.get());
		if (_openingPictureShader) return _CheckOpeningPicture();
	} catch (const winrt::hresult_error& error) {
		Logger::Get().ComError("Read a Windows Graphics Capture frame", error.code());
		return FrameSourceState::Error;
	}
	return FrameSourceState::NewFrame;
}

FrameSourceState GraphicsCaptureFrameSource::_CheckOpeningPicture() {
	auto* context = _deviceResources->GetD3DDC();
	const UINT clear[4]{};
	context->ClearUnorderedAccessViewUint(_resultBufferUav, clear);
	context->CSSetUnorderedAccessViews(0, 1, &_resultBufferUav, nullptr);
	context->CSSetShaderResources(0, 1, &_outputSrv);
	ID3D11Buffer* constants = _openingCornerBounds.get();
	context->CSSetConstantBuffers(0, 1, &constants);
	context->CSSetShader(_openingPictureShader.get(), nullptr, 0);
	context->Dispatch((_frameBox.right - _frameBox.left + 15) / 16, (_frameBox.bottom - _frameBox.top + 15) / 16, 1);
	const auto picture = _ReadFrameFlag();
	constants = nullptr;
	context->CSSetConstantBuffers(0, 1, &constants);
	if (!picture.has_value()) {
		Logger::Get().Error("Could not read the opening picture flag");
		return FrameSourceState::Error;
	}
	const auto& window = ScalingWindow::Get();
	if (!*picture) {
		if (!_reportedBlackOpening) {
			_reportedBlackOpening = true;
			_SetOpeningCaptureRate(true);
			SetPropW(window.Handle(), L"VN.WaitingForPicture", window.SrcTracker().Handle());
			Logger::Get().Info("Captured a black opening; leaving the original game visible");
		}
		return FrameSourceState::BlackOpening;
	}
	if (_reportedBlackOpening) {
		_SetOpeningCaptureRate(false);
		RemovePropW(window.Handle(), L"VN.WaitingForPicture");
	}
	_openingPictureShader = nullptr;
	_openingCornerBounds = nullptr;
	if (_includeCursorAfterOpening) _captureSession.IsCursorCaptureEnabled(true);
	return FrameSourceState::NewFrame;
}

void GraphicsCaptureFrameSource::_SetOpeningCaptureRate(bool waiting) noexcept {
	if (!_canSetUpdateInterval) return;
	try {
		// Windows still delivers the latest change in a static scene. Repeated
		// black presents need at most 15 GPU checks per second while hidden.
		_captureSession.MinUpdateInterval(waiting ? 67ms : 1ms);
	} catch (const winrt::hresult_error& error) {
		Logger::Get().ComError("Adjust capture interval during a black opening", error.code());
	}
}

bool GraphicsCaptureFrameSource::SetPlayerCursorCapture(bool include) noexcept {
	if (!_captureSession) return false;
	try {
		_captureSession.IsCursorCaptureEnabled(include);
		return true;
	} catch (const winrt::hresult_error& error) {
		Logger::Get().ComError("Change cursor capture on the running session", error.code());
		return false;
	}
}

void GraphicsCaptureFrameSource::OnCursorVisibilityChanged(bool isVisible, bool onDestory) noexcept {
	if (ScalingWindow::Get().Options().isolatedCapture) return;
	// 显示光标时必须重启捕获
	if (isVisible) {
		_StopCapture();
		
		if (onDestory) {
			// FIXME: 这里尝试修复拖动窗口时光标不显示的问题，但有些环境下不起作用
			SystemParametersInfo(SPI_SETCURSORS, 0, nullptr, 0);
		} else {
			_StartCapture();
		}
	}
}

static bool CalcWindowCapturedFrameBounds(HWND hWnd, RECT& rect) noexcept {
	// Graphics Capture 的捕获区域没有文档记录，这里的计算是我实验了多种窗口后得出的，
	// 高度依赖实现细节，未来可能会失效。
	// Win10 和 Win11 24H2 开始捕获区域为 extended frame bounds；Win11 24H2 前
	// DwmGetWindowAttribute 对最大化的窗口返回值和 Win10 不同，可能是 OS 的 bug，
	// 应进一步处理。
	const auto& srcTracker = ScalingWindow::Get().SrcTracker();
	rect = srcTracker.WindowFrameRect();
	
	if (!srcTracker.IsZoomed() ||
		Win32Helper::GetOSVersion().IsWin10() ||
		Win32Helper::GetOSVersion().Is24H2OrNewer())
	{
		return true;
	}

	// 如果窗口禁用了非客户区域绘制则捕获区域为 extended frame bounds
	BOOL hasBorder = TRUE;
	HRESULT hr = DwmGetWindowAttribute(hWnd, DWMWA_NCRENDERING_ENABLED, &hasBorder, sizeof(hasBorder));
	if (FAILED(hr)) {
		Logger::Get().ComError("DwmGetWindowAttribute 失败", hr);
		return false;
	}

	if (!hasBorder) {
		return true;
	}

	RECT clientRect;
	if (!Win32Helper::GetClientScreenRect(hWnd, clientRect)) {
		Logger::Get().Error("GetClientScreenRect 失败");
		return false;
	}

	// 有些窗口最大化后有部分客户区在屏幕外，如 UWP 和资源管理器，它们的捕获区域
	// 是整个客户区。否则捕获区域不会超出屏幕
	HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{ .cbSize = sizeof(mi) };
	if (!GetMonitorInfo(hMon, &mi)) {
		Logger::Get().Win32Error("GetMonitorInfo 失败");
		return false;
	}

	if (clientRect.top < mi.rcWork.top) {
		rect = clientRect;
	} else {
		Win32Helper::IntersectRect(rect, rect, mi.rcWork);
	}

	return true;
}

// 部分使用 Kirikiri 引擎的游戏有着这样的架构: 游戏窗口并非顶级窗口，而是被一个零尺寸
// 的窗口所有。此时 Alt+Tab 列表中的窗口和任务栏图标实际上是所有者窗口，这会导致 WGC
// 捕获失败。我们特殊处理这类窗口。
static bool IsKirikiriWindow(HWND hwndSrc) noexcept {
	const HWND hwndOwner = GetWindowOwner(hwndSrc);
	if (!hwndOwner) {
		return false;
	}

	RECT ownerRect;
	if (!GetWindowRect(hwndOwner, &ownerRect)) {
		Logger::Get().Win32Error("GetWindowRect 失败");
		return false;
	}

	// 所有者窗口尺寸为零，而且是顶级窗口
	return ownerRect.left == ownerRect.right && ownerRect.top == ownerRect.bottom &&
		!GetWindowOwner(hwndOwner);
}

bool GraphicsCaptureFrameSource::_CaptureWindow(IGraphicsCaptureItemInterop* interop) noexcept {
	const SrcTracker& srcTracker = ScalingWindow::Get().SrcTracker();
	const HWND hwndSrc = srcTracker.Handle();
	const RECT& srcRect = srcTracker.SrcRect();

	RECT frameBounds;
	if (!CalcWindowCapturedFrameBounds(hwndSrc, frameBounds)) {
		Logger::Get().Error("CalcWindowCapturedFrameBounds 失败");
		return false;
	}

	if (srcRect.left < frameBounds.left || srcRect.top < frameBounds.top) {
		Logger::Get().Error("裁剪边框错误");
		return false;
	}

	// 在源窗口存在 DPI 缩放时有时会有一像素的偏移（取决于窗口在屏幕上的位置）
	// 可能是 DwmGetWindowAttribute 的 bug
	_frameBox = {
		UINT(srcRect.left - frameBounds.left),
		UINT(srcRect.top - frameBounds.top),
		0,
		UINT(srcRect.right - frameBounds.left),
		UINT(srcRect.bottom - frameBounds.top),
		1
	};

	const DWORD srcExStyle = GetWindowExStyle(hwndSrc);
	// WS_EX_APPWINDOW 样式使窗口始终在 Alt+Tab 列表中显示
	if ((srcExStyle & WS_EX_APPWINDOW) || ScalingWindow::Get().Options().detachedOutput ||
		ScalingWindow::Get().Options().preserveSourcePlacement) {
		return _TryCreateGraphicsCaptureItem(interop);
	}

	const bool isSrcKirikiri = IsKirikiriWindow(hwndSrc);
	if (isSrcKirikiri) {
		Logger::Get().Info("源窗口有零尺寸的所有者窗口");
	} else {
		// 第一次尝试捕获。Kirikiri 窗口必定失败，无需尝试
		if (_TryCreateGraphicsCaptureItem(interop)) {
			return true;
		}
	}

	// 添加 WS_EX_APPWINDOW 样式
	if (!SetWindowLongPtr(hwndSrc, GWL_EXSTYLE, srcExStyle | WS_EX_APPWINDOW)) {
		Logger::Get().Win32Error("SetWindowLongPtr 失败");
		return false;
	}

	Logger::Get().Info("已改变源窗口样式");
	_isSrcStyleChanged = true;

	// Kirikiri 窗口改变样式后所有者窗口和游戏窗口将同时出现在 Alt+Tab 列表和任务栏中。
	// 虽然所有窗口都会如此，但 Kirikiri 的特殊之处在于两个窗口的图标和标题相同，为了不
	// 引起困惑应隐藏所有者窗口的图标。
	if (isSrcKirikiri) {
		_taskbarList = winrt::try_create_instance<ITaskbarList>(CLSID_TaskbarList);
		if (_taskbarList) {
			HRESULT hr = _taskbarList->HrInit();
			if (SUCCEEDED(hr)) {
				// 修正任务栏图标
				_taskbarList->DeleteTab(GetWindowOwner(hwndSrc));
				_taskbarList->AddTab(hwndSrc);

				// 修正 Alt+Tab 切换顺序
				if (GetForegroundWindow() == hwndSrc) {
					SetForegroundWindow(GetDesktopWindow());
					SetForegroundWindow(hwndSrc);
				}
			} else {
				Logger::Get().ComError("ITaskbarList::HrInit 失败", hr);
				_taskbarList = nullptr;
			}
		} else {
			Logger::Get().Error("创建 ITaskbarList 失败");
		}
	}

	// 再次尝试捕获
	if (_TryCreateGraphicsCaptureItem(interop)) {
		return true;
	} else {
		if (_isSrcStyleChanged) {
			// 恢复源窗口样式
			SetWindowLongPtr(hwndSrc, GWL_EXSTYLE, srcExStyle);
		}
		return false;
	}
}

bool GraphicsCaptureFrameSource::_TryCreateGraphicsCaptureItem(IGraphicsCaptureItemInterop* interop) noexcept {
	try {
		if (ScalingWindow::Get().Options().isolatedCapture) {
			const HWND source = ScalingWindow::Get().SrcTracker().Handle();
			ABI::Windows::UI::WindowId id{};
			if (FAILED(GetWindowIdFromWindow(source, &id))) return false;
			_captureItem = winrt::GraphicsCaptureItem::TryCreateFromWindowId({id.Value});
			if (!_captureItem) return false;
			// The capture item belongs to this particular window lifetime. A delayed
			// notification from a previous view must never stop its successor.
			_itemClosed = _captureItem.Closed([queue = ScalingWindow::Dispatcher(), run = ScalingWindow::RunId(), source]
				(const auto&, const auto&) {
				queue.TryEnqueue([run, source] {
					auto& window = ScalingWindow::Get();
					if (window.Handle() && ScalingWindow::RunId() == run && window.SrcTracker().Handle() == source) {
						window.Stop();
					}
				});
			});
			return true;
		}
		HRESULT hr = interop->CreateForWindow(
			ScalingWindow::Get().SrcTracker().Handle(),
			winrt::guid_of<winrt::GraphicsCaptureItem>(),
			winrt::put_abi(_captureItem)
		);
		if (FAILED(hr)) {
			Logger::Get().ComError("创建 GraphicsCaptureItem 失败", hr);
			return false;
		}
	} catch (const winrt::hresult_error& e) {
		Logger::Get().Info(StrHelper::Concat("源窗口无法使用窗口捕获: ", StrHelper::UTF16ToUTF8(e.message())));
		return false;
	}

	return true;
}

bool GraphicsCaptureFrameSource::_StartCapture() noexcept {
	if (_captureSession) {
		return true;
	}

	try {
		_reportedFrameExtentMismatch = false;
		const auto& options = ScalingWindow::Get().Options();
		_measureCaptureAge = options.IsVnMeasureEnabled();
		_captureTimestamps = {};
		// 创建帧缓冲池。帧的尺寸和 _captureItem.Size() 不同
		const auto format = _linearInput ? winrt::DirectXPixelFormat::R16G16B16A16Float :
			winrt::DirectXPixelFormat::B8G8R8A8UIntNormalized;
		const winrt::SizeInt32 size{ (int)_frameBox.right, (int)_frameBox.bottom };
		if (options.isolatedCapture) {
			if (const HRESULT failure = Retirement::TakeFailure(); FAILED(failure))
				Logger::Get().ComError("An earlier capture could not shut down cleanly", failure);
			_retirement = Retirement::Reserve();
			if (!_retirement) {
				Logger::Get().Error("Capture shutdown is unavailable or the previous sessions are still closing");
				return false;
			}
			_captureFramePool = winrt::Direct3D11CaptureFramePool::CreateFreeThreaded(_wrappedD3DDevice, format, CapturePoolDepth, size);
			_frameArrived = _captureFramePool.FrameArrived([backend = GetCurrentThreadId()](const auto&, const auto&) {
				PostThreadMessageW(backend, WM_NULL, 0, 0);
			});
		} else {
			_captureFramePool = winrt::Direct3D11CaptureFramePool::Create(_wrappedD3DDevice, format, CapturePoolDepth, size);
			// The backend receives a dispatcher message whenever a frame is ready.
			_frameArrived = _captureFramePool.FrameArrived([](const auto&, const auto&) {});
		}

		_captureSession = _captureFramePool.CreateCaptureSession(_captureItem);
		if (options.captureSecondaryWindows) {
			if (!options.detachedOutput || !winrt::ApiInformation::IsPropertyPresent(
				winrt::name_of<winrt::GraphicsCaptureSession>(), L"IncludeSecondaryWindows")) {
				Logger::Get().Error("Optional popup capture needs detached output and Windows 11 24H2 WGC support");
				return false;
			}
			_captureSession.IncludeSecondaryWindows(true);
			Logger::Get().Info("WGC secondary windows explicitly enabled for detached output");
		}

		// The adjacent picture follows the game cursor. In other views Windows
		// already displays the cursor at the physical interaction surface.
		if (winrt::ApiInformation::IsPropertyPresent(
			winrt::name_of<winrt::GraphicsCaptureSession>(),
			L"IsCursorCaptureEnabled"
		)) {
			const bool companion = options.playerView == VnPlayerView::Companion;
			_includeCursorAfterOpening = companion && bool(_openingPictureShader);
			_captureSession.IsCursorCaptureEnabled(companion && !_includeCursorAfterOpening);
		}

		// Windows applies the user's borderless capture consent for this app.
		if (!options.detachedOutput && winrt::ApiInformation::IsPropertyPresent(
			winrt::name_of<winrt::GraphicsCaptureSession>(),
			L"IsBorderRequired"
		)) {
			try {
				_captureSession.IsBorderRequired(false);
			} catch (const winrt::hresult_error& e) {
				Logger::Get().Info(StrHelper::Concat("Capture border: ", StrHelper::UTF16ToUTF8(e.message())));
			}
		}

		// Win11 24H2 中必须设置 MinUpdateInterval 才能使捕获帧率超过 60FPS
		if (winrt::ApiInformation::IsPropertyPresent(
			winrt::name_of<winrt::GraphicsCaptureSession>(),
			L"MinUpdateInterval"
		)) {
			_captureSession.MinUpdateInterval(1ms);
			_canSetUpdateInterval = true;
		}

		_captureSession.StartCapture();
	} catch (const winrt::hresult_error& e) {
		Logger::Get().Info(StrHelper::Concat("Graphics Capture 失败: ", StrHelper::UTF16ToUTF8(e.message())));
		return false;
	}

	return true;
}

void GraphicsCaptureFrameSource::_StopCapture() noexcept {
	if (_frameArrived) {
		_captureFramePool.FrameArrived(*_frameArrived);
		_frameArrived.reset();
	}
	if (_retirement) {
		// No checked-out frame or callback owns renderer state at this point.
		// Flush the last texture copy before the free-threaded pool retires.
		if (_captureSession) _deviceResources->GetD3DDC()->Flush();
		Retirement::Submit(std::move(_retirement), std::move(_captureSession), std::move(_captureFramePool));
		return;
	}
	const auto close = [](auto object, const char* operation) noexcept {
		if (!object) return;
		try { object.Close(); }
		catch (const winrt::hresult_error& error) { Logger::Get().ComError(operation, error.code()); }
	};
	close(std::exchange(_captureSession, nullptr), "Close the graphics capture session");
	close(std::exchange(_captureFramePool, nullptr), "Close the graphics capture frame pool");
}

GraphicsCaptureFrameSource::~GraphicsCaptureFrameSource() {
	if (_itemClosed) _captureItem.Closed(*_itemClosed);
	_StopCapture();

	const HWND hwndSrc = ScalingWindow::Get().SrcTracker().Handle();

	// 还原源窗口样式
	if (_isSrcStyleChanged) {
		const DWORD srcExStyle = GetWindowExStyle(hwndSrc);
		SetWindowLongPtr(hwndSrc, GWL_EXSTYLE, srcExStyle & ~WS_EX_APPWINDOW);
	}

	// 还原 Kirikiri 窗口
	if (_taskbarList) {
		_taskbarList->DeleteTab(hwndSrc);
		_taskbarList->AddTab(GetWindowOwner(hwndSrc));

		// 修正任务栏焦点窗口和 Alt+Tab 切换顺序
		if (GetForegroundWindow() == hwndSrc) {
			SetForegroundWindow(GetDesktopWindow());
			SetForegroundWindow(hwndSrc);
		}
	}
}

}

// NOLINTEND(clang-analyzer-core.CallAndMessage)
