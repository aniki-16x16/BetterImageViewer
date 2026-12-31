#pragma once

#include "common.h"

namespace biv {

struct DecodedFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t delayMs = 100;
    std::vector<uint8_t> pixels; // Premultiplied 32bpp BGRA (GUID_WICPixelFormat32bppPBGRA)
};

struct DecodedImage {
    std::filesystem::path path;
    bool success = false;
    std::wstring errorMsg;

    uint32_t originalWidth = 0;  // Post-EXIF logical width
    uint32_t originalHeight = 0; // Post-EXIF logical height
    uint64_t fileSizeBytes = 0;
    uint16_t exifOrientation = 1;
    bool hasTransparency = false;
    std::wstring formatName;

    std::vector<DecodedFrame> frames; // 1 frame for static images, N frames for animated GIFs
};

struct DecodedThumbnail {
    std::filesystem::path path;
    uint64_t folderGeneration = 0;
    bool success = false;
    uint32_t width = 0;
    uint32_t height = 0;
    bool hasTransparency = false;
    std::vector<uint8_t> pixels; // Premultiplied 32bpp BGRA
};

// Synchronous WIC helper functions (can be called on worker threads or main thread with COM initialized)
ComPtr<IWICImagingFactory> CreateWicFactory();

DecodedImage DecodeImageWic(
    IWICImagingFactory* factory,
    const std::filesystem::path& path,
    uint32_t maxDimension = 16384);

DecodedThumbnail DecodeThumbnailWic(
    IWICImagingFactory* factory,
    const std::filesystem::path& path,
    uint32_t maxThumbDim = 128);

// Decode an image directly from Windows Clipboard (CF_DIB / CF_DIBV5 / PNG / CF_HDROP)
std::optional<DecodedImage> DecodeClipboardImage(IWICImagingFactory* factory, HWND hwnd, uint32_t maxDimension = 16384);

// Copy raw 32bppPBGRA or file image to Windows Clipboard as CF_DIB
bool CopyImageToClipboard(IWICImagingFactory* factory, HWND hwnd, const std::filesystem::path& path);

// Check whether a file extension is a candidate image file supported by WIC / installed codecs
bool IsSupportedImageExtension(const std::filesystem::path& path);

// Build semicolon-separated wildcard pattern (e.g. "*.jpg;*.png;*.jxl;...") for IFileOpenDialog
std::wstring GetSupportedDialogFilterPattern();

// Preemptive single-worker background image loader:
// Prioritizes the active image immediately (dropping stale intermediate requests when
// the user rapidly navigates through a folder) and optionally preloads an adjacent image.
class AsyncImageLoader {
public:
    explicit AsyncImageLoader(HWND notifyHwnd);
    ~AsyncImageLoader();

    AsyncImageLoader(const AsyncImageLoader&) = delete;
    AsyncImageLoader& operator=(const AsyncImageLoader&) = delete;

    void SetMaxTextureDimension(uint32_t maxDim);
    void Request(
        const std::filesystem::path& primaryPath,
        const std::optional<std::filesystem::path>& preloadPath);
    void CancelPending();

    std::vector<DecodedImage> DrainCompleted();

private:
    void WorkerLoop();

    HWND notifyHwnd_ = nullptr;
    std::atomic<uint32_t> maxDim_{16384};

    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;

    std::optional<std::filesystem::path> desiredPrimary_;
    std::optional<std::filesystem::path> desiredPreload_;
    std::filesystem::path activeDecoding_;

    std::vector<DecodedImage> completed_;
    std::thread worker_;
};

// Lazy thumbnail loader:
// Only decodes the requested window of visible thumbnails (ordered by priority).
// Stale requests outside the visible window are discarded immediately.
class AsyncThumbnailLoader {
public:
    explicit AsyncThumbnailLoader(HWND notifyHwnd);
    ~AsyncThumbnailLoader();

    AsyncThumbnailLoader(const AsyncThumbnailLoader&) = delete;
    AsyncThumbnailLoader& operator=(const AsyncThumbnailLoader&) = delete;

    // Replaces pending queue with an ordered priority list (front = highest priority).
    void SetPriorityQueue(uint64_t generation, std::vector<std::filesystem::path> orderedPaths, uint32_t thumbSize = 128);
    void ClearQueue();

    std::vector<DecodedThumbnail> DrainCompleted();

private:
    void WorkerLoop();

    HWND notifyHwnd_ = nullptr;

    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;

    uint64_t generation_ = 0;
    uint32_t thumbSize_ = 128;
    std::vector<std::filesystem::path> queue_;
    std::vector<DecodedThumbnail> completed_;
    std::thread worker_;
};

} // namespace biv
