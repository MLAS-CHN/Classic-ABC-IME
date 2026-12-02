#include "dictionary_pipe.h"
#include "../pinyin_file_io.h"
#include <filesystem>
#include <sstream>
#pragma comment(lib, "advapi32.lib")

namespace DictionaryPipe {
std::wstring installedValue(const wchar_t* name) {
    DWORD bytes = 0;
    constexpr DWORD flags = RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY;
    constexpr auto key = L"SOFTWARE\\ClassicABC\\Dictionary";
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, name, flags, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes < sizeof(wchar_t) || bytes > 65536) return {};
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, name, flags, nullptr, value.data(), &bytes) != ERROR_SUCCESS)
        return {};
    value.resize(wcslen(value.c_str()));
    return value;
}
bool isInstalledImage(HANDLE process, const std::wstring& expected) {
    wchar_t path[32768];
    DWORD length = ARRAYSIZE(path);
    return QueryFullProcessImageNameW(process, 0, path, &length) &&
        CompareStringOrdinal(path, length, expected.c_str(), -1, TRUE) == CSTR_EQUAL;
}
static bool authenticationId(HANDLE process, LUID& id) {
    HANDLE raw = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) return false;
    Handle token(raw);
    TOKEN_STATISTICS stats{};
    DWORD bytes;
    if (!GetTokenInformation(raw, TokenStatistics, &stats, sizeof(stats), &bytes)) return false;
    id = stats.AuthenticationId;
    return true;
}
bool sameLogin(HANDLE process) {
    LUID ours{}, theirs{};
    return authenticationId(GetCurrentProcess(), ours) && authenticationId(process, theirs)
        && ours.HighPart == theirs.HighPart && ours.LowPart == theirs.LowPart;
}
std::wstring endpoint() {
    const auto path = std::filesystem::u8path(get_pinyin_data_dir());
    Handle dir(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    LUID id{};
    if (!GetFileInformationByHandle(dir.value, &info) || !authenticationId(GetCurrentProcess(), id)) return {};
    std::wostringstream name;
    name << LR"(\\.\pipe\ClassicABC.dictionary.v2.)" << std::hex << id.HighPart << L'.'
         << id.LowPart << L'.' << info.dwVolumeSerialNumber << L'.'
         << info.nFileIndexHigh << L'.' << info.nFileIndexLow;
    return name.str();
}
// Byte-mode pipes can split even a four-byte header. One deadline covers the entire frame.
static bool transfer(HANDLE pipe, void* memory, DWORD bytes, bool writing, ULONGLONG deadline) {
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.value) return false;
    auto cursor = static_cast<char*>(memory);
    while (bytes) {
        auto now = GetTickCount64();
        if (now >= deadline) return false;
        OVERLAPPED io{};
        io.hEvent = event.value;
        ResetEvent(io.hEvent);
        DWORD done = 0;
        BOOL ok = writing ? WriteFile(pipe, cursor, bytes, &done, &io)
                          : ReadFile(pipe, cursor, bytes, &done, &io);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) return false;
            if (WaitForSingleObject(io.hEvent, DWORD(deadline - now)) != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &io);
                GetOverlappedResult(pipe, &io, &done, TRUE);
                SetLastError(ERROR_TIMEOUT);
                return false;
            }
            if (!GetOverlappedResult(pipe, &io, &done, FALSE)) return false;
        }
        if (!done) return false;
        cursor += done;
        bytes -= done;
    }
    return true;
}
bool readFrame(HANDLE pipe, std::string& data, DWORD limit, ULONGLONG deadline) {
    DWORD bytes = 0;
    if (!transfer(pipe, &bytes, sizeof(bytes), false, deadline) || !bytes || bytes > limit) return false;
    data.resize(bytes);
    return transfer(pipe, data.data(), bytes, false, deadline);
}
bool writeFrame(HANDLE pipe, const std::string& data, ULONGLONG deadline) {
    if (data.empty() || data.size() > maxReply) return false;
    DWORD bytes = DWORD(data.size());
    return transfer(pipe, &bytes, sizeof(bytes), true, deadline)
        && transfer(pipe, const_cast<char*>(data.data()), bytes, true, deadline);
}
}
