#include "viewer_app.h"
#include "resource.h"

namespace biv {

namespace {

constexpr wchar_t kWindowClassName[] = L"BetterImageViewerNativeWndClass";
constexpr wchar_t kAppTitle[] = L"Better Image Viewer";

// Context menu command IDs
enum MenuCmd : UINT {
    IDM_OPEN_FILE = 1001,
    IDM_PASTE_IMAGE,
    IDM_COPY_IMAGE,
    IDM_COPY_PATH,
    IDM_REVEAL_EXPLORER,
    IDM_FIT_WINDOW,
    IDM_ACTUAL_SIZE,
    IDM_ROTATE_CW,
    IDM_ROTATE_CCW,
    IDM_SAMPLING_AUTO,
    IDM_SAMPLING_SMOOTH,
    IDM_SAMPLING_NEAREST,
    IDM_BACKDROP_CHECKER,
    IDM_BACKDROP_DARK,
    IDM_BACKDROP_LIGHT,
    IDM_TOGGLE_FILMSTRIP,
    IDM_TOGGLE_INFO,
    IDM_TOGGLE_FULLSCREEN,
};

D2D1_COLOR_F Rgba(uint32_t hexRgb, float alpha = 1.0f) {
    return D2D1::ColorF(hexRgb, alpha);
}

} // namespace

ViewerApp::~ViewerApp() {
    imageLoader_.reset();
    thumbLoader_.reset();
    imageCache_.clear();
    thumbCache_.clear();
    clipboardImage_.reset();
    renderer_.Shutdown();
    uiWicFactory_.Reset();
}

bool ViewerApp::Create(
    HINSTANCE hInstance,
    int nCmdShow,
    const std::optional<std::filesystem::path>& initialPath) {
    hInstance_ = hInstance;
    config_ = AppConfig::Load();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS; // Do not set CS_HREDRAW|CS_VREDRAW so DirectComposition resizes without GDI flicker
    wc.lpfnWndProc = &ViewerApp::StaticWndProc;
    wc.hInstance = hInstance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInstance_, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        hInstance_,
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));
    wc.hbrBackground = nullptr; // Prevent GDI background erase flashes
    wc.lpszClassName = kWindowClassName;

    if (!RegisterClassExW(&wc)) {
        return false;
    }

    int x = config_.hasWindowRect ? config_.windowX : CW_USEDEFAULT;
    int y = config_.hasWindowRect ? config_.windowY : CW_USEDEFAULT;
    int w = config_.windowWidth;
    int h = config_.windowHeight;

    // Ensure saved coordinates are visible on at least one active monitor (handles unplugged monitors on Win10/11)
    if (config_.hasWindowRect) {
        RECT testRc{x, y, x + w, y + h};
        HMONITOR mon = MonitorFromRect(&testRc, MONITOR_DEFAULTTONULL);
        if (!mon) {
            x = CW_USEDEFAULT;
            y = CW_USEDEFAULT;
        }
    }

    hwnd_ = CreateWindowExW(
        WS_EX_ACCEPTFILES,
        kWindowClassName,
        kAppTitle,
        WS_OVERLAPPEDWINDOW,
        x,
        y,
        w,
        h,
        nullptr,
        nullptr,
        hInstance_,
        this);
    if (!hwnd_) {
        return false;
    }

    ApplyDarkTitleBar(hwnd_);
    DragAcceptFiles(hwnd_, TRUE);

    // Kick off asynchronous WIC image decoding on a second CPU core IN PARALLEL
    // with instant WARP Direct2D initialization (~14 ms)!
    if (initialPath && !initialPath->empty()) {
        EnsureImageLoader();
        OpenPath(*initialPath);
    }

    UINT dpi = GetWindowDpiSafe(hwnd_);
    if (!renderer_.Initialize(hwnd_, dpi)) {
        MessageBoxW(hwnd_, L"无法初始化 Direct2D / D3D11 图形设备。", kAppTitle, MB_ICONERROR | MB_OK);
        return false;
    }

    if (imageLoader_) {
        imageLoader_->SetMaxTextureDimension(renderer_.MaxBitmapDimension());
    }

    WakeHud();
    ProcessCompletedImages();
    TickAndRender();

    int showCmd = config_.isMaximized
        ? SW_SHOWMAXIMIZED
        : ((nCmdShow == SW_HIDE || nCmdShow == SW_MINIMIZE || nCmdShow == SW_SHOWMINIMIZED) ? SW_SHOWNORMAL : nCmdShow);
    ShowWindow(hwnd_, showCmd);
    UpdateWindow(hwnd_);
    TickAndRender();

    // Launch background Hardware GPU warm-up AFTER the window and first UI frame are already
    // visible on screen, avoiding Windows LoaderLock contention during ShowWindow!
    renderer_.StartAsyncHardwareInit();

    return true;
}

int ViewerApp::RunMessageLoop() {
    MSG msg{};
    while (true) {
        if (IsAnimating() && !IsIconic(hwnd_)) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    return static_cast<int>(msg.wParam);
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            auto t0 = std::chrono::steady_clock::now();
            TickAndRender();
            auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            // Guard against 0ms Present spin if display is occluded/off
            if (elapsedMs == 0 && IsAnimating()) {
                Sleep(1);
            }
        } else {
            hasValidTick_ = false;
            BOOL ret = GetMessageW(&msg, nullptr, 0, 0);
            if (ret <= 0) {
                return static_cast<int>(msg.wParam);
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}

LRESULT CALLBACK ViewerApp::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ViewerApp* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<ViewerApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<ViewerApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ViewerApp::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd_, &ps);
            if (renderer_.IsReady()) {
                TickAndRender();
            } else if (hdc) {
                // Instant dark canvas fill before D3D11 finishes cold startup
                HBRUSH br = CreateSolidBrush(RGB(20, 20, 23));
                FillRect(hdc, &ps.rcPaint, br);
                DeleteObject(br);
            }
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_SIZE: {
            UINT w = LOWORD(lParam);
            UINT h = HIWORD(lParam);
            if (wParam == SIZE_MINIMIZED) {
                // Active memory slimming on minimize
                KillTimer(hwnd_, kTimerGifFrame);
                EvictNonCurrentImages();
                if (!filmstripExpanded_) {
                    thumbCache_.clear();
                }
                renderer_.TrimMemory();
                return 0;
            }
            if (w > 0 && h > 0) {
                renderer_.Resize(w, h);
                if (renderer_.WasDeviceRecreated()) {
                    renderer_.ClearDeviceRecreatedFlag();
                    imageCache_.clear();
                    cachedImageBytes_ = 0;
                    thumbCache_.clear();
                    if (!currentPath_.empty()) {
                        ScheduleImageRequests();
                    }
                }
                if (autoFitMode_) {
                    ResetViewToFit(true);
                }
                if (filmstripExpanded_) {
                    UpdateLazyThumbnails();
                }
                TickAndRender();
            }
            return 0;
        }

        case WM_DPICHANGED: {
            UINT newDpi = HIWORD(wParam);
            renderer_.SetDpi(newDpi);
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(
                    hwnd_,
                    nullptr,
                    suggested->left,
                    suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }
            if (autoFitMode_) {
                ResetViewToFit(true);
            }
            TickAndRender();
            return 0;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            float scale = renderer_.DpiScale();
            mmi->ptMinTrackSize.x = static_cast<LONG>(420.0f * scale);
            mmi->ptMinTrackSize.y = static_cast<LONG>(300.0f * scale);
            return 0;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wParam) == WA_INACTIVE) {
                // Schedule active VRAM/DXGI trim 4s after moving to background
                SetTimer(hwnd_, kTimerBackgroundTrim, 4000, nullptr);
            } else {
                KillTimer(hwnd_, kTimerBackgroundTrim);
            }
            return 0;
        }

        case WM_TIMER: {
            if (wParam == kTimerHudHide) {
                KillTimer(hwnd_, kTimerHudHide);
                bool overUi = PointInRect(mouseDip_, toolbarRectDip_) ||
                              (filmstripExpanded_ && PointInRect(mouseDip_, filmstripRectDip_));
                if (!overUi && !isPanningCanvas_ && !isDraggingFilmstrip_) {
                    hudAwake_ = false;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (wParam == kTimerToastHide) {
                KillTimer(hwnd_, kTimerToastHide);
                toastVisible_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (wParam == kTimerGifFrame) {
                const CachedImage* img = CurrentCachedImage();
                if (img && img->frames.size() > 1 && !IsIconic(hwnd_)) {
                    currentGifFrame_ = (currentGifFrame_ + 1) % img->frames.size();
                    uint32_t delay = std::max<uint32_t>(16, img->frames[currentGifFrame_].delayMs);
                    SetTimer(hwnd_, kTimerGifFrame, delay, nullptr);
                    TickAndRender();
                } else {
                    KillTimer(hwnd_, kTimerGifFrame);
                }
            } else if (wParam == kTimerBackgroundTrim) {
                KillTimer(hwnd_, kTimerBackgroundTrim);
                EvictNonCurrentImages();
                renderer_.TrimMemory();
            }
            return 0;
        }

        case WM_APP_IMAGE_READY: {
            ProcessCompletedImages();
            TickAndRender();
            return 0;
        }

        case WM_APP_THUMB_READY: {
            ProcessCompletedThumbnails();
            TickAndRender();
            return 0;
        }

        case WM_APP_GPU_READY: {
            OnHardwareGpuReady();
            return 0;
        }

        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            if (count > 0) {
                UINT len = DragQueryFileW(hDrop, 0, nullptr, 0);
                if (len > 0) {
                    std::wstring buf(len + 1, L'\0');
                    DragQueryFileW(hDrop, 0, buf.data(), len + 1);
                    buf.resize(len);
                    OpenPath(std::filesystem::path(buf));
                }
            }
            DragFinish(hDrop);
            WakeHud();
            TickAndRender();
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                trackingMouseLeave_ = true;
            }
            mouseInWindow_ = true;
            D2D1_POINT_2F pt = ClientPixelsToDip(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (std::fabs(pt.x - mouseDip_.x) > 0.5f || std::fabs(pt.y - mouseDip_.y) > 0.5f) {
                mouseDip_ = pt;
                WakeHud();
            }

            if (isPanningCanvas_) {
                float dx = pt.x - lastDragDip_.x;
                float dy = pt.y - lastDragDip_.y;
                lastDragDip_ = pt;
                panDip_.x += dx;
                panDip_.y += dy;
                targetPanDip_.x += dx;
                targetPanDip_.y += dy;
                autoFitMode_ = false;
                TickAndRender();
                return 0;
            }

            if (isDraggingFilmstrip_) {
                float dx = pt.x - dragStartDip_.x;
                if (std::fabs(dx) > 4.0f) {
                    filmstripDragMoved_ = true;
                }
                float maxScroll = std::max(0.0f,
                    static_cast<float>(folderImages_.size()) * (kThumbCardWidthDip + kThumbCardGapDip) -
                    renderer_.ViewportDip().width + 32.0f);
                filmstripScrollX_ = std::clamp(filmstripDragStartScroll_ - dx, 0.0f, maxScroll);
                filmstripTargetScrollX_ = filmstripScrollX_;
                UpdateLazyThumbnails();
                TickAndRender();
                return 0;
            }

            ToolbarButtonId oldHover = hoveredButton_;
            int oldThumb = hoveredThumbIndex_;
            hoveredButton_ = HitTestButtons(pt);
            hoveredThumbIndex_ = HitTestFilmstripItem(pt);
            if (oldHover != hoveredButton_ || oldThumb != hoveredThumbIndex_) {
                TickAndRender();
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            trackingMouseLeave_ = false;
            mouseInWindow_ = false;
            hoveredButton_ = ToolbarButtonId::None;
            hoveredThumbIndex_ = -1;
            if (!isPanningCanvas_ && !isDraggingFilmstrip_) {
                hudAwake_ = false;
            }
            TickAndRender();
            return 0;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd_);
            D2D1_POINT_2F pt = ClientPixelsToDip(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            mouseDip_ = pt;
            WakeHud();

            ToolbarButtonId hitBtn = HitTestButtons(pt);
            if (hitBtn != ToolbarButtonId::None) {
                pressedButton_ = hitBtn;
                SetCapture(hwnd_);
                TickAndRender();
                return 0;
            }

            if (filmstripExpanded_ && PointInRect(pt, filmstripRectDip_)) {
                isDraggingFilmstrip_ = true;
                filmstripDragMoved_ = false;
                dragStartDip_ = pt;
                lastDragDip_ = pt;
                filmstripDragStartScroll_ = filmstripScrollX_;
                SetCapture(hwnd_);
                return 0;
            }

            if (CurrentCachedImage()) {
                isPanningCanvas_ = true;
                dragStartDip_ = pt;
                lastDragDip_ = pt;
                SetCapture(hwnd_);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            D2D1_POINT_2F pt = ClientPixelsToDip(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (GetCapture() == hwnd_) {
                ReleaseCapture();
            }

            if (pressedButton_ != ToolbarButtonId::None) {
                ToolbarButtonId releasedOn = HitTestButtons(pt);
                ToolbarButtonId toRun = (releasedOn == pressedButton_) ? pressedButton_ : ToolbarButtonId::None;
                pressedButton_ = ToolbarButtonId::None;
                if (toRun != ToolbarButtonId::None) {
                    ExecuteButton(toRun);
                }
                TickAndRender();
                return 0;
            }

            if (isDraggingFilmstrip_) {
                isDraggingFilmstrip_ = false;
                if (!filmstripDragMoved_) {
                    int idx = HitTestFilmstripItem(pt);
                    if (idx >= 0 && static_cast<size_t>(idx) < folderImages_.size()) {
                        SelectImageIndex(static_cast<size_t>(idx), true);
                    }
                }
                TickAndRender();
                return 0;
            }

            isPanningCanvas_ = false;
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            D2D1_POINT_2F pt = ClientPixelsToDip(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (HitTestButtons(pt) != ToolbarButtonId::None ||
                (filmstripExpanded_ && PointInRect(pt, filmstripRectDip_))) {
                return 0;
            }
            if (CurrentCachedImage()) {
                ToggleFitOrActualPixels(pt);
                TickAndRender();
            } else {
                ShowOpenFileDialog();
            }
            return 0;
        }

        case WM_MBUTTONDOWN: {
            D2D1_POINT_2F pt = ClientPixelsToDip(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (CurrentCachedImage()) {
                isPanningCanvas_ = true;
                dragStartDip_ = pt;
                lastDragDip_ = pt;
                SetCapture(hwnd_);
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            if (isPanningCanvas_) {
                isPanningCanvas_ = false;
                if (GetCapture() == hwnd_) {
                    ReleaseCapture();
                }
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd_, &screenPt);
            ShowContextMenu(screenPt);
            return 0;
        }

        case WM_XBUTTONDOWN: {
            // Support mouse side Back / Forward buttons for quick folder browsing
            WORD btn = GET_XBUTTON_WPARAM(wParam);
            if (btn == XBUTTON1) {
                PrevImage();
                TickAndRender();
                return TRUE;
            }
            if (btn == XBUTTON2) {
                NextImage();
                TickAndRender();
                return TRUE;
            }
            break;
        }

        case WM_MOUSEWHEEL: {
            POINT clientPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd_, &clientPt);
            D2D1_POINT_2F ptDip = ClientPixelsToDip(clientPt.x, clientPt.y);
            int wheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
            float notches = static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA);

            if (filmstripExpanded_ && PointInRect(ptDip, filmstripRectDip_)) {
                float maxScroll = std::max(0.0f,
                    static_cast<float>(folderImages_.size()) * (kThumbCardWidthDip + kThumbCardGapDip) -
                    renderer_.ViewportDip().width + 32.0f);
                filmstripTargetScrollX_ = std::clamp(
                    filmstripTargetScrollX_ - notches * (kThumbCardWidthDip + kThumbCardGapDip) * 2.5f,
                    0.0f,
                    maxScroll);
                UpdateLazyThumbnails();
                TickAndRender();
                return 0;
            }

            if (CurrentCachedImage()) {
                float factor = std::pow(1.22f, notches);
                SetZoomAnchored(targetZoom_ * factor, ptDip, false);
                TickAndRender();
            }
            return 0;
        }

        case WM_MOUSEHWHEEL: {
            if (filmstripExpanded_ && !folderImages_.empty()) {
                int wheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
                float notches = static_cast<float>(wheelDelta) / static_cast<float>(WHEEL_DELTA);
                float maxScroll = std::max(0.0f,
                    static_cast<float>(folderImages_.size()) * (kThumbCardWidthDip + kThumbCardGapDip) -
                    renderer_.ViewportDip().width + 32.0f);
                filmstripTargetScrollX_ = std::clamp(
                    filmstripTargetScrollX_ + notches * 120.0f,
                    0.0f,
                    maxScroll);
                UpdateLazyThumbnails();
                TickAndRender();
                return 0;
            }
            break;
        }

        case WM_SYSKEYDOWN: {
            if (wParam == VK_RETURN) {
                ToggleFullscreen();
                TickAndRender();
                return 0;
            }
            break;
        }

        case WM_KEYDOWN: {
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

            if (ctrl) {
                switch (wParam) {
                    case 'O':
                        ShowOpenFileDialog();
                        return 0;
                    case 'C':
                        if (shift) CopyCurrentPathToClipboard();
                        else CopyCurrentToClipboard();
                        TickAndRender();
                        return 0;
                    case 'V':
                        PasteFromClipboard();
                        TickAndRender();
                        return 0;
                    case 'E':
                        RevealInExplorer();
                        return 0;
                    case VK_OEM_PLUS:
                    case VK_ADD:
                        if (CurrentCachedImage()) {
                            D2D1_SIZE_F vp = renderer_.ViewportDip();
                            SetZoomAnchored(targetZoom_ * 1.25f, D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f));
                            TickAndRender();
                        }
                        return 0;
                    case VK_OEM_MINUS:
                    case VK_SUBTRACT:
                        if (CurrentCachedImage()) {
                            D2D1_SIZE_F vp = renderer_.ViewportDip();
                            SetZoomAnchored(targetZoom_ / 1.25f, D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f));
                            TickAndRender();
                        }
                        return 0;
                    case '0':
                        ResetViewToFit(false);
                        ShowToast(L"适应窗口");
                        TickAndRender();
                        return 0;
                    case '1':
                        if (CurrentCachedImage()) {
                            D2D1_SIZE_F vp = renderer_.ViewportDip();
                            SetZoomAnchored(1.0f, D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f));
                            ShowToast(L"1:1 实际像素 (100%)");
                            TickAndRender();
                        }
                        return 0;
                }
            }

            switch (wParam) {
                case VK_RIGHT:
                case 'D':
                    NextImage();
                    TickAndRender();
                    return 0;
                case VK_LEFT:
                case 'A':
                    PrevImage();
                    TickAndRender();
                    return 0;
                case VK_HOME:
                    if (!folderImages_.empty()) {
                        SelectImageIndex(0, true);
                        TickAndRender();
                    }
                    return 0;
                case VK_END:
                    if (!folderImages_.empty()) {
                        SelectImageIndex(folderImages_.size() - 1, true);
                        TickAndRender();
                    }
                    return 0;
                case VK_SPACE:
                case '0':
                    if (CurrentCachedImage()) {
                        ResetViewToFit(false);
                        ShowToast(L"适应窗口");
                        TickAndRender();
                    }
                    return 0;
                case '1':
                    if (CurrentCachedImage()) {
                        D2D1_SIZE_F vp = renderer_.ViewportDip();
                        SetZoomAnchored(1.0f, D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f));
                        ShowToast(L"1:1 实际像素 (100%)");
                        TickAndRender();
                    }
                    return 0;
                case 'F':
                    if (const CachedImage* img = CurrentCachedImage()) {
                        float fullFit = ComputeFullFitZoom(img);
                        autoFitMode_ = false;
                        targetZoom_ = std::clamp(fullFit, 0.01f, 64.0f);
                        targetPanDip_ = {0.0f, 0.0f};
                        ShowToast(L"铺满窗口");
                        TickAndRender();
                    }
                    return 0;
                case VK_OEM_PLUS:
                case VK_ADD:
                    if (CurrentCachedImage()) {
                        D2D1_SIZE_F vp = renderer_.ViewportDip();
                        SetZoomAnchored(targetZoom_ * 1.25f, D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f));
                        TickAndRender();
                    }
                    return 0;
                case VK_OEM_MINUS:
                case VK_SUBTRACT:
                    if (CurrentCachedImage()) {
                        D2D1_SIZE_F vp = renderer_.ViewportDip();
                        SetZoomAnchored(targetZoom_ / 1.25f, D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f));
                        TickAndRender();
                    }
                    return 0;
                case 'R':
                    RotateBy90(shift ? -1 : 1);
                    TickAndRender();
                    return 0;
                case 'B':
                    CycleBackdrop();
                    TickAndRender();
                    return 0;
                case 'P':
                    CycleSampling();
                    TickAndRender();
                    return 0;
                case 'T':
                    ExecuteButton(ToolbarButtonId::Filmstrip);
                    TickAndRender();
                    return 0;
                case VK_F1:
                case 'I':
                    config_.showHudInfo = !config_.showHudInfo;
                    TickAndRender();
                    return 0;
                case VK_F11:
                    ToggleFullscreen();
                    TickAndRender();
                    return 0;
                case VK_ESCAPE:
                    if (isFullscreen_) {
                        ToggleFullscreen();
                        TickAndRender();
                    } else if (filmstripExpanded_) {
                        ExecuteButton(ToolbarButtonId::Filmstrip);
                        TickAndRender();
                    } else {
                        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
                    }
                    return 0;
            }
            break;
        }

        case WM_CLOSE: {
            SaveWindowPlacementToConfig();
            config_.Save();
            DestroyWindow(hwnd_);
            return 0;
        }

        case WM_DESTROY: {
            KillTimer(hwnd_, kTimerHudHide);
            KillTimer(hwnd_, kTimerGifFrame);
            KillTimer(hwnd_, kTimerBackgroundTrim);
            KillTimer(hwnd_, kTimerToastHide);
            PostQuitMessage(0);
            return 0;
        }
    }

    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

// ============================================================================
// Folder Navigation, Async Decoding & Byte-Budget Caching
// ============================================================================

void ViewerApp::OpenPath(const std::filesystem::path& rawPath) {
    std::error_code ec;
    std::filesystem::path path = std::filesystem::weakly_canonical(rawPath, ec);
    if (ec || path.empty()) {
        path = rawPath;
    }

    viewingClipboard_ = false;
    clipboardImage_.reset();

    if (std::filesystem::is_directory(path, ec)) {
        ScanFolder(path, std::nullopt);
        if (folderImages_.empty()) {
            currentPath_.clear();
            isLoadingCurrent_ = false;
            currentError_ = L"该文件夹下未找到支持的图片文件";
            UpdateWindowTitle();
        } else {
            SelectImageIndex(0, true);
        }
        return;
    }

    if (path.has_parent_path() && std::filesystem::is_directory(path.parent_path(), ec)) {
        ScanFolder(path.parent_path(), path);
    } else {
        ++folderGeneration_;
        folderImages_ = {path};
        currentIndex_ = 0;
        thumbCache_.clear();
        if (thumbLoader_) {
            thumbLoader_->ClearQueue();
        }
    }

    SelectImageIndex(currentIndex_, true);
}

void ViewerApp::ScanFolder(
    const std::filesystem::path& folder,
    const std::optional<std::filesystem::path>& selectFile) {
    ++folderGeneration_;
    thumbCache_.clear();
    if (thumbLoader_) {
        thumbLoader_->ClearQueue();
    }
    folderImages_.clear();

    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(
             folder, std::filesystem::directory_options::skip_permission_denied, ec)) {
        std::error_code fec;
        if (entry.is_regular_file(fec) && IsSupportedImageExtension(entry.path())) {
            folderImages_.push_back(entry.path());
        }
    }

    // Natural Windows Explorer filename order (img_2.png before img_10.png)
    std::sort(folderImages_.begin(), folderImages_.end(), [](const auto& a, const auto& b) {
        return StrCmpLogicalW(a.filename().c_str(), b.filename().c_str()) < 0;
    });

    currentIndex_ = 0;
    if (selectFile) {
        std::wstring targetName = selectFile->filename().wstring();
        auto it = std::find_if(folderImages_.begin(), folderImages_.end(), [&](const auto& p) {
            return _wcsicmp(p.filename().c_str(), targetName.c_str()) == 0;
        });
        if (it != folderImages_.end()) {
            currentIndex_ = static_cast<size_t>(std::distance(folderImages_.begin(), it));
        } else {
            // File has uncommon extension not in scan list, still open it cleanly!
            folderImages_.insert(folderImages_.begin(), *selectFile);
            currentIndex_ = 0;
        }
    }
}

void ViewerApp::SelectImageIndex(size_t index, bool resetView) {
    if (folderImages_.empty() || index >= folderImages_.size()) {
        return;
    }

    viewingClipboard_ = false;
    clipboardImage_.reset();

    currentIndex_ = index;
    currentPath_ = folderImages_[currentIndex_];
    currentError_.clear();
    currentGifFrame_ = 0;
    KillTimer(hwnd_, kTimerGifFrame);

    if (resetView) {
        rotationSteps_ = 0;
        rotationDeg_ = 0.0f;
        targetRotationDeg_ = 0.0f;
    }

    auto it = imageCache_.find(currentPath_);
    if (it != imageCache_.end()) {
        it->second.lastUsedTick = ++lruClock_;
        isLoadingCurrent_ = false;
        pendingResetView_ = false;
        if (resetView) {
            ResetViewToFit(true);
        }
        if (it->second.frames.size() > 1) {
            uint32_t delay = std::max<uint32_t>(16, it->second.frames[0].delayMs);
            SetTimer(hwnd_, kTimerGifFrame, delay, nullptr);
        }
    } else {
        isLoadingCurrent_ = true;
        pendingResetView_ = resetView;
    }

    UpdateWindowTitle();
    ScheduleImageRequests();

    if (filmstripExpanded_) {
        ScrollFilmstripToCurrent(false);
        UpdateLazyThumbnails();
    }
}

void ViewerApp::NextImage() {
    if (folderImages_.size() <= 1) return;
    lastNavDirection_ = 1;
    size_t next = (currentIndex_ + 1) % folderImages_.size();
    SelectImageIndex(next, true);
}

void ViewerApp::PrevImage() {
    if (folderImages_.size() <= 1) return;
    lastNavDirection_ = -1;
    size_t prev = (currentIndex_ == 0) ? (folderImages_.size() - 1) : (currentIndex_ - 1);
    SelectImageIndex(prev, true);
}

void ViewerApp::ScheduleImageRequests() {
    if (currentPath_.empty()) {
        return;
    }

    std::filesystem::path primaryReq;
    if (imageCache_.find(currentPath_) == imageCache_.end()) {
        primaryReq = currentPath_;
    }

    // Only preload adjacent image in travel direction if current image fits comfortably within half the 96MB budget
    std::optional<std::filesystem::path> preloadReq;
    if (folderImages_.size() > 1) {
        bool allowPreload = true;
        auto curIt = imageCache_.find(currentPath_);
        if (curIt != imageCache_.end() && curIt->second.gpuBytes > (kMaxImageCacheBytes * 2) / 3) {
            allowPreload = false;
        }

        if (allowPreload) {
            size_t adjIdx = 0;
            if (lastNavDirection_ >= 0) {
                adjIdx = (currentIndex_ + 1) % folderImages_.size();
            } else {
                adjIdx = (currentIndex_ == 0) ? (folderImages_.size() - 1) : (currentIndex_ - 1);
            }
            const auto& adjPath = folderImages_[adjIdx];
            if (adjPath != currentPath_ && imageCache_.find(adjPath) == imageCache_.end()) {
                preloadReq = adjPath;
            }
        }
    }

    if (!primaryReq.empty() || preloadReq.has_value()) {
        EnsureImageLoader().Request(primaryReq, preloadReq);
    }
}

void ViewerApp::ProcessCompletedImages() {
    if (!imageLoader_) return;
    auto results = imageLoader_->DrainCompleted();

    for (auto& decoded : results) {
        bool isCurrent = (!viewingClipboard_ && decoded.path == currentPath_);
        if (!decoded.success) {
            if (isCurrent) {
                isLoadingCurrent_ = false;
                currentError_ = decoded.errorMsg.empty() ? L"图像加载失败" : decoded.errorMsg;
            }
            continue;
        }

        std::filesystem::path loadedPath = decoded.path;
        if (!UploadToCache(std::move(decoded))) {
            if (isCurrent) {
                isLoadingCurrent_ = false;
                currentError_ = L"创建 GPU 纹理失败 (显存不足)";
            }
            continue;
        }

        if (isCurrent) {
            isLoadingCurrent_ = false;
            currentError_.clear();
            if (pendingResetView_) {
                pendingResetView_ = false;
                ResetViewToFit(true);
            }
            const CachedImage* img = CurrentCachedImage();
            if (img && img->frames.size() > 1) {
                currentGifFrame_ = 0;
                uint32_t delay = std::max<uint32_t>(16, img->frames[0].delayMs);
                SetTimer(hwnd_, kTimerGifFrame, delay, nullptr);
            }
            UpdateWindowTitle();
            // Now that current image size is known, check if adjacent preload fits budget
            ScheduleImageRequests();
        }
    }
}

bool ViewerApp::UploadToCache(DecodedImage&& decoded) {
    if (decoded.frames.empty()) return false;

    CachedImage entry;
    entry.path = decoded.path;
    entry.originalWidth = decoded.originalWidth;
    entry.originalHeight = decoded.originalHeight;
    entry.bitmapWidth = decoded.frames[0].width;
    entry.bitmapHeight = decoded.frames[0].height;
    entry.fileSizeBytes = decoded.fileSizeBytes;
    entry.exifOrientation = decoded.exifOrientation;
    entry.hasTransparency = decoded.hasTransparency;
    entry.formatName = std::move(decoded.formatName);
    entry.lastUsedTick = ++lruClock_;

    const bool keepWarpBackup = renderer_.IsUsingWarp();
    entry.frames.reserve(decoded.frames.size());
    for (auto& df : decoded.frames) {
        auto bmp = renderer_.UploadBitmap(df.width, df.height, df.pixels.data());
        if (!bmp) {
            std::vector<uint8_t>().swap(df.pixels);
            return false;
        }
        entry.gpuBytes += static_cast<uint64_t>(df.width) * static_cast<uint64_t>(df.height) * 4ULL;
        GpuFrame gf;
        gf.bitmap = std::move(bmp);
        gf.width = df.width;
        gf.height = df.height;
        gf.delayMs = df.delayMs;
        if (keepWarpBackup) {
            gf.warpBackupPixels = std::move(df.pixels);
        } else {
            // Immediately release CPU pixel buffer right after Hardware GPU upload!
            std::vector<uint8_t>().swap(df.pixels);
        }
        entry.frames.push_back(std::move(gf));
    }

    auto existing = imageCache_.find(entry.path);
    if (existing != imageCache_.end()) {
        cachedImageBytes_ -= existing->second.gpuBytes;
        imageCache_.erase(existing);
    }

    cachedImageBytes_ += entry.gpuBytes;
    const uint64_t uploadedBytes = entry.gpuBytes;
    imageCache_.emplace(entry.path, std::move(entry));
    EnforceImageCacheBudget();

    // Reclaim D3D/DXGI driver temporary linear-to-tiled upload staging buffers immediately
    // for large images (>= 8 MB) so unified-memory GPUs don't hold double working set!
    if (uploadedBytes >= 8ULL * 1024ULL * 1024ULL && !renderer_.IsUsingWarp()) {
        renderer_.TrimMemory();
    }
    return true;
}

void ViewerApp::EnforceImageCacheBudget() {
    while (imageCache_.size() > 1 && cachedImageBytes_ > kMaxImageCacheBytes) {
        auto victim = imageCache_.end();
        uint64_t oldestTick = UINT64_MAX;

        for (auto it = imageCache_.begin(); it != imageCache_.end(); ++it) {
            if (it->first == currentPath_) {
                continue; // Never evict the active displayed image
            }
            if (it->second.lastUsedTick < oldestTick) {
                oldestTick = it->second.lastUsedTick;
                victim = it;
            }
        }

        if (victim == imageCache_.end()) {
            break;
        }
        cachedImageBytes_ -= victim->second.gpuBytes;
        imageCache_.erase(victim);
    }
}

void ViewerApp::EvictNonCurrentImages() {
    if (imageLoader_) {
        imageLoader_->CancelPending();
    }
    for (auto it = imageCache_.begin(); it != imageCache_.end();) {
        if (viewingClipboard_ || it->first != currentPath_) {
            cachedImageBytes_ -= it->second.gpuBytes;
            it = imageCache_.erase(it);
        } else {
            ++it;
        }
    }
}

void ViewerApp::UpdateLazyThumbnails() {
    // Strictly lazy: do not spawn or run thumbnail worker while the filmstrip is collapsed!
    if (!filmstripExpanded_ || folderImages_.empty()) {
        if (thumbLoader_) {
            thumbLoader_->ClearQueue();
        }
        return;
    }

    const float stride = kThumbCardWidthDip + kThumbCardGapDip;
    const float vpWidth = std::max(100.0f, renderer_.ViewportDip().width);

    int firstVis = std::max(0, static_cast<int>(std::floor(filmstripTargetScrollX_ / stride)));
    int lastVis = std::min(
        static_cast<int>(folderImages_.size()) - 1,
        static_cast<int>(std::ceil((filmstripTargetScrollX_ + vpWidth) / stride)));

    int winStart = std::max(0, firstVis - 10);
    int winEnd = std::min(static_cast<int>(folderImages_.size()) - 1, lastVis + 10);
    int centerIdx = (firstVis + lastVis) / 2;

    // Evict thumbnails furthest from current window if cache exceeds cap
    if (thumbCache_.size() > kMaxThumbnailCacheCount) {
        std::vector<std::pair<int, std::filesystem::path>> candidates;
        candidates.reserve(thumbCache_.size());
        for (size_t i = 0; i < folderImages_.size(); ++i) {
            auto it = thumbCache_.find(folderImages_[i]);
            if (it != thumbCache_.end()) {
                int dist = std::abs(static_cast<int>(i) - centerIdx);
                candidates.emplace_back(dist, folderImages_[i]);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        size_t idx = 0;
        while (thumbCache_.size() > (kMaxThumbnailCacheCount * 3) / 4 && idx < candidates.size()) {
            thumbCache_.erase(candidates[idx].second);
            ++idx;
        }
    }

    std::vector<std::pair<int, std::filesystem::path>> missing;
    for (int i = winStart; i <= winEnd; ++i) {
        const auto& p = folderImages_[static_cast<size_t>(i)];
        if (thumbCache_.find(p) == thumbCache_.end()) {
            int dist = std::abs(i - centerIdx);
            missing.emplace_back(dist, p);
        }
    }

    std::sort(missing.begin(), missing.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });

    std::vector<std::filesystem::path> ordered;
    ordered.reserve(missing.size());
    for (auto& m : missing) {
        ordered.push_back(std::move(m.second));
    }

    uint32_t targetPx = static_cast<uint32_t>(std::clamp(std::lround(128.0f * renderer_.DpiScale()), 96L, 256L));
    EnsureThumbLoader().SetPriorityQueue(folderGeneration_, std::move(ordered), targetPx);
}

void ViewerApp::ProcessCompletedThumbnails() {
    if (!thumbLoader_) return;
    auto thumbs = thumbLoader_->DrainCompleted();
    const bool keepWarpBackup = renderer_.IsUsingWarp();
    for (auto& t : thumbs) {
        if (t.folderGeneration != folderGeneration_) {
            continue;
        }
        CachedThumb ct;
        if (t.success && !t.pixels.empty()) {
            ct.bitmap = renderer_.UploadBitmap(t.width, t.height, t.pixels.data());
            if (keepWarpBackup && ct.bitmap) {
                ct.warpBackupPixels = std::move(t.pixels);
            } else {
                std::vector<uint8_t>().swap(t.pixels);
            }
            ct.width = t.width;
            ct.height = t.height;
            ct.hasTransparency = t.hasTransparency;
            ct.failed = !ct.bitmap;
        } else {
            ct.failed = true;
        }
        thumbCache_[t.path] = std::move(ct);
    }
}

void ViewerApp::OnHardwareGpuReady() {
    if (!renderer_.UpgradeToHardwareDevice()) {
        return;
    }

    if (imageLoader_) {
        imageLoader_->SetMaxTextureDimension(renderer_.MaxBitmapDimension());
    }

    // Seamlessly migrate any WARP bitmaps uploaded during the first second onto the Hardware GPU
    // and immediately free all temporary CPU backup buffers!
    bool needReloadCurrent = false;
    for (auto it = imageCache_.begin(); it != imageCache_.end();) {
        bool ok = true;
        for (auto& gf : it->second.frames) {
            gf.bitmap.Reset();
            if (!gf.warpBackupPixels.empty()) {
                gf.bitmap = renderer_.UploadBitmap(gf.width, gf.height, gf.warpBackupPixels.data());
                std::vector<uint8_t>().swap(gf.warpBackupPixels);
            }
            if (!gf.bitmap) {
                ok = false;
            }
        }
        if (!ok) {
            if (it->first == currentPath_) {
                needReloadCurrent = true;
            }
            cachedImageBytes_ -= it->second.gpuBytes;
            it = imageCache_.erase(it);
        } else {
            ++it;
        }
    }

    if (clipboardImage_) {
        for (auto& gf : clipboardImage_->frames) {
            gf.bitmap.Reset();
            if (!gf.warpBackupPixels.empty()) {
                gf.bitmap = renderer_.UploadBitmap(gf.width, gf.height, gf.warpBackupPixels.data());
                std::vector<uint8_t>().swap(gf.warpBackupPixels);
            }
        }
    }

    for (auto it = thumbCache_.begin(); it != thumbCache_.end();) {
        if (!it->second.failed) {
            it->second.bitmap.Reset();
            if (!it->second.warpBackupPixels.empty()) {
                it->second.bitmap = renderer_.UploadBitmap(
                    it->second.width,
                    it->second.height,
                    it->second.warpBackupPixels.data());
                std::vector<uint8_t>().swap(it->second.warpBackupPixels);
            }
            if (!it->second.bitmap) {
                it = thumbCache_.erase(it);
                continue;
            }
        }
        ++it;
    }

    if (needReloadCurrent && !currentPath_.empty()) {
        ScheduleImageRequests();
    }

    // Render and present first Hardware frame, triggering atomic DirectComposition visual commit
    // and releasing retired WARP resources & staging buffers!
    TickAndRender();
}

void ViewerApp::UpdateWindowTitle() {
    if (!hwnd_) return;

    if (viewingClipboard_ && clipboardImage_) {
        wchar_t buf[256]{};
        std::swprintf(
            buf,
            std::size(buf),
            L"剪贴板图片 (%ux%u, %.0f%%) - %s",
            clipboardImage_->originalWidth,
            clipboardImage_->originalHeight,
            zoom_ * 100.0f,
            kAppTitle);
        SetWindowTextW(hwnd_, buf);
        return;
    }

    if (currentPath_.empty()) {
        SetWindowTextW(hwnd_, kAppTitle);
        return;
    }

    std::wstring name = currentPath_.filename().wstring();
    const CachedImage* img = CurrentCachedImage();
    wchar_t buf[512]{};
    if (img) {
        if (!folderImages_.empty()) {
            std::swprintf(
                buf,
                std::size(buf),
                L"[%zu/%zu] %s  (%ux%u, %.0f%%) - %s",
                currentIndex_ + 1,
                folderImages_.size(),
                name.c_str(),
                img->originalWidth,
                img->originalHeight,
                zoom_ * 100.0f,
                kAppTitle);
        } else {
            std::swprintf(
                buf,
                std::size(buf),
                L"%s (%ux%u, %.0f%%) - %s",
                name.c_str(),
                img->originalWidth,
                img->originalHeight,
                zoom_ * 100.0f,
                kAppTitle);
        }
    } else {
        std::swprintf(buf, std::size(buf), L"%s - %s", name.c_str(), kAppTitle);
    }
    SetWindowTextW(hwnd_, buf);
}

// ============================================================================
// Actions, Dialogs & Clipboard
// ============================================================================

void ViewerApp::ShowOpenFileDialog() {
    ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(
        CLSID_FileOpenDialog,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&dialog));
    if (SUCCEEDED(hr) && dialog) {
        std::wstring dynamicPattern = GetSupportedDialogFilterPattern();
        const COMDLG_FILTERSPEC filters[] = {
            {L"所有支持的图片", dynamicPattern.c_str()},
            {L"所有文件 (*.*)", L"*.*"},
        };
        dialog->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);
        dialog->SetTitle(L"打开图片");
        DWORD opts = 0;
        if (SUCCEEDED(dialog->GetOptions(&opts))) {
            dialog->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        }
        if (SUCCEEDED(dialog->Show(hwnd_))) {
            ComPtr<IShellItem> item;
            if (SUCCEEDED(dialog->GetResult(&item)) && item) {
                PWSTR pszFilePath = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszFilePath)) && pszFilePath) {
                    std::filesystem::path chosen(pszFilePath);
                    CoTaskMemFree(pszFilePath);
                    OpenPath(chosen);
                    TickAndRender();
                }
            }
        }
    }
}

void ViewerApp::PasteFromClipboard() {
    // Check if clipboard holds file drop (e.g. copied image file in Explorer)
    if (IsClipboardFormatAvailable(CF_HDROP) && OpenClipboard(hwnd_)) {
        HDROP hDrop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        std::wstring fileBuf;
        if (hDrop) {
            UINT len = DragQueryFileW(hDrop, 0, nullptr, 0);
            if (len > 0) {
                fileBuf.resize(len + 1, L'\0');
                DragQueryFileW(hDrop, 0, fileBuf.data(), len + 1);
                fileBuf.resize(len);
            }
        }
        CloseClipboard();
        if (!fileBuf.empty()) {
            OpenPath(std::filesystem::path(fileBuf));
            ShowToast(L"已打开剪贴板中的文件");
            return;
        }
    }

    auto decodedOpt = DecodeClipboardImage(EnsureUiWicFactory(), hwnd_, renderer_.MaxBitmapDimension());
    if (!decodedOpt || !decodedOpt->success || decodedOpt->frames.empty()) {
        ShowToast(L"剪贴板中没有可用的图片");
        return;
    }

    auto& df = decodedOpt->frames[0];
    auto bmp = renderer_.UploadBitmap(df.width, df.height, df.pixels.data());
    if (!bmp) {
        std::vector<uint8_t>().swap(df.pixels);
        ShowToast(L"上传剪贴板图片失败");
        return;
    }

    CachedImage ci;
    ci.path = decodedOpt->path;
    ci.originalWidth = decodedOpt->originalWidth;
    ci.originalHeight = decodedOpt->originalHeight;
    ci.bitmapWidth = df.width;
    ci.bitmapHeight = df.height;
    ci.fileSizeBytes = decodedOpt->fileSizeBytes;
    ci.gpuBytes = static_cast<uint64_t>(df.width) * df.height * 4ULL;
    ci.hasTransparency = decodedOpt->hasTransparency;
    ci.formatName = decodedOpt->formatName;
    GpuFrame gf;
    gf.bitmap = std::move(bmp);
    gf.width = df.width;
    gf.height = df.height;
    gf.delayMs = 0;
    if (renderer_.IsUsingWarp()) {
        gf.warpBackupPixels = std::move(df.pixels);
    } else {
        std::vector<uint8_t>().swap(df.pixels);
    }
    ci.frames.push_back(std::move(gf));

    KillTimer(hwnd_, kTimerGifFrame);
    clipboardImage_ = std::move(ci);
    viewingClipboard_ = true;
    isLoadingCurrent_ = false;
    currentError_.clear();
    rotationSteps_ = 0;
    rotationDeg_ = 0.0f;
    targetRotationDeg_ = 0.0f;
    ResetViewToFit(true);
    UpdateWindowTitle();
    ShowToast(L"已加载剪贴板图片");
}

void ViewerApp::CopyCurrentToClipboard() {
    if (!viewingClipboard_ && !currentPath_.empty()) {
        if (CopyImageToClipboard(EnsureUiWicFactory(), hwnd_, currentPath_)) {
            ShowToast(L"已复制图片到剪贴板");
        } else {
            ShowToast(L"复制图片失败");
        }
    }
}

void ViewerApp::CopyCurrentPathToClipboard() {
    if (viewingClipboard_ || currentPath_.empty()) return;
    std::wstring pathStr = currentPath_.wstring();
    if (!OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    size_t bytes = (pathStr.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* ptr = GlobalLock(hMem);
        if (ptr) {
            std::memcpy(ptr, pathStr.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
    ShowToast(L"已复制文件路径");
}

void ViewerApp::RevealInExplorer() {
    if (viewingClipboard_ || currentPath_.empty()) return;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(currentPath_.c_str());
    if (pidl) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
    }
}

void ViewerApp::ShowContextMenu(POINT screenPt) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool hasImg = (CurrentCachedImage() != nullptr);
    const bool hasFile = (!viewingClipboard_ && !currentPath_.empty());

    AppendMenuW(menu, MF_STRING, IDM_OPEN_FILE, L"打开图片...\tCtrl+O");
    AppendMenuW(menu, MF_STRING, IDM_PASTE_IMAGE, L"粘贴查看剪贴板图片\tCtrl+V");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING | (hasFile ? 0 : MF_GRAYED), IDM_COPY_IMAGE, L"复制图片\tCtrl+C");
    AppendMenuW(menu, MF_STRING | (hasFile ? 0 : MF_GRAYED), IDM_COPY_PATH, L"复制文件路径\tCtrl+Shift+C");
    AppendMenuW(menu, MF_STRING | (hasFile ? 0 : MF_GRAYED), IDM_REVEAL_EXPLORER, L"在资源管理器中显示\tCtrl+E");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING | (hasImg ? 0 : MF_GRAYED), IDM_FIT_WINDOW, L"适应窗口\tSpace / 0");
    AppendMenuW(menu, MF_STRING | (hasImg ? 0 : MF_GRAYED), IDM_ACTUAL_SIZE, L"实际大小 (1:1)\t1");
    AppendMenuW(menu, MF_STRING | (hasImg ? 0 : MF_GRAYED), IDM_ROTATE_CW, L"顺时针旋转 90°\tR");
    AppendMenuW(menu, MF_STRING | (hasImg ? 0 : MF_GRAYED), IDM_ROTATE_CCW, L"逆时针旋转 90°\tShift+R");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    HMENU subSampling = CreatePopupMenu();
    AppendMenuW(subSampling, MF_STRING | (config_.sampling == SamplingMode::Auto ? MF_CHECKED : 0), IDM_SAMPLING_AUTO, L"自动 (放大 400%+ 显示锐利像素)");
    AppendMenuW(subSampling, MF_STRING | (config_.sampling == SamplingMode::Smooth ? MF_CHECKED : 0), IDM_SAMPLING_SMOOTH, L"始终高质量立方平滑");
    AppendMenuW(subSampling, MF_STRING | (config_.sampling == SamplingMode::Nearest ? MF_CHECKED : 0), IDM_SAMPLING_NEAREST, L"始终邻近像素 (像素画模式)");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(subSampling), L"像素采样模式 (P)");

    HMENU subBackdrop = CreatePopupMenu();
    AppendMenuW(subBackdrop, MF_STRING | (config_.backdrop == BackdropMode::Checkerboard ? MF_CHECKED : 0), IDM_BACKDROP_CHECKER, L"透明棋盘格");
    AppendMenuW(subBackdrop, MF_STRING | (config_.backdrop == BackdropMode::Dark ? MF_CHECKED : 0), IDM_BACKDROP_DARK, L"深色纯底");
    AppendMenuW(subBackdrop, MF_STRING | (config_.backdrop == BackdropMode::Light ? MF_CHECKED : 0), IDM_BACKDROP_LIGHT, L"亮白纯底");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(subBackdrop), L"透明背景样式 (B)");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (filmstripExpanded_ ? MF_CHECKED : 0), IDM_TOGGLE_FILMSTRIP, L"底部缩略图栏\tT");
    AppendMenuW(menu, MF_STRING | (config_.showHudInfo ? MF_CHECKED : 0), IDM_TOGGLE_INFO, L"图像与显存状态面板\tI / F1");
    AppendMenuW(menu, MF_STRING | (isFullscreen_ ? MF_CHECKED : 0), IDM_TOGGLE_FULLSCREEN, L"全屏模式\tF11");

    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);

    D2D1_SIZE_F vp = renderer_.ViewportDip();
    D2D1_POINT_2F center = D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f);

    switch (cmd) {
        case IDM_OPEN_FILE: ShowOpenFileDialog(); break;
        case IDM_PASTE_IMAGE: PasteFromClipboard(); break;
        case IDM_COPY_IMAGE: CopyCurrentToClipboard(); break;
        case IDM_COPY_PATH: CopyCurrentPathToClipboard(); break;
        case IDM_REVEAL_EXPLORER: RevealInExplorer(); break;
        case IDM_FIT_WINDOW: ResetViewToFit(false); ShowToast(L"适应窗口"); break;
        case IDM_ACTUAL_SIZE: SetZoomAnchored(1.0f, center); ShowToast(L"1:1 实际像素 (100%)"); break;
        case IDM_ROTATE_CW: RotateBy90(1); break;
        case IDM_ROTATE_CCW: RotateBy90(-1); break;
        case IDM_SAMPLING_AUTO: config_.sampling = SamplingMode::Auto; ShowToast(L"采样: 自动"); break;
        case IDM_SAMPLING_SMOOTH: config_.sampling = SamplingMode::Smooth; ShowToast(L"采样: 高质量平滑"); break;
        case IDM_SAMPLING_NEAREST: config_.sampling = SamplingMode::Nearest; ShowToast(L"采样: 像素邻近"); break;
        case IDM_BACKDROP_CHECKER: config_.backdrop = BackdropMode::Checkerboard; ShowToast(L"透明背景: 棋盘格"); break;
        case IDM_BACKDROP_DARK: config_.backdrop = BackdropMode::Dark; ShowToast(L"透明背景: 深色"); break;
        case IDM_BACKDROP_LIGHT: config_.backdrop = BackdropMode::Light; ShowToast(L"透明背景: 亮色"); break;
        case IDM_TOGGLE_FILMSTRIP: ExecuteButton(ToolbarButtonId::Filmstrip); break;
        case IDM_TOGGLE_INFO: config_.showHudInfo = !config_.showHudInfo; break;
        case IDM_TOGGLE_FULLSCREEN: ToggleFullscreen(); break;
        default: break;
    }

    if (cmd != 0) {
        TickAndRender();
    }
}

void ViewerApp::ToggleFullscreen() {
    DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
    if (!isFullscreen_) {
        MONITORINFO mi{sizeof(mi)};
        if (GetWindowPlacement(hwnd_, &savedPlacement_) &&
            GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            isFullscreen_ = true;
            SetWindowLongPtrW(hwnd_, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(
                hwnd_,
                HWND_TOP,
                mi.rcMonitor.left,
                mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
    } else {
        isFullscreen_ = false;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd_, &savedPlacement_);
        SetWindowPos(
            hwnd_,
            nullptr,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

void ViewerApp::CycleBackdrop() {
    int next = (static_cast<int>(config_.backdrop) + 1) % 3;
    config_.backdrop = static_cast<BackdropMode>(next);
    switch (config_.backdrop) {
        case BackdropMode::Checkerboard: ShowToast(L"透明背景: 棋盘格"); break;
        case BackdropMode::Dark: ShowToast(L"透明背景: 深色纯底"); break;
        case BackdropMode::Light: ShowToast(L"透明背景: 亮白纯底"); break;
    }
}

void ViewerApp::CycleSampling() {
    int next = (static_cast<int>(config_.sampling) + 1) % 3;
    config_.sampling = static_cast<SamplingMode>(next);
    switch (config_.sampling) {
        case SamplingMode::Auto: ShowToast(L"采样: 自动 (放大 ≥400% 自动锐化像素)"); break;
        case SamplingMode::Smooth: ShowToast(L"采样: 始终高质量立方插值"); break;
        case SamplingMode::Nearest: ShowToast(L"采样: 像素画邻近采样"); break;
    }
}

void ViewerApp::RotateBy90(int deltaSteps) {
    if (!CurrentCachedImage()) return;
    rotationSteps_ = ((rotationSteps_ + deltaSteps) % 4 + 4) % 4;
    targetRotationDeg_ += static_cast<float>(deltaSteps) * 90.0f;
    if (autoFitMode_) {
        targetZoom_ = ComputeSmartFitZoom(CurrentCachedImage());
        targetPanDip_ = {0.0f, 0.0f};
    }
}

void ViewerApp::ShowToast(std::wstring text) {
    toastText_ = std::move(text);
    toastVisible_ = true;
    SetTimer(hwnd_, kTimerToastHide, 1600, nullptr);
}

void ViewerApp::WakeHud() {
    hudAwake_ = true;
    SetTimer(hwnd_, kTimerHudHide, 2200, nullptr);
}

IWICImagingFactory* ViewerApp::EnsureUiWicFactory() {
    if (!uiWicFactory_) {
        uiWicFactory_ = CreateWicFactory();
    }
    return uiWicFactory_.Get();
}

AsyncImageLoader& ViewerApp::EnsureImageLoader() {
    if (!imageLoader_) {
        imageLoader_ = std::make_unique<AsyncImageLoader>(hwnd_);
        if (renderer_.IsReady()) {
            imageLoader_->SetMaxTextureDimension(renderer_.MaxBitmapDimension());
        }
    }
    return *imageLoader_;
}

AsyncThumbnailLoader& ViewerApp::EnsureThumbLoader() {
    if (!thumbLoader_) {
        thumbLoader_ = std::make_unique<AsyncThumbnailLoader>(hwnd_);
    }
    return *thumbLoader_;
}

// ============================================================================
// View Transform & Animation Math
// ============================================================================

const CachedImage* ViewerApp::CurrentCachedImage() const {
    if (viewingClipboard_ && clipboardImage_) {
        return &(*clipboardImage_);
    }
    if (currentPath_.empty()) {
        return nullptr;
    }
    auto it = imageCache_.find(currentPath_);
    return (it != imageCache_.end()) ? &(it->second) : nullptr;
}

float ViewerApp::ComputeFullFitZoom(const CachedImage* img) const {
    if (!img || img->bitmapWidth == 0 || img->bitmapHeight == 0) {
        return 1.0f;
    }

    float availPhysW = static_cast<float>(renderer_.PixelWidth());
    float availPhysH = static_cast<float>(renderer_.PixelHeight());
    if (filmstripExpanded_) {
        availPhysH = std::max(64.0f, availPhysH - kFilmstripHeightDip * renderer_.DpiScale());
    }

    bool swapped = (rotationSteps_ % 2) != 0;
    float imgW = static_cast<float>(swapped ? img->bitmapHeight : img->bitmapWidth);
    float imgH = static_cast<float>(swapped ? img->bitmapWidth : img->bitmapHeight);

    return std::min(availPhysW / imgW, availPhysH / imgH);
}

float ViewerApp::ComputeSmartFitZoom(const CachedImage* img) const {
    // Shrink large photos to fit viewport cleanly; keep smaller images crisp at 100% (1:1 physical pixels)
    return std::min(1.0f, ComputeFullFitZoom(img));
}

void ViewerApp::ResetViewToFit(bool instant) {
    const CachedImage* img = CurrentCachedImage();
    float fit = ComputeSmartFitZoom(img);
    autoFitMode_ = true;
    targetZoom_ = fit;
    targetPanDip_ = {0.0f, 0.0f};
    if (instant) {
        zoom_ = fit;
        panDip_ = {0.0f, 0.0f};
    }
    UpdateWindowTitle();
}

void ViewerApp::SetZoomAnchored(float newZoom, D2D1_POINT_2F anchorDip, bool instant) {
    newZoom = std::clamp(newZoom, 0.01f, 64.0f);
    D2D1_SIZE_F vp = renderer_.ViewportDip();
    float canvasH = vp.height - filmstripProgress_ * kFilmstripHeightDip;
    D2D1_POINT_2F center = D2D1::Point2F(vp.width * 0.5f, canvasH * 0.5f);

    D2D1_POINT_2F rel = D2D1::Point2F(anchorDip.x - center.x, anchorDip.y - center.y);
    float ratio = newZoom / std::max(0.0001f, targetZoom_);

    targetPanDip_.x = rel.x - (rel.x - targetPanDip_.x) * ratio;
    targetPanDip_.y = rel.y - (rel.y - targetPanDip_.y) * ratio;
    targetZoom_ = newZoom;
    autoFitMode_ = false;

    if (instant) {
        zoom_ = targetZoom_;
        panDip_ = targetPanDip_;
    }
    UpdateWindowTitle();
}

void ViewerApp::ToggleFitOrActualPixels(D2D1_POINT_2F anchorDip) {
    const CachedImage* img = CurrentCachedImage();
    if (!img) return;

    float smartFit = ComputeSmartFitZoom(img);
    if (std::fabs(targetZoom_ - 1.0f) > 0.02f) {
        SetZoomAnchored(1.0f, anchorDip, false);
        ShowToast(L"1:1 实际像素 (100%)");
    } else if (std::fabs(smartFit - 1.0f) > 0.02f) {
        ResetViewToFit(false);
        ShowToast(L"适应窗口");
    } else {
        // Small image already at 100%: toggle 200% zoom at cursor vs 100% centered
        SetZoomAnchored(2.0f, anchorDip, false);
        ShowToast(L"放大 200%");
    }
}

void ViewerApp::ScrollFilmstripToCurrent(bool instant) {
    if (folderImages_.empty()) return;
    float stride = kThumbCardWidthDip + kThumbCardGapDip;
    float vpW = renderer_.ViewportDip().width;
    float itemCenter = 16.0f + static_cast<float>(currentIndex_) * stride + kThumbCardWidthDip * 0.5f;
    float maxScroll = std::max(0.0f, static_cast<float>(folderImages_.size()) * stride - vpW + 32.0f);
    filmstripTargetScrollX_ = std::clamp(itemCenter - vpW * 0.5f, 0.0f, maxScroll);
    if (instant) {
        filmstripScrollX_ = filmstripTargetScrollX_;
    }
}

bool ViewerApp::IsAnimating() const {
    if (std::fabs(zoom_ - targetZoom_) > 0.0005f) return true;
    if (std::fabs(panDip_.x - targetPanDip_.x) > 0.08f || std::fabs(panDip_.y - targetPanDip_.y) > 0.08f) return true;
    if (std::fabs(rotationDeg_ - targetRotationDeg_) > 0.05f) return true;

    float targetFilm = filmstripExpanded_ ? 1.0f : 0.0f;
    if (std::fabs(filmstripProgress_ - targetFilm) > 0.002f) return true;
    if (filmstripExpanded_ && std::fabs(filmstripScrollX_ - filmstripTargetScrollX_) > 0.2f) return true;

    float targetHud = (hudAwake_ || CurrentCachedImage() == nullptr || filmstripExpanded_) ? 1.0f : 0.0f;
    if (std::fabs(hudOpacity_ - targetHud) > 0.005f) return true;

    float targetToast = toastVisible_ ? 1.0f : 0.0f;
    if (std::fabs(toastOpacity_ - targetToast) > 0.005f) return true;

    return false;
}

void ViewerApp::TickAndRender() {
    if (!hwnd_ || IsIconic(hwnd_)) return;

    auto now = std::chrono::steady_clock::now();
    float dt = 1.0f / 120.0f;
    if (hasValidTick_) {
        dt = std::chrono::duration<float>(now - lastTickTime_).count();
        dt = std::clamp(dt, 0.0005f, 0.05f);
    }
    lastTickTime_ = now;
    hasValidTick_ = true;

    bool prevZoomDiff = std::fabs(zoom_ - targetZoom_) > 0.005f;
    ExpDecay(zoom_, targetZoom_, dt, 18.0f, 0.0004f);
    ExpDecayPoint(panDip_, targetPanDip_, dt, 18.0f, 0.08f);
    ExpDecay(rotationDeg_, targetRotationDeg_, dt, 18.0f, 0.05f);

    if (prevZoomDiff && std::fabs(zoom_ - targetZoom_) <= 0.005f) {
        UpdateWindowTitle();
    }

    float targetFilm = filmstripExpanded_ ? 1.0f : 0.0f;
    ExpDecay(filmstripProgress_, targetFilm, dt, 16.0f, 0.002f);
    ExpDecay(filmstripScrollX_, filmstripTargetScrollX_, dt, 16.0f, 0.2f);

    float targetHud = (hudAwake_ || CurrentCachedImage() == nullptr || filmstripExpanded_) ? 1.0f : 0.0f;
    ExpDecay(hudOpacity_, targetHud, dt, 12.0f, 0.005f);

    float targetToast = toastVisible_ ? 1.0f : 0.0f;
    ExpDecay(toastOpacity_, targetToast, dt, 14.0f, 0.005f);

    if (!renderer_.BeginFrame(Rgba(0x141417, 1.0f))) {
        return;
    }

    RenderScene();

    if (!renderer_.EndFrame(true)) {
        if (renderer_.WasDeviceRecreated()) {
            renderer_.ClearDeviceRecreatedFlag();
            imageCache_.clear();
            cachedImageBytes_ = 0;
            thumbCache_.clear();
            if (!currentPath_.empty()) {
                ScheduleImageRequests();
            }
        }
    }
}

// ============================================================================
// Direct2D Rendering
// ============================================================================

void ViewerApp::RenderScene() {
    hitButtons_.clear();
    toolbarRectDip_ = {};
    filmstripRectDip_ = {};

    D2D1_SIZE_F vp = renderer_.ViewportDip();
    const CachedImage* img = CurrentCachedImage();

    if (img) {
        RenderImageCanvas(vp, img);
    } else if (isLoadingCurrent_ || !currentError_.empty()) {
        RenderLoadingOrError(vp);
    } else {
        RenderEmptyState(vp);
    }

    if (folderImages_.size() > 1 && hudOpacity_ > 0.01f && !viewingClipboard_) {
        RenderSideNavOverlays(vp);
    }

    if (filmstripProgress_ > 0.005f && !folderImages_.empty()) {
        RenderFilmstrip(vp);
    }

    if (hudOpacity_ > 0.01f) {
        RenderToolbar(vp, img);
    }

    if (config_.showHudInfo) {
        RenderInfoOverlay(vp, img);
    }

    if (toastOpacity_ > 0.01f && !toastText_.empty()) {
        RenderToast(vp);
    }
}

void ViewerApp::RenderImageCanvas(D2D1_SIZE_F vp, const CachedImage* img) {
    if (!img || img->frames.empty()) return;

    auto* dc = renderer_.Context();
    const size_t frameIdx = (img->frames.size() > 1) ? (currentGifFrame_ % img->frames.size()) : 0;
    ID2D1Bitmap1* bmp = img->frames[frameIdx].bitmap.Get();
    if (!bmp) return;

    const float dpiScale = renderer_.DpiScale();
    const float canvasH = std::max(1.0f, vp.height - filmstripProgress_ * kFilmstripHeightDip);

    const float drawW = (static_cast<float>(img->bitmapWidth) * zoom_) / dpiScale;
    const float drawH = (static_cast<float>(img->bitmapHeight) * zoom_) / dpiScale;

    D2D1_POINT_2F center = D2D1::Point2F(
        vp.width * 0.5f + panDip_.x,
        canvasH * 0.5f + panDip_.y);

    D2D1_RECT_F destRect = D2D1::RectF(
        center.x - drawW * 0.5f,
        center.y - drawH * 0.5f,
        center.x + drawW * 0.5f,
        center.y + drawH * 0.5f);

    // Pixel-align at rest when unrotated at 1:1 (100%) for razor-sharp UI screenshots & text
    if (!IsAnimating() && (rotationSteps_ % 4 == 0) && std::fabs(zoom_ - 1.0f) < 0.001f) {
        float leftPx = std::round(destRect.left * dpiScale);
        float topPx = std::round(destRect.top * dpiScale);
        destRect.left = leftPx / dpiScale;
        destRect.top = topPx / dpiScale;
        destRect.right = destRect.left + drawW;
        destRect.bottom = destRect.top + drawH;
    }

    D2D1_MATRIX_3X2_F prevTransform{};
    dc->GetTransform(&prevTransform);
    if (std::fabs(rotationDeg_) > 0.01f) {
        dc->SetTransform(D2D1::Matrix3x2F::Rotation(rotationDeg_, center) * prevTransform);
    }

    // Only draw transparency backdrop behind images that actually contain alpha < 255
    if (img->hasTransparency) {
        if (config_.backdrop == BackdropMode::Checkerboard) {
            renderer_.FillCheckerboard(destRect, 12.0f, false);
        } else if (config_.backdrop == BackdropMode::Light) {
            dc->FillRectangle(destRect, renderer_.Brush(Rgba(0xFFFFFF, 1.0f)));
        } else {
            dc->FillRectangle(destRect, renderer_.Brush(Rgba(0x18181C, 1.0f)));
        }
    }

    D2D1_INTERPOLATION_MODE interp = D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
    if (config_.sampling == SamplingMode::Nearest ||
        (config_.sampling == SamplingMode::Auto && zoom_ >= 4.0f)) {
        interp = D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    }

    dc->DrawBitmap(bmp, &destRect, 1.0f, interp, nullptr, nullptr);
    dc->SetTransform(prevTransform);
}

void ViewerApp::RenderEmptyState(D2D1_SIZE_F vp) {
    auto* dc = renderer_.Context();
    float cx = vp.width * 0.5f;
    float cy = vp.height * 0.5f - 16.0f;

    // Dashed / subtle drop zone card
    float cardW = std::min(420.0f, vp.width - 48.0f);
    float cardH = 230.0f;
    D2D1_ROUNDED_RECT card = D2D1::RoundedRect(
        D2D1::RectF(cx - cardW * 0.5f, cy - cardH * 0.5f, cx + cardW * 0.5f, cy + cardH * 0.5f),
        16.0f,
        16.0f);

    dc->FillRoundedRectangle(card, renderer_.Brush(Rgba(0x1B1B21, 0.9f)));
    dc->DrawRoundedRectangle(card, renderer_.Brush(Rgba(0xFFFFFF, 0.10f)), 1.0f);

    // Picture vector emblem
    D2D1_RECT_F iconRc = D2D1::RectF(cx - 24.0f, cy - 82.0f, cx + 24.0f, cy - 38.0f);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(iconRc, 6.0f, 6.0f), renderer_.Brush(Rgba(0x4CC2FF, 0.85f)), 2.0f);
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(iconRc.left + 14.0f, iconRc.top + 14.0f), 4.0f, 4.0f),
                    renderer_.Brush(Rgba(0x4CC2FF, 0.85f)));
    dc->DrawLine(D2D1::Point2F(iconRc.left + 6.0f, iconRc.bottom - 8.0f),
                 D2D1::Point2F(iconRc.left + 20.0f, iconRc.top + 22.0f),
                 renderer_.Brush(Rgba(0x4CC2FF, 0.85f)), 2.0f);
    dc->DrawLine(D2D1::Point2F(iconRc.left + 20.0f, iconRc.top + 22.0f),
                 D2D1::Point2F(iconRc.left + 30.0f, iconRc.bottom - 12.0f),
                 renderer_.Brush(Rgba(0x4CC2FF, 0.85f)), 2.0f);
    dc->DrawLine(D2D1::Point2F(iconRc.left + 30.0f, iconRc.bottom - 12.0f),
                 D2D1::Point2F(iconRc.right - 6.0f, iconRc.bottom - 8.0f),
                 renderer_.Brush(Rgba(0x4CC2FF, 0.85f)), 2.0f);

    const std::wstring title = L"拖入图片或文件夹开始浏览";
    D2D1_RECT_F titleRc = D2D1::RectF(cx - 190.0f, cy - 22.0f, cx + 190.0f, cy + 6.0f);
    dc->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), renderer_.TextTitle(), titleRc,
                  renderer_.Brush(Rgba(0xF3F4F6, 0.95f)));

    // Primary "Open Image" button
    D2D1_RECT_F btnRc = D2D1::RectF(cx - 84.0f, cy + 20.0f, cx + 84.0f, cy + 56.0f);
    hitButtons_.push_back(HitButton{ToolbarButtonId::EmptyOpenBtn, btnRc, L"打开图片 (Ctrl+O)", false, true});

    bool hovered = (hoveredButton_ == ToolbarButtonId::EmptyOpenBtn);
    bool pressed = (pressedButton_ == ToolbarButtonId::EmptyOpenBtn);
    D2D1_COLOR_F btnBg = pressed ? Rgba(0x2899D8, 1.0f) : (hovered ? Rgba(0x5CCBFF, 1.0f) : Rgba(0x4CC2FF, 0.92f));
    dc->FillRoundedRectangle(D2D1::RoundedRect(btnRc, 8.0f, 8.0f), renderer_.Brush(btnBg));

    const std::wstring btnLabel = L"打开图片 (Ctrl+O)";
    dc->DrawTextW(btnLabel.c_str(), static_cast<UINT32>(btnLabel.size()), renderer_.TextUICentered(), btnRc,
                  renderer_.Brush(Rgba(0x0B131A, 1.0f)));

    const std::wstring subHint = L"支持 Ctrl+V 直接查看剪贴板截图  ·  双击空白处打开文件";
    D2D1_RECT_F hintRc = D2D1::RectF(cx - 195.0f, cy + 68.0f, cx + 195.0f, cy + 94.0f);
    dc->DrawTextW(subHint.c_str(), static_cast<UINT32>(subHint.size()), renderer_.TextSmall(), hintRc,
                  renderer_.Brush(Rgba(0x9CA3AF, 0.85f)));
}

void ViewerApp::RenderLoadingOrError(D2D1_SIZE_F vp) {
    auto* dc = renderer_.Context();
    float canvasH = std::max(100.0f, vp.height - filmstripProgress_ * kFilmstripHeightDip);
    D2D1_RECT_F rc = D2D1::RectF(32.0f, canvasH * 0.5f - 30.0f, vp.width - 32.0f, canvasH * 0.5f + 30.0f);

    if (isLoadingCurrent_) {
        const std::wstring msg = L"正在解码图像...";
        dc->DrawTextW(msg.c_str(), static_cast<UINT32>(msg.size()), renderer_.TextUICentered(), rc,
                      renderer_.Brush(Rgba(0x9CA3AF, 0.9f)));
    } else if (!currentError_.empty()) {
        dc->DrawTextW(currentError_.c_str(), static_cast<UINT32>(currentError_.size()), renderer_.TextTitle(), rc,
                      renderer_.Brush(Rgba(0xF87171, 0.95f)));
    }
}

void ViewerApp::RenderSideNavOverlays(D2D1_SIZE_F vp) {
    auto* dc = renderer_.Context();
    float canvasH = std::max(120.0f, vp.height - filmstripProgress_ * kFilmstripHeightDip);
    float cy = canvasH * 0.5f;

    D2D1_RECT_F leftRc = D2D1::RectF(14.0f, cy - 26.0f, 52.0f, cy + 26.0f);
    D2D1_RECT_F rightRc = D2D1::RectF(vp.width - 52.0f, cy - 26.0f, vp.width - 14.0f, cy + 26.0f);

    hitButtons_.push_back(HitButton{ToolbarButtonId::NavLeftOverlay, leftRc, L"上一张 (←)", false, true});
    hitButtons_.push_back(HitButton{ToolbarButtonId::NavRightOverlay, rightRc, L"下一张 (→)", false, true});

    auto drawSideBtn = [&](ToolbarButtonId id, const D2D1_RECT_F& rc, bool nearZone) {
        bool hov = (hoveredButton_ == id);
        float alpha = hudOpacity_ * (hov ? 0.92f : (nearZone ? 0.65f : 0.22f));
        if (alpha <= 0.02f) return;

        dc->FillRoundedRectangle(D2D1::RoundedRect(rc, 10.0f, 10.0f), renderer_.Brush(Rgba(0x1E1E25, alpha)));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, 10.0f, 10.0f), renderer_.Brush(Rgba(0xFFFFFF, alpha * 0.14f)), 1.0f);
        DrawVectorIcon(id, rc, Rgba(0xF3F4F6, alpha));
    };

    bool nearLeft = mouseInWindow_ && mouseDip_.x < 110.0f;
    bool nearRight = mouseInWindow_ && mouseDip_.x > vp.width - 110.0f;
    drawSideBtn(ToolbarButtonId::NavLeftOverlay, leftRc, nearLeft);
    drawSideBtn(ToolbarButtonId::NavRightOverlay, rightRc, nearRight);
}

void ViewerApp::RenderToolbar(D2D1_SIZE_F vp, const CachedImage* img) {
    auto* dc = renderer_.Context();
    const bool hasImg = (img != nullptr);
    const bool hasMulti = (!viewingClipboard_ && folderImages_.size() > 1);

    struct ItemSpec {
        ToolbarButtonId id;
        float width;
        std::wstring label;
        std::wstring tip;
        bool active;
        bool enabled;
        bool isSeparator;
    };

    wchar_t zoomLabel[32]{};
    std::swprintf(zoomLabel, std::size(zoomLabel), L"%.0f%%", zoom_ * 100.0f);

    std::vector<ItemSpec> items;
    items.push_back({ToolbarButtonId::Open, 34.0f, L"", L"打开图片 (Ctrl+O)", false, true, false});

    if (!folderImages_.empty() && !viewingClipboard_) {
        items.push_back({ToolbarButtonId::None, 9.0f, L"", L"", false, false, true});
        items.push_back({ToolbarButtonId::Prev, 32.0f, L"", L"上一张 (← / A)", false, hasMulti, false});

        wchar_t counterBuf[48]{};
        std::swprintf(counterBuf, std::size(counterBuf), L"%zu / %zu", currentIndex_ + 1, folderImages_.size());
        float counterW = std::max(54.0f, static_cast<float>(std::wcslen(counterBuf)) * 8.0f + 12.0f);
        items.push_back({ToolbarButtonId::Filmstrip, counterW, counterBuf, L"展开/收起缩略图栏 (T)", filmstripExpanded_, true, false});

        items.push_back({ToolbarButtonId::Next, 32.0f, L"", L"下一张 (→ / D)", false, hasMulti, false});
    }

    items.push_back({ToolbarButtonId::None, 9.0f, L"", L"", false, false, true});
    items.push_back({ToolbarButtonId::ZoomOut, 32.0f, L"", L"缩小 (-)", false, hasImg, false});
    items.push_back({ToolbarButtonId::ZoomResetToggle, 58.0f, hasImg ? zoomLabel : L"--%", L"切换适应窗口 / 1:1 (双击)", !autoFitMode_ && std::fabs(zoom_ - 1.0f) < 0.02f, hasImg, false});
    items.push_back({ToolbarButtonId::ZoomIn, 32.0f, L"", L"放大 (+)", false, hasImg, false});

    items.push_back({ToolbarButtonId::None, 9.0f, L"", L"", false, false, true});
    items.push_back({ToolbarButtonId::RotateCW, 34.0f, L"", L"顺时针旋转 90° (R)", rotationSteps_ != 0, hasImg, false});
    items.push_back({ToolbarButtonId::Sampling, 34.0f, L"", L"像素采样模式 (P)", config_.sampling == SamplingMode::Nearest, hasImg, false});
    items.push_back({ToolbarButtonId::Backdrop, 34.0f, L"", L"切换透明背景样式 (B)", config_.backdrop != BackdropMode::Checkerboard, hasImg, false});
    items.push_back({ToolbarButtonId::Info, 34.0f, L"", L"图像信息与显存状态 (I / F1)", config_.showHudInfo, true, false});

    if (!folderImages_.empty() && !viewingClipboard_) {
        items.push_back({ToolbarButtonId::Filmstrip, 34.0f, L"", L"缩略图抽屉 (T)", filmstripExpanded_, true, false});
    }

    float totalW = 14.0f;
    for (const auto& it : items) {
        totalW += it.width + 4.0f;
    }
    totalW += 10.0f;

    const float barH = 42.0f;
    const float bottomOffset = 14.0f + filmstripProgress_ * kFilmstripHeightDip;
    const float barLeft = (vp.width - totalW) * 0.5f;
    const float barTop = vp.height - bottomOffset - barH;
    toolbarRectDip_ = D2D1::RectF(barLeft, barTop, barLeft + totalW, barTop + barH);

    const float alpha = hudOpacity_;
    dc->FillRoundedRectangle(D2D1::RoundedRect(toolbarRectDip_, 12.0f, 12.0f),
                             renderer_.Brush(Rgba(0x1D1D24, 0.88f * alpha)));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(toolbarRectDip_, 12.0f, 12.0f),
                             renderer_.Brush(Rgba(0xFFFFFF, 0.13f * alpha)), 1.0f);

    float curX = barLeft + 9.0f;
    std::wstring activeTooltip;
    D2D1_RECT_F activeTipAnchor{};

    for (const auto& it : items) {
        if (it.isSeparator) {
            float sx = curX + it.width * 0.5f;
            dc->DrawLine(D2D1::Point2F(sx, barTop + 10.0f),
                         D2D1::Point2F(sx, barTop + barH - 10.0f),
                         renderer_.Brush(Rgba(0xFFFFFF, 0.12f * alpha)), 1.0f);
            curX += it.width + 4.0f;
            continue;
        }

        D2D1_RECT_F btnRc = D2D1::RectF(curX, barTop + 5.0f, curX + it.width, barTop + barH - 5.0f);
        if (it.enabled) {
            hitButtons_.push_back(HitButton{it.id, btnRc, it.tip, it.active, it.enabled});
        }

        bool hov = it.enabled && (hoveredButton_ == it.id) && PointInRect(mouseDip_, btnRc);
        bool prs = it.enabled && (pressedButton_ == it.id) && PointInRect(mouseDip_, btnRc);

        if (prs || hov || it.active) {
            D2D1_COLOR_F bg = prs
                ? Rgba(0xFFFFFF, 0.20f * alpha)
                : (hov ? Rgba(0xFFFFFF, 0.13f * alpha) : Rgba(0x4CC2FF, 0.18f * alpha));
            dc->FillRoundedRectangle(D2D1::RoundedRect(btnRc, 7.0f, 7.0f), renderer_.Brush(bg));
        }

        D2D1_COLOR_F fg = !it.enabled
            ? Rgba(0x6B7280, 0.45f * alpha)
            : (it.active ? Rgba(0x4CC2FF, alpha) : Rgba(0xF3F4F6, 0.95f * alpha));

        if (!it.label.empty()) {
            dc->DrawTextW(it.label.c_str(), static_cast<UINT32>(it.label.size()),
                          renderer_.TextUICentered(), btnRc, renderer_.Brush(fg));
        } else {
            DrawVectorIcon(it.id, btnRc, fg);
        }

        if (hov && !it.tip.empty()) {
            activeTooltip = it.tip;
            activeTipAnchor = btnRc;
        }

        curX += it.width + 4.0f;
    }

    if (!activeTooltip.empty() && alpha > 0.5f) {
        float tipW = static_cast<float>(activeTooltip.size()) * 11.5f + 20.0f;
        float tipCx = (activeTipAnchor.left + activeTipAnchor.right) * 0.5f;
        D2D1_RECT_F tipRc = D2D1::RectF(
            tipCx - tipW * 0.5f,
            barTop - 34.0f,
            tipCx + tipW * 0.5f,
            barTop - 8.0f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(tipRc, 6.0f, 6.0f),
                                 renderer_.Brush(Rgba(0x111116, 0.94f * alpha)));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(tipRc, 6.0f, 6.0f),
                                 renderer_.Brush(Rgba(0xFFFFFF, 0.14f * alpha)), 1.0f);
        dc->DrawTextW(activeTooltip.c_str(), static_cast<UINT32>(activeTooltip.size()),
                      renderer_.TextSmall(), tipRc, renderer_.Brush(Rgba(0xF3F4F6, alpha)));
    }
}

void ViewerApp::RenderFilmstrip(D2D1_SIZE_F vp) {
    auto* dc = renderer_.Context();
    const float topY = vp.height - filmstripProgress_ * kFilmstripHeightDip;
    filmstripRectDip_ = D2D1::RectF(0.0f, topY, vp.width, topY + kFilmstripHeightDip);

    const float alpha = std::clamp(filmstripProgress_, 0.0f, 1.0f);
    dc->FillRectangle(filmstripRectDip_, renderer_.Brush(Rgba(0x18181E, 0.94f * alpha)));
    dc->DrawLine(D2D1::Point2F(0.0f, topY), D2D1::Point2F(vp.width, topY),
                 renderer_.Brush(Rgba(0xFFFFFF, 0.10f * alpha)), 1.0f);

    dc->PushAxisAlignedClip(filmstripRectDip_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    const float stride = kThumbCardWidthDip + kThumbCardGapDip;
    int firstIdx = std::max(0, static_cast<int>(std::floor((filmstripScrollX_ - 16.0f) / stride)));
    int lastIdx = std::min(
        static_cast<int>(folderImages_.size()) - 1,
        static_cast<int>(std::ceil((filmstripScrollX_ + vp.width) / stride)));

    for (int i = firstIdx; i <= lastIdx; ++i) {
        const auto& path = folderImages_[static_cast<size_t>(i)];
        const bool isCurrent = (!viewingClipboard_ && static_cast<size_t>(i) == currentIndex_);
        const bool isHovered = (hoveredThumbIndex_ == i);

        float x = 16.0f + static_cast<float>(i) * stride - filmstripScrollX_;
        float y = topY + (kFilmstripHeightDip - kThumbCardHeightDip) * 0.5f;
        D2D1_RECT_F cardRc = D2D1::RectF(x, y, x + kThumbCardWidthDip, y + kThumbCardHeightDip);

        if (isCurrent) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(cardRc, 8.0f, 8.0f),
                                     renderer_.Brush(Rgba(0x4CC2FF, 0.16f * alpha)));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(cardRc, 8.0f, 8.0f),
                                     renderer_.Brush(Rgba(0x4CC2FF, 0.95f * alpha)), 1.8f);
        } else if (isHovered) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(cardRc, 8.0f, 8.0f),
                                     renderer_.Brush(Rgba(0xFFFFFF, 0.08f * alpha)));
        }

        D2D1_RECT_F previewBox = D2D1::RectF(x + 6.0f, y + 6.0f, x + kThumbCardWidthDip - 6.0f, y + 78.0f);
        auto it = thumbCache_.find(path);
        if (it != thumbCache_.end() && it->second.bitmap) {
            const auto& ct = it->second;
            float boxW = previewBox.right - previewBox.left;
            float boxH = previewBox.bottom - previewBox.top;
            float aspect = static_cast<float>(ct.width) / std::max(1.0f, static_cast<float>(ct.height));

            float dw = boxW;
            float dh = boxH;
            if (dw / dh > aspect) {
                dw = dh * aspect;
            } else {
                dh = dw / aspect;
            }
            float cx = (previewBox.left + previewBox.right) * 0.5f;
            float cy = (previewBox.top + previewBox.bottom) * 0.5f;
            D2D1_RECT_F imgRc = D2D1::RectF(cx - dw * 0.5f, cy - dh * 0.5f, cx + dw * 0.5f, cy + dh * 0.5f);

            if (ct.hasTransparency) {
                renderer_.FillCheckerboard(imgRc, 6.0f, false);
            }
            dc->DrawBitmap(ct.bitmap.Get(), &imgRc, alpha, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        } else {
            dc->FillRoundedRectangle(D2D1::RoundedRect(previewBox, 5.0f, 5.0f),
                                     renderer_.Brush(Rgba(0x25252E, 0.8f * alpha)));
            const wchar_t* placeholder = (it != thumbCache_.end() && it->second.failed) ? L"!" : L"···";
            dc->DrawTextW(placeholder, static_cast<UINT32>(std::wcslen(placeholder)),
                          renderer_.TextSmall(), previewBox, renderer_.Brush(Rgba(0x6B7280, alpha)));
        }

        std::wstring fname = path.filename().wstring();
        D2D1_RECT_F labelRc = D2D1::RectF(x + 4.0f, y + 80.0f, x + kThumbCardWidthDip - 4.0f, y + kThumbCardHeightDip - 3.0f);
        D2D1_COLOR_F textColor = isCurrent ? Rgba(0x4CC2FF, alpha) : Rgba(0xD1D5DB, 0.9f * alpha);
        dc->DrawTextW(fname.c_str(), static_cast<UINT32>(fname.size()),
                      renderer_.TextSmall(), labelRc, renderer_.Brush(textColor));
    }

    dc->PopAxisAlignedClip();
}

void ViewerApp::RenderInfoOverlay(D2D1_SIZE_F /*vp*/, const CachedImage* img) {
    auto* dc = renderer_.Context();

    std::wstring lines;
    if (img) {
        std::wstring name = viewingClipboard_ ? L"[剪贴板图片]" : currentPath_.filename().wstring();
        lines += L"文件: " + name + L"\n";

        wchar_t dimBuf[160]{};
        if (img->frames.size() > 1) {
            std::swprintf(dimBuf, std::size(dimBuf), L"尺寸: %u × %u  (%s · %zu 帧动画)\n",
                          img->originalWidth, img->originalHeight, img->formatName.c_str(), img->frames.size());
        } else if (img->exifOrientation > 1) {
            std::swprintf(dimBuf, std::size(dimBuf), L"尺寸: %u × %u  (%s · EXIF #%u)\n",
                          img->originalWidth, img->originalHeight, img->formatName.c_str(), img->exifOrientation);
        } else {
            std::swprintf(dimBuf, std::size(dimBuf), L"尺寸: %u × %u  (%s)\n",
                          img->originalWidth, img->originalHeight, img->formatName.c_str());
        }
        lines += dimBuf;

        if (img->fileSizeBytes > 0) {
            lines += L"大小: " + FormatByteSize(img->fileSizeBytes) + L"\n";
        }

        const wchar_t* sampName = L"HighQualityCubic";
        if (config_.sampling == SamplingMode::Nearest ||
            (config_.sampling == SamplingMode::Auto && zoom_ >= 4.0f)) {
            sampName = L"NearestNeighbor (像素锐化)";
        }
        wchar_t viewBuf[160]{};
        std::swprintf(viewBuf, std::size(viewBuf), L"视图: %.1f%%  |  %s\n", zoom_ * 100.0f, sampName);
        lines += viewBuf;
    } else {
        lines += L"状态: 未加载图像\n";
    }

    lines += std::wstring(L"管线: D3D11 + D2D1.1 + ") +
             (renderer_.IsUsingDirectComposition() ? L"DComp Flip" : L"HWND SwapChain") +
             (renderer_.IsUsingWarp() ? L" (WARP 极速预热)\n" : L" (HW GPU)\n");

    wchar_t memBuf[160]{};
    std::swprintf(
        memBuf,
        std::size(memBuf),
        L"缓存: %s / %s (%zu 张原图, %zu 张缩略图)",
        FormatByteSize(cachedImageBytes_).c_str(),
        FormatByteSize(kMaxImageCacheBytes).c_str(),
        imageCache_.size(),
        thumbCache_.size());
    lines += memBuf;

    int lineCount = 1;
    for (wchar_t c : lines) {
        if (c == L'\n') ++lineCount;
    }

    float cardW = 356.0f;
    float cardH = static_cast<float>(lineCount) * 18.5f + 20.0f;
    D2D1_RECT_F cardRc = D2D1::RectF(14.0f, 14.0f, 14.0f + cardW, 14.0f + cardH);

    dc->FillRoundedRectangle(D2D1::RoundedRect(cardRc, 10.0f, 10.0f),
                             renderer_.Brush(Rgba(0x14141A, 0.86f)));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(cardRc, 10.0f, 10.0f),
                             renderer_.Brush(Rgba(0xFFFFFF, 0.13f)), 1.0f);

    D2D1_RECT_F textRc = D2D1::RectF(cardRc.left + 12.0f, cardRc.top + 10.0f, cardRc.right - 10.0f, cardRc.bottom - 8.0f);
    dc->DrawTextW(lines.c_str(), static_cast<UINT32>(lines.size()),
                  renderer_.TextMono(), textRc, renderer_.Brush(Rgba(0xE5E7EB, 0.95f)));
}

void ViewerApp::RenderToast(D2D1_SIZE_F vp) {
    auto* dc = renderer_.Context();
    float w = std::max(140.0f, static_cast<float>(toastText_.size()) * 13.0f + 32.0f);
    float cx = vp.width * 0.5f;
    D2D1_RECT_F rc = D2D1::RectF(cx - w * 0.5f, 18.0f, cx + w * 0.5f, 52.0f);

    dc->FillRoundedRectangle(D2D1::RoundedRect(rc, 17.0f, 17.0f),
                             renderer_.Brush(Rgba(0x1E1E26, 0.92f * toastOpacity_)));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, 17.0f, 17.0f),
                             renderer_.Brush(Rgba(0x4CC2FF, 0.40f * toastOpacity_)), 1.0f);
    dc->DrawTextW(toastText_.c_str(), static_cast<UINT32>(toastText_.size()),
                  renderer_.TextUICentered(), rc, renderer_.Brush(Rgba(0xF3F4F6, toastOpacity_)));
}

// Crisp DPI-independent vector icons without depending on Windows 11-only icon fonts
void ViewerApp::DrawVectorIcon(ToolbarButtonId id, D2D1_RECT_F rc, D2D1_COLOR_F color) {
    auto* dc = renderer_.Context();
    auto* br = renderer_.Brush(color);
    float cx = (rc.left + rc.right) * 0.5f;
    float cy = (rc.top + rc.bottom) * 0.5f;
    const float sw = 1.6f;

    switch (id) {
        case ToolbarButtonId::Open: {
            D2D1_RECT_F folder = D2D1::RectF(cx - 8.0f, cy - 5.0f, cx + 8.0f, cy + 6.5f);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(folder, 1.8f, 1.8f), br, sw);
            dc->DrawLine(D2D1::Point2F(cx - 7.5f, cy - 5.0f), D2D1::Point2F(cx - 5.5f, cy - 7.2f), br, sw);
            dc->DrawLine(D2D1::Point2F(cx - 5.5f, cy - 7.2f), D2D1::Point2F(cx - 1.0f, cy - 7.2f), br, sw);
            dc->DrawLine(D2D1::Point2F(cx - 1.0f, cy - 7.2f), D2D1::Point2F(cx + 0.8f, cy - 5.0f), br, sw);
            break;
        }
        case ToolbarButtonId::Prev:
        case ToolbarButtonId::NavLeftOverlay: {
            float s = (id == ToolbarButtonId::NavLeftOverlay) ? 7.5f : 5.5f;
            dc->DrawLine(D2D1::Point2F(cx + s * 0.5f, cy - s), D2D1::Point2F(cx - s * 0.5f, cy), br, sw + 0.2f);
            dc->DrawLine(D2D1::Point2F(cx - s * 0.5f, cy), D2D1::Point2F(cx + s * 0.5f, cy + s), br, sw + 0.2f);
            break;
        }
        case ToolbarButtonId::Next:
        case ToolbarButtonId::NavRightOverlay: {
            float s = (id == ToolbarButtonId::NavRightOverlay) ? 7.5f : 5.5f;
            dc->DrawLine(D2D1::Point2F(cx - s * 0.5f, cy - s), D2D1::Point2F(cx + s * 0.5f, cy), br, sw + 0.2f);
            dc->DrawLine(D2D1::Point2F(cx + s * 0.5f, cy), D2D1::Point2F(cx - s * 0.5f, cy + s), br, sw + 0.2f);
            break;
        }
        case ToolbarButtonId::ZoomOut: {
            dc->DrawLine(D2D1::Point2F(cx - 6.0f, cy), D2D1::Point2F(cx + 6.0f, cy), br, sw + 0.2f);
            break;
        }
        case ToolbarButtonId::ZoomIn: {
            dc->DrawLine(D2D1::Point2F(cx - 6.0f, cy), D2D1::Point2F(cx + 6.0f, cy), br, sw + 0.2f);
            dc->DrawLine(D2D1::Point2F(cx, cy - 6.0f), D2D1::Point2F(cx, cy + 6.0f), br, sw + 0.2f);
            break;
        }
        case ToolbarButtonId::RotateCW: {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 0.5f), 6.5f, 6.5f), br, sw);
            // Arrow head on top-right
            dc->DrawLine(D2D1::Point2F(cx + 2.5f, cy - 6.0f), D2D1::Point2F(cx + 6.8f, cy - 5.2f), br, sw);
            dc->DrawLine(D2D1::Point2F(cx + 6.8f, cy - 5.2f), D2D1::Point2F(cx + 5.2f, cy - 1.2f), br, sw);
            break;
        }
        case ToolbarButtonId::Sampling: {
            // 2x2 pixel grid icon
            D2D1_RECT_F outer = D2D1::RectF(cx - 6.5f, cy - 6.5f, cx + 6.5f, cy + 6.5f);
            dc->DrawRectangle(outer, br, 1.4f);
            dc->DrawLine(D2D1::Point2F(cx, cy - 6.5f), D2D1::Point2F(cx, cy + 6.5f), br, 1.2f);
            dc->DrawLine(D2D1::Point2F(cx - 6.5f, cy), D2D1::Point2F(cx + 6.5f, cy), br, 1.2f);
            break;
        }
        case ToolbarButtonId::Backdrop: {
            D2D1_RECT_F outer = D2D1::RectF(cx - 6.5f, cy - 6.5f, cx + 6.5f, cy + 6.5f);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(outer, 2.0f, 2.0f), br, 1.4f);
            dc->FillRectangle(D2D1::RectF(cx - 6.0f, cy - 6.0f, cx, cy), br);
            dc->FillRectangle(D2D1::RectF(cx, cy, cx + 6.0f, cy + 6.0f), br);
            break;
        }
        case ToolbarButtonId::Info: {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7.0f, 7.0f), br, sw);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 3.3f), 1.1f, 1.1f), br);
            dc->DrawLine(D2D1::Point2F(cx, cy - 0.6f), D2D1::Point2F(cx, cy + 4.3f), br, sw);
            break;
        }
        case ToolbarButtonId::Filmstrip: {
            D2D1_RECT_F box = D2D1::RectF(cx - 7.5f, cy - 5.5f, cx + 7.5f, cy + 5.5f);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 1.8f, 1.8f), br, 1.5f);
            dc->DrawLine(D2D1::Point2F(cx - 7.5f, cy + 1.2f), D2D1::Point2F(cx + 7.5f, cy + 1.2f), br, 1.3f);
            dc->DrawLine(D2D1::Point2F(cx - 2.5f, cy + 1.2f), D2D1::Point2F(cx - 2.5f, cy + 5.5f), br, 1.2f);
            dc->DrawLine(D2D1::Point2F(cx + 2.5f, cy + 1.2f), D2D1::Point2F(cx + 2.5f, cy + 5.5f), br, 1.2f);
            break;
        }
        default:
            break;
    }
}

// ============================================================================
// Hit Testing & Input Dispatch
// ============================================================================

D2D1_POINT_2F ViewerApp::ClientPixelsToDip(int px, int py) const {
    float scale = renderer_.DpiScale();
    return D2D1::Point2F(static_cast<float>(px) / scale, static_cast<float>(py) / scale);
}

ToolbarButtonId ViewerApp::HitTestButtons(D2D1_POINT_2F ptDip) const {
    for (auto it = hitButtons_.rbegin(); it != hitButtons_.rend(); ++it) {
        if (it->enabled && PointInRect(ptDip, it->rect)) {
            return it->id;
        }
    }
    return ToolbarButtonId::None;
}

int ViewerApp::HitTestFilmstripItem(D2D1_POINT_2F ptDip) const {
    if (!filmstripExpanded_ || folderImages_.empty() || !PointInRect(ptDip, filmstripRectDip_)) {
        return -1;
    }

    float topY = filmstripRectDip_.top;
    float cardTop = topY + (kFilmstripHeightDip - kThumbCardHeightDip) * 0.5f;
    if (ptDip.y < cardTop || ptDip.y > cardTop + kThumbCardHeightDip) {
        return -1;
    }

    float relX = ptDip.x + filmstripScrollX_ - 16.0f;
    if (relX < 0.0f) return -1;

    float stride = kThumbCardWidthDip + kThumbCardGapDip;
    int idx = static_cast<int>(std::floor(relX / stride));
    float offsetInStride = relX - static_cast<float>(idx) * stride;
    if (offsetInStride > kThumbCardWidthDip) {
        return -1;
    }
    if (idx >= 0 && static_cast<size_t>(idx) < folderImages_.size()) {
        return idx;
    }
    return -1;
}

void ViewerApp::ExecuteButton(ToolbarButtonId id) {
    D2D1_SIZE_F vp = renderer_.ViewportDip();
    D2D1_POINT_2F center = D2D1::Point2F(vp.width * 0.5f, vp.height * 0.5f);

    switch (id) {
        case ToolbarButtonId::Open:
        case ToolbarButtonId::EmptyOpenBtn:
            ShowOpenFileDialog();
            break;
        case ToolbarButtonId::Prev:
        case ToolbarButtonId::NavLeftOverlay:
            PrevImage();
            break;
        case ToolbarButtonId::Next:
        case ToolbarButtonId::NavRightOverlay:
            NextImage();
            break;
        case ToolbarButtonId::ZoomOut:
            if (CurrentCachedImage()) SetZoomAnchored(targetZoom_ / 1.25f, center);
            break;
        case ToolbarButtonId::ZoomIn:
            if (CurrentCachedImage()) SetZoomAnchored(targetZoom_ * 1.25f, center);
            break;
        case ToolbarButtonId::ZoomResetToggle:
            ToggleFitOrActualPixels(center);
            break;
        case ToolbarButtonId::RotateCW:
            RotateBy90(1);
            break;
        case ToolbarButtonId::Sampling:
            CycleSampling();
            break;
        case ToolbarButtonId::Backdrop:
            CycleBackdrop();
            break;
        case ToolbarButtonId::Info:
            config_.showHudInfo = !config_.showHudInfo;
            break;
        case ToolbarButtonId::Filmstrip:
            if (!folderImages_.empty()) {
                filmstripExpanded_ = !filmstripExpanded_;
                if (filmstripExpanded_) {
                    ScrollFilmstripToCurrent(true);
                }
                UpdateLazyThumbnails();
                if (autoFitMode_) {
                    targetZoom_ = ComputeSmartFitZoom(CurrentCachedImage());
                    targetPanDip_ = {0.0f, 0.0f};
                }
            }
            break;
        default:
            break;
    }
}

void ViewerApp::SaveWindowPlacementToConfig() {
    if (!hwnd_) return;

    if (isFullscreen_) {
        config_.isMaximized = (savedPlacement_.showCmd == SW_SHOWMAXIMIZED);
        const RECT& r = savedPlacement_.rcNormalPosition;
        config_.windowX = r.left;
        config_.windowY = r.top;
        config_.windowWidth = std::max<int>(320, r.right - r.left);
        config_.windowHeight = std::max<int>(240, r.bottom - r.top);
        config_.hasWindowRect = true;
        return;
    }

    WINDOWPLACEMENT wp{sizeof(wp)};
    if (GetWindowPlacement(hwnd_, &wp)) {
        config_.isMaximized = (wp.showCmd == SW_SHOWMAXIMIZED);
        const RECT& r = wp.rcNormalPosition;
        config_.windowX = r.left;
        config_.windowY = r.top;
        config_.windowWidth = std::max<int>(320, r.right - r.left);
        config_.windowHeight = std::max<int>(240, r.bottom - r.top);
        config_.hasWindowRect = true;
    }
}

} // namespace biv
