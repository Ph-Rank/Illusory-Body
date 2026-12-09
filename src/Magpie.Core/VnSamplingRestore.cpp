// SPDX-License-Identifier: GPL-3.0-only
#include "VnSamplingRestore.h"
#include "shaders/VnGridRestoreHorizontalCS.h"
#include "shaders/VnGridRestoreVerticalCS.h"
#include "shaders/VnGridRestoreCompositeCS.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <ranges>
#include <span>

namespace Magpie {
namespace {

struct Sample {
	UINT left, right;
	float fraction;
};

struct GridFit {
	float confidence;
	bool matchesStrongEdges;
};

// For a bilinear resample B, B^T B is tridiagonal. Factor it once for
// each possible resolution, then solve each sampled row or column.
class BilinearGrid {
public:
	BilinearGrid(UINT original, UINT captured)
		: _samples(captured), _diagonal(original), _upper(original), _lower(original) {
		for (UINT i = 0; i < captured; ++i) {
			const double at = (double(i) + .5) * original / captured - .5;
			const int left = int(std::floor(at));
			const UINT a = UINT(std::clamp(left, 0, int(original) - 1));
			const UINT b = UINT(std::clamp(left + 1, 0, int(original) - 1));
			const float t = a == b ? 0.0f : float(at - left);
			_samples[i] = {a, b, t};
			_diagonal[a] += (1 - t) * (1 - t);
			_diagonal[b] += t * t;
			_upper[a] += (1 - t) * t;
		}
		for (UINT i = 1; i < original; ++i) {
			_lower[i] = _upper[i - 1] / _diagonal[i - 1];
			_diagonal[i] -= _lower[i] * _upper[i - 1];
		}
	}

	void Solve(std::span<float> row) const noexcept {
		for (size_t i = 1; i < row.size(); ++i) row[i] -= _lower[i] * row[i - 1];
		row.back() /= _diagonal.back();
		for (size_t i = row.size() - 1; i > 0; --i) row[i - 1] = (row[i - 1] - _upper[i - 1] * row[i]) / _diagonal[i - 1];
	}

	GridFit FitQuality(std::span<const float> lines) const {
		unsigned edges = 0, predicted = 0, strongEdges = 0;
		float strongErrorSquared = 0;
		std::vector<float> solution(_diagonal.size());
		const size_t length = _samples.size();
		for (size_t start = 0; start < lines.size(); start += length) {
			const auto line = lines.subspan(start, length);
			std::ranges::fill(solution, 0.0f);
			for (size_t i = 0; i < length; ++i) {
				const auto [left, right, fraction] = _samples[i];
				solution[left] += line[i] * (1.0f - fraction);
				solution[right] += line[i] * fraction;
			}
			Solve(solution);
			for (size_t i = 1; i + 1 < length; ++i) {
				const float edge = std::max(std::abs(line[i] - line[i - 1]), std::abs(line[i + 1] - line[i]));
				if (edge <= 5.0f) continue;
				const auto [left, right, fraction] = _samples[i];
				const float value = std::lerp(solution[left], solution[right], fraction);
				const float error = value - line[i];
				++edges;
				predicted += std::abs(error) < 1.25f;
				if (edge > 12.0f) {
					++strongEdges;
					strongErrorSquared += error * error;
				}
			}
		}
		// Smooth regions also fit bicubic captures. The strongest edges must
		// agree within the rounding error of a bilinear 8-bit capture.
		const bool matchesStrongEdges = strongEdges >= 100 && strongErrorSquared <= float(strongEdges) * (0.2f * 0.2f);
		return { edges >= 200 ? float(predicted) / float(edges) : 0, matchesStrongEdges };
	}

	template<class Row>
	std::vector<Row> CreateFilters() const {
		std::vector<Row> output(_samples.size());
		std::vector<float> fitted(_diagonal.size()), sharp(_diagonal.size());
		for (UINT i = 0; i < UINT(output.size()); ++i) {
			const auto [left, right, fraction] = _samples[i];
			std::ranges::fill(fitted, 0.0f);
			std::ranges::fill(sharp, 0.0f);
			fitted[left] = 1.0f - fraction;
			fitted[right] += fraction;

			// Interpolate the reconstructed grid with a three-lobe windowed sinc.
			// Combine the interpolation and inverse into one bounded convolution.
			const double center = (double(i) + .5) * _diagonal.size() / _samples.size() - .5;
			const int origin = int(std::floor(center));
			for (int j = -2; j <= 3; ++j) {
				const double distance = std::abs(center - (origin + j));
				if (distance >= 3.0) continue;
				const double angle = std::numbers::pi * distance;
				const double weight = distance < 1e-8 ? 1.0 : std::sin(angle) / angle * (std::sin(angle / 3) / (angle / 3));
				sharp[std::clamp(origin + j, 0, int(sharp.size()) - 1)] += float(weight);
			}
			Solve(fitted);
			Solve(sharp);
			auto& row = output[i];
			const UINT taps = UINT(std::size(row.restored));
			row.begin = std::min(i > taps / 2 ? i - taps / 2 : 0, UINT(output.size()) - taps);
			float fittedSum = 0, sharpSum = 0;
			for (UINT j = 0; j < taps; ++j) {
				const auto [a, b, f] = _samples[row.begin + j];
				row.restored[j] = std::lerp(sharp[a], sharp[b], f);
				row.predicted[j] = std::lerp(fitted[a], fitted[b], f);
				sharpSum += row.restored[j];
				fittedSum += row.predicted[j];
			}
			for (UINT j = 0; j < taps; ++j) {
				row.restored[j] /= sharpSum;
				row.predicted[j] /= fittedSum;
			}
		}
		return output;
	}

private:
	std::vector<Sample> _samples;
	std::vector<float> _diagonal, _upper, _lower;
};

SIZE EstimateGrid(UINT width, UINT height, std::span<const float> rows, std::span<const float> columns) {
	// Match common bilinear fits and tolerate a one-pixel rounded width.
	constexpr std::array ratios{std::pair{2u, 1u}, std::pair{5u, 3u}, std::pair{3u, 2u},
		std::pair{4u, 3u}, std::pair{5u, 4u}, std::pair{6u, 5u}};
	float best = 0, second = 0;
	bool matchesStrongEdges = false;
	SIZE size{};
	for (const auto [numerator, denominator] : ratios) {
		const UINT originalHeight = (height * denominator + numerator / 2) / numerator;
		const GridFit fitY = BilinearGrid(originalHeight, height).FitQuality(columns);
		if (fitY.confidence < 0.80f) continue;
		const UINT widthFloor = width * denominator / numerator;
		for (UINT originalWidth = widthFloor; originalWidth <= widthFloor + 1; ++originalWidth) {
			const GridFit fitX = BilinearGrid(originalWidth, width).FitQuality(rows);
			const float quality = std::min(fitX.confidence, fitY.confidence);
			if (quality > best) {
				second = best;
				best = quality;
				matchesStrongEdges = fitX.matchesStrongEdges && fitY.matchesStrongEdges;
				size = {LONG(originalWidth), LONG(originalHeight)};
			} else if (quality > second) {
				second = quality;
			}
		}
	}
	if (best < .89f || best - second < .055f || !matchesStrongEdges) return {};
	return size;
}

}

HRESULT VnSamplingRestore::Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* source) noexcept {
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	if (desc.Width < 480 || desc.Height < 270 || uint64_t(desc.Width) * desc.Height > 1920ull * 1080 ||
		desc.SampleDesc.Count != 1 ||
		(desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)) {
		return S_FALSE;
	}
	_width = desc.Width;
	_height = desc.Height;
	_bgra = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
	_context = context;
	context->GetDevice(&_device);
	_source = source;

	HRESULT hr = _device->CreateShaderResourceView(source, nullptr, &_input);
	if (FAILED(hr)) return hr;
	const UINT dimensions[]{_width, _height, 0, 0};
	const D3D11_SUBRESOURCE_DATA data{.pSysMem = dimensions};
	const D3D11_BUFFER_DESC buffer{.ByteWidth = sizeof(dimensions), .Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_CONSTANT_BUFFER};
	if (FAILED(hr = _device->CreateBuffer(&buffer, &data, &_dimensions))) return hr;

	desc.ArraySize = desc.MipLevels = 1;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = 0;
	desc.Height = ProbeLines;
	if (FAILED(hr = _device->CreateTexture2D(&desc, nullptr, &_rows))) return hr;
	desc.Width = ProbeLines;
	desc.Height = _height;
	if (FAILED(hr = _device->CreateTexture2D(&desc, nullptr, &_columns))) return hr;
	desc.Width = _width;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.CPUAccessFlags = 0;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(hr = _device->CreateTexture2D(&desc, nullptr, &_output)) ||
		FAILED(hr = _device->CreateUnorderedAccessView(_output.Get(), nullptr, &_destination)) ||
		FAILED(hr = _device->CreateComputeShader(VnGridRestoreCompositeCS, sizeof(VnGridRestoreCompositeCS), nullptr, &_composite))) return hr;
	return S_OK;
}

HRESULT VnSamplingRestore::_SetGrid(const Grid& grid) noexcept {
	auto makeBuffer = [&](const std::vector<FilterRow>& rows, ID3D11ShaderResourceView** view) -> HRESULT {
		const D3D11_BUFFER_DESC desc{.ByteWidth = UINT(sizeof(FilterRow) * rows.size()), .Usage = D3D11_USAGE_IMMUTABLE,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = sizeof(FilterRow)};
		const D3D11_SUBRESOURCE_DATA data{.pSysMem = rows.data()};
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		HRESULT hr = _device->CreateBuffer(&desc, &data, &buffer);
		return FAILED(hr) ? hr : _device->CreateShaderResourceView(buffer.Get(), nullptr, view);
	};
	auto makeSurface = [&](DXGI_FORMAT format, Surface& surface) -> HRESULT {
		const D3D11_TEXTURE2D_DESC desc{.Width = _width, .Height = _height, .MipLevels = 1, .ArraySize = 1,
			.Format = format, .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
		HRESULT hr = _device->CreateTexture2D(&desc, nullptr, &surface.texture);
		if (FAILED(hr)) return hr;
		if (FAILED(hr = _device->CreateShaderResourceView(surface.texture.Get(), nullptr, &surface.read))) return hr;
		return _device->CreateUnorderedAccessView(surface.texture.Get(), nullptr, &surface.write);
	};
	constexpr DXGI_FORMAT workFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
	HRESULT hr;
	if (FAILED(hr = makeBuffer(grid.horizontal, &_filtersX)) || FAILED(hr = makeBuffer(grid.vertical, &_filtersY)) ||
		FAILED(hr = makeSurface(workFormat, _restoredX)) || FAILED(hr = makeSurface(workFormat, _predictedX)) ||
		FAILED(hr = makeSurface(workFormat, _restored)) || FAILED(hr = makeSurface(DXGI_FORMAT_R32_FLOAT, _residual)) ||
		FAILED(hr = _device->CreateComputeShader(VnGridRestoreHorizontalCS, sizeof(VnGridRestoreHorizontalCS), nullptr, &_horizontal)) ||
		FAILED(hr = _device->CreateComputeShader(VnGridRestoreVerticalCS, sizeof(VnGridRestoreVerticalCS), nullptr, &_vertical))) return hr;
	const UINT enabled[]{_width, _height, 1, 0};
	_context->UpdateSubresource(_dimensions.Get(), 0, nullptr, enabled, 0, 0);
	_recovered = grid.size;
	_rows.Reset();
	_columns.Reset();
	return S_OK;
}

void VnSamplingRestore::_PollGrid() noexcept {
	if (_disabled || _recovered.cx) return;
	try {
		using namespace std::chrono;
		if (_probe.valid()) {
			if (_probe.wait_for(0ms) != std::future_status::ready) return;
			const Grid grid = _probe.get();
			if (grid.size.cx) {
				if (FAILED(_SetGrid(grid))) {
					_filtersX.Reset();
					_filtersY.Reset();
					_restoredX = {};
					_predictedX = {};
					_restored = {};
					_residual = {};
					_horizontal.Reset();
					_vertical.Reset();
					_disabled = true;
				}
				return;
			}
			_nextProbe = steady_clock::now() + 2s;
		}
		if (!_copyPending) {
			if (steady_clock::now() < _nextProbe) return;
			for (UINT i = 0; i < ProbeLines; ++i) {
				const UINT x = (2 * i + 1) * _width / (2 * ProbeLines);
				const UINT y = (2 * i + 1) * _height / (2 * ProbeLines);
				const D3D11_BOX row{0, y, 0, _width, y + 1, 1};
				const D3D11_BOX column{x, 0, 0, x + 1, _height, 1};
				_context->CopySubresourceRegion(_rows.Get(), 0, 0, i, 0, _source.Get(), 0, &row);
				_context->CopySubresourceRegion(_columns.Get(), 0, i, 0, 0, _source.Get(), 0, &column);
			}
			_copyPending = true;
			return;
		}

		// Copy the few scanlines off the GPU without waiting on the render thread.
		D3D11_MAPPED_SUBRESOURCE wide{}, tall{};
		HRESULT status = _context->Map(_rows.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &wide);
		if (FAILED(status)) {
			_disabled = status != DXGI_ERROR_WAS_STILL_DRAWING;
			return;
		}
		status = _context->Map(_columns.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &tall);
		if (FAILED(status)) {
			_disabled = status != DXGI_ERROR_WAS_STILL_DRAWING;
			_context->Unmap(_rows.Get(), 0);
			return;
		}
		std::vector<float> rows, columns;
		try {
			rows.resize(size_t(_width) * ProbeLines);
			columns.resize(size_t(_height) * ProbeLines);
			auto luminance = [this](const BYTE* rgba) {
				return .2126f * rgba[_bgra ? 2 : 0] + .7152f * rgba[1] + .0722f * rgba[_bgra ? 0 : 2];
			};
			for (UINT i = 0; i < ProbeLines; ++i) {
				for (UINT x = 0; x < _width; ++x)
					rows[size_t(i) * _width + x] = luminance(static_cast<const BYTE*>(wide.pData) + i * wide.RowPitch + x * 4);
				for (UINT y = 0; y < _height; ++y)
					columns[size_t(i) * _height + y] = luminance(static_cast<const BYTE*>(tall.pData) + y * tall.RowPitch + i * 4);
			}
		} catch (...) {
			_context->Unmap(_columns.Get(), 0);
			_context->Unmap(_rows.Get(), 0);
			throw;
		}
		_context->Unmap(_columns.Get(), 0);
		_context->Unmap(_rows.Get(), 0);
		_copyPending = false;
		_probe = std::async(std::launch::async, [width = _width, height = _height, rows = std::move(rows), columns = std::move(columns)] {
			Grid grid;
			grid.size = EstimateGrid(width, height, rows, columns);
			if (grid.size.cx) {
				grid.horizontal = BilinearGrid(UINT(grid.size.cx), width).CreateFilters<FilterRow>();
				grid.vertical = BilinearGrid(UINT(grid.size.cy), height).CreateFilters<FilterRow>();
			}
			return grid;
		});
	} catch (...) {
		_disabled = true;
	}
}

bool VnSamplingRestore::Poll() noexcept {
	const bool wasActive = _recovered.cx != 0;
	_PollGrid();
	return !wasActive && _recovered.cx != 0;
}

void VnSamplingRestore::Draw() noexcept {
	if (!_recovered.cx && !_bgra) {
		_context->CopyResource(_output.Get(), _source.Get());
		return;
	}
	auto dispatch = [&](ID3D11ComputeShader* shader, const std::array<ID3D11ShaderResourceView*, 4>& sources,
		const std::array<ID3D11UnorderedAccessView*, 2>& outputs) {
		_context->CSSetShader(shader, nullptr, 0);
		_context->CSSetShaderResources(0, UINT(sources.size()), sources.data());
		_context->CSSetUnorderedAccessViews(0, UINT(outputs.size()), outputs.data(), nullptr);
		_context->Dispatch((_width + 7) / 8, (_height + 7) / 8, 1);
		ID3D11ShaderResourceView* clear[]{nullptr, nullptr, nullptr, nullptr};
		ID3D11UnorderedAccessView* clearOutputs[]{nullptr, nullptr};
		_context->CSSetUnorderedAccessViews(0, UINT(std::size(clearOutputs)), clearOutputs, nullptr);
		_context->CSSetShaderResources(0, UINT(std::size(clear)), clear);
	};
	_context->CSSetConstantBuffers(0, 1, _dimensions.GetAddressOf());
	if (!_recovered.cx) {
		dispatch(_composite.Get(), {_input.Get(), nullptr, nullptr, nullptr}, {_destination.Get(), nullptr});
		return;
	}
	dispatch(_horizontal.Get(), {_input.Get(), nullptr, nullptr, _filtersX.Get()}, {_restoredX.write.Get(), _predictedX.write.Get()});
	dispatch(_vertical.Get(), {_restoredX.read.Get(), _predictedX.read.Get(), _input.Get(), _filtersY.Get()},
		{_restored.write.Get(), _residual.write.Get()});
	dispatch(_composite.Get(), {_input.Get(), _restored.read.Get(), _residual.read.Get(), nullptr}, {_destination.Get(), nullptr});
}

}
