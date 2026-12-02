// WordCount.cpp - "Word counts in the status bar": the status bar's length part says how many words the
// document has ("length: 1,234    lines: 56    words: 210"), and while text is selected its selection part
// says how many words are selected ("Sel: 61 | 2 | 12 words"). The core asks for both every time it updates
// the status bar (kexsuite::statusWords) and makes those two parts wider while this is on.
//
// A word is what a word processor counts: a run of characters between spaces (any Unicode space) with a
// letter or digit in it, so "don't" and "e-mail" are one word each and a dash or bullet on its own is none.
//
// The status bar updates on every caret move, so nothing is counted twice. A document is counted once, then
// kept up to date edit by edit: Scintilla reports each change before and after it is made, and only the lines it
// touches are counted again (words never span lines). A document too big to count at once (over 8 MB) is counted
// a slice at a time between messages, with "words: ..." showing until it is done; so is a very large selection.
#include "KexSuite.h"
#include <algorithm>
#include <map>

namespace kex {

namespace {

const intptr_t kCountAtOnce = 8 << 20;     // bytes counted straight away; more goes in slices
const intptr_t kSlice = 2 << 20;           // a slice
const intptr_t kLinesAtOnce = 1 << 20;     // an edit's lines longer than this: the document is counted again
const UINT_PTR TIMER_SLICE = 1;
const UINT SLICE_MS = 1;

// ---- what a word is ----------------------------------------------------------------------------

bool isSpaceCp(uint32_t c)
{
    return c == 0x20 || (c >= 0x09 && c <= 0x0D) || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200B) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF;
}

// punctuation and symbols above ASCII that don't make a word on their own (dashes, quotes, bullets, the ellipsis,
// Latin-1 signs); ASCII is in kAscii
bool isMarkCp(uint32_t c)
{
    return (c >= 0xA1 && c <= 0xBF && c != 0xAA && c != 0xB2 && c != 0xB3 && c != 0xB5 && c != 0xB9 && c != 0xBA) ||
           c == 0xD7 || c == 0xF7 || (c >= 0x2010 && c <= 0x205E) || (c >= 0x2190 && c <= 0x23FF) ||
           (c >= 0x2500 && c <= 0x27BF) || (c >= 0x3001 && c <= 0x3003) || (c >= 0xFE10 && c <= 0xFE6F) || (c >= 0xFF01 && c <= 0xFF0F);
}

// what each byte below 0x80 is: 0 a letter or digit, 1 a mark, 2 a space
const struct AsciiClass {
    unsigned char c[128] = {};
    constexpr AsciiClass()
    {
        for (int i = 0; i < 128; ++i)
        {
            const bool alnum = (i >= '0' && i <= '9') || ((i | 0x20) >= 'a' && (i | 0x20) <= 'z');
            c[i] = (i == 0x20 || (i >= 0x09 && i <= 0x0D)) ? 2 : alnum ? 0 : 1;
        }
    }
} kAscii;

struct Counter {
    long long words = 0;
    bool inWord = false, hasLetter = false;

    void flush() { if (inWord && hasLetter) ++words; inWord = hasLetter = false; }

    void feed(const unsigned char* p, intptr_t n, bool utf8)
    {
        for (intptr_t i = 0; i < n; ++i)
        {
            const unsigned char b = p[i];
            if (b < 0x80)
            {
                const unsigned char k = kAscii.c[b];
                if (k == 2) { flush(); continue; }
                inWord = true;
                if (k == 0) hasLetter = true;
                continue;
            }
            uint32_t c = b;
            {
                if (!utf8) { if (b == 0xA0) flush(); else { inWord = true; hasLetter = true; } continue; }
                // UTF-8: one code point (a broken sequence counts as a letter, byte by byte)
                const int len = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
                if (len > 1 && i + len <= n)
                {
                    c = b & (0xFF >> (len + 1));
                    bool ok = true;
                    for (int k = 1; k < len; ++k)
                    {
                        if ((p[i + k] & 0xC0) != 0x80) { ok = false; break; }
                        c = (c << 6) | (p[i + k] & 0x3F);
                    }
                    if (ok) i += len - 1;
                    else c = 0x100;   // a letter, for counting
                }
            }
            if (isSpaceCp(c)) { flush(); continue; }
            inWord = true;
            if (!isMarkCp(c)) hasLetter = true;
        }
    }
};

long long countRange(HWND s, intptr_t from, intptr_t to, bool utf8)
{
    if (to <= from) return 0;
    const auto* p = reinterpret_cast<const unsigned char*>(::SendMessageW(s, SCI_GETRANGEPOINTER, static_cast<WPARAM>(from), static_cast<LPARAM>(to - from)));
    if (!p) return 0;
    Counter c;
    c.feed(p, to - from, utf8);
    c.flush();
    return c.words;
}

bool isUtf8(HWND s) { return sci(s, SCI_GETCODEPAGE) == SC_CP_UTF8; }

// the lines from..to (whole lines, line ends included)
intptr_t lineStart(HWND s, intptr_t line) { return static_cast<intptr_t>(sci(s, SCI_POSITIONFROMLINE, static_cast<WPARAM>(line))); }
intptr_t lineEnd(HWND s, intptr_t line) { return static_cast<intptr_t>(sci(s, SCI_GETLINEENDPOSITION, static_cast<WPARAM>(line))); }
intptr_t lineOf(HWND s, intptr_t pos) { return static_cast<intptr_t>(sci(s, SCI_LINEFROMPOSITION, static_cast<WPARAM>(pos))); }

// grouped as the status bar's length and lines are (Notepad++ uses the user's locale for them)
std::wstring commafy(long long n)
{
    static const std::wstring sep = [] {
        wchar_t b[8] = {};
        return ::GetLocaleInfoW(LOCALE_USER_DEFAULT, LOCALE_STHOUSAND, b, 8) > 0 ? std::wstring(b) : std::wstring(L",");
    }();
    std::wstring digits = std::to_wstring(n), out;
    for (size_t i = 0; i < digits.size(); ++i)
    {
        if (i && (digits.size() - i) % 3 == 0) out += sep;
        out += digits[i];
    }
    return out;
}

// ---- the counts ---------------------------------------------------------------------------------

struct DocCount {
    intptr_t length = -1;        // the document's length when the count was right
    long long words = 0;
    // counting in slices
    bool slicing = false;
    HWND view = nullptr;
    intptr_t next = 0;
    long long partial = 0;
};

struct SelCount {
    sptr_t doc = 0;
    intptr_t length = -1, start = -1, end = -1;
    int ranges = 0;
    long long words = -1;        // -1: being counted
};

// an edit being made: the words in its lines before it (Scintilla reports it before and after)
struct Edit {
    HWND view = nullptr;
    sptr_t doc = 0;
    intptr_t firstLine = 0, lastLine = 0;
    long long before = 0;
};

class WordCount;
WordCount* s_self = nullptr;
WordStats s_stats;

class WordCount : public Module, public MsgWindow {
public:
    const wchar_t* key() const override { return L"WordCount"; }
    const wchar_t* title() const override { return L"Word counts in the status bar"; }

    bool selfCheck(std::wstring& why) override
    {
        if (!views.patched()) { why = L"needs the KEX Notepad++ (its status bar asks for the counts)"; return false; }
        return true;
    }

    bool enable() override
    {
        if (!createMsgWindow(L"KexWordCount")) return false;
        nppMsg(NPPM_ADDSCNMODIFIEDFLAGS, 0, SC_MOD_BEFOREINSERT | SC_MOD_BEFOREDELETE | SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT);
        s_self = this;
        refresh();
        return true;
    }

    void disable() override
    {
        s_self = nullptr;
        if (hwnd()) ::KillTimer(hwnd(), TIMER_SLICE);
        destroyMsgWindow();
        _docs.clear();
        _sel = SelCount();
        _edit = Edit();
        refresh();
    }

    void onNotify(SCNotification* n) override
    {
        switch (n->nmhdr.code)
        {
        case SCN_MODIFIED:
            if (n->modificationType & (SC_MOD_BEFOREINSERT | SC_MOD_BEFOREDELETE)) beforeEdit(n);
            else if (n->modificationType & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT)) afterEdit(n);
            break;
        case NPPN_GLOBALMODIFIED:   // Replace All in all documents (Notepad++ turns SCN_MODIFIED off for it)
            _docs.clear();
            _sel = SelCount();
            break;
        case NPPN_FILEBEFORECLOSE:   // a new document can get a closed one's pointer
            if (const sptr_t doc = static_cast<sptr_t>(nppMsg(NPPM_KEX_GETBUFFERDOC, n->nmhdr.idFrom)))
                if (auto it = _docs.find(doc); it != _docs.end() && !it->second.slicing) _docs.erase(it);
            break;
        }
    }

    // the status bar's text: "    words: 1,234" (which 0) or " | 12 words" (which 1)
    bool text(HWND view, int which, std::wstring& out)
    {
        if (!view) return false;
        if (which == 0)
        {
            const long long n = docWords(view);
            out = L"    words: " + (n < 0 ? std::wstring(L"...") : commafy(n));
            return true;
        }
        const long long n = selWords(view);   // the core asks only while text is selected
        out = L" | " + (n < 0 ? std::wstring(L"...") : commafy(n)) + (n == 1 ? L" word" : L" words");
        return true;
    }

protected:
    LRESULT onMessage(UINT m, WPARAM w, LPARAM l) override
    {
        if (m == WM_TIMER && w == TIMER_SLICE)
        {
            try { slice(); } catch (...) { log(L"word count: exception while counting"); }
            return 0;
        }
        return MsgWindow::onMessage(m, w, l);
    }

private:
    static void refresh() { nppMsg(NPPM_KEX_REFRESHSTATUS, 0, 0); }

    static sptr_t docOf(HWND s) { return static_cast<sptr_t>(sci(s, SCI_GETDOCPOINTER)); }
    static intptr_t lengthOf(HWND s) { return static_cast<intptr_t>(sci(s, SCI_GETLENGTH)); }

    long long docWords(HWND s)
    {
        const sptr_t doc = docOf(s);
        const intptr_t len = lengthOf(s);
        DocCount& d = _docs[doc];
        if (d.length == len && !d.slicing) return d.words;
        if (len <= kCountAtOnce)
        {
            d.slicing = false;
            d.words = countRange(s, 0, len, isUtf8(s));
            d.length = len;
            ++s_stats.docCounts;
            return d.words;
        }
        // big: in slices, between messages
        if (!d.slicing || d.view != s)
        {
            d.slicing = true;
            d.view = s;
            d.next = 0;
            d.partial = 0;
            ::SetTimer(hwnd(), TIMER_SLICE, SLICE_MS, nullptr);
        }
        return -1;
    }

    long long selWords(HWND s)
    {
        const int n = static_cast<int>(sci(s, SCI_GETSELECTIONS));
        const sptr_t doc = docOf(s);
        const intptr_t len = lengthOf(s);
        const intptr_t a = static_cast<intptr_t>(sci(s, SCI_GETSELECTIONSTART)), b = static_cast<intptr_t>(sci(s, SCI_GETSELECTIONEND));
        if (_sel.doc == doc && _sel.length == len && _sel.start == a && _sel.end == b && _sel.ranges == n && _sel.words >= 0) return _sel.words;
        _sel = SelCount{ doc, len, a, b, n, -1 };
        // all of it selected (Ctrl+A): the document's own count
        if (n == 1 && a == 0 && b == len) { _sel.words = docWords(s); return _sel.words; }
        intptr_t total = 0;
        for (int i = 0; i < n; ++i) total += static_cast<intptr_t>(sci(s, SCI_GETSELECTIONNEND, i) - sci(s, SCI_GETSELECTIONNSTART, i));
        if (total > kCountAtOnce) { _selPending = s; ::SetTimer(hwnd(), TIMER_SLICE, SLICE_MS, nullptr); return -1; }
        _sel.words = countSelections(s, n);
        return _sel.words;
    }

    static long long countSelections(HWND s, int n)
    {
        const bool utf8 = isUtf8(s);
        long long words = 0;
        for (int i = 0; i < n; ++i)
            words += countRange(s, static_cast<intptr_t>(sci(s, SCI_GETSELECTIONNSTART, i)), static_cast<intptr_t>(sci(s, SCI_GETSELECTIONNEND, i)), utf8);
        ++s_stats.selCounts;
        return words;
    }

    // one slice of a big document (ending on a line end: words never span lines), or a big selection at once
    void slice()
    {
        bool more = false, done = false;
        for (auto& e : _docs)
        {
            DocCount& d = e.second;
            if (!d.slicing) continue;
            if (!::IsWindow(d.view) || docOf(d.view) != e.first) { d.slicing = false; d.length = -1; continue; }
            const intptr_t len = lengthOf(d.view);
            intptr_t to = std::min(len, d.next + kSlice);
            if (to < len) to = lineEnd(d.view, lineOf(d.view, to));
            d.partial += countRange(d.view, d.next, to, isUtf8(d.view));
            d.next = to;
            ++s_stats.slices;
            if (to >= len) { d.slicing = false; d.words = d.partial; d.length = len; done = true; ++s_stats.docCounts; }
            else more = true;
            break;   // one slice per tick
        }
        if (!more)
            for (const auto& e : _docs) if (e.second.slicing) { more = true; break; }
        if (_selPending && !more)
        {
            HWND s = _selPending;
            _selPending = nullptr;
            if (::IsWindow(s) && _sel.words < 0) { _sel.words = countSelections(s, static_cast<int>(sci(s, SCI_GETSELECTIONS))); done = true; }
        }
        if (!more && !_selPending) ::KillTimer(hwnd(), TIMER_SLICE);
        if (done) nppMsg(NPPM_KEX_REFRESHSTATUS, 1, 0);   // the text only: the widths are as they were
    }

    // ---- keeping a count up to date, edit by edit ----
    void beforeEdit(const SCNotification* n)
    {
        HWND s = static_cast<HWND>(n->nmhdr.hwndFrom);
        if (views.viewOf(s) < 0) return;
        const sptr_t doc = docOf(s);
        // a document shown in two views reports each edit to both: count it once
        if (_edit.view && _edit.doc == doc && _edit.view != s) return;
        auto it = _docs.find(doc);
        _edit = Edit();
        if (it == _docs.end() || it->second.slicing || it->second.length != lengthOf(s)) return;   // not counted yet: counted when asked
        const intptr_t pos = static_cast<intptr_t>(n->position);
        const bool del = (n->modificationType & SC_MOD_BEFOREDELETE) != 0;
        const intptr_t first = lineOf(s, pos), last = del ? lineOf(s, pos + static_cast<intptr_t>(n->length)) : first;
        const intptr_t from = lineStart(s, first), to = lineEnd(s, last);
        if (to - from > kLinesAtOnce) { it->second.length = -1; return; }
        _edit = Edit{ s, doc, first, last, countRange(s, from, to, isUtf8(s)) };
    }

    void afterEdit(const SCNotification* n)
    {
        HWND s = static_cast<HWND>(n->nmhdr.hwndFrom);
        if (!_edit.view || s != _edit.view) return;
        const Edit e = _edit;
        _edit = Edit();
        auto it = _docs.find(e.doc);
        if (it == _docs.end()) return;
        const intptr_t last = e.lastLine + static_cast<intptr_t>(n->linesAdded);
        const intptr_t from = lineStart(s, e.firstLine), to = lineEnd(s, std::max(e.firstLine, last));
        if (to - from > kLinesAtOnce) { it->second.length = -1; return; }
        it->second.words += countRange(s, from, to, isUtf8(s)) - e.before;
        it->second.length = lengthOf(s);
        ++s_stats.edits;
    }

    std::map<sptr_t, DocCount> _docs;
    SelCount _sel;
    Edit _edit;
    HWND _selPending = nullptr;
};

} // namespace

Module* createWordCount() { return new WordCount(); }

WordStats wordStats() { return s_stats; }

} // namespace kex

namespace kexsuite {

bool statusWordsOn()
{
    kex::Module* m = kex::modules[0] ? kex::modules[kex::M_WORDS] : nullptr;
    return m && m->isEnabled();
}

bool statusWords(HWND view, int which, wchar_t* out, int len)
{
    if (!kex::s_self || !out || len <= 0) return false;
    try
    {
        std::wstring text;
        if (!kex::s_self->text(view, which, text)) return false;
        wcsncpy_s(out, static_cast<size_t>(len), text.c_str(), _TRUNCATE);
        return true;
    }
    catch (...) { kex::log(L"word count: exception"); return false; }
}

} // namespace kexsuite
