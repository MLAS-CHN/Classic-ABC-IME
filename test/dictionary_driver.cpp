// Test driver for test_dictionary.py. Build against src/, not the test/core copy.
#include "pinyin_file_io.h"
#include "pinyin_composition.h"
#include "util.h"
#include "win/proto_core.h"
#include "win/dictionary_client.h"
#include "win/proto_engine.h"
#include <atomic>
#include <iostream>
#include <thread>

// Exercise the production host lifecycle without sending text to the desktop.
static std::wstring committed;
void ClassicABC::CommitText(const wchar_t* text, size_t length) { committed.assign(text, length); }

int main(int argc, char** argv) {
    // Model an uninstalled client without reading the machine's installed
    // service path. The private view is read-only and ends with this process.
    HKEY testRoot;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_READ, &testRoot) != ERROR_SUCCESS ||
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, testRoot) != ERROR_SUCCESS) return 18;
    set_log_file_enabled(false);
    if (!set_pinyin_data_dir("data")) return 1;
    bool background = argc == 2 && std::string(argv[1]) == "--background";
    ClassicABC::Engine::Init();
    if (!background) ClassicABC::Engine::SetActive(true);
    wait_dict_cache_ready();
    if (is_dict_cache_ready() == background) return 2;
    std::cout << "ready" << std::endl;
    std::string cmd;
    while (std::cin >> cmd) {
        int line;
        if (cmd == "focus" || cmd == "blur") {
            ClassicABC::Engine::SetActive(cmd == "focus");
        } else if (cmd == "queueEdits") {
            for (int i = 0; i < 8; ++i)
                if (!DictionaryService::enqueueEdit(CandidateItem({"a"}, "A", 0, 1), false)) return 16;
        } else if (cmd == "expectDrainTimeout") {
            if (DictionaryService::waitForEdits()) return 17;
        } else if (cmd == "drain") {
            if (!DictionaryService::waitForEdits()) return 15;
        } else if (cmd == "loaded") {
            wait_dict_cache_ready();
            if (!is_dict_cache_ready()) return 6;
        } else if (cmd == "empty") {
            auto dictionary = lock_pinyin_data();
            if (is_dict_cache_ready() || !g_user_dict_lines.empty()) return 7;
        } else if (cmd == "type") {
            std::string keys;
            std::cin >> keys;
            for (char key : keys)
                if (!ClassicABC::Engine::ProcessKey(key)) return 8;
        } else if (cmd == "space") {
            std::string expected;
            std::cin >> expected;
            committed.clear();
            if (!ClassicABC::Engine::ProcessKey(VK_SPACE) ||
                committed != std::wstring(expected.begin(), expected.end())) return 13;
        } else if (cmd == "pick" || cmd == "erase") {
            std::string expected;
            size_t index;
            std::cin >> index >> expected;
            if (ClassicABC::Engine::GetCandidateText(index) != std::wstring(expected.begin(), expected.end())) return 9;
            if (cmd == "erase") ClassicABC::Engine::ProcessKey(VK_DELETE);
            auto result = ClassicABC::Engine::PickCandidateByIndex(index);
            if (result != (cmd == "erase" ? "" : expected)) return 10;
        } else if (cmd == "choose") {
            std::string text;
            std::cin >> text;
            std::wstring expected(text.begin(), text.end());
            size_t index = 0;
            while (index < ClassicABC::Engine::GetCandidateCount() &&
                   ClassicABC::Engine::GetCandidateText(index) != expected) ++index;
            if (ClassicABC::Engine::PickCandidateByIndex(index) != text) return 12;
        } else if (cmd == "next") {
            ClassicABC::Engine::GoNextPage();
            if (ClassicABC::Engine::GetCandidatePage() != 1) return 11;
        } else if (cmd == "awaitCandidates") {
            auto deadline = GetTickCount64() + 4000;
            while (ClassicABC::Engine::QueryPending() && GetTickCount64() < deadline) {
                Sleep(100);
                ClassicABC::Engine::RebuildCandidates();
            }
            if (!ClassicABC::Engine::GetCandidateCount()) return 14;
        } else if (cmd == "refresh") {
            ClassicABC::Engine::RebuildCandidates();
        } else if (cmd == "startsave") {
            flush_dirty_dicts();
        } else if (cmd == "word" || cmd == "char") {
            std::cin >> line;
            update_timestamp_by_line(cmd == "word" ? DictTargetFile::UserDict : DictTargetFile::CharFreq, line);
        } else if (cmd == "insert") {
            write_and_update_index(get_user_dict_file_path(), "c,c CC 1 1", g_user_dict_lines, g_user_dict_index);
        } else if (cmd == "delete") {
            std::cin >> line;
            if (!delete_user_dict_line(line)) return 3;
        } else if (cmd == "stress") {
            std::atomic<bool> stop{false};
            std::thread input([&] {
                while (!stop) {
                    std::vector<std::vector<CandidateItem>> pages;
                    buildComposingDisplayText("aa", 2, 0, 10, &pages);
                }
            });
            for (int i = 0; i < 100; ++i) {
                release_dict_memory_async();
                if (i % 2 == 0) wait_dict_cache_ready();
                init_pinyin_data_async();
                if (i % 3 == 0) wait_dict_cache_ready();
            }
            wait_dict_cache_ready();
            stop = true;
            input.join();
            if (!is_dict_cache_ready()) return 4;
            std::vector<std::vector<CandidateItem>> pages;
            buildComposingDisplayText("a", 1, 0, 10, &pages);
            if (pages.empty() || pages.front().empty() || pages.front().front().getText() != "A") return 4;
        } else if (cmd == "close") {
            if (!DictionaryService::waitForEdits()) return 15;
            ClassicABC::Engine::SetActive(false);
            wait_pending_persists();
            return 0;
        } else if (cmd == "flush") {
            wait_pending_persists();
        } else {
            return 5;
        }
        std::cout << "ok" << std::endl;
    }
    return 0;
}
