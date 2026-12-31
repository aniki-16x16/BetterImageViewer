#include "renderer.h"

namespace biv {

namespace {

HRESULT CreateD3D11DeviceWithType(
    D3D_DRIVER_TYPE driverType,
    ComPtr<ID3D11Device>& outDevice,
    ComPtr<ID3D11DeviceContext>& outContext) {
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED;
    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
    };
    D3D_FEATURE_LEVEL createdLevel = D3D_FEATURE_LEVEL_11_0;
    return D3D11CreateDevice(
        nullptr,
        driverType,
        nullptr,
        flags,
        featureLevels,
        static_cast<UINT>(std::size(featureLevels)),
        D3D11_SDK_VERSION,
        &outDevice,
        &createdLevel,
        &outContext);
}

} // namespace

Renderer::~Renderer() {
    Shutdown();
}

bool Renderer::Initialize(HWND hwnd, UINT dpi) {
    shuttingDown_.store(false, std::memory_order_release);
    hwnd_ = hwnd;
    dpi_ = (dpi > 0) ? static_cast<float>(dpi) : 96.0f;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    pixelWidth_ = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    pixelHeight_ = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

    D2D1_FACTORY_OPTIONS options{};
    HRESULT hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory1),
        &options,
        reinterpret_cast<void**>(d2dFactory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwriteFactory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    if (!CreateTextFormats()) {
        return false;
    }

    // Create device-independent DirectComposition visual host (< 0.5 ms).
    // Passing nullptr allows seamlessly swapping WARP -> Hardware composition swap chains!
    InitDirectCompositionHost();

    // Fast path (~2 ms): Bring up WARP D3D11 immediately so full UI controls and decoded
    // images render within ~15 ms of double-click, avoiding 1s+ GPU driver cold-load stalls
    // (such as Intel Arc shader compiler DLL initialization).
    ComPtr<ID3D11Device> initialDev;
    ComPtr<ID3D11DeviceContext> initialCtx;
    bool startedOnWarp = false;

    if (SUCCEEDED(CreateD3D11DeviceWithType(D3D_DRIVER_TYPE_WARP, initialDev, initialCtx)) && initialDev) {
        if (AdoptD3DDevice(initialDev, initialCtx, /*isWarp=*/true, /*deferDCompCommit=*/false)) {
            startedOnWarp = true;
        }
    }

    // Fallback if WARP is unavailable: initialize Hardware D3D11 synchronously
    if (!startedOnWarp) {
        initialDev.Reset();
        initialCtx.Reset();
        if (FAILED(CreateD3D11DeviceWithType(D3D_DRIVER_TYPE_HARDWARE, initialDev, initialCtx)) ||
            !AdoptD3DDevice(initialDev, initialCtx, /*isWarp=*/false, /*deferDCompCommit=*/false)) {
            return false;
        }
    }

    return true;
}

void Renderer::StartAsyncHardwareInit() {
    if (!isWarp_) return;
    JoinAsyncHardwareInit();
    HWND notifyHwnd = hwnd_;
    hwInitThread_ = std::thread([this, notifyHwnd]() {
        ComPtr<ID3D11Device> hwDev;
        ComPtr<ID3D11DeviceContext> hwCtx;
        HRESULT hr = CreateD3D11DeviceWithType(D3D_DRIVER_TYPE_HARDWARE, hwDev, hwCtx);
        if (SUCCEEDED(hr) && hwDev && !shuttingDown_.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(hwMutex_);
                pendingHwDevice_ = std::move(hwDev);
                pendingHwContext_ = std::move(hwCtx);
            }
            if (!shuttingDown_.load(std::memory_order_acquire) && notifyHwnd) {
                PostMessageW(notifyHwnd, WM_APP_GPU_READY, 0, 0);
            }
        }
    });
}

void Renderer::JoinAsyncHardwareInit() {
    if (hwInitThread_.joinable()) {
        hwInitThread_.join();
    }
}

bool Renderer::UpgradeToHardwareDevice() {
    ComPtr<ID3D11Device> hwDev;
    ComPtr<ID3D11DeviceContext> hwCtx;
    {
        std::lock_guard<std::mutex> lock(hwMutex_);
        hwDev = std::move(pendingHwDevice_);
        hwCtx = std::move(pendingHwContext_);
    }
    JoinAsyncHardwareInit();

    if (!hwDev || !hwCtx || !isWarp_) {
        return false;
    }

    RECT rc{};
    if (hwnd_ && GetClientRect(hwnd_, &rc)) {
        pixelWidth_ = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
        pixelHeight_ = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
    }

    return AdoptD3DDevice(std::move(hwDev), std::move(hwCtx), /*isWarp=*/false, /*deferDCompCommit=*/usingDComp_);
}

void Renderer::Shutdown() {
    shuttingDown_.store(true, std::memory_order_release);
    JoinAsyncHardwareInit();
    {
        std::lock_guard<std::mutex> lock(hwMutex_);
        pendingHwDevice_.Reset();
        pendingHwContext_.Reset();
    }

    ReleaseDeviceResources(/*releaseDCompHost=*/true);
    textUi_.Reset();
    textUiCentered_.Reset();
    textSmall_.Reset();
    textTitle_.Reset();
    textMono_.Reset();
    dwriteFactory_.Reset();
    d2dFactory_.Reset();
}

bool Renderer::InitDirectCompositionHost() {
    usingDComp_ = false;
    dcompVisual_.Reset();
    dcompTarget_.Reset();
    dcompDevice_.Reset();

    if (!hwnd_) return false;

    if (SUCCEEDED(DCompositionCreateDevice(
            nullptr,
            __uuidof(IDCompositionDevice),
            reinterpret_cast<void**>(dcompDevice_.ReleaseAndGetAddressOf()))) &&
        dcompDevice_ &&
        SUCCEEDED(dcompDevice_->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_)) &&
        SUCCEEDED(dcompDevice_->CreateVisual(&dcompVisual_)) &&
        SUCCEEDED(dcompTarget_->SetRoot(dcompVisual_.Get()))) {
        usingDComp_ = true;
        return true;
    }

    dcompVisual_.Reset();
    dcompTarget_.Reset();
    dcompDevice_.Reset();
    return false;
}

void Renderer::ReleaseDeviceResources(bool releaseDCompHost) {
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    checkerLightBrush_.Reset();
    checkerDarkBrush_.Reset();
    sharedBrush_.Reset();

    retiredSwapChain_.Reset();
    swapChain_.Reset();

    if (releaseDCompHost) {
        dcompVisual_.Reset();
        dcompTarget_.Reset();
        dcompDevice_.Reset();
        usingDComp_ = false;
    }

    d2dContext_.Reset();
    d2dDevice_.Reset();
    dxgiDevice_.Reset();
    d3dContext_.Reset();
    d3dDevice_.Reset();
    pendingDCompSwap_ = false;
}

bool Renderer::AdoptD3DDevice(
    ComPtr<ID3D11Device> device,
    ComPtr<ID3D11DeviceContext> context,
    bool isWarp,
    bool deferDCompCommit) {
    if (!device || !context || !d2dFactory_) {
        return false;
    }

    ComPtr<IDXGIDevice1> newDxgi;
    if (FAILED(device.As(&newDxgi)) || !newDxgi) {
        return false;
    }
    newDxgi->SetMaximumFrameLatency(1);

    ComPtr<ID2D1Device> newD2dDev;
    if (FAILED(d2dFactory_->CreateDevice(newDxgi.Get(), &newD2dDev)) || !newD2dDev) {
        return false;
    }

    ComPtr<ID2D1DeviceContext> newD2dCtx;
    if (FAILED(newD2dDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &newD2dCtx)) || !newD2dCtx) {
        return false;
    }

    // Keep old composition swap chain alive on screen until the first frame of the new
    // Hardware swap chain is rendered and presented, guaranteeing a zero-flicker transition.
    if (deferDCompCommit && usingDComp_ && swapChain_) {
        retiredSwapChain_ = std::move(swapChain_);
    } else {
        retiredSwapChain_.Reset();
    }

    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    checkerLightBrush_.Reset();
    checkerDarkBrush_.Reset();
    sharedBrush_.Reset();
    swapChain_.Reset();
    if (!usingDComp_ && d3dContext_) {
        d3dContext_->Flush();
    }

    d3dDevice_ = std::move(device);
    d3dContext_ = std::move(context);
    dxgiDevice_ = std::move(newDxgi);
    d2dDevice_ = std::move(newD2dDev);
    d2dContext_ = std::move(newD2dCtx);
    isWarp_ = isWarp;

    d2dContext_->SetDpi(dpi_, dpi_);
    d2dContext_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    maxBitmapDim_ = d2dContext_->GetMaximumBitmapSize();
    if (maxBitmapDim_ == 0) {
        maxBitmapDim_ = 16384;
    }

    d2dContext_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &sharedBrush_);
    CreateCheckerboardResources();

    return CreateSwapChainForCurrentDevice(deferDCompCommit);
}

bool Renderer::CreateSwapChainForCurrentDevice(bool deferDCompCommit) {
    if (!dxgiDevice_ || !d3dDevice_ || !hwnd_) return false;

    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice_->GetAdapter(&adapter)) || !adapter) {
        return false;
    }

    ComPtr<IDXGIFactory2> dxgiFactory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&dxgiFactory))) || !dxgiFactory) {
        return false;
    }

    // 1. Primary path: DirectComposition + DXGI Flip-Model SwapChain
    if (usingDComp_ && dcompDevice_ && dcompVisual_) {
        DXGI_SWAP_CHAIN_DESC1 compDesc{};
        compDesc.Width = std::max<UINT>(1, pixelWidth_);
        compDesc.Height = std::max<UINT>(1, pixelHeight_);
        compDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        compDesc.Stereo = FALSE;
        compDesc.SampleDesc.Count = 1;
        compDesc.SampleDesc.Quality = 0;
        compDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        compDesc.BufferCount = 2;
        compDesc.Scaling = DXGI_SCALING_STRETCH;
        compDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        compDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        HRESULT hr = dxgiFactory->CreateSwapChainForComposition(
            d3dDevice_.Get(),
            &compDesc,
            nullptr,
            &swapChain_);
        if (FAILED(hr)) {
            compDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            hr = dxgiFactory->CreateSwapChainForComposition(
                d3dDevice_.Get(),
                &compDesc,
                nullptr,
                &swapChain_);
        }

        if (SUCCEEDED(hr) && swapChain_) {
            if (deferDCompCommit) {
                pendingDCompSwap_ = true;
            } else {
                pendingDCompSwap_ = false;
                if (FAILED(dcompVisual_->SetContent(swapChain_.Get())) ||
                    FAILED(dcompDevice_->Commit())) {
                    swapChain_.Reset();
                    dcompVisual_.Reset();
                    dcompTarget_.Reset();
                    dcompDevice_.Reset();
                    usingDComp_ = false;
                }
            }
        } else {
            retiredSwapChain_.Reset();
            dcompVisual_.Reset();
            dcompTarget_.Reset();
            dcompDevice_.Reset();
            usingDComp_ = false;
        }
    }

    // 2. Fallback path for environments without DirectComposition (e.g. legacy Win10 RDP/VMs)
    if (!usingDComp_) {
        pendingDCompSwap_ = false;
        retiredSwapChain_.Reset();

        DXGI_SWAP_CHAIN_DESC1 hwndDesc{};
        hwndDesc.Width = std::max<UINT>(1, pixelWidth_);
        hwndDesc.Height = std::max<UINT>(1, pixelHeight_);
        hwndDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        hwndDesc.Stereo = FALSE;
        hwndDesc.SampleDesc.Count = 1;
        hwndDesc.SampleDesc.Quality = 0;
        hwndDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        hwndDesc.BufferCount = 2;
        hwndDesc.Scaling = DXGI_SCALING_NONE;
        hwndDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        hwndDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        HRESULT hr = dxgiFactory->CreateSwapChainForHwnd(d3dDevice_.Get(), hwnd_, &hwndDesc, nullptr, nullptr, &swapChain_);
        if (FAILED(hr)) {
            hwndDesc.Scaling = DXGI_SCALING_STRETCH;
            hr = dxgiFactory->CreateSwapChainForHwnd(d3dDevice_.Get(), hwnd_, &hwndDesc, nullptr, nullptr, &swapChain_);
        }
        if (FAILED(hr)) {
            hwndDesc.BufferCount = 1;
            hwndDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            hwndDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
            hr = dxgiFactory->CreateSwapChainForHwnd(d3dDevice_.Get(), hwnd_, &hwndDesc, nullptr, nullptr, &swapChain_);
        }
        if (FAILED(hr) || !swapChain_) {
            return false;
        }

        dxgiFactory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
    }

    return BindBackBuffer();
}

bool Renderer::RecoverFromDeviceLoss() {
    ReleaseDeviceResources(/*releaseDCompHost=*/true);
    InitDirectCompositionHost();

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    bool warp = false;
    if (FAILED(CreateD3D11DeviceWithType(D3D_DRIVER_TYPE_HARDWARE, dev, ctx)) || !dev) {
        warp = true;
        if (FAILED(CreateD3D11DeviceWithType(D3D_DRIVER_TYPE_WARP, dev, ctx)) || !dev) {
            return false;
        }
    }
    if (AdoptD3DDevice(std::move(dev), std::move(ctx), warp, /*deferDCompCommit=*/false)) {
        deviceRecreatedFlag_ = true;
        return true;
    }
    return false;
}

bool Renderer::CreateTextFormats() {
    if (!dwriteFactory_) return false;

    auto makeFmt = [&](const wchar_t* font, DWRITE_FONT_WEIGHT weight, float size, ComPtr<IDWriteTextFormat>& out) -> bool {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            font,
            nullptr,
            weight,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            size,
            L"",
            &out);
        if (FAILED(hr)) {
            hr = dwriteFactory_->CreateTextFormat(
                L"Segoe UI",
                nullptr,
                weight,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                size,
                L"",
                &out);
        }
        return SUCCEEDED(hr) && out;
    };

    if (!makeFmt(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 13.0f, textUi_)) return false;
    textUi_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    textUi_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (!makeFmt(L"Segoe UI", DWRITE_FONT_WEIGHT_MEDIUM, 13.0f, textUiCentered_)) return false;
    textUiCentered_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    textUiCentered_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    textUiCentered_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (!makeFmt(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 11.5f, textSmall_)) return false;
    textSmall_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    textSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    textSmall_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(textSmall_.Get(), &ellipsis))) {
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        textSmall_->SetTrimming(&trim, ellipsis.Get());
    }

    if (!makeFmt(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 16.0f, textTitle_)) return false;
    textTitle_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    textTitle_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (!makeFmt(L"Consolas", DWRITE_FONT_WEIGHT_NORMAL, 12.5f, textMono_)) return false;
    textMono_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    return true;
}

bool Renderer::CreateCheckerboardResources() {
    if (!d2dContext_) return false;

    auto make2x2Brush = [&](uint32_t c0, uint32_t c1, ComPtr<ID2D1BitmapBrush1>& outBrush) -> bool {
        uint32_t pixels[4] = {c0, c1, c1, c0};
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f);
        ComPtr<ID2D1Bitmap1> bmp;
        if (FAILED(d2dContext_->CreateBitmap(D2D1::SizeU(2, 2), pixels, 8, &props, &bmp))) {
            return false;
        }
        D2D1_BITMAP_BRUSH_PROPERTIES1 brushProps = D2D1::BitmapBrushProperties1(
            D2D1_EXTEND_MODE_WRAP,
            D2D1_EXTEND_MODE_WRAP,
            D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        return SUCCEEDED(d2dContext_->CreateBitmapBrush(bmp.Get(), brushProps, &outBrush));
    };

    make2x2Brush(0xFFF0F0F0u, 0xFFCCCCCCu, checkerLightBrush_);
    make2x2Brush(0xFF2C2C30u, 0xFF1F1F23u, checkerDarkBrush_);
    return true;
}

bool Renderer::BindBackBuffer() {
    if (!swapChain_ || !d2dContext_) return false;

    ComPtr<IDXGISurface> dxgiSurface;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&dxgiSurface))) || !dxgiSurface) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi_,
        dpi_);

    ComPtr<ID2D1Bitmap1> targetBitmap;
    if (FAILED(d2dContext_->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &targetProps, &targetBitmap)) || !targetBitmap) {
        return false;
    }

    d2dContext_->SetTarget(targetBitmap.Get());
    d2dContext_->SetDpi(dpi_, dpi_);
    return true;
}

bool Renderer::Resize(UINT pixelWidth, UINT pixelHeight) {
    pixelWidth_ = std::max<UINT>(1, pixelWidth);
    pixelHeight_ = std::max<UINT>(1, pixelHeight);

    if (!swapChain_ || !d2dContext_) {
        return false;
    }

    d2dContext_->SetTarget(nullptr);

    HRESULT hr = swapChain_->ResizeBuffers(
        0,
        pixelWidth_,
        pixelHeight_,
        DXGI_FORMAT_UNKNOWN,
        0);

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        return RecoverFromDeviceLoss();
    }

    if (FAILED(hr)) {
        return false;
    }

    bool ok = BindBackBuffer();
    if (ok && usingDComp_ && dcompDevice_ && !pendingDCompSwap_) {
        dcompDevice_->Commit();
    }
    return ok;
}

void Renderer::SetDpi(UINT dpi) {
    if (dpi == 0) return;
    float newDpi = static_cast<float>(dpi);
    if (std::fabs(newDpi - dpi_) < 0.01f) return;
    dpi_ = newDpi;
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
        BindBackBuffer();
    }
}

bool Renderer::BeginFrame(D2D1_COLOR_F clearColor) {
    if (!d2dContext_) return false;
    d2dContext_->BeginDraw();
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext_->Clear(clearColor);
    return true;
}

bool Renderer::EndFrame(bool vsync) {
    if (!d2dContext_ || !swapChain_) return false;

    HRESULT hr = d2dContext_->EndDraw();
    if (hr != D2DERR_RECREATE_TARGET) {
        DXGI_PRESENT_PARAMETERS params{};
        UINT syncInterval = (vsync && !pendingDCompSwap_) ? 1u : 0u;
        hr = swapChain_->Present1(syncInterval, 0, &params);
    }

    if (SUCCEEDED(hr) && pendingDCompSwap_) {
        if (usingDComp_ && dcompVisual_ && dcompDevice_) {
            dcompVisual_->SetContent(swapChain_.Get());
            dcompDevice_->Commit();
        }
        retiredSwapChain_.Reset();
        pendingDCompSwap_ = false;
        TrimMemory();
    }

    if (hr == D2DERR_RECREATE_TARGET ||
        hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_DEVICE_RESET) {
        RecoverFromDeviceLoss();
        return false;
    }

    return SUCCEEDED(hr);
}

ComPtr<ID2D1Bitmap1> Renderer::UploadBitmap(uint32_t width, uint32_t height, const uint8_t* pbgraPixels) {
    if (!d2dContext_ || !d3dDevice_ || !pbgraPixels || width == 0 || height == 0) {
        return nullptr;
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = pbgraPixels;
    initData.SysMemPitch = width * 4;

    ComPtr<ID3D11Texture2D> tex;
    HRESULT hr = d3dDevice_->CreateTexture2D(&texDesc, &initData, &tex);
    if (SUCCEEDED(hr) && tex) {
        ComPtr<IDXGISurface> surface;
        ComPtr<ID2D1Bitmap1> bitmap;
        if (SUCCEEDED(tex.As(&surface)) &&
            SUCCEEDED(d2dContext_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &bitmap)) &&
            bitmap) {
            return bitmap;
        }
    }

    tex.Reset();
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    if (SUCCEEDED(d3dDevice_->CreateTexture2D(&texDesc, &initData, &tex)) && tex) {
        ComPtr<IDXGISurface> surface;
        ComPtr<ID2D1Bitmap1> bitmap;
        if (SUCCEEDED(tex.As(&surface)) &&
            SUCCEEDED(d2dContext_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &bitmap)) &&
            bitmap) {
            return bitmap;
        }
    }

    ComPtr<ID2D1Bitmap1> bitmap;
    if (SUCCEEDED(d2dContext_->CreateBitmap(D2D1::SizeU(width, height), pbgraPixels, width * 4, &props, &bitmap))) {
        return bitmap;
    }
    return nullptr;
}

void Renderer::TrimMemory() {
    if (d2dDevice_) {
        d2dDevice_->ClearResources();
    }
    if (d3dContext_) {
        d3dContext_->Flush();
    }
    if (dxgiDevice_) {
        ComPtr<IDXGIDevice3> dxgiDevice3;
        if (SUCCEEDED(dxgiDevice_.As(&dxgiDevice3)) && dxgiDevice3) {
            dxgiDevice3->Trim();
        }
    }
}

void Renderer::FillCheckerboard(const D2D1_RECT_F& rectDip, float cellSizeDip, bool darkTheme) {
    if (!d2dContext_ || cellSizeDip <= 0.0f) return;
    ID2D1BitmapBrush1* brush = darkTheme ? checkerDarkBrush_.Get() : checkerLightBrush_.Get();
    if (!brush) return;

    brush->SetTransform(
        D2D1::Matrix3x2F::Scale(cellSizeDip, cellSizeDip) *
        D2D1::Matrix3x2F::Translation(rectDip.left, rectDip.top));
    d2dContext_->FillRectangle(rectDip, brush);
}

ID2D1SolidColorBrush* Renderer::Brush(D2D1_COLOR_F color) {
    if (!sharedBrush_) return nullptr;
    sharedBrush_->SetColor(color);
    return sharedBrush_.Get();
}

} // namespace biv
