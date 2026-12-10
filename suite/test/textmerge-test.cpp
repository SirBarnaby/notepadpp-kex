// textmerge-test.cpp - the text merging of the same file in several windows (suite/TextMerge.cpp), on its own:
//   g++ -std=c++17 -O2 -I suite suite/TextMerge.cpp suite/test/textmerge-test.cpp -o textmerge-test && ./textmerge-test
// Prints PASS/FAIL per check and "RESULT <passed> passed, <failed> failed"; exits 1 on any failure.
#include "TextMerge.h"
#include <cstdio>
#include <random>
#include <string>

using namespace kex::merge;

static int g_pass = 0, g_fail = 0;

static void check(bool ok, const char* id, const std::string& what)
{
    (ok ? g_pass : g_fail)++;
    std::printf("%s %s %s\n", ok ? "PASS" : "FAIL", id, what.c_str());
}

static std::string show(const std::string& s)
{
    std::string out;
    for (char c : s) out += c == '\r' ? std::string("\\r") : c == '\n' ? std::string("\\n") : std::string(1, c);
    return "\"" + out + "\"";
}

static bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

int main()
{
    // ---- diff + apply: the replacements always rebuild the other text, and stay small ----
    {
        const std::string a = "one\r\ntwo\r\nthree\r\n", b = "one\r\ntwo and a half\r\nthree\r\n";
        const auto e = diff(a, b);
        check(applyEdits(a, e) == b && e.size() == 1 && e[0].pos == 8 && e[0].len == 0 && e[0].text == " and a half", "TM1",
              "one word typed in a line: one insertion of just that text");
    }
    {
        const std::string a = "a\nb\nc\nd\ne\nf\ng\n", b = "a\nB\nc\nd\ne\nF\ng\n";
        const auto e = diff(a, b);
        check(applyEdits(a, e) == b && e.size() == 2, "TM2", "two far apart changes: two small replacements, not one big one (" + std::to_string(e.size()) + ")");
    }
    {
        const std::string a = "caf\xC3\xA9\r\n", b = "caf\xC3\xA8\r\n";   // é -> è: the bytes differ only in the last one
        const auto e = diff(a, b);
        check(applyEdits(a, e) == b && e.size() == 1 && e[0].pos == 3 && e[0].len == 2, "TM3", "a UTF-8 character is replaced whole, never cut in two");
    }
    {
        const std::string a = "x\r\ny\r\n", b = "x\ny\r\n";
        const auto e = diff(a, b);
        check(applyEdits(a, e) == b, "TM4", "line ends changed: rebuilt exactly");
    }
    {
        std::mt19937 rng(7);
        int ok = 0;
        const int runs = 400;
        const char alphabet[] = "ab \r\n\xC3\xA9xyz";
        for (int i = 0; i < runs; ++i)
        {
            std::string a, b;
            for (int n = rng() % 60; n > 0; --n) a += alphabet[rng() % (sizeof(alphabet) - 1)];
            b = a;
            for (int n = rng() % 6; n > 0; --n)
            {
                const size_t at = b.empty() ? 0 : rng() % b.size();
                if (rng() % 2 && !b.empty()) b.erase(at, 1 + rng() % 4);
                else b.insert(at, std::string(1 + rng() % 3, alphabet[rng() % (sizeof(alphabet) - 1)]));
            }
            if (applyEdits(a, diff(a, b)) == b) ++ok;
        }
        check(ok == runs, "TM5", "random edits: diff then apply gives the edited text every time (" + std::to_string(ok) + " of " + std::to_string(runs) + ")");
    }

    // ---- three-way merge ----
    const std::string base = "line one\r\nline two\r\nline three\r\nline four\r\n";
    {
        const auto r = merge3(base, "line ONE\r\nline two\r\nline three\r\nline four\r\n", "line one\r\nline two\r\nline three\r\nline FOUR\r\n");
        check(r.text == "line ONE\r\nline two\r\nline three\r\nline FOUR\r\n" && r.conflicts == 0, "TM6",
              "edits to different lines in two windows: both kept " + show(r.text));
    }
    {
        const auto r = merge3(base, "line one\r\nline two is mine\r\nline three\r\nline four\r\n", "line one\r\nthe line two\r\nline three\r\nline four\r\n");
        check(r.text == "line one\r\nthe line two is mine\r\nline three\r\nline four\r\n" && r.conflicts == 0, "TM7",
              "edits to different words of the same line: merged word by word " + show(r.text));
    }
    {
        const auto r = merge3(base, "line one\r\nline MINE\r\nline three\r\nline four\r\n", "line one\r\nline THEIRS\r\nline three\r\nline four\r\n");
        check(r.text == "line one\r\nline THEIRS\r\nline MINE\r\nline three\r\nline four\r\n" && r.conflicts == 1, "TM8",
              "the same word changed differently in two windows: both lines kept, theirs first " + show(r.text));
    }
    {
        const auto r = merge3(base, "line one\r\nline three\r\nline four\r\n", "line one\r\nline two, edited\r\nline three\r\nline four\r\n");
        check(contains(r.text, "line two, edited") && r.conflicts == 1, "TM9", "a line deleted in one window and edited in the other: the edit stays " + show(r.text));
    }
    {
        const auto r = merge3(base, "line one\r\nline two\r\nline three\r\nline four\r\nmine at the end\r\n",
                              "line one\r\nline two\r\nline three\r\nline four\r\ntheirs at the end\r\n");
        check(contains(r.text, "mine at the end") && contains(r.text, "theirs at the end") && r.text.find("theirs") < r.text.find("mine"), "TM10",
              "both typed a new last line: both lines are there " + show(r.text));
    }
    {
        const auto r = merge3(base, base + "same\r\n", base + "same\r\n");
        check(r.text == base + "same\r\n" && r.conflicts == 0, "TM11", "the same edit in both: once");
    }
    {
        const auto r = merge3("abc", "abc and mine", "theirs abc");
        check(r.text == "theirs abc and mine" && r.conflicts == 0, "TM12", "one line without a line end, edited at both ends: " + show(r.text));
    }
    {
        // property: whatever both sides do, every line either side added is in the result
        std::mt19937 rng(11);
        int ok = 0;
        const int runs = 300;
        for (int i = 0; i < runs; ++i)
        {
            std::string b;
            for (int n = 0; n < 8; ++n) b += "base " + std::to_string(n) + "\r\n";
            auto edit = [&](std::string s, const std::string& tag) {
                for (int n = rng() % 4 + 1; n > 0; --n)
                {
                    size_t at = 0;
                    for (int k = rng() % 9; k > 0 && at < s.size(); --k) { const size_t e = s.find('\n', at); at = e == std::string::npos ? s.size() : e + 1; }
                    s.insert(at, tag + std::to_string(n) + "\r\n");
                }
                return s;
            };
            const std::string m = edit(b, "mine "), t = edit(b, "theirs ");
            const auto r = merge3(b, m, t);
            bool all = true;
            for (int n = 1; n <= 4; ++n)
            {
                const std::string ml = "mine " + std::to_string(n) + "\r\n", tl = "theirs " + std::to_string(n) + "\r\n";
                if (contains(m, ml) && !contains(r.text, ml)) all = false;
                if (contains(t, tl) && !contains(r.text, tl)) all = false;
            }
            if (all) ++ok;
        }
        check(ok == runs, "TM13", "random lines added in both windows at once: none is lost (" + std::to_string(ok) + " of " + std::to_string(runs) + ")");
    }

    {
        // texts that share their ends only partly (one is the other with a letter in front, line ends of all kinds)
        std::mt19937 rng(23);
        int ok = 0;
        const int runs = 500;
        const char alphabet[] = "ab\r\n\n x";
        for (int i = 0; i < runs; ++i)
        {
            std::string b;
            for (int n = rng() % 30; n > 0; --n) b += alphabet[rng() % (sizeof(alphabet) - 1)];
            const std::string m = std::string(1, alphabet[rng() % (sizeof(alphabet) - 1)]) + b, t = b + "\r\nend";
            const auto r = merge3(b, m, t);
            if (applyEdits(b, diff(b, m)) == m && applyEdits(m, diff(m, t)) == t && merge3(b, m, b).text == m && merge3(b, b, t).text == t
                && r.text.find("end") != std::string::npos)
                ++ok;
        }
        check(ok == runs, "TM16", "texts sharing only part of their ends: diffs rebuild them and merges keep both sides (" + std::to_string(ok) + " of " + std::to_string(runs) + ")");
    }

    // ---- no common ancestor ----
    {
        const auto r = unite("a\r\nmine\r\nc\r\n", "a\r\ntheirs\r\nc\r\n");
        check(r.text == "a\r\ntheirs\r\nmine\r\nc\r\n" && r.conflicts == 1, "TM14", "two different versions and no ancestor: both kept " + show(r.text));
    }
    {
        const auto r = unite("a\r\nb\r\n", "a\r\nb\r\nc\r\n");
        check(r.text == "a\r\nb\r\nc\r\n", "TM15", "one has a line the other lacks: kept " + show(r.text));
    }

    std::printf("RESULT %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
