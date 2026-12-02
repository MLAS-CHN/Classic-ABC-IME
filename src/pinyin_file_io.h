#ifndef PINYIN_FILE_IO_H
#define PINYIN_FILE_IO_H

#include <mutex>
#include <string>
#include <vector>
#include "pinyin_data.h"

class CandidateItem;

bool set_pinyin_data_dir(const std::string& dir);
std::string get_pinyin_data_dir();
std::string get_pinyin_map_file_path();
std::string get_user_dict_file_path();
std::string get_char_freq_file_path();

void init_pinyin_data();

// Covers a complete lookup, including every borrowed pointer into the mapped file.
std::unique_lock<std::recursive_mutex> lock_pinyin_data();

void init_pinyin_data_async();
bool is_dict_cache_ready();
void wait_dict_cache_ready();

// Optional callback invoked (on the background thread) once the async cache
// build finishes. The adapter uses it to notify the UI thread to rebuild the
// candidate list so words appear without user interaction.
using DictReadyCallback = void (*)();
void set_dict_ready_callback(DictReadyCallback cb);

void write_and_update_index(const std::string& file_path,
                            const std::string& content,
                            std::vector<std::string>& lines,
                            std::vector<PinyinIndexItem>& index);

void write_and_update_index(const std::string& file_path,
                            const CandidateItem& candidate,
                            std::vector<std::string>& lines,
                            std::vector<PinyinIndexItem>& index);

void apply_candidate_edit(const CandidateItem& item, bool remove);

bool delete_user_dict_line(int line_number);

enum class DictTargetFile {
    UserDict,
    CharFreq
};

void update_timestamp_by_line(DictTargetFile target_file, int line_number);

// Flush queued learning operations and wait for the worker on shutdown.
void flush_dirty_dicts();
void wait_pending_persists();  // 等待后台写盘全部完成（Shutdown 时调用）

// ---- 词库 parts 硬盘缓存（mmap）----
// 二进制格式：词库每行的拼音段数组序列化到 cache 文件，mmap 映射按需加载，
// 避免把 328MB 的 vector<vector<string>> 常驻内存，同时省去匹配时按需 split。
// 构建：async 构建 cache 时生成（词库文件变化则重建）。
// 访问：match 时用 get_parts_cached_line() 读某行段数据。
const char* get_parts_cached_line(int line_index);  // 返回第 line_index 行(0-based)的数据指针
uint8_t get_parts_cached_seg_count(const char* p);  // 读段数
const char* get_parts_cached_seg(const char* p, int seg_index, int& seg_len);  // 读第 seg 段
void release_dict_memory();               // 窗口失焦：释放全部词库内存（lines/index/parts cache）
void release_dict_memory_async();         // 失焦异步释放：flush+清理全后台，UI 不卡

#endif // PINYIN_FILE_IO_H
