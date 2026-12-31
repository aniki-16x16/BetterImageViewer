#pragma once

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <d2d1_1.h>
#include <d2d1helper.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_3.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace biv {

using Microsoft::WRL::ComPtr;

constexpr UINT WM_APP_IMAGE_READY = WM_APP + 1;
constexpr UINT WM_APP_THUMB_READY = WM_APP + 2;
constexpr UINT WM_APP_GPU_READY   = WM_APP + 3;

enum class BackdropMode : int {
    Checkerboard = 0,
    Dark = 1,
    Light = 2,
};

enum class SamplingMode : int {
    Auto = 0,    // HighQualityCubic normally, NearestNeighbor when zoom >= 400%
    Smooth = 1,  // Always HighQualityCubic
    Nearest = 2, // Always NearestNeighbor (pixel art)
};

// Dynamic DPI lookup safe across all Windows 10 releases (1507..22H2) and Windows 11.
// Avoids hard import table binding to user32!GetDpiForWindow on early Win10 builds.
inline UINT GetWindowDpiSafe(HWND hwnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const auto pGetDpiForWindow = []() -> GetDpiForWindowFn {
        if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
            return reinterpret_cast<GetDpiForWindowFn>(
                GetProcAddress(user32, "GetDpiForWindow"));
        }
        return nullptr;
    }();

    if (pGetDpiForWindow && hwnd) {
        UINT dpi = pGetDpiForWindow(hwnd);
        if (dpi > 0) {
            return dpi;
        }
    }

    // Fallback for early Win10 (1507/1511): Shcore!GetDpiForMonitor (available since Win8.1)
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static const auto pGetDpiForMonitor = []() -> GetDpiForMonitorFn {
        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (!shcore) {
            shcore = LoadLibraryW(L"shcore.dll");
        }
        if (shcore) {
            return reinterpret_cast<GetDpiForMonitorFn>(
                GetProcAddress(shcore, "GetDpiForMonitor"));
        }
        return nullptr;
    }();

    if (pGetDpiForMonitor && hwnd) {
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        UINT dpiX = 96, dpiY = 96;
        if (mon && SUCCEEDED(pGetDpiForMonitor(mon, 0 /*MDT_EFFECTIVE_DPI*/, &dpiX, &dpiY)) && dpiX > 0) {
            return dpiX;
        }
    }

    HDC hdc = GetDC(hwnd);
    UINT dpi = 96;
    if (hdc) {
        int logPixels = GetDeviceCaps(hdc, LOGPIXELSX);
        if (logPixels > 0) {
            dpi = static_cast<UINT>(logPixels);
        }
        ReleaseDC(hwnd, hdc);
    }
    return dpi;
}

// Enable native dark window title bar on Windows 11 and Windows 10 (1809+).
inline void ApplyDarkTitleBar(HWND hwnd) {
    if (!hwnd) return;
    BOOL useDark = TRUE;
    // Attribute 20: Windows 10 2004+ (Build 18985+) and Windows 11
    HRESULT hr = DwmSetWindowAttribute(hwnd, 20, &useDark, sizeof(useDark));
    if (FAILED(hr)) {
        // Attribute 19: Windows 10 1809 - 1909
        DwmSetWindowAttribute(hwnd, 19, &useDark, sizeof(useDark));
    }
}

inline bool ExpDecay(float& current, float target, float dt, float speed, float epsilon = 0.0005f) {
    float diff = std::fabs(current - target);
    if (diff > epsilon) {
        float t = 1.0f - std::exp(-speed * dt);
        current += (target - current) * t;
        if (std::fabs(current - target) <= epsilon) {
            current = target;
            return false;
        }
        return true;
    }
    current = target;
    return false;
}

inline bool ExpDecayPoint(D2D1_POINT_2F& current, D2D1_POINT_2F target, float dt, float speed, float epsilon = 0.08f) {
    float dx = target.x - current.x;
    float dy = target.y - current.y;
    float dist = std::sqrt(dx * dx + dy * dy);
    if (dist > epsilon) {
        float t = 1.0f - std::exp(-speed * dt);
        current.x += dx * t;
        current.y += dy * t;
        float ndx = target.x - current.x;
        float ndy = target.y - current.y;
        if (std::sqrt(ndx * ndx + ndy * ndy) <= epsilon) {
            current = target;
            return false;
        }
        return true;
    }
    current = target;
    return false;
}

inline std::wstring FormatByteSize(uint64_t bytes) {
    wchar_t buf[64]{};
    if (bytes < 1024) {
        std::swprintf(buf, std::size(buf), L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ULL * 1024ULL) {
        std::swprintf(buf, std::size(buf), L"%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::swprintf(buf, std::size(buf), L"%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    return buf;
}

inline bool PointInRect(D2D1_POINT_2F pt, const D2D1_RECT_F& rc) {
    return pt.x >= rc.left && pt.x <= rc.right && pt.y >= rc.top && pt.y <= rc.bottom;
}

} // namespace biv
