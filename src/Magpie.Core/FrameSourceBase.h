#pragma once

#include <optional>

namespace Magpie {

class DeviceResources;
class BackendDescriptorStore;
enum class DuplicateFrameDetectionMode;

// Immutable decisions made when constructing the capture pipeline. The
// detector does not need a live ScalingWindow (also true in EffectLab).
struct FrameDetection {
	DuplicateFrameDetectionMode mode{};
	bool statistics = false;
	bool isolated = false;
};

enum class FrameSourceWaitType {
	NoWait,
	WaitForMessage,
	WaitForFrame
};

enum class FrameSourceState {
	NewFrame,
	BlackOpening,
	Waiting,
	Error
};

struct CaptureTimestamps {
	int64_t compositor = 0;
	int64_t dequeued = 0;
};

// Optional GPU analysis of a retained pair. An unavailable result falls
// back to the local duplicate test. Only called on scheduled checks.
class FrameComparison {
public:
	virtual std::optional<bool> Duplicate(ID3D11Texture2D* incoming) noexcept = 0;
protected:
	~FrameComparison() = default;
};

class FrameSourceBase {
public:
	FrameSourceBase() noexcept;

	virtual ~FrameSourceBase() noexcept;

	// 不可复制，不可移动
	FrameSourceBase(const FrameSourceBase&) = delete;
	FrameSourceBase(FrameSourceBase&&) = delete;

	bool Initialize(DeviceResources& deviceResources, BackendDescriptorStore& descriptorStore, FrameDetection detection) noexcept;

	virtual bool Start() noexcept { return true; }

	FrameSourceState Update() noexcept;

	// Opt in only when capture writes directly to the output and does not
	// retain resources such as UAVs that would still target the old texture.
	virtual bool CanRotateOutput() const noexcept { return false; }
	FrameSourceState UpdateInto(ID3D11Texture2D* spare, FrameComparison* comparison = nullptr) noexcept;

	ID3D11Texture2D* GetOutput() noexcept {
		return _output.get();
	}
	CaptureTimestamps LatestCaptureTimestamps() const noexcept { return _captureTimestamps; }

	std::pair<uint32_t, uint32_t> GetStatisticsForDynamicDetection() const noexcept;

	virtual const char* Name() const noexcept = 0;

	virtual FrameSourceWaitType WaitType() const noexcept = 0;

	// Top-left of the copied source rectangle in the upright, untransformed
	// capture texture. Only exposed by a verified compatible capture backend.
	virtual std::optional<POINT> BitmapGridCropOrigin() const noexcept { return std::nullopt; }
	
	virtual void OnCursorVisibilityChanged(bool /*isVisible*/, bool /*onDestory*/) noexcept {};
	virtual bool SetPlayerCursorCapture(bool /*include*/) noexcept { return false; }

protected:
	virtual bool _Initialize() noexcept = 0;

	virtual FrameSourceState _Update() noexcept = 0;

	bool _InitFrameFlag() noexcept;
	std::optional<bool> _ReadFrameFlag() noexcept;

	void _DisableRoundCornerInWin11() noexcept;

	// 获取坐标系 1 到坐标系 2 的映射关系
	// 坐标系 1: 屏幕坐标系，即虚拟化后的坐标系。原点为屏幕左上角
	// 坐标系 2: 虚拟化前的坐标系，即源窗口所见的坐标系，原点为窗口左上角
	// 两坐标系为线性映射，a 和 b 返回该映射的参数
	// 如果窗口本身支持高 DPI，则 a 为 1，否则 a 为 DPI 缩放的倒数
	// 此函数是为了将屏幕上的点映射到窗口坐标系中，并且无视 DPI 虚拟化
	// 坐标系 1 中的 (x1, y1) 映射到 (x1 * a + bx, x2 * a + by)
	static bool _GetMapToOriginDPI(HWND hWnd, double& a, double& bx, double& by) noexcept;

	DeviceResources* _deviceResources = nullptr;
	BackendDescriptorStore* _descriptorStore = nullptr;
	winrt::com_ptr<ID3D11Texture2D> _output;
	CaptureTimestamps _captureTimestamps;
	ID3D11ShaderResourceView* _outputSrv = nullptr;

	winrt::com_ptr<ID3D11Buffer> _resultBuffer;
	ID3D11UnorderedAccessView* _resultBufferUav = nullptr;
	winrt::com_ptr<ID3D11Buffer> _readBackBuffer;
	winrt::com_ptr<ID3D11ComputeShader> _dupFrameCS;
	std::pair<uint32_t, uint32_t> _dispatchCount;

private:
	FrameDetection _detection{};
	FrameSourceState _Acquire(ID3D11ShaderResourceView* retained, FrameComparison* comparison) noexcept;
	bool _InitCheckingForDuplicateFrame() noexcept;
	bool _SaveLastFrame() noexcept;
	bool _IsDuplicateFrame(ID3D11ShaderResourceView* previous) noexcept;

	winrt::com_ptr<ID3D11ComputeShader> _dupFrameProbeCS;

	// (预测错误帧数, 总计跳过帧数)
	std::atomic<std::pair<uint32_t, uint32_t>> _statistics;

	// The latest accepted image lives in _output until in-place capture
	// might overwrite it. Keep one backup only for those acquisitions.
	bool _detectionUnavailable = false;
	bool _savedLastFrame = false;
	winrt::com_ptr<ID3D11Texture2D> _prevFrame;
	winrt::com_ptr<ID3D11ShaderResourceView> _prevFrameSrv;
	uint16_t _nextSkipCount;
	uint16_t _framesLeft;
	
	bool _isCheckingForDuplicateFrame = true;

protected:
	bool _roundCornerDisabled = false;
};

}
