// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "VnSharedTexture.h"

namespace Magpie {

// The published texture contains just the fitted picture. Its selected capture
// rectangle is relative to the top-level window's client in physical pixels.
struct VnSharedViewportInfo {
	HWND source = nullptr;
	DWORD sourcePid = 0;
	SIZE client{};
	RECT captured{};
};

class VnSharedViewportManifest final {
public:
	VnSharedViewportManifest() = default;
	~VnSharedViewportManifest();
	VnSharedViewportManifest(const VnSharedViewportManifest&) = delete;
	VnSharedViewportManifest& operator=(const VnSharedViewportManifest&) = delete;

	HRESULT Create(const wchar_t* path) noexcept;
	HRESULT Write(const VnSharedTextureInfo& texture, const VnSharedViewportInfo& viewport) noexcept;
	void Clear() noexcept;

private:
	HANDLE _file = INVALID_HANDLE_VALUE;
};

// Use the accompanying current texture manifest's identity. A stale descriptor
// must not control a different output or source after a reconnect.
HRESULT VnReadSharedViewport(const wchar_t* path, const VnSharedTextureInfo& texture,
	DWORD producerPid, VnSharedViewportInfo& viewport) noexcept;

}
