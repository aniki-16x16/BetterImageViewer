#pragma once

#include "common.h"

namespace biv {

struct AppConfig {
    bool hasWindowRect = false;
    int windowX = CW_USEDEFAULT;
    int windowY = CW_USEDEFAULT;
    int windowWidth = 1100;
    int windowHeight = 740;
    bool isMaximized = false;

    BackdropMode backdrop = BackdropMode::Checkerboard;
    SamplingMode sampling = SamplingMode::Auto;
    bool showHudInfo = false;

    static AppConfig Load();
    void Save() const;

private:
    static std::filesystem::path GetConfigFilePath();
};

} // namespace biv
