#include "pch.h"
#include "FrameSourceBase.h"
#include "BackendDescriptorStore.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include "ScalingOptions.h"
#include "ScalingWindow.h"
#include "shaders/DuplicateFrameCS.h"
#include "shaders/DuplicateFrameProbeCS.h"
#include "Win32Helper.h"
#include <dwmapi.h>

namespace Magpie {

static constexpr uint16_t INITIAL_CHECK_COUNT = 16;
static constexpr uint16_t INITIAL_SKIP_COUNT = 1;
static constexpr uint16_t MAX_SKIP_COUNT = 16;

FrameSourceBase::FrameSourceBase() noexcept :
	_nextSkipCount(INITIAL_SKIP_COUNT), _framesLeft(INITIAL_CHECK_COUNT) {}

FrameSourceBase::~FrameSourceBase() noexcept {
	// 还原窗口圆角
	if (_roundCornerDisabled) {
		const HWND hwndSrc = ScalingWindow::Get().SrcTracker().Handle();

		INT attr = DWMWCP_DEFAULT;
		HRESULT hr = DwmSetWindowAttribute(
			hwndSrc, DWMWA_WINDOW_CORNER_PREFERENCE, &attr, sizeof(attr));
		if (FAILED(hr)) {
			Logger::Get().ComError("取消禁用窗口圆角失败", hr);
		} else {
			Logger::Get().Info("已取消禁用窗口圆角");
		}
	}
}

bool FrameSourceBase::Initialize(DeviceResources& deviceResources, BackendDescriptorStore& descriptorStore,
	FrameDetection detection) noexcept {
	_detection = detection;
	_deviceResources = &deviceResources;
	_descriptorStore = &descriptorStore;

	if (!_Initialize()) {
		Logger::Get().Error("_Initialize 失败");
		return false;
	}

	assert(_output);
	_outputSrv = descriptorStore.GetShaderResourceView(_output.get());
	if (!_outputSrv) {
		Logger::Get().Error("GetShaderResourceView 失败");
		return false;
	}

	return true;
}

FrameSourceState FrameSourceBase::UpdateInto(ID3D11Texture2D* spare, FrameComparison* comparison) noexcept {
	if (!spare || spare == _output.get() || !CanRotateOutput()) return FrameSourceState::Error;
	auto* view = _descriptorStore->GetShaderResourceView(spare);
	if (!view) return FrameSourceState::Error;

	// Duplicate detection must examine the incoming pixels too. Only publish
	// them if Update accepted a new frame. Waiting includes duplicate frames.
	auto current = std::move(_output);
	auto* currentView = _outputSrv;
	_output.copy_from(spare);
	_outputSrv = view;
	const auto result = _Acquire(currentView, comparison);
	if (result != FrameSourceState::NewFrame) {
		_output = std::move(current);
		_outputSrv = currentView;
	}
	return result;
}

FrameSourceState FrameSourceBase::Update() noexcept {
	return _Acquire(nullptr, nullptr);
}

FrameSourceState FrameSourceBase::_Acquire(ID3D11ShaderResourceView* retained, FrameComparison* comparison) noexcept {
	// In-place capture may write before returning Waiting, BlackOpening or
	// Error. Save at most once, until a new frame is accepted. A rotating
	// capture already has the old pixels and never needs that copy.
	const bool check = _isCheckingForDuplicateFrame || _detection.statistics;
	if (!retained && _dupFrameCS && check && !_savedLastFrame && !_SaveLastFrame()) {
		Logger::Get().Error("Duplicate frame history unavailable");
		_dupFrameCS = nullptr;
		_detectionUnavailable = true;
	}

	const FrameSourceState state = _Update();
	if (state != FrameSourceState::NewFrame || _detection.mode == DuplicateFrameDetectionMode::Never ||
		_detectionUnavailable) {
		return state;
	}
	if (!_dupFrameCS) {
		if (!_InitCheckingForDuplicateFrame()) {
			Logger::Get().Error("_InitCheckingForDuplicateFrame 失败");
			_detectionUnavailable = true;
		}
		return FrameSourceState::NewFrame;
	}

	const auto analyzed = check && !_savedLastFrame && comparison ?
		comparison->Duplicate(_output.get()) : std::nullopt;
	const bool duplicate = analyzed ? *analyzed :
		check && _IsDuplicateFrame(_savedLastFrame ? _prevFrameSrv.get() : retained);
	if (_isCheckingForDuplicateFrame && duplicate) {
		_framesLeft = INITIAL_CHECK_COUNT;
		_nextSkipCount = INITIAL_SKIP_COUNT;
		return FrameSourceState::Waiting;
	}

	_savedLastFrame = false;
	if (_detection.mode == DuplicateFrameDetectionMode::Dynamic) {
		if (!_isCheckingForDuplicateFrame && _detection.statistics) {
			auto statistics = _statistics.load(std::memory_order_relaxed);
			statistics.first += duplicate;
			++statistics.second;
			_statistics.store(statistics, std::memory_order_relaxed);
		}
		if (--_framesLeft == 0) {
			_isCheckingForDuplicateFrame = !_isCheckingForDuplicateFrame;
			if (_isCheckingForDuplicateFrame) {
				// Resume with 10 checks, gradually declining to two.
				_framesLeft = uint16_t((78 - 4 * _nextSkipCount) / 7);
			} else {
				_framesLeft = _nextSkipCount;
				if (_nextSkipCount < MAX_SKIP_COUNT) ++_nextSkipCount;
			}
		}
	}
	return FrameSourceState::NewFrame;
}

std::pair<uint32_t, uint32_t> FrameSourceBase::GetStatisticsForDynamicDetection() const noexcept {
	return _statistics.load(std::memory_order_relaxed);
}

void FrameSourceBase::_DisableRoundCornerInWin11() noexcept {
	const auto& options = ScalingWindow::Get().Options();
	if (Win32Helper::GetOSVersion().IsWin10() || options.detachedOutput || options.preserveSourcePlacement) {
		return;
	}

	const HWND hwndSrc = ScalingWindow::Get().SrcTracker().Handle();
	INT attr = DWMWCP_DONOTROUND;
	HRESULT hr = DwmSetWindowAttribute(
		hwndSrc, DWMWA_WINDOW_CORNER_PREFERENCE, &attr, sizeof(attr));
	if (FAILED(hr)) {
		Logger::Get().ComError("禁用窗口圆角失败", hr);
		return;
	}

	Logger::Get().Info("已禁用窗口圆角");
	_roundCornerDisabled = true;
}

bool FrameSourceBase::_GetMapToOriginDPI(HWND hWnd, double& a, double& bx, double& by) noexcept {
	// HDC 中的 HBITMAP 尺寸为窗口的原始尺寸
	// 通过 GetWindowRect 获得的尺寸为窗口的 DPI 缩放后尺寸
	// 它们的商即为窗口的 DPI 缩放
	wil::unique_hdc_window hdcWindow(wil::window_dc(
		GetDCEx(hWnd, NULL, DCX_WINDOW), hWnd));
	if (!hdcWindow) {
		Logger::Get().Win32Error("GetDCEx 失败");
		return false;
	}

	wil::unique_hdc_window hdcClient(wil::window_dc(
		GetDCEx(hWnd, NULL, 0), hWnd));
	if (!hdcClient) {
		Logger::Get().Win32Error("GetDCEx 失败");
		return false;
	}

	HGDIOBJ hBmpWindow = GetCurrentObject(hdcWindow.get(), OBJ_BITMAP);
	if (!hBmpWindow) {
		Logger::Get().Win32Error("GetCurrentObject 失败");
		return false;
	}

	if (GetObjectType(hBmpWindow) != OBJ_BITMAP) {
		Logger::Get().Error("无法获取窗口的重定向表面");
		return false;
	}

	BITMAP bmp{};
	if (!GetObject(hBmpWindow, sizeof(bmp), &bmp)) {
		Logger::Get().Win32Error("GetObject 失败");
		return false;
	}

	RECT rect;
	if (!GetWindowRect(hWnd, &rect)) {
		Logger::Get().Win32Error("GetWindowRect 失败");
		return false;
	}

	a = bmp.bmWidth / double(rect.right - rect.left);

	// 使用 DPI 缩放无法可靠计算出窗口客户区的位置
	// 这里使用窗口 HDC 和客户区 HDC 的原点坐标差值
	// GetDCOrgEx 获得的是 DC 原点的屏幕坐标

	POINT ptClient{}, ptWindow{};
	if (!GetDCOrgEx(hdcClient.get(), &ptClient)) {
		Logger::Get().Win32Error("GetDCOrgEx 失败");
		return false;
	}
	if (!GetDCOrgEx(hdcWindow.get(), &ptWindow)) {
		Logger::Get().Win32Error("GetDCOrgEx 失败");
		return false;
	}

	if (!Win32Helper::GetClientScreenRect(hWnd, rect)) {
		Logger::Get().Error("GetClientScreenRect 失败");
		return false;
	}

	// 以窗口的客户区左上角为基准
	// 该点在坐标系 1 中坐标为 (rect.left, rect.top)
	// 在坐标系 2 中坐标为 (ptClient.x - ptWindow.x, ptClient.y - ptWindow.y)
	// 由此计算出 b
	bx = ptClient.x - ptWindow.x - rect.left * a;
	by = ptClient.y - ptWindow.y - rect.top * a;

	return true;
}

bool FrameSourceBase::_SaveLastFrame() noexcept {
	if (!_prevFrame) {
		auto* device = _deviceResources->GetD3DDevice();
		D3D11_TEXTURE2D_DESC td;
		_output->GetDesc(&td);
		_prevFrame = DirectXHelper::CreateTexture2D(
			device, td.Format, td.Width, td.Height, D3D11_BIND_SHADER_RESOURCE);
		if (!_prevFrame) return false;
		const HRESULT hr = device->CreateShaderResourceView(_prevFrame.get(), nullptr, _prevFrameSrv.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("CreateShaderResourceView 失败", hr);
			_prevFrame = nullptr;
			return false;
		}
	}
	_deviceResources->GetD3DDC()->CopyResource(_prevFrame.get(), _output.get());
	_savedLastFrame = true;
	return true;
}

bool FrameSourceBase::_InitCheckingForDuplicateFrame() noexcept {
	auto* d3dDevice = _deviceResources->GetD3DDevice();
	D3D11_TEXTURE2D_DESC td;
	_output->GetDesc(&td);

	if (!_InitFrameFlag()) return false;

	HRESULT hr = d3dDevice->CreateComputeShader(
		DuplicateFrameCS, sizeof(DuplicateFrameCS), nullptr, _dupFrameCS.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateComputeShader 失败", hr);
		return false;
	}
	// The small probe avoids most texture reads when it detects a change.
	// Keep the original exhaustive pass available on every capture backend.
	if (_detection.isolated && uint64_t(td.Width) * td.Height >= 1280u * 720u) {
		hr = d3dDevice->CreateComputeShader(DuplicateFrameProbeCS, sizeof(DuplicateFrameProbeCS),
			nullptr, _dupFrameProbeCS.put());
		if (FAILED(hr)) Logger::Get().ComInfo("Frame change probe unavailable", hr);
	}

	static constexpr std::pair<uint32_t, uint32_t> BLOCK_SIZE{ 16, 16 };
	_dispatchCount.first = (td.Width + BLOCK_SIZE.first - 1) / BLOCK_SIZE.first;
	_dispatchCount.second = (td.Height + BLOCK_SIZE.second - 1) / BLOCK_SIZE.second;

	return true;
}

bool FrameSourceBase::_InitFrameFlag() noexcept {
	if (_readBackBuffer) return true;
	auto* d3dDevice = _deviceResources->GetD3DDevice();
	D3D11_BUFFER_DESC bd{
		.ByteWidth = 4,
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_UNORDERED_ACCESS,
		.StructureByteStride = 4
	};
	HRESULT hr = d3dDevice->CreateBuffer(&bd, nullptr, _resultBuffer.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateBuffer 失败", hr);
		return false;
	}

	_resultBufferUav = _descriptorStore->GetUnorderedAccessView(
		_resultBuffer.get(), 1, DXGI_FORMAT_R32_UINT);
	if (!_resultBufferUav) {
		Logger::Get().Error("Could not create the frame flag view");
		return false;
	}

	bd.Usage = D3D11_USAGE_STAGING;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	bd.BindFlags = 0;
	hr = d3dDevice->CreateBuffer(&bd, nullptr, _readBackBuffer.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateBuffer 失败", hr);
		return false;
	}

	return true;
}

bool FrameSourceBase::_IsDuplicateFrame(ID3D11ShaderResourceView* previous) noexcept {
	assert(previous && previous != _outputSrv);
	// 检查是否和前一帧相同
	ID3D11DeviceContext4* d3dDC = _deviceResources->GetD3DDC();

	ID3D11ShaderResourceView* srvs[]{ _outputSrv, previous };
	d3dDC->CSSetShaderResources(0, 2, srvs);

	ID3D11SamplerState* sam = _deviceResources->GetSampler(
		D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP);
	d3dDC->CSSetSamplers(0, 1, &sam);

	// 将缓冲区置零
	static constexpr UINT ZERO[4]{};
	d3dDC->ClearUnorderedAccessViewUint(_resultBufferUav, ZERO);
	d3dDC->CSSetUnorderedAccessViews(0, 1, &_resultBufferUav, nullptr);

	if (_dupFrameProbeCS) {
		d3dDC->CSSetShader(_dupFrameProbeCS.get(), nullptr, 0);
		d3dDC->Dispatch(1, 1, 1);
	}
	d3dDC->CSSetShader(_dupFrameCS.get(), nullptr, 0);

	d3dDC->Dispatch(_dispatchCount.first, _dispatchCount.second, 1);

	// If readback fails, treat the current frame as changed.
	return !_ReadFrameFlag().value_or(true);
}

std::optional<bool> FrameSourceBase::_ReadFrameFlag() noexcept {
	auto* d3dDC = _deviceResources->GetD3DDC();
	ID3D11UnorderedAccessView* noOutput = nullptr;
	ID3D11ShaderResourceView* noInputs[2]{};
	d3dDC->CSSetUnorderedAccessViews(0, 1, &noOutput, nullptr);
	d3dDC->CSSetShaderResources(0, 2, noInputs);
	d3dDC->CopyResource(_readBackBuffer.get(), _resultBuffer.get());
	D3D11_MAPPED_SUBRESOURCE ms{};
	HRESULT hr = d3dDC->Map(_readBackBuffer.get(), 0, D3D11_MAP_READ, 0, &ms);
	if (FAILED(hr)) return std::nullopt;
	const bool set = *static_cast<const uint32_t*>(ms.pData) != 0;
	d3dDC->Unmap(_readBackBuffer.get(), 0);
	return set;
}

}
