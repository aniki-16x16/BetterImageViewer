#include "renderer.h"

namespace biv {

Renderer::~Renderer() {
    Shutdown();
}

bool Renderer::Initialize(HWND hwnd, UINT dpi) {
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

    if (!CreateDeviceResources()) {
        return false;
    }

    if (!CreateSwapChainResources()) {
        return false;
    }

    return true;
}

void Renderer::Shutdown() {
    ReleaseDeviceResources();
    textUi_.Reset();
    textUiCentered_.Reset();
    textSmall_.Reset();
    textTitle_.Reset();
    textMono_.Reset();
    dwriteFactory_.Reset();
    d2dFactory_.Reset();
}

void Renderer::ReleaseDeviceResources() {
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    checkerLightBrush_.Reset();
    checkerDarkBrush_.Reset();
    sharedBrush_.Reset();

    dcompVisual_.Reset();
    dcompTarget_.Reset();
    dcompDevice_.Reset();
    swapChain_.Reset();

    d2dContext_.Reset();
    d2dDevice_.Reset();
    dxgiDevice_.Reset();
    d3dContext_.Reset();
    d3dDevice_.Reset();
    usingDComp_ = false;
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

bool Renderer::CreateDeviceResources() {
    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED;

    // Broad feature level list supporting modern GPUs down to older Win10 DX10/DX9_3 hardware
    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
    };

    D3D_FEATURE_LEVEL createdLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        creationFlags,
        featureLevels,
        static_cast<UINT>(std::size(featureLevels)),
        D3D11_SDK_VERSION,
        &d3dDevice_,
        &createdLevel,
        &d3dContext_);

    // Fallback to WARP software rasterizer on headless/VM Win10 systems without GPU drivers
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            creationFlags,
            featureLevels,
            static_cast<UINT>(std::size(featureLevels)),
            D3D11_SDK_VERSION,
            &d3dDevice_,
            &createdLevel,
            &d3dContext_);
    }
    if (FAILED(hr) || !d3dDevice_) {
        return false;
    }

    if (FAILED(d3dDevice_.As(&dxgiDevice_)) || !dxgiDevice_) {
        return false;
    }

    // Minimize DXGI frame latency to 1 for responsive high-refresh-rate panning & zooming
    dxgiDevice_->SetMaximumFrameLatency(1);

    if (FAILED(d2dFactory_->CreateDevice(dxgiDevice_.Get(), &d2dDevice_)) || !d2dDevice_) {
        return false;
    }

    if (FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext_)) || !d2dContext_) {
        return false;
    }

    d2dContext_->SetDpi(dpi_, dpi_);
    d2dContext_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    maxBitmapDim_ = d2dContext_->GetMaximumBitmapSize();
    if (maxBitmapDim_ == 0) {
        maxBitmapDim_ = 16384;
    }

    d2dContext_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &sharedBrush_);
    CreateCheckerboardResources();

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

bool Renderer::CreateSwapChainResources() {
    if (!dxgiDevice_ || !hwnd_) return false;

    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice_->GetAdapter(&adapter)) || !adapter) {
        return false;
    }

    ComPtr<IDXGIFactory2> dxgiFactory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&dxgiFactory))) || !dxgiFactory) {
        return false;
    }

    usingDComp_ = false;

    // 1. Primary path: DirectComposition + DXGI Flip-Model SwapChain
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
        if (SUCCEEDED(DCompositionCreateDevice(
                dxgiDevice_.Get(),
                __uuidof(IDCompositionDevice),
                reinterpret_cast<void**>(dcompDevice_.ReleaseAndGetAddressOf()))) &&
            dcompDevice_ &&
            SUCCEEDED(dcompDevice_->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_)) &&
            SUCCEEDED(dcompDevice_->CreateVisual(&dcompVisual_)) &&
            SUCCEEDED(dcompVisual_->SetContent(swapChain_.Get())) &&
            SUCCEEDED(dcompTarget_->SetRoot(dcompVisual_.Get())) &&
            SUCCEEDED(dcompDevice_->Commit())) {
            usingDComp_ = true;
        } else {
            dcompVisual_.Reset();
            dcompTarget_.Reset();
            dcompDevice_.Reset();
            swapChain_.Reset();
        }
    }

    // 2. Fallback path for environments where DirectComposition is disabled (e.g. legacy Win10 RDP/VMs)
    if (!usingDComp_) {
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

        hr = dxgiFactory->CreateSwapChainForHwnd(d3dDevice_.Get(), hwnd_, &hwndDesc, nullptr, nullptr, &swapChain_);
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
        ReleaseDeviceResources();
        if (CreateDeviceResources() && CreateSwapChainResources()) {
            deviceRecreatedFlag_ = true;
            return true;
        }
        return false;
    }

    if (FAILED(hr)) {
        return false;
    }

    bool ok = BindBackBuffer();
    if (ok && usingDComp_ && dcompDevice_) {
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
        hr = swapChain_->Present1(vsync ? 1 : 0, 0, &params);
    }

    if (hr == D2DERR_RECREATE_TARGET ||
        hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_DEVICE_RESET) {
        ReleaseDeviceResources();
        if (CreateDeviceResources() && CreateSwapChainResources()) {
            deviceRecreatedFlag_ = true;
        }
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

    // Upload directly via D3D11 CreateTexture2D with initial subresource data and wrap its
    // IDXGISurface in Direct2D. This avoids retaining multi-megabyte staging buffers inside
    // Direct2D's internal upload pool on unified-memory GPUs.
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

    // Fallback 1: D3D11_USAGE_DEFAULT with initial data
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

    // Fallback 2: Standard Direct2D CreateBitmap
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
