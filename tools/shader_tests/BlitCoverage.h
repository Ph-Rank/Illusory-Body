// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../../src/Magpie.Core/DisplayBlit.h"
#include "../../src/Magpie.Core/include/OutputAlignment.h"
#include <climits>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace BlitCoverage {

using Magpie::AlignOutput;
using Magpie::Graphics::DisplayBlit;
using Magpie::Graphics::Letterbox;
using Magpie::OutputAlignment;

inline void Require(bool ok, const char* message) {
	if (!ok) throw std::runtime_error(message);
}

inline bool Inside(const RECT& rect, LONG x, LONG y) {
	return rect.left <= x && x < rect.right && rect.top <= y && y < rect.bottom;
}

inline void CheckGeometry() {
	const RECT unit{0, 0, 1, 1};
	Require(!DisplayBlit::Plan(unit, unit, {-1, 0}, 16, 16) &&
		!DisplayBlit::Plan(unit, unit, {16, 16}, 16, 16) &&
		!DisplayBlit::Plan(unit, RECT{4, 5, 6, 7}, {}, 16, 16) &&
		!DisplayBlit::Plan(unit, RECT{}, {}, 16, 16) &&
		!DisplayBlit::Plan(RECT{LONG_MIN, 0, LONG_MAX, 1}, unit, {}, 16, 16) &&
		!DisplayBlit::Plan(unit, RECT{LONG_MIN, 0, LONG_MAX, 1}, {}, 16, 16), "invalid display bounds");
	UINT cases = 0;
	for (LONG w = 1; w <= 8; ++w) for (LONG h = 1; h <= 6; ++h)
	for (LONG sx = 1; sx <= 11; ++sx) for (LONG sy = 1; sy <= 8; ++sy)
	for (int a = 0; a < int(OutputAlignment::COUNT); ++a) for (LONG pad : {0L, 2L}) {
		const RECT view{-5, -4, w - 5, h - 4};
		const auto image = AlignOutput(view, {sx, sy}, OutputAlignment(a));
		const auto plan = DisplayBlit::Plan(view, image, {pad, pad}, w + 2 * pad, h + 2 * pad);
		Require(plan && plan->count <= 4 && plan->direct == (!pad && w == sx && h == sy), "display plan");
		Require(plan->source.right - plan->source.left == UINT(plan->picture.right - plan->picture.left) &&
			plan->source.bottom - plan->source.top == UINT(plan->picture.bottom - plan->picture.top), "blit extent");
		for (LONG y = 0; y < h + 2 * pad; ++y) for (LONG x = 0; x < w + 2 * pad; ++x) {
			const LONG px = x - pad + view.left, py = y - pad + view.top;
			const bool update = Inside(view, px, py);
			const bool content = update && Inside(image, px, py);
			unsigned bars = 0;
			for (UINT i = 0; i < plan->count; ++i) bars += Inside(plan->bars[i], x, y);
			Require(Inside(plan->picture, x, y) == content && bars == unsigned(update && !content), "overlap or hole");
			if (content) Require(x - plan->picture.left + LONG(plan->source.left) == px - image.left &&
				y - plan->picture.top + LONG(plan->source.top) == py - image.top, "clipped source texel");
		}
		++cases;
	}
	std::printf("display layouts=%u\n", cases);
}

inline void CheckPixels(ID3D11Device* device, ID3D11DeviceContext1* context) {
	struct Surface { LONG w, h, imageW, imageH, dx, dy; };
	constexpr Surface samples[]{
		{617, 393, 31, 17, 7, 11}, {7, 11, 15, 19, 3, 8}, {319, 201, 202, 243, 0, 0},
		{129, 71, 129, 71, 0, 0}, {35, 18, 35, 18, 9, 1}, {127, 95, 90, 63, 0, 0}
	};
	Letterbox normal, legacy;
	normal.Initialize(device);
	uint64_t verified = 0;
	for (const auto& [w, h, iw, ih, dx, dy] : samples) {
		const RECT view{-1920, 57, -1920 + w, 57 + h};
		const UINT tw = UINT(w + dx * 3), th = UINT(h + dy * 3);
		D3D11_TEXTURE2D_DESC desc{tw, th, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
			D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
		winrt::com_ptr<ID3D11Texture2D> target, staging, source;
		winrt::com_ptr<ID3D11RenderTargetView> viewTarget;
		Require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, target.put())) &&
			SUCCEEDED(device->CreateRenderTargetView(target.get(), nullptr, viewTarget.put())), "display texture");
		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		Require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, staging.put())), "display readback");

		std::vector<uint32_t> pixels(iw * ih);
		for (UINT i = 0; i < UINT(pixels.size()); ++i) pixels[i] = 0xff000001u + i;
		const D3D11_SUBRESOURCE_DATA initial{pixels.data(), UINT(iw) * 4, 0};
		desc = {UINT(iw), UINT(ih), 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
			D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
		Require(SUCCEEDED(device->CreateTexture2D(&desc, &initial, source.put())), "display pattern");
		// Try the presenter's cached RTV, an unbound composition texture
		// and the non-isolated path which needs a view to draw its overlay.
		for (int mode = 0; mode < 3; ++mode) {
			for (auto* brush : {&normal, &legacy}) for (int a = 0; a < int(OutputAlignment::COUNT); ++a) {
				const auto image = AlignOutput(view, {iw, ih}, OutputAlignment(a));
				Magpie::Graphics::DisplayTarget frame;
				Require(!frame.Plan(view, image), "a frame without a texture cannot be presented");
				frame.texture = target;
				frame.offset = {dx, dy};
				const bool cached = mode == 0, overlay = mode == 2;
				if (cached) frame.view = viewTarget;
				auto blit = frame.Plan(view, image);
				Require(blit.has_value(), "display layout");
				constexpr FLOAT sentinel[]{1, 0, 1, 1};
				context->ClearRenderTargetView(viewTarget.get(), sentinel);
				context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
				Require(frame.Prepare(context, *brush, *blit, overlay) == S_OK, "prepare display target");
				Require(bool(frame.view) == (cached || overlay || brush->NeedsView(*blit)), "view lifetime");
				Require(!cached || frame.view.get() == viewTarget.get(), "lost cached view");
				D3D11_PRIMITIVE_TOPOLOGY actual{};
				context->IAGetPrimitiveTopology(&actual);
				Require(actual == (overlay ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP :
					D3D11_PRIMITIVE_TOPOLOGY_LINELIST), "unexpected pipeline state");
				blit->Copy(context, target.get(), source.get());
				context->CopyResource(staging.get(), target.get());
				D3D11_MAPPED_SUBRESOURCE mapped{};
				Require(SUCCEEDED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)), "map display result");
				bool valid = true;
				for (LONG y = 0; y < LONG(th); ++y) {
					const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) +
						size_t(y) * mapped.RowPitch);
					for (LONG x = 0; x < LONG(tw); ++x) {
						const LONG px = x - dx + view.left, py = y - dy + view.top;
						uint32_t expected = 0xffff00ffu;
						if (Inside(view, px, py)) expected = Inside(image, px, py) ?
							pixels[(py - image.top) * iw + px - image.left] : 0xff000000u;
						valid &= row[x] == expected;
					}
				}
				context->Unmap(staging.get(), 0);
				Require(valid, "display crop, bars or adjacent surface corrupted");
				verified += uint64_t(tw) * th;
			}
		}
	}
	std::printf("display verified_pixels=%llu\n", static_cast<unsigned long long>(verified));
}

} // namespace BlitCoverage
