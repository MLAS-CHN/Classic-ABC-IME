#include "pinyin_file_io.h"
#include "candidate_item.h"
#include "util.h"
#include <fstream>
#include <algorithm>
#include <iostream>
#include <sstream>
#include <cstdlib>
#include <filesystem>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <chrono>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <map>
#include <memory>
#include <limits>
#include <utility>
#include <cstring>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

static long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static std::mutex g_dir_mutex;
static std::string g_data_dir = "";

static std::string join_path(const std::string& dir, const std::string& file) {
    if (dir.empty()) return file;
#ifdef _WIN32
    if (dir.back() == '\\' || dir.back() == '/') return dir + file;
    return dir + "\\" + file;
#else
    if (dir.back() == '/') return dir + file;
    return dir + "/" + file;
#endif
}

static bool file_exists(const std::string& file_path) {
    std::ifstream f(std::filesystem::u8path(file_path));
    return f.is_open();
}

static bool data_dir_valid(const std::string& dir) {
    return file_exists(join_path(dir, "pinyin_map.txt")) &&
           file_exists(join_path(dir, "user_dict.txt")) &&
           file_exists(join_path(dir, "char_freq.txt"));
}

static std::string resolve_default_data_dir() {
    std::vector<std::string> candidates;

#ifdef _WIN32
    const char* appdata = getenv("APPDATA");
    if (appdata && *appdata)
        candidates.push_back(std::string(appdata) + "\\lite-tty-ime\\data");
    const char* localappdata = getenv("LOCALAPPDATA");
    if (localappdata && *localappdata)
        candidates.push_back(std::string(localappdata) + "\\lite-tty-ime\\data");
    const char* userprofile = getenv("USERPROFILE");
    if (userprofile && *userprofile)
        candidates.push_back(std::string(userprofile) + "\\.lite-tty-ime\\data");
#else
    candidates.push_back("/usr/share/lite-tty-ime/data");
    const char* home = getenv("HOME");
    if (home && *home) candidates.push_back(std::string(home) + "/.lite-tty-ime/data");
#endif

    candidates.push_back("data");

    for (const auto& dir : candidates) {
        if (data_dir_valid(dir)) return dir;
    }
    return "data";
}

static void ensure_data_dir_resolved() {
    if (!g_data_dir.empty()) return;
    g_data_dir = resolve_default_data_dir();
}

bool set_pinyin_data_dir(const std::string& dir) {
    if (dir.empty()) return false;
    if (!data_dir_valid(dir)) return false;
    std::lock_guard<std::mutex> lock(g_dir_mutex);
    g_data_dir = dir;
    return true;
}

std::string get_pinyin_data_dir() {
    std::lock_guard<std::mutex> lock(g_dir_mutex);
    ensure_data_dir_resolved();
    return g_data_dir;
}

std::string get_pinyin_map_file_path() { return join_path(get_pinyin_data_dir(), "pinyin_map.txt"); }
std::string get_user_dict_file_path() { return join_path(get_pinyin_data_dir(), "user_dict.txt"); }
std::string get_char_freq_file_path() { return join_path(get_pinyin_data_dir(), "char_freq.txt"); }

static void build_index_from_lines(const std::vector<std::string>& lines,
                                   std::vector<PinyinIndexItem>& index) {
    index.clear();
    if (lines.empty()) return;

    int current_line_num = 1;
    char current_char = '\0';
    int start_line = -1;

    for (const auto& line : lines) {
        if (line.empty()) {
            ++current_line_num;
            continue;
        }

        char first_char = line[0];
        if (first_char != current_char) {
            if (current_char != '\0') {
                index.push_back({(int)current_char, start_line, current_line_num - 1});
            }
            current_char = first_char;
            start_line = current_line_num;
        }
        ++current_line_num;
    }

    if (current_char != '\0') {
        index.push_back({(int)current_char, start_line, current_line_num - 1});
    }
}

// Edits refer to a word, never to a line number in another process's snapshot.
struct DictionaryEdit {
    std::string key;
    std::string line;  // empty for deletion
};
using EditBatch = std::map<std::string, std::vector<DictionaryEdit>>;
static void queue_edit(const std::string& path, const std::string& line, bool erase = false);

static std::recursive_mutex g_lines_mutex;
static std::atomic<uint64_t> g_generation{0};
std::unique_lock<std::recursive_mutex> lock_pinyin_data() {
    return std::unique_lock<std::recursive_mutex>(g_lines_mutex);
}

static bool read_lines(const std::string& path, std::vector<std::string>& lines, uint64_t gen) {
    std::ifstream file(std::filesystem::u8path(path));
    if (!file) return false;
    std::string line;
    while (std::getline(file, line)) {
        if ((lines.size() % 4096) == 0 && gen != g_generation) return false;
        if (!line.empty()) lines.push_back(line);
    }
    return file.eof() && !file.bad();
}

struct WordStats {
    long long timestamp = 0;
    int count = 1;
};
static WordStats read_stats(const std::string& line) {
    std::istringstream input(line);
    std::string pinyin, word;
    WordStats stats;
    input >> pinyin >> word;
    if (!(input >> stats.timestamp)) stats.timestamp = 0;
    if (!(input >> stats.count)) stats.count = 1;
    return stats;
}

static int increment_count(int count) {
    return count < (std::numeric_limits<int>::max)() ? count + 1 : count;
}

static bool matches_word(const std::string& row, const std::string& key) {
    return row.compare(0, key.size(), key) == 0 && (row.size() == key.size() || row[key.size()] == ' ');
}

static std::string updated_row(const std::string& row, const DictionaryEdit& edit) {
    if (row.empty() || edit.line.empty()) return edit.line;
    auto current = read_stats(row);
    auto update = read_stats(edit.line);
    return edit.key + " " + std::to_string(std::max(current.timestamp, update.timestamp)) +
           " " + std::to_string(increment_count(current.count));
}

// Used only to overlay edits which could not be saved onto a newly loaded cache.
static void apply_edits(std::vector<std::string>& lines, const std::vector<DictionaryEdit>& edits) {
    for (const auto& edit : edits) {
        auto it = std::lower_bound(lines.begin(), lines.end(), edit.key);
        if (it != lines.end() && matches_word(*it, edit.key)) {
            if (edit.line.empty()) lines.erase(it);
            else *it = updated_row(*it, edit);
        } else if (!edit.line.empty()) {
            lines.insert(it, edit.line);
        }
    }
}

// The base files can be installed read-only. Keep one compact override per
// touched key. A bare key is a tombstone. Use the directory identity so that
// host bitness, aliases and current directories do not fork learning histories.
static std::filesystem::path learned_file(const std::string& base) {
    auto file = std::filesystem::u8path(base);
    auto parent = std::filesystem::absolute(file).parent_path();
    HANDLE dir = CreateFileW(parent.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE |
        FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    BY_HANDLE_FILE_INFORMATION id{};
    if (dir == INVALID_HANDLE_VALUE) throw std::runtime_error("dictionary directory unavailable");
    BOOL ok = GetFileInformationByHandle(dir, &id);
    CloseHandle(dir);
    DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    std::wstring root(size, L'\0');
    DWORD length = size ? GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), size) : 0;
    if (!ok || !length || length >= size) throw std::runtime_error("learning directory unavailable");
    root.resize(length);
    std::ostringstream key;
    key << std::hex << id.dwVolumeSerialNumber << '-' << id.nFileIndexHigh << '-' << id.nFileIndexLow;
    return std::filesystem::path(root) / L"ClassicABC" / L"learning" / key.str() / file.filename();
}
using Overrides = std::map<std::string, std::string>;
static bool read_overrides(const std::filesystem::path& path, Overrides& rows) {
    std::ifstream in(path);
    if (!in) return !std::filesystem::exists(path);
    std::string row;
    while (std::getline(in, row)) {
        auto first = row.find(' ');
        if (first == std::string::npos || first == 0 || first + 1 == row.size()) return false;
        auto end = row.find(' ', first + 1);
        rows[row.substr(0, end)] = end == std::string::npos ? std::string{} : row;
    }
    return in.eof() && !in.bad();
}
static bool overlay_learned(const std::string& base, std::vector<std::string>& rows, uint64_t* layout = nullptr) {
    Overrides learned;
    try {
        auto path = learned_file(base);
        std::error_code ignored;
        std::filesystem::create_directories(path.parent_path(), ignored);
        if (!read_overrides(path, learned)) throw std::runtime_error("invalid learning file");
    } catch (const std::exception& e) {
        write_log(std::string("FileIO: using base dictionary: ") + e.what(), LOG_WARN);
        return false;
    }
    std::vector<std::string> additions;
    std::vector<size_t> removals;
    for (auto& entry : learned) {
        auto it = std::lower_bound(rows.begin(), rows.end(), entry.first);
        bool exists = it != rows.end() && matches_word(*it, entry.first);
        bool removed = entry.second.empty();
        if (exists && !removed) {
            *it = std::move(entry.second);
            continue;
        }
        if (!exists && removed) continue;
        if (removed) removals.push_back(size_t(it - rows.begin()));
        else additions.push_back(std::move(entry.second));
        // Only changes to row membership invalidate the mapped syllable offsets.
        if (layout) {
            for (unsigned char ch : entry.first) *layout = (*layout ^ ch) * 1099511628211ULL;
            *layout = (*layout ^ (removed ? 0u : 1u)) * 1099511628211ULL;
        }
    }
    if (additions.empty() && removals.empty()) return true;
    for (auto index : removals) rows[index].clear();
    rows.erase(std::remove(rows.begin(), rows.end(), std::string{}), rows.end());
    auto original = rows.size();
    rows.insert(rows.end(), std::make_move_iterator(additions.begin()), std::make_move_iterator(additions.end()));
    std::inplace_merge(rows.begin(), rows.begin() + original, rows.end());
    return true;
}
static bool merge_edits_on_disk(const std::string& base, const std::vector<DictionaryEdit>& edits) {
    auto target = learned_file(base);
    std::filesystem::create_directories(target.parent_path());
    auto path = target.u8string();
    // Lock a stable sidecar: replacing the dictionary changes its file identity.
    auto lock_path = std::filesystem::u8path(path + ".lock");
    HANDLE handle = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    struct CloseFile { HANDLE handle; ~CloseFile() { CloseHandle(handle); } } close{handle};
    OVERLAPPED region{};
    if (!LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &region)) return false;

    Overrides rows;
    if (!read_overrides(target, rows)) return false;
    for (const auto& edit : edits) {
        auto& value = rows[edit.key];
        value = updated_row(value, edit);
    }
    auto tmp = std::filesystem::u8path(path + ".merge.tmp");
    std::ofstream output(tmp, std::ios::trunc);
    if (!output) return false;
    for (const auto& entry : rows) output << (entry.second.empty() ? entry.first : entry.second) << '\n';
    output.close();
    bool complete = bool(output);
    std::error_code ec;
    if (complete) {
        // A concurrent reader can temporarily deny FILE_SHARE_DELETE. Reuse the
        // completed temporary file while still holding the interprocess lock.
        for (int attempt = 0; ; ++attempt) {
            std::filesystem::rename(tmp, target, ec);
            if (!ec) return true;
            if (attempt == 4 || (ec.value() != ERROR_SHARING_VIOLATION &&
                                 ec.value() != ERROR_LOCK_VIOLATION)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(25 << attempt));
        }
    }
    if (std::filesystem::is_regular_file(tmp, ec)) std::filesystem::remove(tmp, ec);
    return false;
}

// ---- 词库 parts 硬盘缓存（mmap）----
// 二进制格式：
//   [u32 magic=0x50415944][u32 line_count]
//   [u64 user_dict mtime][u64 user_dict size]
//   [offset 表: line_count × u32]      每行数据区起始偏移
//   [数据区: 逐行]  u8 seg_count, 每段: u8 seg_len + seg_len 字节
//
// 头里带词库文件的 mtime+size 指纹：行数相同不代表内容相同（外部修改、
// 恢复备份等），仅校验行数会复用陈旧 cache，导致拼音段与文本按行错位
// （表现为输入 dyx 匹配出超长词）。指纹一致才允许复用。
static const uint32_t kPartsMagic = 0x50415944;  // "PYAD"

// The mapping and dictionary rows share g_lines_mutex.
static HANDLE g_parts_file = INVALID_HANDLE_VALUE;
static HANDLE g_parts_mapping = nullptr;
static const uint8_t* g_parts_base = nullptr;
static uint32_t g_parts_line_count = 0;

static std::string get_parts_cache_path() {
    return (learned_file(get_user_dict_file_path()).parent_path() / "cache" / "user_dict_parts.bin").u8string();
}

// 词库文件指纹：修改时间 + 文件大小（64 位）。失败返回 false。
static bool user_dict_file_fingerprint(uint64_t& mtime, uint64_t& size) {
    std::error_code ec;
    auto path = std::filesystem::u8path(get_user_dict_file_path());
    auto ft = std::filesystem::last_write_time(path, ec);
    if (ec) return false;
    uint64_t sz = (uint64_t)std::filesystem::file_size(path, ec);
    if (ec) return false;
    mtime = (uint64_t)ft.time_since_epoch().count();
    size = sz;
    return true;
}

// 逐段遍历拼音 CSV（如 "a,bc,d" → 依次回调 "a","bc","d"）。
template <typename F>
static void for_each_segment(const std::string& pinyin_csv, F&& fn) {
    size_t pos = 0;
    while (pos <= pinyin_csv.size()) {
        size_t next = pinyin_csv.find(',', pos);
        size_t end = (next == std::string::npos) ? pinyin_csv.size() : next;
        size_t len = end - pos;
        if (len > 0) fn(pinyin_csv.data() + pos, len);
        if (next == std::string::npos) break;
        pos = next + 1;
    }
}

// 删除历史遗留的 parts 临时文件。重建/重命名失败或进程崩溃都会留下
// ~40MB 的 tmp；只清理 1 小时前的，避免误删其他进程正在写的新文件。
static void cleanup_stale_parts_tmp_files(const std::string& cache_dir) {
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::u8path(cache_dir), ec);
    std::filesystem::directory_iterator end;
    auto now = std::filesystem::file_time_type::clock::now();
    int removed = 0;
    while (!ec && it != end) {
        const auto& entry = *it;
        std::error_code fec;
        if (entry.is_regular_file(fec)) {
            std::string name = entry.path().filename().u8string();
            if (name.rfind("user_dict_parts.bin.tmp", 0) == 0) {
                auto mt = entry.last_write_time(fec);
                if (!fec && now - mt >= std::chrono::hours(1)) {
                    std::error_code rec;
                    if (std::filesystem::remove(entry.path(), rec)) ++removed;
                }
            }
        }
        it.increment(ec);
    }
    if (removed > 0) {
        write_log("FileIO: removed " + std::to_string(removed) + " stale parts cache tmp files", LOG_INFO);
    }
}

// 词库变化时基于加载快照生成 parts cache 文件。
// 基于调用方提供的 lines（局部快照），避免与主线程的释放竞争。
// 临时文件用唯一名，允许并发生成（内容相同，后完成的原子替换先完成的）。
static std::atomic<uint64_t> g_parts_tmp_seq{0};
static void generate_parts_cache_file(const std::vector<std::string>& lines, uint64_t src_mtime,
                                      uint64_t src_size, uint64_t gen) {
    std::string path = get_parts_cache_path();
    std::string cache_dir = std::filesystem::u8path(path).parent_path().u8string();
    std::error_code mkdir_error;
    std::filesystem::create_directories(std::filesystem::u8path(cache_dir), mkdir_error);
    if (mkdir_error) return;
    cleanup_stale_parts_tmp_files(cache_dir);

    // 每行数据字节数 = 段数(1) + Σ(长度(1) + 内容)。
    auto row_bytes = [](const std::string& line) {
        std::string py = get_pinyin_from_line(line);
        uint64_t size = 1;  // 段数
        for_each_segment(py, [&size](const char* s, size_t n) { size += 1 + n; });
        return size;
    };
    uint64_t header_size = 8 + 8 + 8 + (uint64_t)lines.size() * 4;

    // 写入临时文件。文件名带 PID：多个宿主进程各自加载本 DLL，
    // 仅用进程内序号会跨进程撞名、互相覆盖。
#ifdef _WIN32
    unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    auto tmp = std::filesystem::u8path(path + ".tmp." + std::to_string(pid) + "." + std::to_string(++g_parts_tmp_seq));
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return;

        uint32_t magic = kPartsMagic;
        uint32_t count = (uint32_t)lines.size();
        f.write((const char*)&magic, 4);
        f.write((const char*)&count, 4);
        f.write((const char*)&src_mtime, 8);
        f.write((const char*)&src_size, 8);

        // 先写完整 offset 表（占位），再写数据区。
        uint32_t cur_offset = (uint32_t)header_size;
        for (uint32_t i = 0; i < count; ++i) {
            if (i % 4096 == 0 && gen != g_generation) break;
            f.write((const char*)&cur_offset, 4);
            cur_offset += (uint32_t)row_bytes(lines[i]);
        }

        // 写数据区。
        for (uint32_t i = 0; i < count; ++i) {
            if (i % 4096 == 0 && gen != g_generation) break;
            const std::string& line = lines[i];
            std::string py = get_pinyin_from_line(line);
            uint8_t seg_count = 0;
            for_each_segment(py, [&seg_count](const char*, size_t) { ++seg_count; });
            f.write((const char*)&seg_count, 1);
            for_each_segment(py, [&f](const char* s, size_t n) {
                uint8_t slen = (uint8_t)n;
                f.write((const char*)&slen, 1);
                f.write(s, (std::streamsize)n);
            });
        }
        f.close();
        if (!f || gen != g_generation) {
            std::error_code ignored;
            std::filesystem::remove(tmp, ignored);
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, std::filesystem::u8path(path), ec);
    if (ec) {
        // 目标文件可能仍被旧版 DLL 映射（打开时未加 FILE_SHARE_DELETE）。
        // 失败时删除 tmp：以前忽略错误会为每次重建留下一个 40MB 文件。
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        write_log("FileIO: parts cache rename " + tmp.u8string() + " -> " + path + " failed: " + ec.message() +
                      (rm_ec ? ", tmp cleanup failed: " + rm_ec.message() : ", tmp removed") +
                      "; keeping existing cache",
                  LOG_WARN);
    }
}

// unmap 并关闭句柄（不删文件）。
static void unmap_parts_cache() {
    if (g_parts_base) {
        UnmapViewOfFile((LPVOID)g_parts_base);
        g_parts_base = nullptr;
    }
    if (g_parts_mapping) {
        CloseHandle(g_parts_mapping);
        g_parts_mapping = nullptr;
    }
    if (g_parts_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_parts_file);
        g_parts_file = INVALID_HANDLE_VALUE;
    }
    g_parts_line_count = 0;
}

// mmap 映射 parts cache 文件；返回是否成功。
// expect_count 来自调用方快照（async 线程传局部，同步路径传全局行数）。
static bool map_parts_cache(uint32_t expect_count, uint64_t mtime, uint64_t bytes) {
    std::string path = get_parts_cache_path();
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (n <= 0) return false;
    std::wstring wpath((size_t)(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], n);

    // FILE_SHARE_DELETE：允许其他进程在重建 cache 时 rename 替换本文件。
    // 缺了它，只要任一宿主进程仍映射着旧 cache，替换就会失败并残留 tmp。
    g_parts_file = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_parts_file == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size;
    if (!GetFileSizeEx(g_parts_file, &size) || size.QuadPart <= 0) {
        CloseHandle(g_parts_file);
        g_parts_file = INVALID_HANDLE_VALUE;
        return false;
    }

    g_parts_mapping = CreateFileMappingW(g_parts_file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!g_parts_mapping) {
        CloseHandle(g_parts_file);
        g_parts_file = INVALID_HANDLE_VALUE;
        return false;
    }

    g_parts_base = (const uint8_t*)MapViewOfFile(g_parts_mapping, FILE_MAP_READ, 0, 0, 0);
    if (!g_parts_base) {
        CloseHandle(g_parts_mapping);
        CloseHandle(g_parts_file);
        g_parts_mapping = nullptr;
        g_parts_file = INVALID_HANDLE_VALUE;
        return false;
    }

    // 校验头。
    if (size.QuadPart >= 24 + 4LL * expect_count) {
        uint32_t magic = *(const uint32_t*)g_parts_base;
        g_parts_line_count = *(const uint32_t*)(g_parts_base + 4);
        if (magic != kPartsMagic || g_parts_line_count != expect_count ||
            std::memcmp(g_parts_base + 8, &mtime, sizeof(mtime)) != 0 ||
            std::memcmp(g_parts_base + 16, &bytes, sizeof(bytes)) != 0) {
            unmap_parts_cache();
            return false;
        }
        return true;
    }
    unmap_parts_cache();
    return false;
}

// Do the expensive disk work off the input thread. Publication validates the
// fingerprint again on the actual mapped handle in case another process replaced it.
static void prepare_parts_cache(const std::vector<std::string>& lines, uint64_t mtime, uint64_t bytes, uint64_t gen) {
    std::ifstream f(std::filesystem::u8path(get_parts_cache_path()), std::ios::binary);
    uint32_t magic = 0, count = 0;
    uint64_t cached_mtime = 0, cached_size = 0;
    if (f.read(reinterpret_cast<char*>(&magic), 4) && f.read(reinterpret_cast<char*>(&count), 4) &&
        f.read(reinterpret_cast<char*>(&cached_mtime), 8) && f.read(reinterpret_cast<char*>(&cached_size), 8) &&
        magic == kPartsMagic && count == lines.size() && cached_mtime == mtime && cached_size == bytes) return;
    f.close();
    generate_parts_cache_file(lines, mtime, bytes, gen);
}

const char* get_parts_cached_line(int line_index) {
    if (!g_parts_base || line_index < 0 || line_index >= (int)g_parts_line_count) return nullptr;
    const uint32_t* offsets = (const uint32_t*)(g_parts_base + 24);
    return (const char*)(g_parts_base + offsets[line_index]);
}

uint8_t get_parts_cached_seg_count(const char* p) {
    if (!p) return 0;
    return (uint8_t)*p;
}

const char* get_parts_cached_seg(const char* p, int seg_index, int& seg_len) {
    if (!p) { seg_len = 0; return nullptr; }
    uint8_t count = (uint8_t)*p;
    if (seg_index < 0 || seg_index >= (int)count) { seg_len = 0; return nullptr; }
    const uint8_t* cur = (const uint8_t*)p + 1;  // 跳过段数
    for (int i = 0; i < seg_index; ++i) {
        uint8_t len = *cur++;
        cur += len;
    }
    uint8_t len = *cur++;
    seg_len = (int)len;
    return (const char*)cur;
}

static void insert_line_keep_ascii_sorted(const std::string& file_path,
                                          const std::string& new_line,
                                          std::vector<std::string>& lines,
                                          std::vector<PinyinIndexItem>& index) {
    long long t0 = now_ms();
    if (new_line.empty()) return;
    auto dictionary = lock_pinyin_data();

    // Loaded dictionaries are sorted by their full record; keep the same
    // order on insertion so lookup by "pinyin word" continues to work.
    auto pos = std::lower_bound(lines.begin(), lines.end(), new_line);
    int line_number = static_cast<int>(pos - lines.begin()) + 1;
    lines.insert(pos, new_line);
    queue_edit(file_path, new_line);
    if (&lines == &g_user_dict_lines) unmap_parts_cache();
    build_index_from_lines(lines, index);
    if (&lines == &g_char_freq_lines) {
        std::istringstream input(new_line);
        std::string py, text;
        if (input >> py >> text) {
            auto stats = read_stats(new_line);
            for (auto& kv : g_char_freq_lookup)
                if (kv.second.line_number >= line_number) ++kv.second.line_number;
            g_char_freq_lookup[py + " " + text] = {line_number, stats.timestamp, stats.count};
        }
    }
    write_log("FileIO: insert " + file_path + " at line " + std::to_string(line_number) + " took " +
                  std::to_string(now_ms() - t0) + " ms",
              LOG_INFO);
}

// ---- async cache build ----
enum class CacheRequest { None, Load, Release };

static std::atomic<bool> g_cache_ready{false};
static std::atomic<DictReadyCallback> g_ready_cb{nullptr};
static std::mutex g_work_mutex;
static std::condition_variable g_work_changed;
static CacheRequest g_request = CacheRequest::None;
static bool g_want_loaded = false;
static bool g_running = false;
static unsigned g_pending_releases = 0;
static bool g_save_requested = false;
static bool g_flush_now = false;
static EditBatch g_edits;

struct DictionaryRows {
    std::vector<std::string> map, words, freq;
    std::vector<PinyinIndexItem> map_idx, word_idx, freq_idx;
    std::unordered_map<std::string, CharFreqLookupEntry> lookup;
};

struct RetiredDictionary {
    DictionaryRows rows;
    HMODULE module = nullptr;
};

static void CALLBACK free_retired_dictionary(PTP_CALLBACK_INSTANCE instance, void* context) {
    auto* retired = static_cast<RetiredDictionary*>(context);
    FreeLibraryWhenCallbackReturns(instance, retired->module);
    delete retired;
    std::lock_guard<std::mutex> work(g_work_mutex);
    --g_pending_releases;
    g_work_changed.notify_all();
}

// Swapping with an empty set releases memory on the worker after dropping the lock.
static bool publish_rows(DictionaryRows& rows, uint64_t gen, bool loaded,
                         bool use_parts = false, uint64_t mtime = 0, uint64_t bytes = 0) {
    auto dictionary = lock_pinyin_data();
    if (gen != g_generation) return false;
    unmap_parts_cache();
    if (use_parts) map_parts_cache(static_cast<uint32_t>(rows.words.size()), mtime, bytes);
    g_pinyin_map_lines.swap(rows.map);
    g_user_dict_lines.swap(rows.words);
    g_char_freq_lines.swap(rows.freq);
    g_pinyin_map_index.swap(rows.map_idx);
    g_user_dict_index.swap(rows.word_idx);
    g_char_freq_index.swap(rows.freq_idx);
    g_char_freq_lookup.swap(rows.lookup);
    g_cache_ready = loaded;
    return true;
}

static void update_cache(CacheRequest request, uint64_t gen, const EditBatch& unsaved) {
    if (request != CacheRequest::Load || gen != g_generation) return;
    {
        std::unique_lock<std::mutex> work(g_work_mutex);
        g_work_changed.wait(work, [gen] { return !g_pending_releases || gen != g_generation; });
    }
    if (gen != g_generation) return;
    DictionaryRows rows;
    auto words_path = get_user_dict_file_path();
    auto freq_path = get_char_freq_file_path();
    uint64_t mtime = 0, bytes = 0, end_mtime = 0, end_bytes = 0;
    bool use_parts = user_dict_file_fingerprint(mtime, bytes);
    if (!read_lines(get_pinyin_map_file_path(), rows.map, gen) || !read_lines(words_path, rows.words, gen) ||
        !read_lines(freq_path, rows.freq, gen)) {
        if (gen == g_generation) write_log("FileIO: could not read dictionaries", LOG_WARN);
        return;
    }
    if (gen != g_generation) return;
    use_parts = use_parts && user_dict_file_fingerprint(end_mtime, end_bytes) &&
                mtime == end_mtime && bytes == end_bytes;
    if (!std::is_sorted(rows.words.begin(), rows.words.end())) {
        std::stable_sort(rows.words.begin(), rows.words.end());
        use_parts = false;  // On-disk offsets refer to the original row order.
    }
    if (!overlay_learned(words_path, rows.words, &mtime)) use_parts = false;
    auto words = unsaved.find(words_path);
    if (words != unsaved.end()) {
        apply_edits(rows.words, words->second);
        use_parts = false;
    }
    // Early versions appended new characters after the last initial-letter block.
    if (!std::is_sorted(rows.freq.begin(), rows.freq.end())) std::stable_sort(rows.freq.begin(), rows.freq.end());
    overlay_learned(freq_path, rows.freq);
    auto freq = unsaved.find(freq_path);
    if (freq != unsaved.end()) apply_edits(rows.freq, freq->second);
    build_index_from_lines(rows.map, rows.map_idx);
    build_index_from_lines(rows.words, rows.word_idx);
    build_index_from_lines(rows.freq, rows.freq_idx);
    for (size_t i = 0; i < rows.freq.size(); ++i) {
        std::istringstream input(rows.freq[i]);
        std::string py, text;
        if (!(input >> py >> text)) continue;
        auto stats = read_stats(rows.freq[i]);
        rows.lookup[py + " " + text] = {static_cast<int>(i + 1), stats.timestamp, stats.count};
    }
    if (gen != g_generation) return;
    if (use_parts) prepare_parts_cache(rows.words, mtime, bytes, gen);
    if (publish_rows(rows, gen, true, use_parts, mtime, bytes)) {
        if (auto cb = g_ready_cb.load()) cb();
    }
}

static void CALLBACK run_dictionary_work(PTP_CALLBACK_INSTANCE instance, void* module) {
    FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
    std::unique_lock<std::mutex> work(g_work_mutex);
    while (g_request != CacheRequest::None || g_save_requested) {
        if (!g_flush_now && g_request == CacheRequest::None) {
            g_work_changed.wait_for(work, std::chrono::milliseconds(400), [] {
                return g_flush_now || g_request != CacheRequest::None;
            });
        }
        auto request = std::exchange(g_request, CacheRequest::None);
        uint64_t gen = g_generation;
        g_save_requested = false;
        g_flush_now = false;
        EditBatch edits;
        edits.swap(g_edits);
        work.unlock();

        // Remove each successful file before retrying: increments must be applied once.
        for (auto it = edits.begin(); it != edits.end();) {
            bool saved = false;
            try {
                saved = merge_edits_on_disk(it->first, it->second);
            } catch (const std::exception& e) {
                write_log(std::string("FileIO: save failed: ") + e.what(), LOG_WARN);
            }
            if (saved) {
                it = edits.erase(it);
            } else {
                write_log("FileIO: could not save " + it->first + ", retaining pending edits", LOG_WARN);
                ++it;
            }
        }
        try {
            update_cache(request, gen, edits);
        } catch (const std::exception& e) {
            write_log(std::string("FileIO: cache update failed: ") + e.what(), LOG_WARN);
        }

        work.lock();
        for (auto& batch : edits) {
            auto& pending = g_edits[batch.first];
            pending.insert(pending.begin(), std::make_move_iterator(batch.second.begin()),
                           std::make_move_iterator(batch.second.end()));
        }
    }
    g_running = false;
    g_work_changed.notify_all();
}

// Worker callbacks may outlive a focus change. Hold the DLL until the callback
// has actually returned; ordinary deactivation also waits before destroying the UI.
static void schedule_work_locked() {
    g_work_changed.notify_all();
    if (g_running) return;
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           reinterpret_cast<LPCWSTR>(&run_dictionary_work), &module)) {
        g_running = TrySubmitThreadpoolCallback(run_dictionary_work, module, nullptr) != FALSE;
        if (!g_running) FreeLibrary(module);
    }
    if (!g_running) write_log("FileIO: could not schedule dictionary work", LOG_WARN);
}

static void queue_edit(const std::string& path, const std::string& line, bool erase) {
    std::istringstream input(line);
    std::string py, text;
    if (!(input >> py >> text)) return;
    std::lock_guard<std::mutex> work(g_work_mutex);
    g_edits[path].push_back({py + " " + text, erase ? std::string{} : line});
    g_save_requested = true;
    schedule_work_locked();
}

static void request_cache(bool load) {
    // In the thread-pool failure path the caller frees these rows after unlocking.
    std::unique_ptr<RetiredDictionary> retired;
    auto dictionary = lock_pinyin_data();
    std::lock_guard<std::mutex> work(g_work_mutex);
    if (g_want_loaded == load && (g_running || g_cache_ready == load)) return;
    g_want_loaded = load;
    ++g_generation;
    if (!load && g_cache_ready) {
        // The writer has its own edit batch. Release the large lookup tables
        // even if a different process holds the file lock for a long time.
        retired = std::make_unique<RetiredDictionary>();
        publish_rows(retired->rows, g_generation, false);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                               reinterpret_cast<LPCWSTR>(&free_retired_dictionary), &retired->module)) {
            if (TrySubmitThreadpoolCallback(free_retired_dictionary, retired.get(), nullptr)) {
                retired.release();
                ++g_pending_releases;
            } else {
                FreeLibrary(retired->module);
            }
        }
    }
    g_cache_ready = false;
    g_request = load ? CacheRequest::Load : CacheRequest::Release;
    schedule_work_locked();
}

void init_pinyin_data_async() { request_cache(true); }
void release_dict_memory_async() { request_cache(false); }
bool is_dict_cache_ready() { return g_cache_ready.load(); }
void set_dict_ready_callback(DictReadyCallback cb) { g_ready_cb = cb; }

void flush_dirty_dicts() {
    std::lock_guard<std::mutex> work(g_work_mutex);
    if (g_edits.empty() && !g_running) return;
    g_save_requested = true;
    g_flush_now = true;
    schedule_work_locked();
}

void wait_dict_cache_ready() {
    std::unique_lock<std::mutex> work(g_work_mutex);
    g_work_changed.wait(work, [] { return !g_running && !g_pending_releases; });
}

void wait_pending_persists() {
    flush_dirty_dicts();
    wait_dict_cache_ready();
}

void init_pinyin_data() { init_pinyin_data_async(); wait_dict_cache_ready(); }
void release_dict_memory() { release_dict_memory_async(); wait_pending_persists(); }

void write_and_update_index(const std::string& file_path,
                            const std::string& content,
                            std::vector<std::string>& lines,
                            std::vector<PinyinIndexItem>& index) {
    insert_line_keep_ascii_sorted(file_path, content, lines, index);
}

void write_and_update_index(const std::string& file_path,
                            const CandidateItem& candidate,
                            std::vector<std::string>& lines,
                            std::vector<PinyinIndexItem>& index) {
    insert_line_keep_ascii_sorted(file_path, candidate.toString(), lines, index);
}

bool delete_user_dict_line(int line_number) {
    long long t0 = now_ms();
    if (line_number <= 0) return false;
    int idx = line_number - 1;
    auto dictionary = lock_pinyin_data();
    if (idx < 0 || idx >= (int)g_user_dict_lines.size()) return false;

    std::string removed = g_user_dict_lines[idx];
    g_user_dict_lines.erase(g_user_dict_lines.begin() + idx);
    queue_edit(get_user_dict_file_path(), removed, true);
    unmap_parts_cache();
    build_index_from_lines(g_user_dict_lines, g_user_dict_index);
    // UserDict 无内存查找表（findSourceLineNumber 用二分），无需增量更新。
    write_log("FileIO: delete line " + std::to_string(line_number) + " took " + std::to_string(now_ms() - t0) + " ms",
              LOG_INFO);
    return true;
}

void update_timestamp_by_line(DictTargetFile target_file, int line_number) {
    if (line_number <= 0) return;
    auto dictionary = lock_pinyin_data();
    std::vector<std::string>* lines = (target_file == DictTargetFile::CharFreq) ? &g_char_freq_lines
                                                                                : &g_user_dict_lines;

    int idx = line_number - 1;
    if (idx < 0 || idx >= (int)lines->size()) return;

    long long now = (long long)time(nullptr);

    const std::string& raw_line = (*lines)[idx];
    std::istringstream iss(raw_line);
    std::string py, text;
    if (!(iss >> py >> text)) return;

    int count = increment_count(read_stats(raw_line).count);

    std::string new_line = py + " " + text + " " + std::to_string(now) + " " + std::to_string(count);

    (*lines)[idx] = new_line;
    queue_edit(target_file == DictTargetFile::CharFreq ? get_char_freq_file_path() : get_user_dict_file_path(), new_line);
    // No index rebuild needed: line content (ts/count) changed but the
    // leading pinyin character (the only thing the index keys on) is intact.
    // UserDict 无内存查找表（findSourceLineNumber 用二分），无需增量更新。
    if (target_file == DictTargetFile::CharFreq) {
        // CharFreq lookup is keyed the same way; update it in place.
        std::string key = py + " " + text;
        auto it = g_char_freq_lookup.find(key);
        if (it != g_char_freq_lookup.end()) {
            it->second.timestamp = now;
            it->second.count = count;
        }
    }
}

void apply_candidate_edit(const CandidateItem& item, bool remove) {
    auto guard = lock_pinyin_data();
    if (!is_dict_cache_ready()) return;
    bool single = item.getPinyinParts().size() == 1;
    int line = item.findSourceLineNumber();
    if (remove) {
        if (!single && line > 0) delete_user_dict_line(line);
    } else if (line > 0) {
        update_timestamp_by_line(single ? DictTargetFile::CharFreq : DictTargetFile::UserDict, line);
    } else {
        CandidateItem fresh = item;
        if (!fresh.getTimestamp()) {
            fresh.setTimestamp(time(nullptr));
            fresh.setCount(1);
        }
        if (single) write_and_update_index(get_char_freq_file_path(), fresh, g_char_freq_lines, g_char_freq_index);
        else write_and_update_index(get_user_dict_file_path(), fresh, g_user_dict_lines, g_user_dict_index);
    }
}
