#include "dictionary_client.h"
#include "dictionary_pipe.h"
#include "../util.h"
#include <iomanip>
#include <sstream>
#include <mutex>
#include <filesystem>
#include "../pinyin_file_io.h"
#include <deque>
#include <condition_variable>
#include <chrono>

namespace DictionaryService {
using namespace DictionaryPipe;
static std::wstring activeEndpoint;

// Each querying thread owns its connection. Workers use a separate channel.
struct Channel {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::wstring name;
    bool denied = false;
    bool disconnected = false;
    void close() {
        if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
        pipe = INVALID_HANDLE_VALUE;
    }
    ~Channel() { close(); }
    bool open(const std::wstring& endpoint, DWORD waitMs = 40) {
        denied = false;
        disconnected = false;
        if (pipe != INVALID_HANDLE_VALUE && name == endpoint) return true;
        close();
        if (endpoint.empty()) return false;
        name = endpoint;
        auto acquire = [&] { return CreateFileW(name.c_str(), FILE_READ_DATA | FILE_WRITE_DATA,
            0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr); };
        auto until = GetTickCount64() + waitMs;
        for (;;) {
            pipe = acquire();
            if (pipe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) break;
            auto now = GetTickCount64();
            if (now >= until || !WaitNamedPipeW(name.c_str(), DWORD(until - now))) break;
        }
        ULONG pid;
        if (pipe == INVALID_HANDLE_VALUE) {
            denied = GetLastError() == ERROR_ACCESS_DENIED;
            return false;
        }
        if (GetNamedPipeServerProcessId(pipe, &pid)) {
            Handle server(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            auto expected = installedValue(L"ServicePath");
            if (server.value && sameLogin(server.value) &&
                (expected.empty() || isInstalledImage(server.value, expected))) return true;
        }
        denied = true;
        close();
        return false;
    }
    bool exchange(const std::wstring& endpoint, const std::string& request, std::string& response) {
        if (request.size() > maxRequest || !open(endpoint)) return false;
        auto deadline = GetTickCount64() + 180;
        if (writeFrame(pipe, request, deadline) && readFrame(pipe, response, maxReply, deadline)) return true;
        DWORD error = GetLastError();
        disconnected = error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA;
        close();
        return false;
    }
};
static thread_local Channel queries;
static Handle starting(nullptr);
static ULONGLONG startupDeadline = 0;
static bool launchInstalled() {
    auto exe = installedValue(L"ServicePath");
    auto data = installedValue(L"DataDir");
    std::error_code ec;
    if (exe.empty() || data.empty() || !std::filesystem::equivalent(std::filesystem::path(data),
        std::filesystem::u8path(get_pinyin_data_dir()), ec)) return false;
    HANDLE raw;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return false;
    Handle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD bytes, container = 0;
    if (!GetTokenInformation(raw, TokenElevation, &elevation, sizeof(elevation), &bytes) ||
        elevation.TokenIsElevated || !GetTokenInformation(raw, TokenIsAppContainer, &container,
        sizeof(container), &bytes) || container) return false;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION process{};
    std::wstring command = L"\"" + exe + L"\" --installed";
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &process)) return false;
    if (starting.value) CloseHandle(starting.value);
    starting.value = process.hProcess;
    CloseHandle(process.hThread);
    startupDeadline = GetTickCount64() + 5000;
    return true;
}
bool available() {
    if (activeEndpoint.empty() || queries.denied) return false;
    if (WaitNamedPipeW(activeEndpoint.c_str(), 1)) return true;
    if (GetLastError() == ERROR_SEM_TIMEOUT) return true;
    return starting.value && GetTickCount64() < startupDeadline &&
        WaitForSingleObject(starting.value, 0) == WAIT_TIMEOUT;
}
bool connect() {
    activeEndpoint = endpoint();
    if (activeEndpoint.empty()) return false;
    std::string reply;
    if (queries.exchange(activeEndpoint, "hello 2", reply)) return reply == "version 2";
    return !queries.denied && (available() || launchInstalled());
}
void disconnect() { queries.close(); }
QueryResult query(const std::string& buffer, size_t cursor, size_t page, size_t size,
           std::string& display, Pages& pages) {
    std::ostringstream request;
    request << "query " << cursor << ' ' << page << ' ' << size << ' ' << buffer;
    std::string reply;
    const auto message = request.str();
    if (!queries.exchange(activeEndpoint, message, reply) &&
        !(queries.disconnected && queries.exchange(activeEndpoint, message, reply)))
        return available() ? QueryResult::Busy : QueryResult::Unavailable;
    if (reply == "loading") return QueryResult::Busy;
    std::istringstream in(reply);
    std::string status, csv, word;
    if (!(in >> status >> std::quoted(display)) || status != "result" || !size) return QueryResult::Unavailable;
    Pages result;
    long long timestamp;
    int count;
    while (in >> std::quoted(csv)) {
        if (!(in >> std::quoted(word) >> timestamp >> count)) return QueryResult::Unavailable;
        if (result.empty() || result.back().size() == size) result.emplace_back();
        result.back().emplace_back(split_csv(csv), word, timestamp, count);
    }
    pages.swap(result);
    return QueryResult::Ready;
}
struct PendingEdit {
    std::wstring endpoint;
    std::string message;
};
static std::deque<PendingEdit> edits;
static std::mutex editMutex;
static std::condition_variable drained;
static bool running = false;

static void CALLBACK sendEdits(PTP_CALLBACK_INSTANCE instance, void* module) {
    FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
    Channel channel;
    std::unique_lock<std::mutex> lock(editMutex);
    while (!edits.empty()) {
        PendingEdit edit = std::move(edits.front());
        edits.pop_front();
        lock.unlock();
        std::string reply;
        // Never resend a mutation after an ambiguous transport failure.
        if (!channel.open(edit.endpoint, 2000) ||
            !channel.exchange(edit.endpoint, edit.message, reply) || reply != "ok")
            write_log("Dictionary service edit was not confirmed", LOG_WARN);
        lock.lock();
    }
    running = false;
    drained.notify_all();
}
bool enqueueEdit(const CandidateItem& item, bool remove) {
    PendingEdit edit{activeEndpoint, std::string(remove ? "delete " : "learn ") + item.toString()};
    std::lock_guard<std::mutex> lock(editMutex);
    if (edits.size() >= 256 || edit.message.size() > maxRequest) return false;
    edits.push_back(std::move(edit));
    if (running) return true;
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           reinterpret_cast<LPCWSTR>(&sendEdits), &module)) {
        running = TrySubmitThreadpoolCallback(sendEdits, module, nullptr) != FALSE;
        if (!running) FreeLibrary(module);
    }
    if (!running) edits.pop_back();
    return running;
}
bool waitForEdits() {
    std::unique_lock<std::mutex> lock(editMutex);
    return drained.wait_for(lock, std::chrono::milliseconds(250), [] { return !running; });
}
}
