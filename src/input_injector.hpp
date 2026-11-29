#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "../shared/protocol.hpp"

namespace oss {

class InputInjector {
public:
    static void inject(const InputEventMsg& ev) {
        INPUT in{};
        switch (static_cast<InputKind>(ev.input_kind)) {
            case InputKind::MouseMoveAbs: {
                in.type = INPUT_MOUSE;
                in.mi.dx = ev.x_or_dx; // 0..65535 normalized
                in.mi.dy = ev.y_or_dy;
                in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
                SendInput(1, &in, sizeof(INPUT));
                break;
            }
            case InputKind::MouseMoveRel: {
                in.type = INPUT_MOUSE;
                in.mi.dx = ev.x_or_dx;
                in.mi.dy = ev.y_or_dy;
                in.mi.dwFlags = MOUSEEVENTF_MOVE;
                SendInput(1, &in, sizeof(INPUT));
                break;
            }
            case InputKind::MouseButton: {
                in.type = INPUT_MOUSE;
                // button_or_down: bit 7 = down(1)/up(0), bits 0..2 = button (1=L, 2=R, 3=M)
                bool down = (ev.button_or_down & 0x80) != 0;
                uint8_t btn = ev.button_or_down & 0x7F;
                if (btn == 1) in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                else if (btn == 2) in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
                else if (btn == 3) in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
                if (in.mi.dwFlags) SendInput(1, &in, sizeof(INPUT));
                break;
            }
            case InputKind::MouseWheel: {
                in.type = INPUT_MOUSE;
                in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                in.mi.mouseData = static_cast<DWORD>(ev.wheel_delta);
                SendInput(1, &in, sizeof(INPUT));
                break;
            }
            case InputKind::MouseHWheel: {
                in.type = INPUT_MOUSE;
                in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
                in.mi.mouseData = static_cast<DWORD>(ev.wheel_delta);
                SendInput(1, &in, sizeof(INPUT));
                break;
            }
            case InputKind::KeyScancode: {
                in.type = INPUT_KEYBOARD;
                bool down = (ev.button_or_down & 0x80) != 0;
                bool ext  = (ev.button_or_down & 0x40) != 0;
                in.ki.wScan = ev.scancode;
                in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP) | (ext ? KEYEVENTF_EXTENDEDKEY : 0);
                SendInput(1, &in, sizeof(INPUT));
                break;
            }
        }
    }
};

} // namespace oss
