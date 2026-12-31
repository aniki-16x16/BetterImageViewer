#include "wic_loader.h"
#include <unordered_set>

namespace biv {

namespace {

// Classic CLSID_WICImagingFactory1 fallback just in case
const CLSID kClsidWicFactory1 = {
    0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};

bool CheckBufferHasAlpha(const uint8_t* pixels, size_t byteCount) {
    if (!pixels || byteCount < 4) return false;
    const auto* px32 = reinterpret_cast<const uint32_t*>(pixels);
    const size_t count = byteCount / 4;
    uint32_t mask = 0xFFFFFFFFu;
    for (size_t i = 0; i < count; ++i) {
        mask &= px32[i];
    }
    return (mask & 0xFF000000u) != 0xFF000000u;
}

std::wstring QueryDecoderFormatName(IWICBitmapDecoder* decoder, const GUID& guid) {
    if (guid == GUID_ContainerFormatJpeg) return L"JPEG";
    if (guid == GUID_ContainerFormatPng) return L"PNG";
    if (guid == GUID_ContainerFormatGif) return L"GIF";
    if (guid == GUID_ContainerFormatBmp) return L"BMP";
    if (guid == GUID_ContainerFormatTiff) return L"TIFF";
    if (guid == GUID_ContainerFormatIco) return L"ICO";
    if (guid == GUID_ContainerFormatWmp) return L"JPEG XR";
#ifdef GUID_ContainerFormatWebp
    if (guid == GUID_ContainerFormatWebp) return L"WebP";
#endif
    static const GUID kGuidWebp = {0xe094b0e2, 0x67f2, 0x45b3, {0xb0, 0xea, 0x11, 0x53, 0x37, 0xca, 0x7c, 0xf3}};
    static const GUID kGuidHeif = {0xe1e62521, 0x6787, 0x405b, {0xa3, 0x39, 0x50, 0x07, 0x15, 0xb5, 0x76, 0x3f}};
    static const GUID kGuidRaw  = {0xfe99ce60, 0xf19c, 0x433c, {0xa3, 0xae, 0x00, 0xac, 0xef, 0xa9, 0xca, 0x21}};
    if (guid == kGuidWebp) return L"WebP";
    if (guid == kGuidHeif) return L"HEIF/AVIF";
    if (guid == kGuidRaw)  return L"RAW";

    if (decoder) {
        ComPtr<IWICBitmapDecoderInfo> info;
        if (SUCCEEDED(decoder->GetDecoderInfo(&info)) && info) {
            UINT cch = 0;
            if (SUCCEEDED(info->GetFriendlyName(0, nullptr, &cch)) && cch > 0 && cch < 256) {
                std::wstring name(cch, L'\0');
                if (SUCCEEDED(info->GetFriendlyName(cch, name.data(), &cch))) {
                    while (!name.empty() && name.back() == L'\0') name.pop_back();
                    const std::wstring prefix = L"Microsoft ";
                    if (name.rfind(prefix, 0) == 0) {
                        name.erase(0, prefix.size());
                    }
                    const std::wstring suffix = L" Decoder";
                    if (name.size() > suffix.size() &&
                        name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
                        name.erase(name.size() - suffix.size());
                    }
                    if (!name.empty()) return name;
                }
            }
        }
    }
    return L"Image";
}

uint16_t ReadExifOrientation(IWICBitmapFrameDecode* frame) {
    if (!frame) return 1;
    ComPtr<IWICMetadataQueryReader> reader;
    if (FAILED(frame->GetMetadataQueryReader(&reader)) || !reader) {
        return 1;
    }

    const wchar_t* queries[] = {
        L"/app1/ifd/{ushort=274}",
        L"/ifd/{ushort=274}",
        L"/xmp/tiff:Orientation",
    };

    for (const wchar_t* q : queries) {
        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(reader->GetMetadataByName(q, &var))) {
            uint16_t val = 1;
            if (var.vt == VT_UI2) {
                val = var.uiVal;
            } else if (var.vt == VT_I2 && var.iVal > 0) {
                val = static_cast<uint16_t>(var.iVal);
            } else if (var.vt == VT_UI4 && var.ulVal <= 8) {
                val = static_cast<uint16_t>(var.ulVal);
            } else if (var.vt == VT_LPWSTR && var.pwszVal) {
                int parsed = _wtoi(var.pwszVal);
                if (parsed >= 1 && parsed <= 8) val = static_cast<uint16_t>(parsed);
            }
            PropVariantClear(&var);
            if (val >= 1 && val <= 8) {
                return val;
            }
        } else {
            PropVariantClear(&var);
        }
    }
    return 1;
}

// WIC performs rotation prior to flip when both flags are combined.
WICBitmapTransformOptions ExifToWicTransform(uint16_t orientation) {
    switch (orientation) {
        case 2: return WICBitmapTransformFlipHorizontal;
        case 3: return WICBitmapTransformRotate180;
        case 4: return WICBitmapTransformFlipVertical;
        case 5: return static_cast<WICBitmapTransformOptions>(
            WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
        case 6: return WICBitmapTransformRotate90;
        case 7: return static_cast<WICBitmapTransformOptions>(
            WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
        case 8: return WICBitmapTransformRotate270;
        default: return WICBitmapTransformRotate0;
    }
}

uint16_t ReadPropUShort(IWICMetadataQueryReader* reader, const wchar_t* name, uint16_t fallback) {
    if (!reader) return fallback;
    PROPVARIANT var;
    PropVariantInit(&var);
    uint16_t out = fallback;
    if (SUCCEEDED(reader->GetMetadataByName(name, &var))) {
        if (var.vt == VT_UI2) out = var.uiVal;
        else if (var.vt == VT_UI1) out = var.bVal;
        else if (var.vt == VT_I2) out = static_cast<uint16_t>(var.iVal);
    }
    PropVariantClear(&var);
    return out;
}

bool DecodeAnimatedGif(
    IWICImagingFactory* factory,
    IWICBitmapDecoder* decoder,
    uint32_t frameCount,
    uint32_t maxDimension,
    DecodedImage& out) {
    uint32_t canvasW = 0, canvasH = 0;

    ComPtr<IWICMetadataQueryReader> globalMeta;
    if (SUCCEEDED(decoder->GetMetadataQueryReader(&globalMeta)) && globalMeta) {
        canvasW = ReadPropUShort(globalMeta.Get(), L"/logscrdesc/Width", 0);
        canvasH = ReadPropUShort(globalMeta.Get(), L"/logscrdesc/Height", 0);
    }

    ComPtr<IWICBitmapFrameDecode> firstFrame;
    if (FAILED(decoder->GetFrame(0, &firstFrame)) || !firstFrame) {
        return false;
    }
    uint32_t f0W = 0, f0H = 0;
    firstFrame->GetSize(&f0W, &f0H);
    if (canvasW == 0) canvasW = f0W;
    if (canvasH == 0) canvasH = f0H;
    if (canvasW == 0 || canvasH == 0 || canvasW > maxDimension || canvasH > maxDimension) {
        return false;
    }

    const size_t frameBytes = static_cast<size_t>(canvasW) * static_cast<size_t>(canvasH) * 4;
    constexpr size_t kMaxGifMemoryBudget = 64ULL * 1024ULL * 1024ULL; // 64 MB cap for animated GIF cache
    uint32_t maxFramesToDecode = frameCount;
    if (frameBytes > 0 && static_cast<size_t>(frameCount) * frameBytes > kMaxGifMemoryBudget) {
        maxFramesToDecode = static_cast<uint32_t>(std::max<size_t>(1, kMaxGifMemoryBudget / frameBytes));
    }

    out.originalWidth = canvasW;
    out.originalHeight = canvasH;
    out.exifOrientation = 1;

    std::vector<uint8_t> canvas(frameBytes, 0);
    std::vector<uint8_t> backupCanvas;
    std::vector<uint8_t> patchBuf;
    bool anyAlpha = false;

    out.frames.reserve(maxFramesToDecode);

    for (uint32_t i = 0; i < maxFramesToDecode; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(i, &frame)) || !frame) {
            break;
        }

        uint32_t fw = 0, fh = 0;
        frame->GetSize(&fw, &fh);

        uint32_t left = 0, top = 0;
        uint16_t delayCs = 10; // 10 * 10ms = 100ms default
        uint16_t disposal = 0;

        ComPtr<IWICMetadataQueryReader> fmeta;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&fmeta)) && fmeta) {
            left = ReadPropUShort(fmeta.Get(), L"/imgdesc/Left", 0);
            top = ReadPropUShort(fmeta.Get(), L"/imgdesc/Top", 0);
            fw = ReadPropUShort(fmeta.Get(), L"/imgdesc/Width", static_cast<uint16_t>(fw));
            fh = ReadPropUShort(fmeta.Get(), L"/imgdesc/Height", static_cast<uint16_t>(fh));
            delayCs = ReadPropUShort(fmeta.Get(), L"/grctlext/Delay", 10);
            disposal = ReadPropUShort(fmeta.Get(), L"/grctlext/Disposal", 0);
        }

        if (disposal == 3) {
            backupCanvas = canvas;
        }

        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(
                frame.Get(),
                GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone,
                nullptr,
                0.0,
                WICBitmapPaletteTypeCustom))) {
            break;
        }

        const size_t patchBytes = static_cast<size_t>(fw) * static_cast<size_t>(fh) * 4;
        patchBuf.resize(patchBytes);
        if (FAILED(converter->CopyPixels(nullptr, fw * 4, static_cast<UINT>(patchBytes), patchBuf.data()))) {
            break;
        }

        // Alpha-over blend patch onto canvas (premultiplied BGRA)
        for (uint32_t y = 0; y < fh; ++y) {
            uint32_t cy = top + y;
            if (cy >= canvasH) break;
            const uint8_t* srcRow = patchBuf.data() + static_cast<size_t>(y) * fw * 4;
            uint8_t* dstRow = canvas.data() + static_cast<size_t>(cy) * canvasW * 4;

            for (uint32_t x = 0; x < fw; ++x) {
                uint32_t cx = left + x;
                if (cx >= canvasW) break;
                const uint8_t* sp = srcRow + static_cast<size_t>(x) * 4;
                uint8_t* dp = dstRow + static_cast<size_t>(cx) * 4;
                uint8_t sa = sp[3];
                if (sa == 255) {
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                    dp[3] = 255;
                } else if (sa > 0) {
                    uint32_t invA = 255 - sa;
                    dp[0] = static_cast<uint8_t>(sp[0] + (dp[0] * invA + 127) / 255);
                    dp[1] = static_cast<uint8_t>(sp[1] + (dp[1] * invA + 127) / 255);
                    dp[2] = static_cast<uint8_t>(sp[2] + (dp[2] * invA + 127) / 255);
                    dp[3] = static_cast<uint8_t>(sa + (dp[3] * invA + 127) / 255);
                }
            }
        }

        if (!anyAlpha && CheckBufferHasAlpha(canvas.data(), canvas.size())) {
            anyAlpha = true;
        }

        DecodedFrame df;
        df.width = canvasW;
        df.height = canvasH;
        // Per web/viewer standard: 0ms or 10ms GIF delays play at 100ms
        df.delayMs = (delayCs <= 1) ? 100u : static_cast<uint32_t>(delayCs) * 10u;
        df.pixels = canvas;
        out.frames.push_back(std::move(df));

        // Apply disposal for next frame
        if (disposal == 2) {
            for (uint32_t y = 0; y < fh; ++y) {
                uint32_t cy = top + y;
                if (cy >= canvasH) break;
                uint8_t* dstRow = canvas.data() + static_cast<size_t>(cy) * canvasW * 4;
                uint32_t maxX = std::min(canvasW, left + fw);
                if (left < maxX) {
                    std::memset(dstRow + static_cast<size_t>(left) * 4, 0, static_cast<size_t>(maxX - left) * 4);
                }
            }
        } else if (disposal == 3 && backupCanvas.size() == canvas.size()) {
            canvas = backupCanvas;
        }
    }

    out.hasTransparency = anyAlpha;
    return !out.frames.empty();
}

std::wstring FormatWicError(HRESULT hr, const std::filesystem::path& path) {
    if (hr == WINCODEC_ERR_COMPONENTNOTFOUND || hr == WINCODEC_ERR_BADHEADER) {
        std::wstring ext = path.extension().wstring();
        for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
        if (ext == L".heic" || ext == L".heif" || ext == L".avif" || ext == L".webp") {
            return L"当前系统缺少 " + ext + L" 图像解码组件 (可在 Microsoft Store 安装对应扩展)";
        }
        return L"无法识别或不支持的图像格式";
    }
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
        return L"找不到指定的图像文件";
    }
    if (hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
        return L"没有访问该文件的权限";
    }
    wchar_t buf[128]{};
    std::swprintf(buf, std::size(buf), L"图像解码失败 (0x%08X)", static_cast<unsigned int>(hr));
    return buf;
}

} // namespace

ComPtr<IWICImagingFactory> CreateWicFactory() {
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        CoCreateInstance(
            kClsidWicFactory1,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory));
    }
    return factory;
}

const std::unordered_set<std::wstring>& GetBuiltinExtensionSet() {
    static const std::unordered_set<std::wstring> kBuiltin = {
        L".jpg", L".jpeg", L".jpe", L".jfif", L".exif",
        L".png", L".apng",
        L".gif",
        L".bmp", L".dib", L".rle",
        L".webp",
        L".ico", L".icon", L".cur",
        L".tif", L".tiff",
        L".jxr", L".wdp", L".hdp",
        L".heic", L".heif", L".hif", L".heics", L".heifs", L".avci", L".avcs",
        L".avif", L".avifs",
        L".jxl",
        L".dds",
        L".dng", L".cr2", L".cr3", L".crw", L".nef", L".nrw",
        L".arw", L".srf", L".sr2", L".raf", L".orf", L".ori",
        L".rw2", L".raw", L".rwl", L".pef", L".srw", L".3fr",
        L".fff", L".iiq", L".erf", L".mef", L".mos", L".mrw",
        L".kdc", L".dcr", L".x3f", L".bay", L".cap", L".dcs",
        L".drf", L".eip", L".k25", L".ptx", L".pxn"
    };
    return kBuiltin;
}

const std::unordered_set<std::wstring>& GetDynamicExtensionSet() {
    static const std::unordered_set<std::wstring> kSet = []() {
        std::unordered_set<std::wstring> exts = GetBuiltinExtensionSet();

        // Dynamically merge any additional third-party WIC decoder extensions installed on the system
        ComPtr<IWICImagingFactory> factory = CreateWicFactory();
        if (factory) {
            ComPtr<IEnumUnknown> enumerator;
            if (SUCCEEDED(factory->CreateComponentEnumerator(WICDecoder, WICComponentEnumerateDefault, &enumerator)) && enumerator) {
                ComPtr<IUnknown> unk;
                ULONG fetched = 0;
                while (enumerator->Next(1, &unk, &fetched) == S_OK && fetched == 1) {
                    ComPtr<IWICBitmapCodecInfo> info;
                    if (SUCCEEDED(unk.As(&info)) && info) {
                        UINT cch = 0;
                        if (SUCCEEDED(info->GetFileExtensions(0, nullptr, &cch)) && cch > 0 && cch < 2048) {
                            std::wstring list(cch, L'\0');
                            if (SUCCEEDED(info->GetFileExtensions(cch, list.data(), &cch))) {
                                while (!list.empty() && list.back() == L'\0') list.pop_back();
                                size_t start = 0;
                                while (start < list.size()) {
                                    size_t comma = list.find(L',', start);
                                    std::wstring token = (comma == std::wstring::npos)
                                        ? list.substr(start)
                                        : list.substr(start, comma - start);
                                    for (auto& ch : token) ch = static_cast<wchar_t>(std::towlower(ch));
                                    if (!token.empty() && token[0] == L'.') {
                                        exts.insert(std::move(token));
                                    }
                                    if (comma == std::wstring::npos) break;
                                    start = comma + 1;
                                }
                            }
                        }
                    }
                    unk.Reset();
                }
            }
        }
        return exts;
    }();
    return kSet;
}

bool IsSupportedImageExtension(const std::filesystem::path& path) {
    if (!path.has_extension()) return false;
    std::wstring ext = path.extension().wstring();
    for (auto& ch : ext) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    // Zero-overhead O(1) lookup on cold start without touching COM/AppX registry
    const auto& builtin = GetBuiltinExtensionSet();
    return builtin.find(ext) != builtin.end();
}

std::wstring GetSupportedDialogFilterPattern() {
    const auto& exts = GetDynamicExtensionSet();
    std::vector<std::wstring> sorted(exts.begin(), exts.end());
    std::sort(sorted.begin(), sorted.end());
    std::wstring pattern;
    for (size_t i = 0; i < sorted.size(); ++i) {
        if (i > 0) pattern += L';';
        pattern += L'*';
        pattern += sorted[i];
    }
    return pattern;
}

DecodedImage DecodeImageWic(
    IWICImagingFactory* factory,
    const std::filesystem::path& path,
    uint32_t maxDimension) {
    DecodedImage result;
    result.path = path;

    if (!factory) {
        result.errorMsg = L"WIC 工厂未初始化";
        return result;
    }

    std::error_code ec;
    auto fsize = std::filesystem::file_size(path, ec);
    if (!ec) {
        result.fileSizeBytes = fsize;
    }

    // Open with STGM_SHARE_DENY_NONE so the file is never locked from Explorer edits/renames
    ComPtr<IStream> stream;
    HRESULT hr = SHCreateStreamOnFileEx(
        path.c_str(),
        STGM_READ | STGM_SHARE_DENY_NONE,
        FILE_ATTRIBUTE_NORMAL,
        FALSE,
        nullptr,
        &stream);
    if (FAILED(hr) || !stream) {
        result.errorMsg = FormatWicError(hr, path);
        return result;
    }

    // Sniff format from stream content rather than trusting file extension
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(
        stream.Get(),
        nullptr,
        WICDecodeMetadataCacheOnDemand,
        &decoder);
    if (FAILED(hr) || !decoder) {
        result.errorMsg = FormatWicError(hr, path);
        return result;
    }

    GUID containerGuid{};
    if (SUCCEEDED(decoder->GetContainerFormat(&containerGuid))) {
        result.formatName = QueryDecoderFormatName(decoder.Get(), containerGuid);
    }

    UINT frameCount = 0;
    decoder->GetFrameCount(&frameCount);
    if (frameCount == 0) {
        result.errorMsg = L"图像不包含任何有效帧";
        return result;
    }

    if (containerGuid == GUID_ContainerFormatGif && frameCount > 1) {
        if (DecodeAnimatedGif(factory, decoder.Get(), frameCount, maxDimension, result)) {
            result.success = true;
            return result;
        }
        result.frames.clear();
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) {
        result.errorMsg = FormatWicError(hr, path);
        return result;
    }

    result.exifOrientation = ReadExifOrientation(frame.Get());

    // Convert to 32bppPBGRA first so all indexed/grayscale/CMYK/16bpc formats support rotation & scaling
    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr)) {
        result.errorMsg = FormatWicError(hr, path);
        return result;
    }

    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        result.errorMsg = FormatWicError(hr, path);
        return result;
    }

    ComPtr<IWICBitmapSource> source = converter;

    WICBitmapTransformOptions transform = ExifToWicTransform(result.exifOrientation);
    ComPtr<IWICBitmapFlipRotator> rotator;
    if (transform != WICBitmapTransformRotate0) {
        if (SUCCEEDED(factory->CreateBitmapFlipRotator(&rotator)) &&
            SUCCEEDED(rotator->Initialize(source.Get(), transform))) {
            source = rotator;
        }
    }

    UINT width = 0, height = 0;
    source->GetSize(&width, &height);
    if (width == 0 || height == 0) {
        result.errorMsg = L"图像尺寸无效";
        return result;
    }

    result.originalWidth = width;
    result.originalHeight = height;

    // Clamp oversized panoramas/scans to D3D11 maximum texture size
    uint32_t outW = width;
    uint32_t outH = height;
    ComPtr<IWICBitmapScaler> scaler;
    if (maxDimension > 0 && (outW > maxDimension || outH > maxDimension)) {
        double scale = std::min(
            static_cast<double>(maxDimension) / static_cast<double>(outW),
            static_cast<double>(maxDimension) / static_cast<double>(outH));
        outW = std::max<uint32_t>(1, static_cast<uint32_t>( std::lround(outW * scale) ));
        outH = std::max<uint32_t>(1, static_cast<uint32_t>( std::lround(outH * scale) ));

        if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(source.Get(), outW, outH, WICBitmapInterpolationModeHighQualityCubic))) {
            source = scaler;
        } else {
            result.errorMsg = L"超大图像降采样失败";
            return result;
        }
    }

    const uint64_t stride = static_cast<uint64_t>(outW) * 4ULL;
    const uint64_t totalBytes = stride * static_cast<uint64_t>(outH);
    if (totalBytes == 0 || totalBytes > 1024ULL * 1024ULL * 1024ULL) {
        result.errorMsg = L"图像尺寸超出内存安全上限";
        return result;
    }

    DecodedFrame df;
    df.width = outW;
    df.height = outH;
    df.delayMs = 0;
    df.pixels.resize(static_cast<size_t>(totalBytes));

    hr = source->CopyPixels(
        nullptr,
        static_cast<UINT>(stride),
        static_cast<UINT>(totalBytes),
        df.pixels.data());
    if (FAILED(hr)) {
        result.errorMsg = FormatWicError(hr, path);
        return result;
    }

    result.hasTransparency = CheckBufferHasAlpha(df.pixels.data(), df.pixels.size());
    result.frames.push_back(std::move(df));
    result.success = true;
    return result;
}

DecodedThumbnail DecodeThumbnailWic(
    IWICImagingFactory* factory,
    const std::filesystem::path& path,
    uint32_t maxThumbDim) {
    DecodedThumbnail thumb;
    thumb.path = path;
    if (!factory || maxThumbDim == 0) {
        return thumb;
    }

    ComPtr<IStream> stream;
    if (FAILED(SHCreateStreamOnFileEx(
            path.c_str(),
            STGM_READ | STGM_SHARE_DENY_NONE,
            FILE_ATTRIBUTE_NORMAL,
            FALSE,
            nullptr,
            &stream)) || !stream) {
        return thumb;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(
            stream.Get(),
            nullptr,
            WICDecodeMetadataCacheOnDemand,
            &decoder)) || !decoder) {
        return thumb;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return thumb;
    }

    UINT srcW = 0, srcH = 0;
    if (FAILED(frame->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0) {
        return thumb;
    }

    uint16_t exif = ReadExifOrientation(frame.Get());
    WICBitmapTransformOptions transform = ExifToWicTransform(exif);

    uint32_t dstW = srcW;
    uint32_t dstH = srcH;
    if (dstW > maxThumbDim || dstH > maxThumbDim) {
        double scale = std::min(
            static_cast<double>(maxThumbDim) / static_cast<double>(dstW),
            static_cast<double>(maxThumbDim) / static_cast<double>(dstH));
        dstW = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(dstW * scale)));
        dstH = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(dstH * scale)));
    }

    // Fast path: scale directly on IWICBitmapFrameDecode first so WIC's JPEG decoder
    // performs hardware/SIMD DCT decode-time downsampling (1/2, 1/4, 1/8) without
    // allocating a full-resolution 24MP buffer!
    ComPtr<IWICBitmapSource> pipeline;
    ComPtr<IWICBitmapScaler> preScaler;
    ComPtr<IWICFormatConverter> converter;

    bool fastScaled = false;
    if (SUCCEEDED(factory->CreateBitmapScaler(&preScaler)) &&
        SUCCEEDED(preScaler->Initialize(frame.Get(), dstW, dstH, WICBitmapInterpolationModeFant))) {
        if (SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
            SUCCEEDED(converter->Initialize(
                preScaler.Get(),
                GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone,
                nullptr,
                0.0,
                WICBitmapPaletteTypeCustom))) {
            pipeline = converter;
            fastScaled = true;
        }
    }

    // Fallback for indexed/exotic formats that require format conversion before scaling
    ComPtr<IWICBitmapScaler> postScaler;
    if (!fastScaled) {
        converter.Reset();
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(
                frame.Get(),
                GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone,
                nullptr,
                0.0,
                WICBitmapPaletteTypeCustom))) {
            return thumb;
        }
        if (FAILED(factory->CreateBitmapScaler(&postScaler)) ||
            FAILED(postScaler->Initialize(converter.Get(), dstW, dstH, WICBitmapInterpolationModeFant))) {
            return thumb;
        }
        pipeline = postScaler;
    }

    ComPtr<IWICBitmapFlipRotator> rotator;
    if (transform != WICBitmapTransformRotate0) {
        if (SUCCEEDED(factory->CreateBitmapFlipRotator(&rotator)) &&
            SUCCEEDED(rotator->Initialize(pipeline.Get(), transform))) {
            pipeline = rotator;
        }
    }

    UINT finalW = 0, finalH = 0;
    if (FAILED(pipeline->GetSize(&finalW, &finalH)) || finalW == 0 || finalH == 0) {
        return thumb;
    }

    const UINT stride = finalW * 4;
    const UINT totalBytes = stride * finalH;
    thumb.pixels.resize(totalBytes);
    if (FAILED(pipeline->CopyPixels(nullptr, stride, totalBytes, thumb.pixels.data()))) {
        thumb.pixels.clear();
        return thumb;
    }

    thumb.width = finalW;
    thumb.height = finalH;
    thumb.hasTransparency = CheckBufferHasAlpha(thumb.pixels.data(), thumb.pixels.size());
    thumb.success = true;
    return thumb;
}

std::optional<DecodedImage> DecodeClipboardImage(IWICImagingFactory* factory, HWND hwnd, uint32_t maxDimension) {
    if (!factory || !OpenClipboard(hwnd)) {
        return std::nullopt;
    }

    struct ClipboardGuard {
        ~ClipboardGuard() { CloseClipboard(); }
    } guard;

    // 1. Check PNG clipboard format first (preserves full alpha channel from browsers / screenshot tools)
    UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    if (pngFmt && IsClipboardFormatAvailable(pngFmt)) {
        HANDLE hData = GetClipboardData(pngFmt);
        if (hData) {
            SIZE_T sz = GlobalSize(hData);
            const void* ptr = GlobalLock(hData);
            if (ptr && sz > 0) {
                ComPtr<IWICStream> stream;
                if (SUCCEEDED(factory->CreateStream(&stream))) {
                    // Copy to safe temporary buffer before unlocking clipboard memory
                    std::vector<uint8_t> pngBytes(
                        static_cast<const uint8_t*>(ptr),
                        static_cast<const uint8_t*>(ptr) + sz);
                    GlobalUnlock(hData);

                    if (SUCCEEDED(stream->InitializeFromMemory(pngBytes.data(), static_cast<DWORD>(pngBytes.size())))) {
                        ComPtr<IWICBitmapDecoder> decoder;
                        ComPtr<IWICBitmapFrameDecode> frame;
                        ComPtr<IWICFormatConverter> converter;
                        if (SUCCEEDED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) &&
                            SUCCEEDED(decoder->GetFrame(0, &frame)) &&
                            SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
                            SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                            UINT w = 0, h = 0;
                            converter->GetSize(&w, &h);
                            if (w > 0 && h > 0 && w <= maxDimension && h <= maxDimension) {
                                DecodedImage img;
                                img.path = L"[剪贴板图片]";
                                img.formatName = L"Clipboard PNG";
                                img.originalWidth = w;
                                img.originalHeight = h;
                                img.fileSizeBytes = pngBytes.size();
                                DecodedFrame df;
                                df.width = w;
                                df.height = h;
                                df.pixels.resize(static_cast<size_t>(w) * h * 4);
                                if (SUCCEEDED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(df.pixels.size()), df.pixels.data()))) {
                                    img.hasTransparency = CheckBufferHasAlpha(df.pixels.data(), df.pixels.size());
                                    img.frames.push_back(std::move(df));
                                    img.success = true;
                                    return img;
                                }
                            }
                        }
                    }
                    return std::nullopt;
                }
                GlobalUnlock(hData);
            }
        }
    }

    // 2. Standard CF_DIB (from PrintScreen / Win+Shift+S / image editors)
    if (IsClipboardFormatAvailable(CF_DIB)) {
        HBITMAP hbm = nullptr;
        HANDLE hDib = GetClipboardData(CF_DIB);
        if (hDib) {
            const auto* bmi = static_cast<const BITMAPINFO*>(GlobalLock(hDib));
            if (bmi) {
                HDC hdc = GetDC(nullptr);
                const uint8_t* bits = reinterpret_cast<const uint8_t*>(bmi) + bmi->bmiHeader.biSize;
                if (bmi->bmiHeader.biBitCount <= 8) {
                    UINT colors = bmi->bmiHeader.biClrUsed ? bmi->bmiHeader.biClrUsed : (1u << bmi->bmiHeader.biBitCount);
                    bits += colors * sizeof(RGBQUAD);
                } else if (bmi->bmiHeader.biCompression == BI_BITFIELDS) {
                    bits += 3 * sizeof(DWORD);
                }
                hbm = CreateDIBitmap(hdc, &bmi->bmiHeader, CBM_INIT, bits, bmi, DIB_RGB_COLORS);
                ReleaseDC(nullptr, hdc);
                GlobalUnlock(hDib);
            }
        }
        if (hbm) {
            ComPtr<IWICBitmap> wicBmp;
            HRESULT hr = factory->CreateBitmapFromHBITMAP(hbm, nullptr, WICBitmapIgnoreAlpha, &wicBmp);
            DeleteObject(hbm);
            if (SUCCEEDED(hr) && wicBmp) {
                ComPtr<IWICFormatConverter> converter;
                if (SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
                    SUCCEEDED(converter->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                    UINT w = 0, h = 0;
                    converter->GetSize(&w, &h);
                    if (w > 0 && h > 0 && w <= maxDimension && h <= maxDimension) {
                        DecodedImage img;
                        img.path = L"[剪贴板图片]";
                        img.formatName = L"Clipboard Bitmap";
                        img.originalWidth = w;
                        img.originalHeight = h;
                        DecodedFrame df;
                        df.width = w;
                        df.height = h;
                        df.pixels.resize(static_cast<size_t>(w) * h * 4);
                        if (SUCCEEDED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(df.pixels.size()), df.pixels.data()))) {
                            img.hasTransparency = false;
                            img.frames.push_back(std::move(df));
                            img.success = true;
                            return img;
                        }
                    }
                }
            }
        }
    }

    return std::nullopt;
}

bool CopyImageToClipboard(IWICImagingFactory* factory, HWND hwnd, const std::filesystem::path& path) {
    if (!factory || path.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return false;

    DecodedImage decoded = DecodeImageWic(factory, path, 16384);
    if (!decoded.success || decoded.frames.empty()) {
        return false;
    }

    const auto& frame = decoded.frames[0];
    const uint32_t w = frame.width;
    const uint32_t h = frame.height;
    if (w == 0 || h == 0) return false;

    const size_t pixelBytes = static_cast<size_t>(w) * h * 4;
    const size_t totalSize = sizeof(BITMAPINFOHEADER) + pixelBytes;

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, totalSize);
    if (!hMem) return false;

    auto* dst = static_cast<uint8_t*>(GlobalLock(hMem));
    if (!dst) {
        GlobalFree(hMem);
        return false;
    }

    auto* bih = reinterpret_cast<BITMAPINFOHEADER*>(dst);
    std::memset(bih, 0, sizeof(BITMAPINFOHEADER));
    bih->biSize = sizeof(BITMAPINFOHEADER);
    bih->biWidth = static_cast<LONG>(w);
    bih->biHeight = static_cast<LONG>(h); // Bottom-up DIB for maximum app compatibility (WeChat/QQ/Office/Paint)
    bih->biPlanes = 1;
    bih->biBitCount = 32;
    bih->biCompression = BI_RGB;
    bih->biSizeImage = static_cast<DWORD>(pixelBytes);

    uint8_t* dstPixels = dst + sizeof(BITMAPINFOHEADER);
    // Composite transparent pixels over white for standard CF_DIB receivers & flip bottom-up
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* srcRow = frame.pixels.data() + static_cast<size_t>(h - 1 - y) * w * 4;
        uint8_t* dstRow = dstPixels + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* sp = srcRow + static_cast<size_t>(x) * 4;
            uint8_t* dp = dstRow + static_cast<size_t>(x) * 4;
            uint8_t a = sp[3];
            uint8_t invA = static_cast<uint8_t>(255 - a);
            dp[0] = static_cast<uint8_t>(std::min<int>(255, sp[0] + invA));
            dp[1] = static_cast<uint8_t>(std::min<int>(255, sp[1] + invA));
            dp[2] = static_cast<uint8_t>(std::min<int>(255, sp[2] + invA));
            dp[3] = 255;
        }
    }

    GlobalUnlock(hMem);

    if (!OpenClipboard(hwnd)) {
        GlobalFree(hMem);
        return false;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, hMem)) {
        CloseClipboard();
        GlobalFree(hMem);
        return false;
    }
    CloseClipboard();
    return true;
}

// ============================================================================
// AsyncImageLoader
// ============================================================================

AsyncImageLoader::AsyncImageLoader(HWND notifyHwnd)
    : notifyHwnd_(notifyHwnd),
      worker_(&AsyncImageLoader::WorkerLoop, this) {}

AsyncImageLoader::~AsyncImageLoader() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        desiredPrimary_.reset();
        desiredPreload_.reset();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AsyncImageLoader::SetMaxTextureDimension(uint32_t maxDim) {
    if (maxDim > 0) {
        maxDim_.store(maxDim, std::memory_order_relaxed);
    }
}

void AsyncImageLoader::Request(
    const std::filesystem::path& primaryPath,
    const std::optional<std::filesystem::path>& preloadPath) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!primaryPath.empty() && primaryPath != activeDecoding_) {
            desiredPrimary_ = primaryPath;
        } else if (primaryPath.empty()) {
            desiredPrimary_.reset();
        }

        if (preloadPath && !preloadPath->empty() && *preloadPath != activeDecoding_) {
            desiredPreload_ = preloadPath;
        } else {
            desiredPreload_.reset();
        }
    }
    cv_.notify_one();
}

void AsyncImageLoader::CancelPending() {
    std::lock_guard<std::mutex> lock(mutex_);
    desiredPrimary_.reset();
    desiredPreload_.reset();
}

std::vector<DecodedImage> AsyncImageLoader::DrainCompleted() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<DecodedImage> out = std::move(completed_);
    completed_.clear();
    return out;
}

void AsyncImageLoader::WorkerLoop() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> factory = CreateWicFactory();

    while (true) {
        std::filesystem::path taskPath;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() {
                return stop_ || desiredPrimary_.has_value() || desiredPreload_.has_value();
            });
            if (stop_) {
                break;
            }
            if (desiredPrimary_.has_value()) {
                taskPath = std::move(*desiredPrimary_);
                desiredPrimary_.reset();
                if (desiredPreload_ && *desiredPreload_ == taskPath) {
                    desiredPreload_.reset();
                }
            } else if (desiredPreload_.has_value()) {
                taskPath = std::move(*desiredPreload_);
                desiredPreload_.reset();
            } else {
                continue;
            }
            activeDecoding_ = taskPath;
        }

        uint32_t maxDim = maxDim_.load(std::memory_order_relaxed);
        DecodedImage img = DecodeImageWic(factory.Get(), taskPath, maxDim);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            activeDecoding_.clear();
            // Cap pending uncollected decoded buffers to avoid memory buildup if UI is blocked
            if (completed_.size() >= 3) {
                completed_.erase(completed_.begin());
            }
            completed_.push_back(std::move(img));
        }

        if (notifyHwnd_) {
            PostMessageW(notifyHwnd_, WM_APP_IMAGE_READY, 0, 0);
        }
    }

    factory.Reset();
    if (SUCCEEDED(coHr)) {
        CoUninitialize();
    }
}

// ============================================================================
// AsyncThumbnailLoader
// ============================================================================

AsyncThumbnailLoader::AsyncThumbnailLoader(HWND notifyHwnd)
    : notifyHwnd_(notifyHwnd),
      worker_(&AsyncThumbnailLoader::WorkerLoop, this) {}

AsyncThumbnailLoader::~AsyncThumbnailLoader() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        queue_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AsyncThumbnailLoader::SetPriorityQueue(
    uint64_t generation,
    std::vector<std::filesystem::path> orderedPaths,
    uint32_t thumbSize) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        generation_ = generation;
        thumbSize_ = thumbSize;
        queue_ = std::move(orderedPaths);
    }
    cv_.notify_one();
}

void AsyncThumbnailLoader::ClearQueue() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
}

std::vector<DecodedThumbnail> AsyncThumbnailLoader::DrainCompleted() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<DecodedThumbnail> out = std::move(completed_);
    completed_.clear();
    return out;
}

void AsyncThumbnailLoader::WorkerLoop() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> factory = CreateWicFactory();

    while (true) {
        std::filesystem::path nextPath;
        uint64_t gen = 0;
        uint32_t thumbSize = 128;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return stop_ || !queue_.empty(); });
            if (stop_) {
                break;
            }
            nextPath = std::move(queue_.front());
            queue_.erase(queue_.begin());
            gen = generation_;
            thumbSize = thumbSize_;
        }

        DecodedThumbnail thumb = DecodeThumbnailWic(factory.Get(), nextPath, thumbSize);
        thumb.folderGeneration = gen;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (gen == generation_) {
                completed_.push_back(std::move(thumb));
            }
        }

        if (notifyHwnd_) {
            PostMessageW(notifyHwnd_, WM_APP_THUMB_READY, 0, 0);
        }
    }

    factory.Reset();
    if (SUCCEEDED(coHr)) {
        CoUninitialize();
    }
}

} // namespace biv
