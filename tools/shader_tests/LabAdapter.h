// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "DeviceResources.h"
#include "ScalingWindow.h"
#include <stdexcept>
#include <string_view>

namespace Vn::Lab {

inline Magpie::GraphicsCardId RequestedAdapter(std::wstring_view token) {
    if (token == L"auto") return {};
    const bool software = token == L"warp";
    const UINT vendor = software ? 0x1414 : token == L"intel" ? 0x8086 :
                        token == L"nvidia" ? 0x10de : token == L"amd" ? 0x1002 : 0;
    if (!vendor) throw std::invalid_argument("Unknown DXGI adapter selection");
    winrt::com_ptr<IDXGIFactory4> factory;
    winrt::check_hresult(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())));
    for (UINT index = 0; ; ++index) {
        winrt::com_ptr<IDXGIAdapter1> adapter;
        const HRESULT hr = factory->EnumAdapters1(index, adapter.put());
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        winrt::check_hresult(hr);
        DXGI_ADAPTER_DESC1 desc{};
        winrt::check_hresult(adapter->GetDesc1(&desc));
        if (desc.VendorId == vendor && bool(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == software)
            return {int(index), desc.VendorId, desc.DeviceId};
    }
    throw std::runtime_error("Requested adapter is absent from DXGI enumeration");
}

inline DXGI_ADAPTER_DESC3 InitializeAdapter(Magpie::DeviceResources& resources, std::wstring_view name) {
    const auto selected = RequestedAdapter(name);
    // These standalone processes configure their own mutable options before any device exists.
    auto& options = const_cast<Magpie::ScalingOptions&>(Magpie::ScalingWindow::Get().Options());
    options.graphicsCardId = selected;
    if (!resources.Initialize(false)) throw std::runtime_error("Could not initialize the native D3D11 device");
    DXGI_ADAPTER_DESC3 actual{};
    winrt::check_hresult(resources.GetGraphicsAdapter()->GetDesc3(&actual));
    if (selected.idx >= 0 && (selected.vendorId != actual.VendorId || selected.deviceId != actual.DeviceId))
        throw std::runtime_error("The native D3D11 device fell back to a different adapter");
    return actual;
}

}
