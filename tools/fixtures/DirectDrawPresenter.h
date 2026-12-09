#pragma once

#include <Windows.h>
#include <ddraw.h>
#include <wrl/client.h>

class DirectDrawPresenter {
public:
    HRESULT Present(HWND window, HDC canvas, int width, int height) {
        if (!primary_) {
            const HRESULT result = CreatePrimary(window);
            if (FAILED(result)) return result;
        }
        if (!upload_ || width_ != width || height_ != height) {
            const HRESULT result = CreateUpload(width, height);
            if (FAILED(result)) return result;
        }
        if (primary_->IsLost() == DDERR_SURFACELOST || upload_->IsLost() == DDERR_SURFACELOST) {
            const HRESULT result = directDraw_->RestoreAllSurfaces();
            if (FAILED(result)) return result;
        }

        HDC dest = nullptr;
        HRESULT result = upload_->GetDC(&dest);
        if (FAILED(result)) return result;
        const BOOL copied = BitBlt(dest, 0, 0, width, height, canvas, 0, 0, SRCCOPY);
        result = upload_->ReleaseDC(dest);
        if (FAILED(result)) return result;
        if (!copied) return E_FAIL;

        POINT topLeft{};
        POINT bottomRight{width, height};
        if (!ClientToScreen(window, &topLeft) || !ClientToScreen(window, &bottomRight)) return E_FAIL;
        if (!LogicalToPhysicalPointForPerMonitorDPI(window, &topLeft) ||
            !LogicalToPhysicalPointForPerMonitorDPI(window, &bottomRight)) return E_FAIL;
        RECT area{topLeft.x, topLeft.y, bottomRight.x, bottomRight.y};
        return primary_->Blt(&area, upload_.Get(), nullptr, DDBLT_WAIT, nullptr);
    }

private:
    HRESULT CreatePrimary(HWND window) {
        Microsoft::WRL::ComPtr<IDirectDraw7> directDraw;
        HRESULT result = DirectDrawCreateEx(nullptr, reinterpret_cast<void**>(directDraw.GetAddressOf()),
            IID_IDirectDraw7, nullptr);
        if (FAILED(result)) return result;
        result = directDraw->SetCooperativeLevel(GetAncestor(window, GA_ROOT), DDSCL_NORMAL | DDSCL_NOWINDOWCHANGES);
        if (FAILED(result)) return result;

        DDSURFACEDESC2 desc{};
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS;
        desc.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
        Microsoft::WRL::ComPtr<IDirectDrawSurface7> primary;
        result = directDraw->CreateSurface(&desc, primary.GetAddressOf(), nullptr);
        if (FAILED(result)) return result;

        Microsoft::WRL::ComPtr<IDirectDrawClipper> clipper;
        result = directDraw->CreateClipper(0, clipper.GetAddressOf(), nullptr);
        if (FAILED(result)) return result;
        result = clipper->SetHWnd(0, window);
        if (FAILED(result)) return result;
        result = primary->SetClipper(clipper.Get());
        if (FAILED(result)) return result;

        directDraw_ = directDraw;
        primary_ = primary;
        return S_OK;
    }

    HRESULT CreateUpload(int width, int height) {
        DDSURFACEDESC2 desc{};
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
        desc.dwWidth = static_cast<DWORD>(width);
        desc.dwHeight = static_cast<DWORD>(height);
        desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
        Microsoft::WRL::ComPtr<IDirectDrawSurface7> upload;
        const HRESULT result = directDraw_->CreateSurface(&desc, upload.GetAddressOf(), nullptr);
        if (FAILED(result)) return result;
        upload_ = upload;
        width_ = width;
        height_ = height;
        return S_OK;
    }

    Microsoft::WRL::ComPtr<IDirectDraw7> directDraw_;
    Microsoft::WRL::ComPtr<IDirectDrawSurface7> primary_;
    Microsoft::WRL::ComPtr<IDirectDrawSurface7> upload_;
    int width_ = 0;
    int height_ = 0;
};
