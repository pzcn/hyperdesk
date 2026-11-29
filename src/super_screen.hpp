#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>
#include <algorithm>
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

    static std::vector<std::wstring> list_active_display_devices() {
        std::vector<std::wstring> out;
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
            if (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) {
                out.emplace_back(dd.DeviceName);
            }
        }
        return out;
    }

    // Re-attaches a physical display if an external virtual-display tool (e.g. UU/GameViewer)
    // previously switched Windows topology to virtual-only and unplugged it on exit.
    static bool ensure_any_display_active() {
        if (!list_active_display_devices().empty()) {
            return true;
        }
        std::printf("[SuperScreen] No active display attached; waking monitor and restoring display topology...\n");
        SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, static_cast<LPARAM>(-1));

        const UINT32 topologies[] = {
            SDC_TOPOLOGY_EXTEND | SDC_APPLY,
            SDC_TOPOLOGY_INTERNAL | SDC_APPLY,
            SDC_TOPOLOGY_EXTERNAL | SDC_APPLY,
            SDC_TOPOLOGY_CLONE | SDC_APPLY,
        };
        for (UINT32 flags : topologies) {
            LONG rc = SetDisplayConfig(0, nullptr, 0, nullptr, flags);
            if (rc == ERROR_SUCCESS) {
                Sleep(300);
                if (!list_active_display_devices().empty()) {
                    std::printf("[SuperScreen] Display topology restored cleanly.\n");
                    return true;
                }
            }
        }
        return !list_active_display_devices().empty();
    }

    static DisplayModeSpec query_primary_display() {
        DisplayModeSpec spec{};
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        std::wstring fallback_active;
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
            if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
            if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
                spec.device_name = dd.DeviceName;
                break;
            }
            if (fallback_active.empty()) fallback_active = dd.DeviceName;
        }
        if (spec.device_name.empty()) {
            spec.device_name = fallback_active;
        }

        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        const wchar_t* dev = spec.device_name.empty() ? nullptr : spec.device_name.c_str();
        if (EnumDisplaySettingsExW(dev, ENUM_CURRENT_SETTINGS, &dm, 0)) {
            spec.width = dm.dmPelsWidth;
            spec.height = dm.dmPelsHeight;
            spec.hz = dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60;
        } else {
            spec.width = GetSystemMetrics(SM_CXSCREEN);
            spec.height = GetSystemMetrics(SM_CYSCREEN);
            spec.hz = 60;
        }
        return spec;
    }

    static bool is_mtt_vdd_available() {
        HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\MTTVirtualDisplayPipe",
                                  GENERIC_WRITE | GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe);
            return true;
        }
        return false;
    }

    const std::wstring& active_device_name() const { return active_device_name_; }

    bool apply(SuperScreenMode mode, uint32_t req_w, uint32_t req_h, uint32_t req_hz) {
        restore();
        ensure_any_display_active();

        auto cur = query_primary_display();
        active_device_name_ = cur.device_name;
        if (mode == SuperScreenMode::Off || req_w == 0 || req_h == 0) {
            return false;
        }

        const wchar_t* dev = cur.device_name.empty() ? nullptr : cur.device_name.c_str();
        bool exact_mode_supported = find_best_mode(dev, req_w, req_h, req_hz, nullptr);

        // Option A: Hot-plug MttVDD virtual monitor when VirtualIdd is requested, OR when MatchMode
        // cannot natively match req_w x req_h (e.g. 16:10 3024x1890 on a 16:9 4K physical monitor)
        // and MttVDD pipe is running.
        bool try_vdd = (mode == SuperScreenMode::VirtualIdd) ||
                       (mode == SuperScreenMode::MatchMode && (!exact_mode_supported || cur.width == 0));
        if (try_vdd && apply_mtt_vdd(req_w, req_h, req_hz)) {
            return true;
        }
        if (mode == SuperScreenMode::VirtualIdd) {
            std::printf("[SuperScreen] MttVDD pipe (\\\\.\\pipe\\MTTVirtualDisplayPipe) not running; falling back safely.\n");
        }

        // Option B: Dynamic DEVMODEW matching on the active physical display
        if (cur.width == 0 || cur.height == 0) {
            return false;
        }
        if (cur.width == req_w && cur.height == req_h && cur.hz == req_hz) {
            std::printf("[SuperScreen] Host display already matches %ux%u @ %uHz (1:1 native).\n", req_w, req_h, req_hz);
            return true;
        }

        DEVMODEW cur_dm{};
        cur_dm.dmSize = sizeof(cur_dm);
        if (!EnumDisplaySettingsExW(dev, ENUM_CURRENT_SETTINGS, &cur_dm, 0)) {
            return false;
        }

        DEVMODEW best_dm{};
        bool match_res_only = exact_mode_supported && find_best_mode(dev, req_w, req_h, req_hz, &best_dm);
        if (!match_res_only) {
            // Never force an unenumerated resolution onto a physical display (can cause signal out-of-range).
            // Try matching high refresh rate at native resolution instead; GPU VideoProcessor will scale cleanly.
            DEVMODEW hz_dm{};
            if (req_hz != cur.hz && find_best_mode(dev, cur.width, cur.height, req_hz, &hz_dm) &&
                hz_dm.dmDisplayFrequency != cur.hz) {
                saved_dm_ = cur_dm;
                saved_device_ = cur.device_name;
                LONG rc = ChangeDisplaySettingsExW(dev, &hz_dm, nullptr, CDS_FULLSCREEN, nullptr);
                if (rc == DISP_CHANGE_SUCCESSFUL) {
                    mode_switched_ = true;
                    Sleep(200);
                    std::printf("[SuperScreen] Monitor %ls does not advertise %ux%u; matched %uHz @ native %ux%u (GPU will scale).\n",
                                dev ? dev : L"primary", req_w, req_h, hz_dm.dmDisplayFrequency, cur.width, cur.height);
                    return false; // Resolution was not matched natively -> caller should GPU-scale
                }
            }
            std::printf("[SuperScreen] Monitor %ls does not advertise %ux%u; keeping native %ux%u @ %uHz (GPU scaling active).\n",
                        dev ? dev : L"primary", req_w, req_h, cur.width, cur.height, cur.hz);
            return false;
        }

        saved_dm_ = cur_dm;
        saved_device_ = cur.device_name;
        // CDS_FULLSCREEN makes Windows automatically revert if our process terminates unexpectedly!
        LONG res = ChangeDisplaySettingsExW(dev, &best_dm, nullptr, CDS_FULLSCREEN, nullptr);
        if (res == DISP_CHANGE_SUCCESSFUL) {
            mode_switched_ = true;
            Sleep(200);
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
        active_device_name_.clear();
    }

private:
    static bool find_best_mode(const wchar_t* dev, uint32_t req_w, uint32_t req_h, uint32_t req_hz, DEVMODEW* out_dm) {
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
                if (diff < best_hz_diff &&
                    ChangeDisplaySettingsExW(dev, &iter, nullptr, CDS_TEST, nullptr) == DISP_CHANGE_SUCCESSFUL) {
                    best_hz_diff = diff;
                    best_dm = iter;
                    found = true;
                    if (diff == 0) break;
                }
            }
        }
        if (found && out_dm) *out_dm = best_dm;
        return found;
    }

    bool apply_mtt_vdd(uint32_t req_w, uint32_t req_h, uint32_t req_hz) {
        auto before = list_active_display_devices();
        HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\MTTVirtualDisplayPipe",
                                  GENERIC_WRITE | GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            return false;
        }
        wchar_t cmd[128];
        swprintf_s(cmd, L"add 1 %u %u %u", req_w, req_h, req_hz);
        DWORD written = 0;
        WriteFile(pipe, cmd, static_cast<DWORD>((wcslen(cmd) + 1) * sizeof(wchar_t)), &written, nullptr);
        CloseHandle(pipe);
        vdd_pipe_active_ = true;

        std::wstring new_dev;
        for (int attempt = 0; attempt < 15; ++attempt) {
            Sleep(100);
            auto after = list_active_display_devices();
            for (const auto& d : after) {
                if (std::find(before.begin(), before.end(), d) == before.end()) {
                    new_dev = d;
                    break;
                }
            }
            if (!new_dev.empty()) break;
        }

        if (!new_dev.empty()) {
            DEVMODEW vdd_dm{};
            if (find_best_mode(new_dev.c_str(), req_w, req_h, req_hz, &vdd_dm)) {
                ChangeDisplaySettingsExW(new_dev.c_str(), &vdd_dm, nullptr, CDS_FULLSCREEN, nullptr);
            }
            active_device_name_ = new_dev;
            Sleep(150);
            std::wprintf(L"[SuperScreen] Hot-plugged MttVDD virtual display %s (%ux%u @ %uHz)\n",
                         new_dev.c_str(), req_w, req_h, req_hz);
            return true;
        }

        std::printf("[SuperScreen] MttVDD hot-plug command sent, waiting for Windows output failed; reverting.\n");
        restore();
        return false;
    }

    bool mode_switched_ = false;
    bool vdd_pipe_active_ = false;
    std::wstring active_device_name_;
    std::wstring saved_device_;
    DEVMODEW saved_dm_{};
};

} // namespace oss
