// TextMerge.h - line diffs and three-way merges of a document's text (its bytes, as Scintilla holds them), for the same
// file open in several windows (DocSync.cpp). No Windows code: suite/test/textmerge-test.cpp tests it on its own.
#pragma once
#include <string>
#include <vector>
#include <cstddef>

namespace kex::merge {

// One replacement: [pos, pos + len) of the old text becomes text.
struct Edit { size_t pos = 0, len = 0; std::string text; };

// The replacements that turn a into b, in order and apart: whole changed lines, trimmed to the changed part
// (never inside a UTF-8 character or between \r and \n). Empty when a == b.
std::vector<Edit> diff(const std::string& a, const std::string& b);

// a with those replacements made (edits from diff(a, ...))
std::string applyEdits(const std::string& a, const std::vector<Edit>& edits);

// conflicts: places both sides changed differently; both are kept there, theirs first, so nothing is lost
struct Result { std::string text; int conflicts = 0; };

// Three-way merge: what changed from base to mine and from base to theirs, both. Lines both changed differently are
// merged word by word; where the words clash too, both versions of those lines are kept, theirs then mine.
Result merge3(const std::string& base, const std::string& mine, const std::string& theirs);

// No common ancestor known: everything of both. Where they differ, theirs then mine; nothing either has is dropped.
Result unite(const std::string& mine, const std::string& theirs);

} // namespace kex::merge
