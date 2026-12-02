#include "dictionary_pipe.h"
#include "../pinyin_composition.h"
#include "../pinyin_file_io.h"
#include "../util.h"
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>
#include <sddl.h>

using namespace DictionaryPipe;

static std::string dispatch(const std::string& request) {
    if (request == "hello 2") return "version 2";
    std::istringstream in(request);
    std::string op;
    in >> op;
    if (op == "query") {
        if (!is_dict_cache_ready()) return "loading";
        unsigned cursor, page, size;
        std::string buffer;
        if (!(in >> cursor >> page >> size >> buffer) || !size || size > 10 ||
            buffer.size() > 256 || cursor > buffer.size() ||
            buffer.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ'") != std::string::npos) return "error";
        std::vector<std::vector<CandidateItem>> pages;
        auto display = buildComposingDisplayText(buffer, cursor, page, size, &pages);
        std::ostringstream out;
        out << "result " << std::quoted(display);
        for (const auto& group : pages) {
            for (const auto& item : group) {
                out << '\n' << std::quoted(join_csv(item.getPinyinParts())) << ' ' << std::quoted(item.getText())
                    << ' ' << item.getTimestamp() << ' ' << item.getCount();
                if (out.tellp() > std::streamoff(maxReply)) return "error";
            }
        }
        return out.str();
    }
    std::string csv, word, extra;
    long long timestamp;
    int count;
    if ((op != "learn" && op != "delete") || !(in >> csv >> word >> timestamp >> count) ||
        (in >> extra) || count < 0 || csv.find_first_of("\r\n\t") != std::string::npos) return "error";
    if (!is_dict_cache_ready()) return "loading";
    apply_candidate_edit(CandidateItem(split_csv(csv), word, timestamp, count), op == "delete");
    return "ok";
}

static void serve(HANDLE pipe, HANDLE stop) {
    Handle connected(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!connected.value) return;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        OVERLAPPED io{};
        io.hEvent = connected.value;
        ResetEvent(io.hEvent);
        if (!ConnectNamedPipe(pipe, &io)) {
            DWORD error = GetLastError();
            if (error == ERROR_IO_PENDING) {
                HANDLE events[] = {stop, connected.value};
                DWORD done;
                if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
                    CancelIoEx(pipe, &io);
                    GetOverlappedResult(pipe, &io, &done, TRUE);
                    break;
                }
                if (!GetOverlappedResult(pipe, &io, &done, FALSE)) {
                    DisconnectNamedPipe(pipe);
                    continue;
                }
            } else if (error != ERROR_PIPE_CONNECTED) {
                DisconnectNamedPipe(pipe);
                continue;
            }
        }
        ULONG pid;
        if (GetNamedPipeClientProcessId(pipe, &pid)) {
            Handle peer(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            if (peer.value && sameLogin(peer.value)) {
                std::string request;
                while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT &&
                       readFrame(pipe, request, maxRequest, GetTickCount64() + 1500)) {
                    if (!writeFrame(pipe, dispatch(request), GetTickCount64() + 500)) break;
                }
            }
        }
        DisconnectNamedPipe(pipe);
    }
}
static HANDLE createEndpoint(const std::wstring& name, bool first) {
    HANDLE raw;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return INVALID_HANDLE_VALUE;
    Handle token(raw);
    DWORD bytes = 0;
    GetTokenInformation(raw, TokenUser, nullptr, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    if (!GetTokenInformation(raw, TokenUser, storage.data(), bytes, &bytes)) return INVALID_HANDLE_VALUE;
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid, &sid))
        return INVALID_HANDLE_VALUE;
    std::wstring acl = std::wstring(L"D:P(A;;GA;;;") + sid + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES security{sizeof(security), sd, FALSE};
    HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
        (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0), PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES, 65536, 16384, 40, &security);
    LocalFree(sd);
    return pipe;
}
int wmain(int argc, wchar_t** argv) {
    set_log_file_enabled(false);
    if (argc != 2) return 1;
    bool installed = std::wstring(argv[1]) == L"--installed";
    auto path = installed ? installedValue(L"DataDir") : std::wstring(argv[1]);
    if (path.empty() || !set_pinyin_data_dir(std::filesystem::path(path).u8string())) {
        std::cerr << "Usage: ClassicABCDict <existing dictionary directory> or --installed\n";
        return 1;
    }
    if (installed) FreeConsole();
    auto name = endpoint();
    if (name.empty()) return 2;
    Handle pipe(createEndpoint(name, true));
    Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (pipe.value == INVALID_HANDLE_VALUE || !stop.value) {
        std::cerr << "Cannot open dictionary endpoint (already running or access denied).\n";
        return 2;
    }
    init_pinyin_data_async();
    std::vector<std::thread> workers;
    workers.emplace_back(serve, pipe.value, stop.value);
    for (int i = 1; i < 12; ++i) {
        HANDLE next = createEndpoint(name, false);
        if (next == INVALID_HANDLE_VALUE) break;
        workers.emplace_back([next, &stop] {
            Handle owner(next);
            serve(next, stop.value);
        });
    }
    wait_dict_cache_ready();
    if (!is_dict_cache_ready()) {
        SetEvent(stop.value);
        for (auto& worker : workers) worker.join();
        return 3;
    }
    if (!installed) std::wcout << L"Ready. Press Enter to save and exit. " << name << std::endl;
    std::string line;
    if (installed) {
        while (isInstalledImage(GetCurrentProcess(), installedValue(L"ServicePath")) &&
               installedValue(L"DataDir") == path) Sleep(500);
    } else {
        std::getline(std::cin, line);
    }
    SetEvent(stop.value);
    for (auto& worker : workers) worker.join();
    wait_pending_persists();
    return 0;
}
