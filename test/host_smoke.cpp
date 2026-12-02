#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <imm.h>
#include <msctf.h>
#include <cstdio>
#include <string>
#include <vector>
#include <userenv.h>
#include <sddl.h>
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "advapi32.lib")

// Console probes. Run against a test build, with CLASSICABC_DATA_DIR set to a
// fixture. The TSF/IMM probes do not register a TIP or change the active layout.
static int failed(const char* stage, int code) {
    fprintf(stderr, "%s failed (probe exit %d)\n", stage, code);
    return code;
}
static int imm(HMODULE dll) {
    using Switch = BOOL (WINAPI*)(HIMC, BOOL);
    auto select = reinterpret_cast<Switch>(GetProcAddress(dll, "ImeSelect"));
    auto focus = reinterpret_cast<Switch>(GetProcAddress(dll, "ImeSetActiveContext"));
    auto destroy = reinterpret_cast<BOOL(WINAPI*)(UINT)>(GetProcAddress(dll, "ImeDestroy"));
    if (!select || !focus || !destroy) return failed("GetProcAddress(IME exports)", 10);
    HWND edit = CreateWindowExW(0, L"EDIT", L"", WS_POPUP, 0, 0, 100, 20,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!edit) return failed("CreateWindowExW(EDIT)", 16);
    for (int i = 0; i < 2; ++i) {
        HIMC ctx = ImmCreateContext();
        if (!ctx) return failed("ImmCreateContext", 11);
        HIMC original = ImmAssociateContext(edit, ctx);
        if (!select(ctx, TRUE)) { printf("ImeSelect(TRUE) failed, Win32 %lu\n", GetLastError()); return 12; }
        if (!focus(ctx, TRUE)) return failed("ImeSetActiveContext(TRUE)", 13);
        if (!focus(ctx, FALSE)) return failed("ImeSetActiveContext(FALSE)", 13);
        if (!select(ctx, FALSE)) return failed("ImeSelect(FALSE)", 14);
        ImmAssociateContext(edit, original);
        if (!ImmDestroyContext(ctx)) return failed("ImmDestroyContext", 17);
        if (!destroy(0)) return failed("ImeDestroy", 15);
    }
    DestroyWindow(edit);
    return 0;
}
static HRESULT tsf(HMODULE dll) {
    CLSID service{};
    CLSIDFromString(L"{A3F4CDED-B1E9-41EE-9CA6-7B4D0DE6CB0A}", &service);
    auto factoryFn = reinterpret_cast<HRESULT(WINAPI*)(REFCLSID, REFIID, void**)>(
        GetProcAddress(dll, "DllGetClassObject"));
    if (!factoryFn) { fprintf(stderr, "DllGetClassObject export missing\n"); return E_FAIL; }
    IClassFactory* factory = nullptr;
    HRESULT hr = factoryFn(service, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { printf("DllGetClassObject 0x%08lx\n", hr); return hr; }
    ITfTextInputProcessor* tip = nullptr;
    hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&tip));
    factory->Release();
    if (FAILED(hr)) { printf("CreateInstance(TIP) 0x%08lx\n", hr); return hr; }
    ITfThreadMgr* manager = nullptr;
    hr = CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager));
    if (FAILED(hr)) printf("CoCreateInstance(ThreadMgr) 0x%08lx\n", hr);
    if (SUCCEEDED(hr)) {
        TfClientId appId{};
        hr = manager->Activate(&appId);
        printf("ITfThreadMgr::Activate 0x%08lx\n", hr);
        if (SUCCEEDED(hr)) {
            ITfClientId* ids = nullptr;
            hr = manager->QueryInterface(IID_PPV_ARGS(&ids));
            if (FAILED(hr)) printf("QueryInterface(ITfClientId) 0x%08lx\n", hr);
            TfClientId tipId{};
            if (SUCCEEDED(hr)) {
                hr = ids->GetClientId(service, &tipId);
                ids->Release();
                printf("ITfClientId::GetClientId 0x%08lx\n", hr);
            }
            if (SUCCEEDED(hr)) {
                hr = tip->Activate(manager, tipId);
                printf("ITfTextInputProcessor::Activate 0x%08lx\n", hr);
            }
            if (SUCCEEDED(hr)) {
                hr = tip->Deactivate();
                if (FAILED(hr)) printf("ITfTextInputProcessor::Deactivate 0x%08lx\n", hr);
            }
            manager->Deactivate();
        }
        manager->Release();
    }
    tip->Release();
    return hr;
}
// Use a real capability-free AppContainer token. The child only reports the
// Win32 result of opening the already running server's exact endpoint.
static int container(const wchar_t* exe, const wchar_t* pipe) {
    PSID sid = nullptr;
    wchar_t profile[128]{};
    DWORD length = GetEnvironmentVariableW(L"CLASSICABC_TEST_CONTAINER", profile, ARRAYSIZE(profile));
    if (!length || length >= ARRAYSIZE(profile)) return 19;
    HRESULT hr = pipe ? CreateAppContainerProfile(profile, profile, L"Temporary ClassicABC pipe test", nullptr, 0, &sid)
                      : DeriveAppContainerSidFromAppContainerName(profile, &sid);
    if (FAILED(hr)) printf("AppContainer profile HRESULT 0x%08lx\n", hr);
    struct Cleanup {
        const wchar_t* name;
        ~Cleanup() { if (name) DeleteAppContainerProfile(name); }
    } cleanup{pipe && SUCCEEDED(hr) ? profile : nullptr};
    if (FAILED(hr)) return 20;
    LPWSTR sidText = nullptr;
    ConvertSidToStringSidW(sid, &sidText);
    if (!pipe) {
        wprintf(L"%ls\n", sidText);
        LocalFree(sidText);
        FreeSid(sid);
        return 0;
    }
    LocalFree(sidText);
    SECURITY_CAPABILITIES caps{};
    caps.AppContainerSid = sid;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<BYTE> storage(size);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size) ||
        !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
                                   &caps, sizeof(caps), nullptr, nullptr)) return 21;
    PROCESS_INFORMATION child{};
    std::wstring args = L"\"" + std::wstring(exe) + L"\" open \"" + pipe + L"\"";
    wchar_t system[MAX_PATH]{};
    GetSystemDirectoryW(system, ARRAYSIZE(system));
    BOOL ok = CreateProcessW(exe, args.data(), nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT |
        CREATE_NO_WINDOW, nullptr, system, &startup.StartupInfo, &child);
    DWORD error = GetLastError();
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    FreeSid(sid);
    if (!ok) { printf("AppContainer launch error %lu\n", error); return 22; }
    CloseHandle(child.hThread);
    if (WaitForSingleObject(child.hProcess, 5000) != WAIT_OBJECT_0) return 23;
    DWORD status = 0;
    GetExitCodeProcess(child.hProcess, &status);
    CloseHandle(child.hProcess);
    printf("AppContainer open result 0x%08lx\n", status);
    return status == (0x10000 | ERROR_ACCESS_DENIED) || status == (0x10000 | ERROR_FILE_NOT_FOUND) ? 0 : 24;
}
int wmain(int argc, wchar_t** argv) {
    std::wstring mode = argc > 1 ? argv[1] : L"";
    if (mode == L"sid") return container(argv[0], nullptr);
    if (argc != 3) return 1;
    if (mode == L"container") return container(argv[0], argv[2]);
    if (mode == L"open") {
        HANDLE token;
        DWORD containerFlag = 0, bytes;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) ||
            !GetTokenInformation(token, TokenIsAppContainer, &containerFlag, sizeof(containerFlag), &bytes) ||
            !containerFlag) return 25;
        CloseHandle(token);
        HANDLE h = CreateFileW(argv[2], FILE_READ_DATA | FILE_WRITE_DATA, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return 0x10000 | GetLastError();
        CloseHandle(h);
        return 0x10000;
    }
    HMODULE dll = LoadLibraryW(argv[2]);
    if (!dll) return failed("LoadLibraryW", 2);
    if (mode == L"imm") return imm(dll);
    if (mode != L"tsf" || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return failed("CoInitializeEx / mode", 3);
    HRESULT hr = tsf(dll);
    printf("TSF activation cycle HRESULT 0x%08lx\n", hr);
    CoUninitialize();
    return FAILED(hr) ? 4 : 0;
}
