//
// Copyright 2016 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//

// NativeWindow11Win32.cpp: Implementation of NativeWindow11 using win32 window APIs.

#include "libANGLE/renderer/d3d/d3d11/win32/NativeWindow11Win32.h"
#include "libANGLE/renderer/d3d/d3d11/renderer11_utils.h"

#include "common/debug.h"

// This header must be included before dcomp.h.
#include <initguid.h>

#include <dcomp.h>

// carnelian diagnostic: opt-in trace (WEBKIT_TRACE_DIR/angle-present.txt, same topic file as
// SwapChain11.cpp) so every run says which present model its swap chain was created with.
#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace
{
// carnelian: honor the WEBKIT_TRACE_TOPICS allowlist (same token-loop semantics as the guarded
// diagnosticTraceFile copies).
static bool carnelianTraceTopicAllowed(const char* topic)
{
    static const char* topics = getenv("WEBKIT_TRACE_TOPICS");
    if (!topics || !*topics)
        return true;
    size_t n = strlen(topic);
    for (const char* t = topics; *t;) {
        const char* comma = strchr(t, ',');
        size_t len = comma ? static_cast<size_t>(comma - t) : strlen(t);
        if (len == n && !strncmp(t, topic, n))
            return true;
        if (!comma)
            break;
        t = comma + 1;
    }
    return false;
}

FILE *carnelianNativeWindowTraceFile()
{
    static const char *directory = getenv("WEBKIT_TRACE_DIR");
    if (!directory || !*directory)
        return nullptr;
    if (!carnelianTraceTopicAllowed("angle-present"))
        return nullptr;
    char path[1024];
    snprintf(path, sizeof(path), "%s/angle-present.txt", directory);
    return fopen(path, "a");
}
} // namespace


namespace rx
{

NativeWindow11Win32::NativeWindow11Win32(EGLNativeWindowType window,
                                         bool hasAlpha,
                                         bool directComposition)
    : NativeWindow11(window), mDirectComposition(directComposition), mHasAlpha(hasAlpha)
{}

NativeWindow11Win32::~NativeWindow11Win32()
{
    if (FILE *file = carnelianNativeWindowTraceFile())
    {
        fprintf(file, "angle nativewindow dtor this=%p hwnd=%p\n", static_cast<void*>(this), static_cast<void*>(getNativeWindow()));
        fclose(file);
    }
}

bool NativeWindow11Win32::initialize()
{
    return true;
}

bool NativeWindow11Win32::getClientRect(LPRECT rect) const
{
    return GetClientRect(getNativeWindow(), rect) == TRUE;
}

bool NativeWindow11Win32::isIconic() const
{
    return IsIconic(getNativeWindow()) == TRUE;
}

HRESULT NativeWindow11Win32::createSwapChain(ID3D11Device *device,
                                             IDXGIFactory *factory,
                                             DXGI_FORMAT format,
                                             UINT width,
                                             UINT height,
                                             UINT samples,
                                             angle::ComPtr<IDXGISwapChain> *swapChain)
{
    if (device == nullptr || factory == nullptr || swapChain == nullptr || width == 0 ||
        height == 0)
    {
        return E_INVALIDARG;
    }

    if (mDirectComposition)
    {
        HMODULE dcomp = ::GetModuleHandle(TEXT("dcomp.dll"));
        if (!dcomp)
        {
            return E_INVALIDARG;
        }

        typedef HRESULT(WINAPI * PFN_DCOMPOSITION_CREATE_DEVICE)(
            IDXGIDevice * dxgiDevice, REFIID iid, void **dcompositionDevice);
        PFN_DCOMPOSITION_CREATE_DEVICE createDComp =
            reinterpret_cast<PFN_DCOMPOSITION_CREATE_DEVICE>(
                GetProcAddress(dcomp, "DCompositionCreateDevice"));
        if (!createDComp)
        {
            return E_INVALIDARG;
        }

        if (!mDevice)
        {
            angle::ComPtr<IDXGIDevice> dxgiDevice =
                angle::DynamicCastComObject<IDXGIDevice>(device);
            HRESULT result = createDComp(dxgiDevice.Get(), IID_PPV_ARGS(&mDevice));

            if (FAILED(result))
            {
                return result;
            }
        }

        if (!mCompositionTarget)
        {
            HRESULT result =
                mDevice->CreateTargetForHwnd(getNativeWindow(), TRUE, &mCompositionTarget);
            if (FAILED(result))
            {
                return result;
            }
        }

        if (!mVisual)
        {
            HRESULT result = mDevice->CreateVisual(&mVisual);
            if (FAILED(result))
            {
                return result;
            }
        }

        angle::ComPtr<IDXGIFactory2> factory2 = angle::DynamicCastComObject<IDXGIFactory2>(factory);
        DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
        swapChainDesc.Width                 = width;
        swapChainDesc.Height                = height;
        swapChainDesc.Format                = format;
        swapChainDesc.Stereo                = FALSE;
        swapChainDesc.SampleDesc.Count      = 1;
        swapChainDesc.SampleDesc.Quality    = 0;
        swapChainDesc.BufferUsage =
            DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_BACK_BUFFER | DXGI_USAGE_SHADER_INPUT;
        swapChainDesc.BufferCount = 2;
        swapChainDesc.Scaling     = DXGI_SCALING_STRETCH;
        swapChainDesc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        swapChainDesc.AlphaMode =
            mHasAlpha ? DXGI_ALPHA_MODE_PREMULTIPLIED : DXGI_ALPHA_MODE_IGNORE;
        swapChainDesc.Flags         = 0;
        angle::ComPtr<IDXGISwapChain1> swapChain1;
        HRESULT result =
            factory2->CreateSwapChainForComposition(device, &swapChainDesc, nullptr, &swapChain1);
        if (SUCCEEDED(result))
        {
            mVisual->SetContent(swapChain1.Get());
            mCompositionTarget->SetRoot(mVisual.Get());
            *swapChain = std::move(swapChain1);
        }
        return result;
    }

    // Use IDXGIFactory2::CreateSwapChainForHwnd if DXGI 1.2 is available.
    //
    // carnelian: the default here is the flip model (DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 2 buffers),
    // not the bitblt model this branch originally created (DXGI_SWAP_EFFECT_SEQUENTIAL, 1 buffer).
    // A single-buffer bitblt chain has no present queue: every Present waits for the previous blt
    // and for the DWM composition that still holds the one front buffer, which measured on this box
    // as IDXGISwapChain1::Present1 blocking 6-15 ms per swap under GPU load and 25-88 ms at video
    // rendition up-switches (trace: WEBKIT_TRACE_DIR/angle-present.txt, runs rend27trace-vp9angle*).
    // Flip presents queue instead of blt, so a loaded GPU delays frames rather than blocking the
    // repaint thread, and it removes the full back-buffer blt copy every present. Set
    // WEBKIT_ANGLE_BITBLT_PRESENT=1 to get the old single-buffer bitblt chain back for comparison.
    angle::ComPtr<IDXGIFactory2> factory2 = angle::DynamicCastComObject<IDXGIFactory2>(factory);
    if (factory2 != nullptr)
    {
        // carnelian issues.md row 59: bitblt is the default now. the flip model permanently stops
        // gdi drawing to the hwnd from reaching the screen after the first present, so every page
        // that left accelerated compositing mode froze on the last presented frame; the bitblt model
        // keeps gdi working, and with multiple buffers (above) its presents queue and measured the
        // same 60/s at the same sub-millisecond cost as flip on this box. WEBKIT_ANGLE_FLIP_PRESENT=1
        // gets the flip model back for comparison measurements only - it cannot support ac<->non-ac
        // transitions.
        const bool bitbltPresent = getenv("WEBKIT_ANGLE_FLIP_PRESENT") == nullptr;
        DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
        swapChainDesc.Width                 = width;
        swapChainDesc.Height                = height;
        swapChainDesc.Format                = format;
        swapChainDesc.Stereo                = FALSE;
        swapChainDesc.SampleDesc.Count      = samples;
        swapChainDesc.SampleDesc.Quality    = 0;
        swapChainDesc.BufferUsage =
            DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_BACK_BUFFER;
        // carnelian issues.md row 59: the bitblt model keeps GDI drawing to the hwnd visible (the
        // flip model permanently stops it after the first present, which froze every page that
        // left accelerated compositing mode on the last presented frame), but a single-buffer
        // bitblt chain has no present queue and its Present blocked on this box, stalling the
        // whole video path. multi-buffer SEQUENTIAL queues presents like the flip model does
        // while staying in the GDI-compatible bitblt model. WEBKIT_ANGLE_BITBLT_BUFFERS overrides
        // the count for measurement.
        static const UINT bitbltBuffers = [] {
            const char* value = getenv("WEBKIT_ANGLE_BITBLT_BUFFERS");
            if (!value || !*value)
                return 3u;
            unsigned parsed = static_cast<unsigned>(atoi(value));
            return parsed >= 1 && parsed <= 8 ? parsed : 3u;
        }();
        swapChainDesc.BufferCount = bitbltPresent ? bitbltBuffers : 2;
        swapChainDesc.Scaling     = DXGI_SCALING_STRETCH;
        swapChainDesc.SwapEffect =
            bitbltPresent ? DXGI_SWAP_EFFECT_SEQUENTIAL : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        swapChainDesc.AlphaMode = bitbltPresent ? DXGI_ALPHA_MODE_UNSPECIFIED : DXGI_ALPHA_MODE_IGNORE;
        swapChainDesc.Flags     = 0;
        angle::ComPtr<IDXGISwapChain1> swapChain1;
        HRESULT result = factory2->CreateSwapChainForHwnd(device, getNativeWindow(), &swapChainDesc,
                                                          nullptr, nullptr, &swapChain1);
        if (FILE *file = carnelianNativeWindowTraceFile())
        {
            fprintf(file, "angle swapchain: pid=%d tid=%u hwnd %dx%d bitblt=%d buffers=%d effect=%d hr=0x%08x\n",
                    GetCurrentProcessId(), GetCurrentThreadId(), width, height, bitbltPresent ? 1 : 0,
                    swapChainDesc.BufferCount, static_cast<int>(swapChainDesc.SwapEffect),
                    static_cast<unsigned>(result));
            fclose(file);
        }
        if (SUCCEEDED(result))
        {
            factory2->MakeWindowAssociation(getNativeWindow(), DXGI_MWA_NO_ALT_ENTER);
            *swapChain = std::move(swapChain1);
        }
        return result;
    }

    DXGI_SWAP_CHAIN_DESC swapChainDesc               = {};
    swapChainDesc.BufferCount                        = 1;
    swapChainDesc.BufferDesc.Format                  = format;
    swapChainDesc.BufferDesc.Width                   = width;
    swapChainDesc.BufferDesc.Height                  = height;
    swapChainDesc.BufferDesc.Scaling                 = DXGI_MODE_SCALING_UNSPECIFIED;
    swapChainDesc.BufferDesc.ScanlineOrdering        = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
    swapChainDesc.BufferDesc.RefreshRate.Numerator   = 0;
    swapChainDesc.BufferDesc.RefreshRate.Denominator = 1;
    swapChainDesc.BufferUsage =
        DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_BACK_BUFFER;
    swapChainDesc.Flags              = 0;
    swapChainDesc.OutputWindow       = getNativeWindow();
    swapChainDesc.SampleDesc.Count   = samples;
    swapChainDesc.SampleDesc.Quality = 0;
    swapChainDesc.Windowed           = TRUE;
    swapChainDesc.SwapEffect         = DXGI_SWAP_EFFECT_DISCARD;

    angle::ComPtr<IDXGISwapChain> newSwapChain;
    HRESULT result = factory->CreateSwapChain(device, &swapChainDesc, &newSwapChain);
    if (SUCCEEDED(result))
    {
        factory->MakeWindowAssociation(getNativeWindow(), DXGI_MWA_NO_ALT_ENTER);
        *swapChain = std::move(newSwapChain);
    }
    return result;
}

void NativeWindow11Win32::commitChange()
{
    if (mDevice)
    {
        mDevice->Commit();
    }
}

// static
bool NativeWindow11Win32::IsValidNativeWindow(EGLNativeWindowType window)
{
    return IsWindow(window) == TRUE;
}
}  // namespace rx
