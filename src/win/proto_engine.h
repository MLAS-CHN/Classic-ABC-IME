// proto_engine.h - Real pinyin engine for Windows TSF.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace ClassicABC {
namespace Engine {

struct Candidate { std::wstring text; int weight; };

void Init();
void SetActive(bool active);
bool IsActive();
void ReloadDict();

bool TestKey(UINT vk);
bool ProcessKey(UINT vk);
bool ProcessShiftTap();
void ToggleChineseMode();
bool IsLocked();
void ToggleLock();
bool FlushPending();  // flush buffer text + hide UI; returns true if flushed
void SendTextFallback(const wchar_t* text, size_t len);  // SendInput fallback for IMM32
bool QueryPending();
void RebuildCandidates();  // recompute candidate list for current buffer (e.g. after dict load)

const std::wstring& CompStr();
bool HasText();

// Candidate access
size_t GetCandidateCount();
std::wstring GetCandidateText(size_t i);
size_t GetCandidatePage();
size_t GetTotalPages();
size_t GetSelectedIndex();
void CommitCandidateByIndex(size_t idx);
std::string PickCandidateByIndex(size_t idx);  // Return the selected text without committing it
void SetPageSize(size_t size);  // settings changed: apply + rebuild
bool IsChineseMode();
bool IsDelMode();
bool IsCapsLockActive();  // CapsLock toggled English/caps mode is on

void GoFirstPage();
void GoLastPage();
void GoNextPage();
void GoPrevPage();

} // Engine
} // ClassicABC
