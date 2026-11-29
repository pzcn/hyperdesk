#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <cstdio>
#include "../shared/protocol.hpp"

namespace oss {

struct DisplayModeSpec {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t hz = 0;
    std::wstring device_name;
};

// Manages "Super Screen" dynamic resolution & high-refresh-rate matching + clean restoration on disconnect
class SuperScreenManager {
public:
    ~SuperScreenManager() {
        restore();
    }

    static DisplayModeSpec query_primary_display() {
        DisplayModeSpec spec{};
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsExW(nullptr, ENUM_CURRENT_SETTINGS, &dm, 0)) {
            spec.width = dm.dmPelsWidth;
            spec.height = dm.dmPelsHeight;
            spec.hz = dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60;
        } else {
            spec.width = GetSystemMetrics(SM_CXSCREEN);
            spec.height = GetSystemMetrics(SM_CYSCREEN);
            spec.hz = 60;
        }
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
            if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
                spec.device_name = dd.DeviceName;
                break;
            }
        }
        return spec;
    }

    bool apply(SuperScreenMode mode, uint32_t req_w, uint32_t req_h, uint32_t req_hz) {
        if (mode == SuperScreenMode::Off || req_w == 0 || req_h == 0) {
            return false;
        }
        restore();

        // Option A: Try open-source Virtual-Display-Driver named pipe (`\\.\pipe\MTTVirtualDisplayPipe`) if VirtualIdd requested
        if (mode == SuperScreenMode::VirtualIdd) {
            HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\MTTVirtualDisplayPipe",
                                      GENERIC_WRITE | GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                wchar_t cmd[128];
                swprintf_s(cmd, L"add 1 %u %u %u", req_w, req_h, req_hz);
                DWORD written = 0;
                WriteFile(pipe, cmd, static_cast<DWORD>((wcslen(cmd) + 1) * sizeof(wchar_t)), &written, nullptr);
                CloseHandle(pipe);
                vdd_pipe_active_ = true;
                std::printf("[SuperScreen] Hot-plugged MttVDD virtual display %ux%u @ %uHz\n", req_w, req_h, req_hz);
                Sleep(400);
                return true;
            }
            std::printf("[SuperScreen] MttVDD pipe not running; falling back to dynamic DEVMODE matching.\n");
        }

        // Option B: Dynamic DEVMODEW 1:1 resolution + high-refresh-rate switch on active display
        auto cur = query_primary_display();
        if (cur.width == req_w && cur.height == req_h && cur.hz == req_hz) {
            std::printf("[SuperScreen] Host display already matches %ux%u @ %uHz (1:1 native).\n", req_w, req_h, req_hz);
            return true;
        }

        saved_dm_ = {};
        saved_dm_.dmSize = sizeof(saved_dm_);
        const wchar_t* dev = cur.device_name.empty() ? nullptr : cur.device_name.c_str();
        if (!EnumDisplaySettingsExW(dev, ENUM_CURRENT_SETTINGS, &saved_dm_, 0)) {
            return false;
        }
        saved_device_ = cur.device_name;

        // Search driver mode list for best matching WxH and highest supported refresh <= req_hz (or closest)
        DEVMODEW best_dm{};
        bool found = false;
        uint32_t best_hz_diff = 0xFFFFFFFF;

        DEVMODEW iter{};
        iter.dmSize = sizeof(iter);
        for (DWORD idx = 0; EnumDisplaySettingsExW(dev, idx, &iter, 0); ++idx) {
            if (iter.dmPelsWidth == req_w && iter.dmPelsHeight == req_h && iter.dmBitsPerPel >= 32) {
                uint32_t diff = (iter.dmDisplayFrequency >= req_hz)
                                    ? (iter.dmDisplayFrequency - req_hz)
                                    : (req_hz - iter.dmDisplayFrequency);
                if (diff < best_hz_diff) {
                    best_hz_diff = diff;
                    best_dm = iter;
                    found = true;
                    if (diff == 0) break;
                }
            }
        }

        if (!found) {
            // Attempt custom timing request directly
            best_dm = saved_dm_;
            best_dm.dmPelsWidth = req_w;
            best_dm.dmPelsHeight = req_h;
            best_dm.dmDisplayFrequency = req_hz;
            best_dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
        }

        // CDS_FULLSCREEN makes Windows automatically revert if our process terminates unexpectedly!
        LONG res = ChangeDisplaySettingsExW(dev, &best_dm, nullptr, CDS_FULLSCREEN, nullptr);
        if (res == DISP_CHANGE_SUCCESSFUL) {
            mode_switched_ = true;
            std::printf("[SuperScreen] Switched Host display -> %ux%u @ %uHz (was %ux%u @ %uHz)\n",
                        best_dm.dmPelsWidth, best_dm.dmPelsHeight, best_dm.dmDisplayFrequency,
                        saved_dm_.dmPelsWidth, saved_dm_.dmPelsHeight, saved_dm_.dmDisplayFrequency);
            return true;
        } else {
            std::printf("[SuperScreen] Display driver rejected %ux%u @ %uHz (code %ld); keeping native %ux%u @ %uHz.\n",
                        req_w, req_h, req_hz, res, cur.width, cur.height, cur.hz);
            return false;
        }
    }

    void restore() {
        if (vdd_pipe_active_) {
            HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\MTTVirtualDisplayPipe",
                                      GENERIC_WRITE | GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                const wchar_t* cmd = L"removeall";
                DWORD written = 0;
                WriteFile(pipe, cmd, static_cast<DWORD>((wcslen(cmd) + 1) * sizeof(wchar_t)), &written, nullptr);
                CloseHandle(pipe);
            }
            vdd_pipe_active_ = false;
            std::printf("[SuperScreen] Unplugged virtual display.\n");
        }
        if (mode_switched_) {
            const wchar_t* dev = saved_device_.empty() ? nullptr : saved_device_.c_str();
            ChangeDisplaySettingsExW(dev, nullptr, nullptr, 0, nullptr);
            mode_switched_ = false;
            std::printf("[SuperScreen] Restored original Host display mode (%ux%u @ %uHz).\n",
                        saved_dm_.dmPelsWidth, saved_dm_.dmPelsHeight, saved_dm_.dmDisplayFrequency);
        }
    }

private:
    bool mode_switched_ = false;
    bool vdd_pipe_active_ = false;
    std::wstring saved_device_;
    DEVMODEW saved_dm_{};
};

} // namespace oss
