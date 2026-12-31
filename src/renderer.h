#pragma once

#include "common.h"

namespace biv {

class Renderer {
public:
    Renderer() = default;
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool Initialize(HWND hwnd, UINT dpi);
    void Shutdown();

    bool Resize(UINT pixelWidth, UINT pixelHeight);
    void SetDpi(UINT dpi);

    bool BeginFrame(D2D1_COLOR_F clearColor);
    // Returns false if device was lost and recreated (caller should re-upload GPU bitmaps)
    bool EndFrame(bool vsync = true);

    // Upload 32bppPBGRA CPU buffer to a GPU ID2D1Bitmap1 (96 DPI logical so pixel math is exact)
    ComPtr<ID2D1Bitmap1> UploadBitmap(uint32_t width, uint32_t height, const uint8_t* pbgraPixels);

    // Release cached D2D/D3D driver staging buffers when minimized or idle in background
    void TrimMemory();

    // Fill a rectangle with hardware-tiled 2x2 checkerboard brush (O(1) single GPU draw call)
    void FillCheckerboard(const D2D1_RECT_F& rectDip, float cellSizeDip = 12.0f, bool darkTheme = false);

    ID2D1Factory1* Factory() const { return d2dFactory_.Get(); }
    ID2D1DeviceContext* Context() const { return d2dContext_.Get(); }
    IDWriteFactory* WriteFactory() const { return dwriteFactory_.Get(); }

    ID2D1SolidColorBrush* Brush(D2D1_COLOR_F color);

    IDWriteTextFormat* TextUI() const { return textUi_.Get(); }
    IDWriteTextFormat* TextUICentered() const { return textUiCentered_.Get(); }
    IDWriteTextFormat* TextSmall() const { return textSmall_.Get(); }
    IDWriteTextFormat* TextTitle() const { return textTitle_.Get(); }
    IDWriteTextFormat* TextMono() const { return textMono_.Get(); }

    uint32_t MaxBitmapDimension() const { return maxBitmapDim_; }
    float Dpi() const { return dpi_; }
    float DpiScale() const { return dpi_ / 96.0f; }
    D2D1_SIZE_F ViewportDip() const {
        float scale = DpiScale();
        return D2D1::SizeF(
            static_cast<float>(pixelWidth_) / scale,
            static_cast<float>(pixelHeight_) / scale);
    }
    UINT PixelWidth() const { return pixelWidth_; }
    UINT PixelHeight() const { return pixelHeight_; }
    bool IsReady() const { return d2dContext_ != nullptr && swapChain_ != nullptr; }
    bool IsUsingDirectComposition() const { return usingDComp_; }
    bool WasDeviceRecreated() const { return deviceRecreatedFlag_; }
    void ClearDeviceRecreatedFlag() { deviceRecreatedFlag_ = false; }

private:
    bool CreateDeviceResources();
    bool CreateSwapChainResources();
    bool BindBackBuffer();
    bool CreateTextFormats();
    bool CreateCheckerboardResources();
    void ReleaseDeviceResources();

    HWND hwnd_ = nullptr;
    float dpi_ = 96.0f;
    UINT pixelWidth_ = 1;
    UINT pixelHeight_ = 1;
    uint32_t maxBitmapDim_ = 16384;
    bool usingDComp_ = false;
    bool deviceRecreatedFlag_ = false;

    ComPtr<ID2D1Factory1> d2dFactory_;
    ComPtr<IDWriteFactory> dwriteFactory_;

    ComPtr<ID3D11Device> d3dDevice_;
    ComPtr<ID3D11DeviceContext> d3dContext_;
    ComPtr<IDXGIDevice1> dxgiDevice_;
    ComPtr<ID2D1Device> d2dDevice_;
    ComPtr<ID2D1DeviceContext> d2dContext_;

    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<IDCompositionDevice> dcompDevice_;
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> dcompVisual_;

    ComPtr<ID2D1SolidColorBrush> sharedBrush_;
    ComPtr<ID2D1BitmapBrush1> checkerLightBrush_;
    ComPtr<ID2D1BitmapBrush1> checkerDarkBrush_;

    ComPtr<IDWriteTextFormat> textUi_;
    ComPtr<IDWriteTextFormat> textUiCentered_;
    ComPtr<IDWriteTextFormat> textSmall_;
    ComPtr<IDWriteTextFormat> textTitle_;
    ComPtr<IDWriteTextFormat> textMono_;
};

} // namespace biv
