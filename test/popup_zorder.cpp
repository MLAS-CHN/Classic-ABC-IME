#include "../src/win/proto_core.h"
#include "../src/pinyin_file_io.h"
#include "../src/util.h"
#include <cstdio>
#include <filesystem>

// Link with the Release adapter and dictionary objects. Pass a temporary data
// directory. All windows live on a private desktop which is never displayed.
static bool above(HWND upper, HWND lower) {
    for (HWND w = GetWindow(upper, GW_HWNDNEXT); w; w = GetWindow(w, GW_HWNDNEXT))
        if (w == lower) return true;
    return false;
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 1;
    std::wstring name = L"ClassicABC-popup-" + std::to_wstring(GetCurrentProcessId());
    HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop || !SetThreadDesktop(desktop)) return 2;
    auto instance = GetModuleHandleW(nullptr);
    HWND hosts[3]{};
    for (auto& host : hosts) {
        host = CreateWindowExW(0, L"STATIC", L"host", WS_OVERLAPPEDWINDOW,
                               10, 10, 400, 300, nullptr, nullptr, instance, nullptr);
        if (!host) return 3;
        ShowWindow(host, SW_SHOWNOACTIVATE);
    }
    set_log_file_enabled(false);
    if (!set_pinyin_data_dir(std::filesystem::path(argv[1]).u8string())) return 4;
    ClassicABC::Initialize(instance);
    for (int index : {0, 2, 1, 2}) {
        HWND host = hosts[index];
        SetWindowPos(host, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetActiveWindow(host);
        SetFocus(host);
        ClassicABC::SetFocused(true);
        wait_dict_cache_ready();
        if (!ClassicABC::OnKeyDown('A') || !ClassicABC::GetCandidateCount()) return 5;
        for (auto cls : {L"ProtoCandWnd", L"ProtoCandListWnd", L"ProtoSettingsWnd"}) {
            HWND popup = FindWindowW(cls, nullptr);
            if (!popup || !IsWindowVisible(popup) || GetWindow(popup, GW_OWNER)) return 6;
        }
        if (GetFocus() != host || GetActiveWindow() != host) return 7;
        for (auto other : hosts) if (other != host && !above(host, other)) return 8;
        ClassicABC::SetFocused(false);
    }
    ClassicABC::Shutdown();
    for (auto host : hosts) DestroyWindow(host);
    puts("Popup visibility, ownership, focus and host Z-order passed on A/C/B/C.");
    return 0;
}

