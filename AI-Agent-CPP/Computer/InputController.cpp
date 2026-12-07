#include "InputController.h"
#include <windows.h>
#include <string>

void InputController::MoveTo(int x, int y)
{
    SetCursorPos(x, y);
}

void InputController::LeftClick()
{
    INPUT inputs[2] = {};

    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;

    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;

    SendInput(2, inputs, sizeof(INPUT));
}

void InputController::RightClick()
{
    INPUT inputs[2] = {};

    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;

    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP;

    SendInput(2, inputs, sizeof(INPUT));
}

void InputController::DoubleClick()
{
    LeftClick();
    Sleep(50);
    LeftClick();
}

void InputController::Scroll(int delta)
{
    INPUT input = {};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_WHEEL;
    input.mi.mouseData = delta;     // 120 = один щелчок вверх
    SendInput(1, &input, sizeof(INPUT));
}

void InputController::KeyDown(WORD vk)
{
    INPUT input = {};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    SendInput(1, &input, sizeof(INPUT));
}

void InputController::KeyUp(WORD vk)
{
    INPUT input = {};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(INPUT));
}

void InputController::KeyPress(WORD vk)
{
    KeyDown(vk);
    Sleep(30);
    KeyUp(vk);
}

void InputController::KeyCombination(WORD vk1, WORD vk2, WORD vk3)
{
    if (vk1) KeyDown(vk1);
    if (vk2) KeyDown(vk2);
    if (vk3) KeyDown(vk3);

    Sleep(50);

    if (vk3) KeyUp(vk3);
    if (vk2) KeyUp(vk2);
    if (vk1) KeyUp(vk1);
}
void InputController::TypeText(const std::string &utf8)
{
    if(utf8.empty())
        return;

    // UTF-8 -> UTF-16
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if(len <= 1)
        return;

    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, w.data(), len);
    w.resize(len - 1);

    for(wchar_t ch : w)
    {
        if(ch == L'\r')
            continue;

        INPUT in[2] = {};
        in[0].type = INPUT_KEYBOARD;
        in[1].type = INPUT_KEYBOARD;

        if(ch == L'\n')
        {
            in[0].ki.wVk = VK_RETURN;
            in[1].ki.wVk = VK_RETURN;
            in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        }
        else
        {
            in[0].ki.wScan = ch;
            in[0].ki.dwFlags = KEYEVENTF_UNICODE;
            in[1].ki.wScan = ch;
            in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        }

        SendInput(2, in, sizeof(INPUT));
        Sleep(5);
    }
}