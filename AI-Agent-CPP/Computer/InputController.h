#pragma once

#include <string>
#include <windows.h>

class InputController
{
public:
    // Мышь
    static void MoveTo(int x, int y);
    static void LeftClick();
    static void RightClick();
    static void DoubleClick();
    static void Scroll(int delta);          // положительное = вверх

    // Клавиатура
    static void TypeText(const std::string& text);
    static void KeyPress(WORD vk);          // одна клавиша
    static void KeyCombination(WORD vk1, WORD vk2 = 0, WORD vk3 = 0);

    // Вспомогательные
    static void KeyDown(WORD vk);
    static void KeyUp(WORD vk);
};