#include "config.h"

#include <fstream>
#include <sstream>

namespace biv {

std::filesystem::path AppConfig::GetConfigFilePath() {
    std::filesystem::path dir;
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        dir = std::filesystem::path(buf) / L"BetterImageViewer";
    } else {
        PWSTR roamingPath = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roamingPath)) && roamingPath) {
            dir = std::filesystem::path(roamingPath) / L"BetterImageViewer";
            CoTaskMemFree(roamingPath);
        }
    }

    if (!dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir / L"config.ini";
    }
    return {};
}

AppConfig AppConfig::Load() {
    AppConfig cfg;
    auto path = GetConfigFilePath();
    if (path.empty()) {
        return cfg;
    }

    std::ifstream file(path);
    if (!file.is_open()) {
        return cfg;
    }

    std::string line;
    bool gotX = false, gotY = false, gotW = false, gotH = false;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        try {
            int iv = std::stoi(val);
            if (key == "window_x") { cfg.windowX = iv; gotX = true; }
            else if (key == "window_y") { cfg.windowY = iv; gotY = true; }
            else if (key == "window_w" && iv >= 320) { cfg.windowWidth = iv; gotW = true; }
            else if (key == "window_h" && iv >= 240) { cfg.windowHeight = iv; gotH = true; }
            else if (key == "maximized") { cfg.isMaximized = (iv != 0); }
            else if (key == "backdrop" && iv >= 0 && iv <= 2) { cfg.backdrop = static_cast<BackdropMode>(iv); }
            else if (key == "sampling" && iv >= 0 && iv <= 2) { cfg.sampling = static_cast<SamplingMode>(iv); }
            else if (key == "show_info") { cfg.showHudInfo = (iv != 0); }
        } catch (...) {
            // Ignore malformed lines
        }
    }

    cfg.hasWindowRect = (gotX && gotY && gotW && gotH);
    return cfg;
}

void AppConfig::Save() const {
    auto path = GetConfigFilePath();
    if (path.empty()) {
        return;
    }

    std::ofstream file(path, std::ios::trunc);
    if (!file.is_open()) {
        return;
    }

    if (hasWindowRect) {
        file << "window_x=" << windowX << "\n";
        file << "window_y=" << windowY << "\n";
    }
    file << "window_w=" << windowWidth << "\n";
    file << "window_h=" << windowHeight << "\n";
    file << "maximized=" << (isMaximized ? 1 : 0) << "\n";
    file << "backdrop=" << static_cast<int>(backdrop) << "\n";
    file << "sampling=" << static_cast<int>(sampling) << "\n";
    file << "show_info=" << (showHudInfo ? 1 : 0) << "\n";
}

} // namespace biv
