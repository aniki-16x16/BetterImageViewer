#include "viewer_app.h"

int WINAPI wWinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE /*hPrevInstance*/,
    _In_ LPWSTR /*lpCmdLine*/,
    _In_ int nCmdShow) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    std::optional<std::filesystem::path> initialPath;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        if (argc > 1 && argv[1] && argv[1][0] != L'\0') {
            initialPath = std::filesystem::path(argv[1]);
        }
        LocalFree(argv);
    }

    int exitCode = 0;
    {
        biv::ViewerApp app;
        if (app.Create(hInstance, nCmdShow, initialPath)) {
            exitCode = app.RunMessageLoop();
        } else {
            exitCode = 1;
        }
    }

    if (SUCCEEDED(coHr)) {
        CoUninitialize();
    }
    return exitCode;
}
