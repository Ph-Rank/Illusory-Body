// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include "../../src/Magpie.Core/VnDirtyRegions.h"

namespace PlanCoverage {
using Microsoft::WRL::ComPtr;
using Graph = Magpie::VnDirtyGraph;
constexpr UINT Cells = 16, Dense = 1u << Cells;
constexpr UINT MaxPasses = Graph::MaxNetworkPasses + Graph::MaxFitPasses + 3;
constexpr UINT Batch = 128;

struct Bounds {
	UINT x, y, w, h;
	bool Includes(Bounds other) const noexcept {
		return other.x >= x && other.y >= y &&
			uint64_t(other.x) + other.w <= uint64_t(x) + w &&
			uint64_t(other.y) + other.h <= uint64_t(y) + h;
	}
};
struct Pass {
	UINT x, y, padding[2];
	Bounds sparse[4];
};
struct Dispatch { UINT x, y, z; };
struct Result {
	Pass passes[MaxPasses];
	Dispatch groups[MaxPasses];
};
static_assert(sizeof(Pass) == Graph::OriginWords * sizeof(UINT));
static_assert(sizeof(Result) == (sizeof(Pass) + 12) * MaxPasses);

struct Geometry {
	UINT w, h, outputW, outputH, fit, percent, anime, pad;
	UINT Artwork() const noexcept { return (anime ? anime : 6) + fit; }
};

inline void Require(bool ok, const char* why) {
	if (!ok) throw std::runtime_error(why);
}

struct Output {
	ComPtr<ID3D11Buffer> data;
	ComPtr<ID3D11UnorderedAccessView> view;
	void Create(ID3D11Device* device, UINT bytes) {
		D3D11_BUFFER_DESC d{bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
			D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
		Require(SUCCEEDED(device->CreateBuffer(&d, nullptr, &data)), "plan result buffer");
		D3D11_UNORDERED_ACCESS_VIEW_DESC v{};
		v.Format = DXGI_FORMAT_R32_TYPELESS;
		v.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		v.Buffer.NumElements = bytes / 4;
		v.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		Require(SUCCEEDED(device->CreateUnorderedAccessView(data.Get(), &v, &view)), "plan result UAV");
	}
};

class Planner {
public:
	Planner(ID3D11Device* device, ID3D11DeviceContext* context, bool text)
		: _context(context), _text(text) {
		ComPtr<ID3DBlob> code, error;
		const auto* source = text ? L"src/Magpie.Core/shaders/VnPlanArtworkTextCS.hlsl"
			: L"src/Magpie.Core/shaders/VnPlanArtworkCS.hlsl";
		const HRESULT hr = D3DCompileFromFile(source, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, "Plan", "cs_5_0",
			D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error);
		if (error) std::fwrite(error->GetBufferPointer(), 1, error->GetBufferSize(), stderr);
		Require(SUCCEEDED(hr), "compile production planner from the repository root");
		Require(SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
			nullptr, &_shader)), "create plan shader");

		const D3D11_BUFFER_DESC c{sizeof(Geometry), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
		const D3D11_BUFFER_DESC b{sizeof(Decisions), D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
		const D3D11_BUFFER_DESC r{Batch * sizeof(Result), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
		Require(SUCCEEDED(device->CreateBuffer(&c, nullptr, &_geometry)) &&
			SUCCEEDED(device->CreateBuffer(&b, nullptr, &_input)) &&
			SUCCEEDED(device->CreateBuffer(&r, nullptr, &_readback)), "plan test buffers");
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_UINT;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = UINT(sizeof(Decisions) / 4);
		Require(SUCCEEDED(device->CreateShaderResourceView(_input.Get(), &srv, &_bounds)), "plan bounds SRV");
		_origins.Create(device, sizeof(Result::passes));
		_arguments.Create(device, sizeof(Result::groups));
		_context->CSSetShader(_shader.Get(), nullptr, 0);
		_context->CSSetShaderResources(2, 1, _bounds.GetAddressOf());
		_context->CSSetConstantBuffers(0, 1, _geometry.GetAddressOf());
		ID3D11UnorderedAccessView* views[]{_origins.view.Get(), _arguments.view.Get()};
		_context->CSSetUnorderedAccessViews(1, 2, views, nullptr);
	}

	~Planner() { _context->ClearState(); }
	Planner(const Planner&) = delete;
	Planner& operator=(const Planner&) = delete;

	void Run(Geometry g, bool exhaustive) {
		_geometryValue = g;
		_context->UpdateSubresource(_geometry.Get(), 0, nullptr, &g, 0, 0);
		// Build an independent union oracle using single-tile direct draws.
		// No candidate binning or flattened dispatch is used by these draws.
		Issue(Dense, 0);
		Issue(0, 1);
		for (UINT i = 0; i < Cells; ++i) Issue(1u << i, 2 + i);
		Read();
		std::array<Result, Cells + 2> reference;
		std::copy_n(_results.begin(), reference.size(), reference.begin());
		const UINT passes = g.Artwork() + (_text ? 3 : 0);
		for (UINT i = 0; i < passes; ++i) {
			const auto& full = reference[0].groups[i];
			Require(full.x && full.y && full.z == (i == g.Artwork() ? 4u : 1u) &&
				reference[0].passes[i].x == 0 && reference[0].passes[i].y == 0, "dense plan");
			Require(!reference[1].groups[i].x && !reference[1].groups[i].y, "duplicate plan");
			for (UINT j = 0; j < Cells; ++j) {
				const auto& single = reference[j + 2];
				Require(single.passes[i].x != UINT_MAX && single.groups[i].x && single.groups[i].y,
					"expected a direct, nonempty reference");
			}
		}
		const UINT cases = exhaustive ? Dense : 512;
		for (UINT start = 0; start < cases; start += Batch) {
			std::array<UINT, Batch> masks{};
			for (UINT i = 0; i < Batch; ++i) {
				const UINT n = start + i;
				masks[i] = exhaustive ? n : ((n * 40507u) & (Dense - 1u));
				Issue(masks[i], i);
			}
			Read();
			for (UINT i = 0; i < Batch; ++i) {
				for (UINT j = 0; j < passes; ++j) {
					if (!Covers(_results[i], j, reference, masks[i])) {
						std::fprintf(stderr, "plan failed at mask=%04x stage=%u\n", masks[i], j);
						throw std::runtime_error("missing or out-of-range dispatch group");
					}
				}
			}
		}
		std::printf("plan checks=%u passes=%u source=%ux%u output=%ux%u\n",
			cases, passes, g.w, g.h, g.outputW, g.outputH);
	}

private:
	using Decisions = std::array<UINT, Cells * 4 + 1>;
	void Issue(UINT bits, UINT slot) {
		Decisions dirty{};
		dirty.back() = UINT(bits == Dense);
		const auto g = _geometryValue;
		for (UINT i = 0; i < Cells; ++i) {
			UINT* rect = dirty.data() + 4 * i;
			rect[0] = rect[1] = UINT_MAX;
			if (!(bits & (1u << i))) continue;
			// Hit both clipped edges and opposing sides of interior cells.
			const auto tile = [](UINT extent, UINT bin, bool last) {
				const UINT count = (extent + 15) / 16;
				return 16 * (last ? ((bin + 1) * count + 3) / 4 - 1 : (bin * count + 3) / 4);
			};
			rect[0] = tile(g.w, i % 4, (i & 1) != 0);
			rect[1] = tile(g.h, i / 4, (i & 4) != 0);
			rect[2] = std::min(g.w, rect[0] + 16);
			rect[3] = std::min(g.h, rect[1] + 16);
		}
		_context->UpdateSubresource(_input.Get(), 0, nullptr, dirty.data(), 0, 0);
		_context->Dispatch(1, 1, 1);
		const UINT offset = slot * UINT(sizeof(Result));
		_context->CopySubresourceRegion(_readback.Get(), 0, offset, 0, 0, _origins.data.Get(), 0, nullptr);
		_context->CopySubresourceRegion(_readback.Get(), 0, offset + UINT(sizeof(Result::passes)),
			0, 0, _arguments.data.Get(), 0, nullptr);
	}

	void Read() {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		Require(SUCCEEDED(_context->Map(_readback.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "read plan batch");
		std::memcpy(_results.data(), mapped.pData, sizeof(_results));
		_context->Unmap(_readback.Get(), 0);
	}

	static bool Covers(const Result& actual, UINT stage,
		const std::array<Result, Cells + 2>& ref, UINT bits) {
		const auto draw = actual.groups[stage], full = ref[0].groups[stage];
		if (!bits) return !draw.x && !draw.y && draw.z == full.z;
		if (!draw.x || !draw.y || draw.z != full.z || draw.x > 65535 || draw.y > 65535) return false;
		const auto& plan = actual.passes[stage];
		const Bounds canvas{0, 0, full.x, full.y}, direct{plan.x, plan.y, draw.x, draw.y};
		const bool split = plan.x == UINT_MAX;
		const UINT count = split ? (plan.y & 7) : 1;
		const auto* rects = split ? plan.sparse : &direct;
		if (!count || count > 4 || (split && (plan.y >> 3) != draw.x)) return false;
		uint64_t area = 0;
		for (UINT i = 0; i < count; ++i) {
			if (!rects[i].w || !rects[i].h || !canvas.Includes(rects[i])) return false;
			area += uint64_t(rects[i].w) * rects[i].h;
		}
		if (area > uint64_t(draw.x) * draw.y || area <= uint64_t(draw.x) * (draw.y - 1)) return false;
		while (bits) {
			const auto& single = ref[std::countr_zero(bits) + 2];
			const auto& a = single.passes[stage];
			const auto b = single.groups[stage];
			bool covered = false;
			for (UINT i = 0; i < count; ++i) {
				if (rects[i].Includes({a.x, a.y, b.x, b.y})) covered = true;
			}
			if (!covered) return false;
			bits &= bits - 1;
		}
		return true;
	}

	ID3D11DeviceContext* _context;
	bool _text;
	Geometry _geometryValue{};
	ComPtr<ID3D11ComputeShader> _shader;
	ComPtr<ID3D11Buffer> _geometry, _input, _readback;
	ComPtr<ID3D11ShaderResourceView> _bounds;
	Output _origins, _arguments;
	std::array<Result, Batch> _results{};
};

inline void Exercise(ID3D11Device* device, ID3D11DeviceContext* context, bool exhaustive) {
	{
		Planner plan(device, context, true);
		plan.Run({1921, 1089, 2882, 1634, 2, 60, 8, 0}, exhaustive);
		plan.Run({1279, 719, 1920, 1079, 1, 60, 4, 0}, exhaustive);
		plan.Run({1357, 833, 1920, 1179, 1, 60, 0, 0}, exhaustive);
		// Multiple text strides, non-square tiles and the largest source
		// width accepted by a network that creates an exact 2x texture.
		plan.Run({165, 2171, 254, 3342, 1, 60, 4, 0}, exhaustive);
		plan.Run({8192, 4608, 16384, 9216, 0, 60, 8, 0}, exhaustive);
	}
	Planner(device, context, false).Run({889, 509, 1778, 1018, 0, 60, 8, 0}, exhaustive);
}
} // namespace PlanCoverage
