#pragma once
#include "../candidate_item.h"
#include <string>
#include <vector>

namespace DictionaryService {
using Pages = std::vector<std::vector<CandidateItem>>;
bool connect();
enum class QueryResult { Ready, Busy, Unavailable };
QueryResult query(const std::string& buffer, size_t cursor, size_t page, size_t size,
           std::string& display, Pages& pages);
bool waitForEdits();
void disconnect();
bool available();
bool enqueueEdit(const CandidateItem& item, bool remove);
}
