#pragma once
#include <windows.h>
#include <string>

namespace DictionaryPipe {
constexpr DWORD maxRequest = 16384;
constexpr DWORD maxReply = 2 * 1024 * 1024;
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h) : value(h) {}
    Handle(const Handle&) = delete;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
std::wstring endpoint();
std::wstring installedValue(const wchar_t* name);
bool isInstalledImage(HANDLE process, const std::wstring& expected);
bool sameLogin(HANDLE process);
bool readFrame(HANDLE pipe, std::string& data, DWORD limit, ULONGLONG deadline);
bool writeFrame(HANDLE pipe, const std::string& data, ULONGLONG deadline);
}
