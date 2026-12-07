#pragma once

#include <string>
#include <vector>
#include <cstdint>

struct Screenshot
{
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra;   // BGRA, 4 байта на пиксель
    bool success = false;
    std::string error;
};

class ScreenCapture
{
public:
    // Скриншот всего виртуального экрана (все мониторы)
    static Screenshot CapturePrimary();

    // Скриншот конкретного монитора (0 = основной)
    static Screenshot CaptureMonitor(int monitorIndex = 0);

    // Сохранить в PNG (нужен будет позже для отправки ИИ)
    static bool SaveToPng(const Screenshot& shot, const std::string& path);
};