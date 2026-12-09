// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <chrono>
#include <future>
#include <vector>

namespace Magpie {

// Recovers edges only when the captured image matches a bilinear source grid.
class VnSamplingRestore {
public:
	HRESULT Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* source) noexcept;
	bool Matches(ID3D11Texture2D* source) const noexcept { return _source.Get() == source; }
	ID3D11Texture2D* Output() const noexcept { return _output.Get(); }
	SIZE RecoveredSize() const noexcept { return _recovered; }
	bool Poll() noexcept;
	void Draw() noexcept;

private:
	static constexpr UINT ProbeLines = 24;
	static constexpr UINT TapCount = 24;
	struct FilterRow {
		UINT begin;
		float restored[TapCount];
		float predicted[TapCount];
	};
	struct Grid {
		SIZE size{};
		std::vector<FilterRow> horizontal, vertical;
	};
	struct Surface {
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> read;
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> write;
	};

	void _PollGrid() noexcept;
	HRESULT _SetGrid(const Grid& grid) noexcept;

	Microsoft::WRL::ComPtr<ID3D11DeviceContext> _context;
	Microsoft::WRL::ComPtr<ID3D11Device> _device;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _source, _output, _rows, _columns;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _input;
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> _destination;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _horizontal, _vertical, _composite;
	Microsoft::WRL::ComPtr<ID3D11Buffer> _dimensions;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _filtersX, _filtersY;
	Surface _restoredX, _predictedX, _restored, _residual;
	SIZE _recovered{};
	std::future<Grid> _probe;
	std::chrono::steady_clock::time_point _nextProbe{};
	UINT _width = 0, _height = 0;
	bool _bgra = false;
	bool _copyPending = false;
	bool _disabled = false;
};

}
