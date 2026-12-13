// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <d3d11_4.h>
#include <winrt/base.h>

namespace Magpie::Graphics {

// BeginDraw can hand out a subrectangle of a larger texture. Only the
// update rectangle belongs to this frame. The rest may back another visual.
// The screen origin can be negative, the target and source texels cannot.
struct DisplayBlit {
	RECT update{};
	RECT picture{};
	D3D11_BOX source{};
	std::array<RECT, 4> bars{};
	UINT count = 0;
	bool entireTarget = false;
	bool direct = false;

	static std::optional<DisplayBlit> Plan(RECT viewport, RECT image, POINT offset,
		UINT width, UINT height) noexcept {
		const int64_t viewW = int64_t(viewport.right) - viewport.left;
		const int64_t viewH = int64_t(viewport.bottom) - viewport.top;
		const int64_t imageW = int64_t(image.right) - image.left;
		const int64_t imageH = int64_t(image.bottom) - image.top;
		constexpr UINT limit = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
		if (width > limit || height > limit || imageW <= 0 || imageW > limit || imageH <= 0 || imageH > limit ||
			offset.x < 0 || offset.y < 0 || viewW <= 0 || viewH <= 0 ||
			offset.x + viewW > width || offset.y + viewH > height) return std::nullopt;

		const LONG left = (std::max)(viewport.left, image.left);
		const LONG top = (std::max)(viewport.top, image.top);
		const LONG right = (std::min)(viewport.right, image.right);
		const LONG bottom = (std::min)(viewport.bottom, image.bottom);
		if (left >= right || top >= bottom) return std::nullopt;

		DisplayBlit plan;
		plan.update = {offset.x, offset.y, LONG(offset.x + viewW), LONG(offset.y + viewH)};
		plan.picture = {offset.x + (left - viewport.left), offset.y + (top - viewport.top),
			offset.x + (right - viewport.left), offset.y + (bottom - viewport.top)};
		plan.source = {UINT(left - image.left), UINT(top - image.top), 0,
			UINT(right - image.left), UINT(bottom - image.top), 1};
		plan.entireTarget = viewW == width && viewH == height;
		plan.direct = plan.entireTarget && image.left == viewport.left && image.right == viewport.right &&
			image.top == viewport.top && image.bottom == viewport.bottom;

		const RECT& a = plan.update;
		const RECT& b = plan.picture;
		if (a.top < b.top) plan.bars[plan.count++] = {a.left, a.top, a.right, b.top};
		if (a.bottom > b.bottom) plan.bars[plan.count++] = {a.left, b.bottom, a.right, a.bottom};
		if (a.left < b.left) plan.bars[plan.count++] = {a.left, b.top, b.left, b.bottom};
		if (a.right > b.right) plan.bars[plan.count++] = {b.right, b.top, a.right, b.bottom};
		return plan;
	}

	void Copy(ID3D11DeviceContext* context, ID3D11Texture2D* target, ID3D11Texture2D* shared) const noexcept {
		if (direct) context->CopyResource(target, shared);
		else context->CopySubresourceRegion(target, 0, UINT(picture.left), UINT(picture.top), 0, shared, 0, &source);
	}
};

class Letterbox {
public:
	void Initialize(ID3D11Device* device) noexcept {
		D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
		_clearView = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options)))
			&& options.ClearView;
	}

	bool NeedsView(const DisplayBlit& plan) const noexcept {
		return plan.count && (_clearView || plan.entireTarget);
	}

	HRESULT Clear(ID3D11DeviceContext1* context, ID3D11Texture2D* target,
		ID3D11RenderTargetView* view, const DisplayBlit& plan) noexcept {
		if (!plan.count) return S_OK;
		if (!view && NeedsView(plan)) return E_POINTER;
		if (_clearView) {
			context->ClearView(view, Black, plan.bars.data(), plan.count);
			return S_OK;
		}
		if (plan.entireTarget) {
			context->ClearRenderTargetView(view, Black);
			return S_OK;
		}

		// A legacy driver without rectangle clears must not clear the atlas.
		// One opaque tile suffices regardless of the dimensions of the bars.
		if (!_tile) {
			const HRESULT hr = _PrepareTile(context);
			if (FAILED(hr)) return hr;
		}
		for (UINT i = 0; i < plan.count; ++i) {
			const RECT& bar = plan.bars[i];
			for (LONG y = bar.top; y < bar.bottom; y += Side) {
				for (LONG x = bar.left; x < bar.right; x += Side) {
					const D3D11_BOX part{0, 0, 0, UINT((std::min)(Side, bar.right - x)),
						UINT((std::min)(Side, bar.bottom - y)), 1};
					context->CopySubresourceRegion(target, 0, UINT(x), UINT(y), 0, _tile.get(), 0, &part);
				}
			}
		}
		return S_OK;
	}

private:
	HRESULT _PrepareTile(ID3D11DeviceContext1* context) noexcept {
		winrt::com_ptr<ID3D11Device> device;
		context->GetDevice(device.put());
		const D3D11_TEXTURE2D_DESC desc{Side, Side, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
			D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
		winrt::com_ptr<ID3D11Texture2D> tile;
		HRESULT hr = device->CreateTexture2D(&desc, nullptr, tile.put());
		if (FAILED(hr)) return hr;
		winrt::com_ptr<ID3D11RenderTargetView> view;
		hr = device->CreateRenderTargetView(tile.get(), nullptr, view.put());
		if (FAILED(hr)) return hr;
		context->ClearRenderTargetView(view.get(), Black);
		_tile = std::move(tile);
		return S_OK;
	}

	static constexpr FLOAT Black[]{0, 0, 0, 1};
	static constexpr LONG Side = 256;
	bool _clearView = false;
	winrt::com_ptr<ID3D11Texture2D> _tile;
};

// One update from the presenter. A swap chain can supply its cached view.
// Composition surfaces need no view or drawing state for a copy-only frame.
// The texture and any temporary view belong to this update, never to the next.
struct DisplayTarget {
	winrt::com_ptr<ID3D11Texture2D> texture;
	winrt::com_ptr<ID3D11RenderTargetView> view;
	POINT offset{};

	std::optional<DisplayBlit> Plan(RECT viewport, RECT image) const noexcept {
		if (!texture) return std::nullopt;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		return DisplayBlit::Plan(viewport, image, offset, desc.Width, desc.Height);
	}

	HRESULT Prepare(ID3D11DeviceContext1* context, Letterbox& matte,
		const DisplayBlit& blit, bool overlay) noexcept {
		if (!texture || !context) return E_POINTER;
		if (!view && (overlay || matte.NeedsView(blit))) {
			winrt::com_ptr<ID3D11Device> device;
			context->GetDevice(device.put());
			const HRESULT hr = device->CreateRenderTargetView(texture.get(), nullptr, view.put());
			if (FAILED(hr)) return hr;
		}
		if (overlay) {
			context->ClearState();
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		}
		return matte.Clear(context, texture.get(), view.get(), blit);
	}
};

} // namespace Magpie::Graphics
