#include "ScreenCapture.h"
#include <windows.h>
#include <vector>
#include <string>

#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

Screenshot ScreenCapture::CapturePrimary()
{
    Screenshot result;

    // Виртуальный экран (все мониторы)
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    if (w <= 0 || h <= 0)
    {
        result.error = "Не удалось получить размеры экрана";
        return result;
    }

    HDC hScreen = GetDC(nullptr);
    if (!hScreen)
    {
        result.error = "GetDC failed";
        return result;
    }

    HDC hMem = CreateCompatibleDC(hScreen);
    HBITMAP hBitmap = CreateCompatibleBitmap(hScreen, w, h);
    HGDIOBJ old = SelectObject(hMem, hBitmap);

    if (!BitBlt(hMem, 0, 0, w, h, hScreen, x, y, SRCCOPY))
    {
        result.error = "BitBlt failed";
        SelectObject(hMem, old);
        DeleteObject(hBitmap);
        DeleteDC(hMem);
        ReleaseDC(nullptr, hScreen);
        return result;
    }

    // курсор мыши (BitBlt его не захватывает)
    {
        CURSORINFO ci = {};
        ci.cbSize = sizeof(ci);

        if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING))
        {
            const int cx = ci.ptScreenPos.x - x;
            const int cy = ci.ptScreenPos.y - y;

            ICONINFO ii = {};
            int hotX = 0, hotY = 0;

            if (GetIconInfo(ci.hCursor, &ii))
            {
                hotX = static_cast<int>(ii.xHotspot);
                hotY = static_cast<int>(ii.yHotspot);
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
            }

            DrawIconEx(hMem, cx - hotX, cy - hotY, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);

            // красное кольцо вокруг точки клика
            HPEN pen = CreatePen(PS_SOLID, 3, RGB(255, 0, 0));
            HGDIOBJ oldPen = SelectObject(hMem, pen);
            HGDIOBJ oldBrush = SelectObject(hMem, GetStockObject(NULL_BRUSH));
            Ellipse(hMem, cx - 16, cy - 16, cx + 16, cy + 16);
            SelectObject(hMem, oldBrush);
            SelectObject(hMem, oldPen);
            DeleteObject(pen);
        }
    }

    BITMAPINFOHEADER bi = {};
    bi.biSize = sizeof(BITMAPINFOHEADER);
    bi.biWidth = w;
    bi.biHeight = -h;          // top-down
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;

    result.bgra.resize(static_cast<size_t>(w) * h * 4);

    if (!GetDIBits(hScreen, hBitmap, 0, h, result.bgra.data(),
                   reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS))
    {
        result.error = "GetDIBits failed";
        result.bgra.clear();
    }
    else
    {
        result.width = w;
        result.height = h;
        result.success = true;
    }

    SelectObject(hMem, old);
    DeleteObject(hBitmap);
    DeleteDC(hMem);
    ReleaseDC(nullptr, hScreen);

    return result;
}

Screenshot ScreenCapture::CaptureMonitor(int /*monitorIndex*/)
{
    // Пока просто основной (виртуальный) экран
    return CapturePrimary();
}

bool ScreenCapture::SaveToPng(const Screenshot& shot, const std::string& path)
{
    // Пока заглушка. Позже добавим stb_image_write или WIC.
    // Сейчас сохраняем как .bmp для быстрой проверки.
    if (!shot.success || shot.bgra.empty())
        return false;

    std::string bmpPath = path;
    if (bmpPath.size() > 4 && bmpPath.substr(bmpPath.size() - 4) == ".png")
        bmpPath.replace(bmpPath.size() - 4, 4, ".bmp");

    BITMAPFILEHEADER bfh = {};
    BITMAPINFOHEADER bih = {};

    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = shot.width;
    bih.biHeight = -shot.height;
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(shot.bgra.size());

    bfh.bfType = 0x4D42; // 'BM'
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + bih.biSizeImage;

    FILE* f = nullptr;
    if (fopen_s(&f, bmpPath.c_str(), "wb") != 0 || !f)
        return false;

    fwrite(&bfh, sizeof(bfh), 1, f);
    fwrite(&bih, sizeof(bih), 1, f);
    fwrite(shot.bgra.data(), 1, shot.bgra.size(), f);
    fclose(f);

    return true;
}