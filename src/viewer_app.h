#pragma once

#include "common.h"
#include "config.h"
#include "renderer.h"
#include "wic_loader.h"

#include <unordered_map>
#include <unordered_set>

namespace biv {

struct PathHash {
    size_t operator()(const std::filesystem::path& p) const noexcept {
        return std::filesystem::hash_value(p);
    }
};

struct GpuFrame {
    ComPtr<ID2D1Bitmap1> bitmap;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t delayMs = 100;
    // Retained ONLY during the initial ~1s WARP instant-startup window so the frame
    // can be seamlessly migrated to the Hardware GPU without re-decoding from disk.
    std::vector<uint8_t> warpBackupPixels;
};

struct CachedImage {
    std::filesystem::path path;
    uint32_t originalWidth = 0;
    uint32_t originalHeight = 0;
    uint32_t bitmapWidth = 0;
    uint32_t bitmapHeight = 0;
    uint64_t fileSizeBytes = 0;
    uint64_t gpuBytes = 0;
    uint16_t exifOrientation = 1;
    bool hasTransparency = false;
    std::wstring formatName;
    std::vector<GpuFrame> frames;
    uint64_t lastUsedTick = 0;
};

struct CachedThumb {
    ComPtr<ID2D1Bitmap1> bitmap;
    uint32_t width = 0;
    uint32_t height = 0;
    bool hasTransparency = false;
    bool failed = false;
    std::vector<uint8_t> warpBackupPixels;
};

enum class ToolbarButtonId : int {
    None = 0,
    Open,
    Prev,
    Next,
    ZoomOut,
    ZoomResetToggle,
    ZoomIn,
    RotateCW,
    Sampling,
    Backdrop,
    Info,
    Filmstrip,
    NavLeftOverlay,
    NavRightOverlay,
    EmptyOpenBtn,
};

struct HitButton {
    ToolbarButtonId id = ToolbarButtonId::None;
    D2D1_RECT_F rect{};
    std::wstring tooltip;
    bool active = false;
    bool enabled = true;
};

class ViewerApp {
public:
    ViewerApp() = default;
    ~ViewerApp();

    ViewerApp(const ViewerApp&) = delete;
    ViewerApp& operator=(const ViewerApp&) = delete;

    bool Create(HINSTANCE hInstance, int nCmdShow, const std::optional<std::filesystem::path>& initialPath);
    int RunMessageLoop();

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // Core navigation & loading
    void OpenPath(const std::filesystem::path& path);
    void ScanFolder(const std::filesystem::path& folder, const std::optional<std::filesystem::path>& selectFile);
    void SelectImageIndex(size_t index, bool resetView);
    void NextImage();
    void PrevImage();
    void ScheduleImageRequests();
    void ProcessCompletedImages();
    void ProcessCompletedThumbnails();
    void OnHardwareGpuReady();
    bool UploadToCache(DecodedImage&& decoded);
    void EnforceImageCacheBudget();
    void EvictNonCurrentImages();
    void UpdateLazyThumbnails();
    void UpdateWindowTitle();

    // Actions & dialogs
    void ShowOpenFileDialog();
    void PasteFromClipboard();
    void CopyCurrentToClipboard();
    void CopyCurrentPathToClipboard();
    void RevealInExplorer();
    void ShowContextMenu(POINT screenPt);
    void ToggleFullscreen();
    void CycleBackdrop();
    void CycleSampling();
    void RotateBy90(int deltaSteps);
    void ShowToast(std::wstring text);
    void WakeHud();
    IWICImagingFactory* EnsureUiWicFactory();
    AsyncImageLoader& EnsureImageLoader();
    AsyncThumbnailLoader& EnsureThumbLoader();

    // View math
    const CachedImage* CurrentCachedImage() const;
    float ComputeSmartFitZoom(const CachedImage* img) const;
    float ComputeFullFitZoom(const CachedImage* img) const;
    void ResetViewToFit(bool instant);
    void SetZoomAnchored(float newZoom, D2D1_POINT_2F anchorDip, bool instant = false);
    void ToggleFitOrActualPixels(D2D1_POINT_2F anchorDip);
    void ScrollFilmstripToCurrent(bool instant = false);

    // Frame update & rendering
    bool IsAnimating() const;
    void TickAndRender();
    void RenderScene();
    void RenderEmptyState(D2D1_SIZE_F vp);
    void RenderImageCanvas(D2D1_SIZE_F vp, const CachedImage* img);
    void RenderLoadingOrError(D2D1_SIZE_F vp);
    void RenderSideNavOverlays(D2D1_SIZE_F vp);
    void RenderToolbar(D2D1_SIZE_F vp, const CachedImage* img);
    void RenderFilmstrip(D2D1_SIZE_F vp);
    void RenderInfoOverlay(D2D1_SIZE_F vp, const CachedImage* img);
    void RenderToast(D2D1_SIZE_F vp);
    void DrawVectorIcon(ToolbarButtonId id, D2D1_RECT_F rc, D2D1_COLOR_F color);

    // Input helpers
    D2D1_POINT_2F ClientPixelsToDip(int px, int py) const;
    ToolbarButtonId HitTestButtons(D2D1_POINT_2F ptDip) const;
    int HitTestFilmstripItem(D2D1_POINT_2F ptDip) const;
    void ExecuteButton(ToolbarButtonId id);
    void SaveWindowPlacementToConfig();

private:
    static constexpr uint64_t kMaxImageCacheBytes = 72ULL * 1024ULL * 1024ULL; // 72 MB VRAM budget (fits two 4K textures)
    static constexpr size_t kMaxThumbnailCacheCount = 120;
    static constexpr UINT_PTR kTimerHudHide = 1;
    static constexpr UINT_PTR kTimerGifFrame = 2;
    static constexpr UINT_PTR kTimerBackgroundTrim = 3;
    static constexpr UINT_PTR kTimerToastHide = 4;

    static constexpr float kFilmstripHeightDip = 122.0f;
    static constexpr float kThumbCardWidthDip = 92.0f;
    static constexpr float kThumbCardHeightDip = 104.0f;
    static constexpr float kThumbCardGapDip = 6.0f;

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    AppConfig config_{};
    Renderer renderer_{};
    ComPtr<IWICImagingFactory> uiWicFactory_;

    std::unique_ptr<AsyncImageLoader> imageLoader_;
    std::unique_ptr<AsyncThumbnailLoader> thumbLoader_;

    // Folder & image state
    uint64_t folderGeneration_ = 1;
    std::vector<std::filesystem::path> folderImages_;
    size_t currentIndex_ = 0;
    std::filesystem::path currentPath_;
    int lastNavDirection_ = 1; // +1 forward, -1 backward
    bool isLoadingCurrent_ = false;
    std::wstring currentError_;

    // Byte-budget GPU texture cache & lazy thumbnail cache
    uint64_t lruClock_ = 1;
    uint64_t cachedImageBytes_ = 0;
    std::unordered_map<std::filesystem::path, CachedImage, PathHash> imageCache_;
    std::unordered_map<std::filesystem::path, CachedThumb, PathHash> thumbCache_;

    // Clipboard virtual image (when viewing Ctrl+V pasted image not backed by folder)
    std::optional<CachedImage> clipboardImage_;
    bool viewingClipboard_ = false;

    // Animated GIF playback state
    size_t currentGifFrame_ = 0;

    // View transform & smooth animations
    float zoom_ = 1.0f;
    float targetZoom_ = 1.0f;
    D2D1_POINT_2F panDip_{0.0f, 0.0f};
    D2D1_POINT_2F targetPanDip_{0.0f, 0.0f};
    int rotationSteps_ = 0; // 0..3 (x90 deg CW)
    float rotationDeg_ = 0.0f;
    float targetRotationDeg_ = 0.0f;
    bool autoFitMode_ = true; // Keep auto-fitting on window resize until user manually zooms/pans
    bool pendingResetView_ = true;

    // Filmstrip & HUD animation state
    bool filmstripExpanded_ = false;
    float filmstripProgress_ = 0.0f; // 0.0 collapsed -> 1.0 expanded
    float filmstripScrollX_ = 0.0f;
    float filmstripTargetScrollX_ = 0.0f;

    bool hudAwake_ = true;
    float hudOpacity_ = 1.0f;

    std::wstring toastText_;
    bool toastVisible_ = false;
    float toastOpacity_ = 0.0f;

    // Pointer interaction state
    bool trackingMouseLeave_ = false;
    bool mouseInWindow_ = false;
    D2D1_POINT_2F mouseDip_{-1000.0f, -1000.0f};
    bool isPanningCanvas_ = false;
    bool isDraggingFilmstrip_ = false;
    bool filmstripDragMoved_ = false;
    D2D1_POINT_2F dragStartDip_{0.0f, 0.0f};
    D2D1_POINT_2F lastDragDip_{0.0f, 0.0f};
    float filmstripDragStartScroll_ = 0.0f;

    ToolbarButtonId hoveredButton_ = ToolbarButtonId::None;
    ToolbarButtonId pressedButton_ = ToolbarButtonId::None;
    int hoveredThumbIndex_ = -1;
    std::vector<HitButton> hitButtons_;
    D2D1_RECT_F toolbarRectDip_{};
    D2D1_RECT_F filmstripRectDip_{};

    // Borderless fullscreen state
    bool isFullscreen_ = false;
    WINDOWPLACEMENT savedPlacement_{sizeof(WINDOWPLACEMENT)};

    // High-precision frame timer
    std::chrono::steady_clock::time_point lastTickTime_{};
    bool hasValidTick_ = false;
};

} // namespace biv
