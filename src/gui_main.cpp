#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

enum ControlId : int {
    ID_EDIT_LOCAL_IP = 1001,
    ID_BTN_COPY_IP   = 1002,

    ID_EDIT_HOST_PORT = 1010,
    ID_CHK_HOST_SS    = 1011,
    ID_BTN_HOST_TOGGLE = 1012,

    ID_EDIT_PEER_IP   = 1020,
    ID_EDIT_PEER_PORT = 1021,
    ID_CMB_RESOLUTION = 1022,
    ID_CMB_FPS        = 1023,
    ID_CMB_BITRATE    = 1024,
    ID_CMB_CODEC      = 1025,
    ID_CMB_SS_MODE    = 1026,
    ID_BTN_CONNECT    = 1027,
    ID_BTN_SELFTEST   = 1028,

    ID_EDIT_LOG       = 1040,
    ID_BTN_CLEAR_LOG  = 1041,
};

constexpr UINT WM_APP_APPEND_LOG = WM_APP + 1;
constexpr UINT WM_APP_HOST_EXITED = WM_APP + 2;

struct AppState {
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HFONT font_bold = nullptr;
    HFONT font_mono = nullptr;

    HWND edit_local_ip = nullptr;
    HWND edit_host_port = nullptr;
    HWND chk_host_ss = nullptr;
    HWND btn_host_toggle = nullptr;

    HWND edit_peer_ip = nullptr;
    HWND edit_peer_port = nullptr;
    HWND cmb_res = nullptr;
    HWND cmb_fps = nullptr;
    HWND cmb_bitrate = nullptr;
    HWND cmb_codec = nullptr;
    HWND cmb_ss_mode = nullptr;
    HWND btn_connect = nullptr;
    HWND btn_selftest = nullptr;
    HWND edit_log = nullptr;

    PROCESS_INFORMATION host_pi{};
    HANDLE host_stop_event = nullptr;
    bool host_running = false;
    std::wstring exe_dir;
    std::wstring ini_path;
};

static AppState g_app;

std::wstring get_exe_dir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    auto pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : p.substr(0, pos);
}

std::wstring detect_primary_lan_ip() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    std::wstring best = L"127.0.0.1";
    char host[256]{};
    if (gethostname(host, sizeof(host)) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host, nullptr, &hints, &res) == 0) {
            for (auto* p = res; p; p = p->ai_next) {
                char ip[INET_ADDRSTRLEN]{};
                auto* sin = reinterpret_cast<sockaddr_in*>(p->ai_addr);
                inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
                std::string s(ip);
                // Prefer typical LAN subnets (192.168.x.x or 10.x.x.x)
                if (s.rfind("192.168.", 0) == 0 || s.rfind("10.", 0) == 0) {
                    best = std::wstring(s.begin(), s.end());
                    break;
                }
                if (best == L"127.0.0.1" && s != "127.0.0.1") {
                    best = std::wstring(s.begin(), s.end());
                }
            }
            freeaddrinfo(res);
        }
    }
    WSACleanup();
    return best;
}

std::wstring get_window_text(HWND h) {
    int len = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(len), L'\0');
    if (len > 0) GetWindowTextW(h, s.data(), len + 1);
    return s;
}

void post_log(const std::wstring& msg) {
    if (!g_app.hwnd) return;
    auto* copy = new std::wstring(msg);
    PostMessageW(g_app.hwnd, WM_APP_APPEND_LOG, 0, reinterpret_cast<LPARAM>(copy));
}

void append_log_ui(const std::wstring& msg) {
    if (!g_app.edit_log) return;
    int len = GetWindowTextLengthW(g_app.edit_log);
    if (len > 24000) {
        SetWindowTextW(g_app.edit_log, L"");
        len = 0;
    }
    SendMessageW(g_app.edit_log, EM_SETSEL, len, len);
    SendMessageW(g_app.edit_log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(msg.c_str()));
}

void spawn_pipe_reader(HANDLE hRead, bool is_host_proc, HANDLE hProc) {
    std::thread([hRead, is_host_proc, hProc]() {
        char buf[1024];
        DWORD read_bytes = 0;
        while (ReadFile(hRead, buf, sizeof(buf) - 1, &read_bytes, nullptr) && read_bytes > 0) {
            buf[read_bytes] = '\0';
            int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, static_cast<int>(read_bytes), nullptr, 0);
            std::wstring ws(static_cast<size_t>(wlen), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, buf, static_cast<int>(read_bytes), ws.data(), wlen);
            // Normalize \n -> \r\n for Win32 multiline EDIT control
            std::wstring out;
            out.reserve(ws.size() + 32);
            for (size_t i = 0; i < ws.size(); ++i) {
                if (ws[i] == L'\n' && (i == 0 || ws[i - 1] != L'\r')) out.push_back(L'\r');
                out.push_back(ws[i]);
            }
            post_log(out);
        }
        CloseHandle(hRead);
        if (is_host_proc) {
            WaitForSingleObject(hProc, 3000);
            PostMessageW(g_app.hwnd, WM_APP_HOST_EXITED, 0, 0);
        } else {
            CloseHandle(hProc);
        }
    }).detach();
}

bool launch_oss_process(const std::wstring& args, bool is_host, PROCESS_INFORMATION* out_pi = nullptr) {
    std::wstring oss_exe = g_app.exe_dir + L"\\oss.exe";
    if (GetFileAttributesW(oss_exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(g_app.hwnd, L"未找到同目录下的 oss.exe，请先运行 build.bat 编译。", L"OpenSuperScreen", MB_ICONERROR);
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return false;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + oss_exe + L"\" " + args;
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    BOOL ok = CreateProcessW(nullptr, cmd_mut.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, g_app.exe_dir.c_str(), &si, &pi);
    CloseHandle(hWrite);

    if (!ok) {
        CloseHandle(hRead);
        post_log(L"[GUI] 启动 oss.exe 失败。\r\n");
        return false;
    }

    CloseHandle(pi.hThread);
    if (out_pi) *out_pi = pi;
    spawn_pipe_reader(hRead, is_host, pi.hProcess);
    return true;
}

void save_settings() {
    WritePrivateProfileStringW(L"Viewer", L"PeerIP", get_window_text(g_app.edit_peer_ip).c_str(), g_app.ini_path.c_str());
    WritePrivateProfileStringW(L"Viewer", L"PeerPort", get_window_text(g_app.edit_peer_port).c_str(), g_app.ini_path.c_str());
    WritePrivateProfileStringW(L"Viewer", L"ResIdx", std::to_wstring(SendMessageW(g_app.cmb_res, CB_GETCURSEL, 0, 0)).c_str(), g_app.ini_path.c_str());
    WritePrivateProfileStringW(L"Viewer", L"FpsIdx", std::to_wstring(SendMessageW(g_app.cmb_fps, CB_GETCURSEL, 0, 0)).c_str(), g_app.ini_path.c_str());
    WritePrivateProfileStringW(L"Viewer", L"BitrateIdx", std::to_wstring(SendMessageW(g_app.cmb_bitrate, CB_GETCURSEL, 0, 0)).c_str(), g_app.ini_path.c_str());
    WritePrivateProfileStringW(L"Viewer", L"CodecIdx", std::to_wstring(SendMessageW(g_app.cmb_codec, CB_GETCURSEL, 0, 0)).c_str(), g_app.ini_path.c_str());
    WritePrivateProfileStringW(L"Viewer", L"SsIdx", std::to_wstring(SendMessageW(g_app.cmb_ss_mode, CB_GETCURSEL, 0, 0)).c_str(), g_app.ini_path.c_str());
    WritePrivateProfileStringW(L"Host", L"Port", get_window_text(g_app.edit_host_port).c_str(), g_app.ini_path.c_str());
}

void stop_host_cleanly() {
    if (!g_app.host_running) return;
    if (g_app.host_stop_event) {
        SetEvent(g_app.host_stop_event);
        WaitForSingleObject(g_app.host_pi.hProcess, 1500);
        CloseHandle(g_app.host_stop_event);
        g_app.host_stop_event = nullptr;
    }
    DWORD code = 0;
    if (GetExitCodeProcess(g_app.host_pi.hProcess, &code) && code == STILL_ACTIVE) {
        TerminateProcess(g_app.host_pi.hProcess, 0);
    }
    CloseHandle(g_app.host_pi.hProcess);
    g_app.host_pi = {};
    g_app.host_running = false;
    SetWindowTextW(g_app.btn_host_toggle, L"启动被控端 (Host)");
}

void toggle_host() {
    if (g_app.host_running) {
        post_log(L"[GUI] 正在停止被控端并还原显示设置...\r\n");
        stop_host_cleanly();
        return;
    }

    save_settings();
    std::wstring port = get_window_text(g_app.edit_host_port);
    if (port.empty()) port = L"19770";
    bool allow_ss = (SendMessageW(g_app.chk_host_ss, BM_GETCHECK, 0, 0) == BST_CHECKED);

    std::wstring evt_name = L"OpenSuperScreen_StopHost_" + std::to_wstring(GetCurrentProcessId());
    g_app.host_stop_event = CreateEventW(nullptr, TRUE, FALSE, evt_name.c_str());

    std::wstring args = L"host --port " + port + L" --stop-event " + evt_name;
    if (allow_ss) args += L" --allow-superscreen";

    post_log(L"[GUI] 启动被控端: oss.exe " + args + L"\r\n");
    if (launch_oss_process(args, true, &g_app.host_pi)) {
        g_app.host_running = true;
        SetWindowTextW(g_app.btn_host_toggle, L"停止被控端 (运行中)");
    } else if (g_app.host_stop_event) {
        CloseHandle(g_app.host_stop_event);
        g_app.host_stop_event = nullptr;
    }
}

void start_viewer() {
    save_settings();
    std::wstring ip = get_window_text(g_app.edit_peer_ip);
    std::wstring port = get_window_text(g_app.edit_peer_port);
    if (ip.empty()) {
        MessageBoxW(g_app.hwnd, L"请先填写对端局域网 IP 地址。", L"OpenSuperScreen", MB_ICONWARNING);
        return;
    }
    if (port.empty()) port = L"19770";

    const wchar_t* res_args[] = {
        L"", // 跟随本机显示器
        L" --width 3840 --height 2160",
        L" --width 2560 --height 1440",
        L" --width 3440 --height 1440",
        L" --width 1920 --height 1080",
        L" --width 1280 --height 720"
    };
    const wchar_t* fps_vals[] = { L"60", L"90", L"120", L"144", L"165", L"240" };
    const wchar_t* br_vals[]  = { L"20", L"40", L"60", L"80", L"100", L"150", L"200" };
    const wchar_t* ss_vals[]  = { L"off", L"match", L"idd" };

    int r_idx = static_cast<int>(SendMessageW(g_app.cmb_res, CB_GETCURSEL, 0, 0));
    int f_idx = static_cast<int>(SendMessageW(g_app.cmb_fps, CB_GETCURSEL, 0, 0));
    int b_idx = static_cast<int>(SendMessageW(g_app.cmb_bitrate, CB_GETCURSEL, 0, 0));
    int c_idx = static_cast<int>(SendMessageW(g_app.cmb_codec, CB_GETCURSEL, 0, 0));
    int s_idx = static_cast<int>(SendMessageW(g_app.cmb_ss_mode, CB_GETCURSEL, 0, 0));

    if (r_idx < 0 || r_idx > 5) r_idx = 0;
    if (f_idx < 0 || f_idx > 5) f_idx = 3;
    if (b_idx < 0 || b_idx > 6) b_idx = 3;
    if (s_idx < 0 || s_idx > 2) s_idx = 0;

    std::wstring args = L"viewer --connect " + ip + L" --port " + port +
                        res_args[r_idx] +
                        L" --fps " + fps_vals[f_idx] +
                        L" --bitrate " + br_vals[b_idx] +
                        L" --superscreen " + ss_vals[s_idx];
    if (c_idx == 1) args += L" --h264";

    post_log(L"[GUI] 发起连接: oss.exe " + args + L"\r\n");
    launch_oss_process(args, false);
}

void run_local_selftest() {
    const wchar_t* fps_vals[] = { L"60", L"90", L"120", L"144", L"165", L"240" };
    const wchar_t* br_vals[]  = { L"20", L"40", L"60", L"80", L"100", L"150", L"200" };
    int f_idx = static_cast<int>(SendMessageW(g_app.cmb_fps, CB_GETCURSEL, 0, 0));
    int b_idx = static_cast<int>(SendMessageW(g_app.cmb_bitrate, CB_GETCURSEL, 0, 0));
    if (f_idx < 0 || f_idx > 5) f_idx = 3;
    if (b_idx < 0 || b_idx > 6) b_idx = 3;

    std::wstring args = L"selftest --width 2560 --height 1440 --fps " + std::wstring(fps_vals[f_idx]) +
                        L" --bitrate " + std::wstring(br_vals[b_idx]) + L" --duration-sec 4 --headless";
    post_log(L"[GUI] 运行本机 4 秒回环压测...\r\n");
    launch_oss_process(args, false);
}

void copy_text_to_clipboard(const std::wstring& s) {
    if (!OpenClipboard(g_app.hwnd)) return;
    EmptyClipboard();
    size_t bytes = (s.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* p = GlobalLock(hg);
        std::memcpy(p, s.c_str(), bytes);
        GlobalUnlock(hg);
        SetClipboardData(CF_UNICODETEXT, hg);
    }
    CloseClipboard();
}

int S(int px, UINT dpi) { return MulDiv(px, static_cast<int>(dpi), 96); }

void create_controls(HWND hwnd) {
    UINT dpi = GetDpiForWindow(hwnd);
    auto sx = [&](int v) { return S(v, dpi); };

    g_app.font = CreateFontW(-sx(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_app.font_bold = CreateFontW(-sx(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_app.font_mono = CreateFontW(-sx(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD ex,
                    int x, int y, int w, int h, int id, HFONT f = nullptr) {
        HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                                 sx(x), sx(y), sx(w), sx(h), hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                 GetModuleHandleW(nullptr), nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f ? f : g_app.font), TRUE);
        return c;
    };

    // --- 1. Local IP Bar ---
    make(L"STATIC", L"本机局域网 IP:", 0, 0, 16, 16, 110, 22, 0, g_app.font_bold);
    std::wstring my_ip = detect_primary_lan_ip();
    g_app.edit_local_ip = make(L"EDIT", my_ip.c_str(), ES_READONLY | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, 130, 13, 180, 26, ID_EDIT_LOCAL_IP);
    make(L"BUTTON", L"复制本机 IP", BS_PUSHBUTTON, 0, 320, 12, 100, 28, ID_BTN_COPY_IP);

    // --- 2. Host Group ---
    make(L"BUTTON", L"被控端模式 (共享本机屏幕给局域网其他电脑)", BS_GROUPBOX, 0, 14, 52, 552, 74, 0, g_app.font_bold);
    make(L"STATIC", L"监听端口:", 0, 0, 28, 84, 70, 22, 0);
    wchar_t saved_hport[32]{};
    GetPrivateProfileStringW(L"Host", L"Port", L"19770", saved_hport, 32, g_app.ini_path.c_str());
    g_app.edit_host_port = make(L"EDIT", saved_hport, ES_NUMBER | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, 98, 80, 72, 26, ID_EDIT_HOST_PORT);
    g_app.chk_host_ss = make(L"BUTTON", L"允许超级屏自动匹配分辨率/高刷", BS_AUTOCHECKBOX, 0, 182, 82, 215, 22, ID_CHK_HOST_SS);
    SendMessageW(g_app.chk_host_ss, BM_SETCHECK, BST_CHECKED, 0);
    g_app.btn_host_toggle = make(L"BUTTON", L"启动被控端 (Host)", BS_PUSHBUTTON, 0, 406, 78, 146, 30, ID_BTN_HOST_TOGGLE, g_app.font_bold);

    // --- 3. Viewer Group ---
    make(L"BUTTON", L"主控端模式 (连接局域网另一台电脑)", BS_GROUPBOX, 0, 14, 138, 552, 204, 0, g_app.font_bold);

    make(L"STATIC", L"对端 IP 地址:", 0, 0, 28, 170, 92, 22, 0);
    wchar_t saved_ip[64]{};
    GetPrivateProfileStringW(L"Viewer", L"PeerIP", my_ip.c_str(), saved_ip, 64, g_app.ini_path.c_str());
    g_app.edit_peer_ip = make(L"EDIT", saved_ip, ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, 124, 166, 220, 26, ID_EDIT_PEER_IP);

    make(L"STATIC", L"端口:", 0, 0, 360, 170, 40, 22, 0);
    wchar_t saved_pport[32]{};
    GetPrivateProfileStringW(L"Viewer", L"PeerPort", L"19770", saved_pport, 32, g_app.ini_path.c_str());
    g_app.edit_peer_port = make(L"EDIT", saved_pport, ES_NUMBER | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, 404, 166, 76, 26, ID_EDIT_PEER_PORT);

    make(L"STATIC", L"目标分辨率:", 0, 0, 28, 208, 92, 22, 0);
    g_app.cmb_res = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 0, 124, 204, 180, 180, ID_CMB_RESOLUTION);
    const wchar_t* res_items[] = {
        L"跟随本机显示器 (默认)", L"3840 x 2160 (4K)", L"2560 x 1440 (2K)",
        L"3440 x 1440 (带鱼屏)", L"1920 x 1080 (1080P)", L"1280 x 720 (720P)"
    };
    for (auto* it : res_items) SendMessageW(g_app.cmb_res, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it));
    SendMessageW(g_app.cmb_res, CB_SETCURSEL, GetPrivateProfileIntW(L"Viewer", L"ResIdx", 0, g_app.ini_path.c_str()), 0);

    make(L"STATIC", L"目标帧率:", 0, 0, 322, 208, 72, 22, 0);
    g_app.cmb_fps = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 0, 398, 204, 154, 160, ID_CMB_FPS);
    const wchar_t* fps_items[] = { L"60 FPS", L"90 FPS", L"120 FPS", L"144 FPS (推荐)", L"165 FPS", L"240 FPS" };
    for (auto* it : fps_items) SendMessageW(g_app.cmb_fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it));
    SendMessageW(g_app.cmb_fps, CB_SETCURSEL, GetPrivateProfileIntW(L"Viewer", L"FpsIdx", 3, g_app.ini_path.c_str()), 0);

    make(L"STATIC", L"目标码率:", 0, 0, 28, 246, 92, 22, 0);
    g_app.cmb_bitrate = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 0, 124, 242, 180, 180, ID_CMB_BITRATE);
    const wchar_t* br_items[] = { L"20 Mbps", L"40 Mbps", L"60 Mbps", L"80 Mbps (推荐)", L"100 Mbps (高画质)", L"150 Mbps (极限)", L"200 Mbps (千兆满载)" };
    for (auto* it : br_items) SendMessageW(g_app.cmb_bitrate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it));
    SendMessageW(g_app.cmb_bitrate, CB_SETCURSEL, GetPrivateProfileIntW(L"Viewer", L"BitrateIdx", 3, g_app.ini_path.c_str()), 0);

    make(L"STATIC", L"编码格式:", 0, 0, 322, 246, 72, 22, 0);
    g_app.cmb_codec = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 0, 398, 242, 154, 120, ID_CMB_CODEC);
    SendMessageW(g_app.cmb_codec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"HEVC / H.265 (优先)"));
    SendMessageW(g_app.cmb_codec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"H.264 (高兼容)"));
    SendMessageW(g_app.cmb_codec, CB_SETCURSEL, GetPrivateProfileIntW(L"Viewer", L"CodecIdx", 0, g_app.ini_path.c_str()), 0);

    make(L"STATIC", L"超级屏模式:", 0, 0, 28, 284, 92, 22, 0);
    g_app.cmb_ss_mode = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 0, 124, 280, 240, 120, ID_CMB_SS_MODE);
    SendMessageW(g_app.cmb_ss_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"关闭 (直接采集对端当前屏)"));
    SendMessageW(g_app.cmb_ss_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"动态切换分辨率/高刷 (断连还原)"));
    SendMessageW(g_app.cmb_ss_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"虚拟显示器热插拔 (MttVDD 管道)"));
    SendMessageW(g_app.cmb_ss_mode, CB_SETCURSEL, GetPrivateProfileIntW(L"Viewer", L"SsIdx", 0, g_app.ini_path.c_str()), 0);

    g_app.btn_connect = make(L"BUTTON", L"连接远控", BS_DEFPUSHBUTTON, 0, 376, 278, 176, 34, ID_BTN_CONNECT, g_app.font_bold);
    g_app.btn_selftest = make(L"BUTTON", L"本机 144Hz 回环压测", BS_PUSHBUTTON, 0, 28, 314, 160, 22, ID_BTN_SELFTEST);
    make(L"STATIC", L"快捷键: [F11] 全屏切换   [F8] 开关键鼠控制转发", 0, 0, 200, 316, 350, 20, 0);

    // --- 4. Live Log Box ---
    make(L"STATIC", L"实时运行日志与延迟监控:", 0, 0, 16, 352, 200, 20, 0, g_app.font_bold);
    make(L"BUTTON", L"清空日志", BS_PUSHBUTTON, 0, 486, 348, 80, 24, ID_BTN_CLEAR_LOG);
    g_app.edit_log = make(L"EDIT", L"就绪。输入对端局域网 IP 并点击“连接远控”，或点击“启动被控端”共享本机桌面。\r\n",
                          ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
                          WS_EX_CLIENTEDGE, 14, 376, 552, 162, ID_EDIT_LOG, g_app.font_mono);
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            g_app.hwnd = hwnd;
            create_controls(hwnd);
            return 0;
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == ID_BTN_COPY_IP) {
                std::wstring ip = get_window_text(g_app.edit_local_ip);
                copy_text_to_clipboard(ip);
                post_log(L"[GUI] 已复制本机局域网 IP: " + ip + L"\r\n");
            } else if (id == ID_BTN_HOST_TOGGLE) {
                toggle_host();
            } else if (id == ID_BTN_CONNECT) {
                start_viewer();
            } else if (id == ID_BTN_SELFTEST) {
                run_local_selftest();
            } else if (id == ID_BTN_CLEAR_LOG) {
                SetWindowTextW(g_app.edit_log, L"");
            }
            return 0;
        }
        case WM_APP_APPEND_LOG: {
            auto* s = reinterpret_cast<std::wstring*>(lp);
            if (s) {
                append_log_ui(*s);
                delete s;
            }
            return 0;
        }
        case WM_APP_HOST_EXITED: {
            if (g_app.host_running) {
                if (g_app.host_stop_event) {
                    CloseHandle(g_app.host_stop_event);
                    g_app.host_stop_event = nullptr;
                }
                CloseHandle(g_app.host_pi.hProcess);
                g_app.host_pi = {};
                g_app.host_running = false;
                SetWindowTextW(g_app.btn_host_toggle, L"启动被控端 (Host)");
                append_log_ui(L"[GUI] 被控端进程已退出。\r\n");
            }
            return 0;
        }
        case WM_CLOSE:
            save_settings();
            stop_host_cleanly();
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    g_app.exe_dir = get_exe_dir();
    g_app.ini_path = g_app.exe_dir + L"\\oss_gui.ini";

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"OpenSuperScreenGuiWnd";
    RegisterClassExW(&wc);

    // Scale initial window size for primary monitor DPI
    HDC hdc = GetDC(nullptr);
    UINT dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc{0, 0, S(580, dpi), S(554, dpi)};
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"OpenSuperScreen — 局域网高码率高帧率远程桌面",
        style, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, nullptr);

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}
