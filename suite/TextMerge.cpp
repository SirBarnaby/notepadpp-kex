// TextMerge.cpp - see TextMerge.h. Myers' diff over lines (or words), then diff3-style merging.
#include "TextMerge.h"
#include <algorithm>
#include <unordered_map>

namespace kex::merge {

namespace {

// a token: [pos, pos + len) of its text
struct Tok { size_t pos, len; };

// one change between two token sequences: a[a0, a1) became b[b0, b1)
struct Hunk { size_t a0, a1, b0, b1; };

// Lines, each with its line end (\r\n, \n or a lone \r).
std::vector<Tok> lines(const std::string& s)
{
    std::vector<Tok> out;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i)
    {
        const char c = s[i];
        if (c == '\n' || (c == '\r' && (i + 1 == s.size() || s[i + 1] != '\n')))
        {
            out.push_back({ start, i + 1 - start });
            start = i + 1;
        }
    }
    if (start < s.size()) out.push_back({ start, s.size() - start });
    return out;
}

bool wordByte(unsigned char c) { return c >= 0x80 || c == '_' || (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z'); }

// Words (letters, digits, _ and any non-ASCII byte, so a UTF-8 character is never split), each other byte on its own,
// \r\n as one.
std::vector<Tok> words(const std::string& s)
{
    std::vector<Tok> out;
    for (size_t i = 0; i < s.size();)
    {
        size_t j = i + 1;
        if (wordByte(static_cast<unsigned char>(s[i]))) { while (j < s.size() && wordByte(static_cast<unsigned char>(s[j]))) ++j; }
        else if (s[i] == '\r' && j < s.size() && s[j] == '\n') ++j;
        out.push_back({ i, j - i });
        i = j;
    }
    return out;
}

// the same number for the same token text, across all the texts of one merge
class Ids {
public:
    std::vector<int> of(const std::string& s, const std::vector<Tok>& toks)
    {
        std::vector<int> out;
        out.reserve(toks.size());
        for (const Tok& t : toks)
        {
            auto r = _map.emplace(s.substr(t.pos, t.len), static_cast<int>(_map.size()));
            out.push_back(r.first->second);
        }
        return out;
    }
private:
    std::unordered_map<std::string, int> _map;
};

// Myers' diff limits its work to this many differences; beyond, the changed middle is one change (still correct).
const int kMaxD = 1500;

std::vector<Hunk> diffSeq(const std::vector<int>& A, const std::vector<int>& B)
{
    size_t pre = 0;
    while (pre < A.size() && pre < B.size() && A[pre] == B[pre]) ++pre;
    size_t suf = 0;
    while (suf < A.size() - pre && suf < B.size() - pre && A[A.size() - 1 - suf] == B[B.size() - 1 - suf]) ++suf;
    const int n = static_cast<int>(A.size() - pre - suf), m = static_cast<int>(B.size() - pre - suf);
    if (n == 0 && m == 0) return {};
    const Hunk whole{ pre, pre + static_cast<size_t>(n), pre, pre + static_cast<size_t>(m) };
    if (n == 0 || m == 0) return { whole };
    auto a = [&](int i) { return A[pre + static_cast<size_t>(i)]; };
    auto b = [&](int i) { return B[pre + static_cast<size_t>(i)]; };

    const int cap = std::min(n + m, kMaxD);
    const int off = cap + 1;
    std::vector<int> v(static_cast<size_t>(2 * cap + 3), 0);
    std::vector<std::vector<int>> trace;   // trace[d][k + d]: furthest x on diagonal k after d differences
    int found = -1;
    for (int d = 0; d <= cap && found < 0; ++d)
    {
        for (int k = -d; k <= d; k += 2)
        {
            int x = (k == -d || (k != d && v[static_cast<size_t>(off + k - 1)] < v[static_cast<size_t>(off + k + 1)]))
                    ? v[static_cast<size_t>(off + k + 1)] : v[static_cast<size_t>(off + k - 1)] + 1;
            int y = x - k;
            while (x < n && y < m && a(x) == b(y)) { ++x; ++y; }
            v[static_cast<size_t>(off + k)] = x;
            if (x >= n && y >= m) found = d;
        }
        trace.emplace_back(v.begin() + (off - d), v.begin() + (off + d + 1));
    }
    if (found < 0) return { whole };

    // back from the end: the matching runs (diagonals), last first
    std::vector<std::pair<int, int>> match;   // (x, y) of matched tokens
    int x = n, y = m;
    for (int d = found; d > 0; --d)
    {
        const std::vector<int>& p = trace[static_cast<size_t>(d - 1)];
        auto at = [&](int k) { return p[static_cast<size_t>(k + d - 1)]; };
        const int k = x - y;
        const bool down = k == -d || (k != d && at(k - 1) < at(k + 1));
        const int pk = down ? k + 1 : k - 1;
        const int px = at(pk), py = px - pk;
        const int sx = down ? px : px + 1, sy = sx - k;   // after the one insertion or deletion
        while (x > sx && y > sy) match.emplace_back(--x, --y);
        x = px; y = py;
    }
    while (x > 0 && y > 0) match.emplace_back(--x, --y);
    std::reverse(match.begin(), match.end());

    std::vector<Hunk> out;
    int ax = 0, by = 0;
    auto gap = [&](int toX, int toY)
    {
        if (toX > ax || toY > by)
            out.push_back({ pre + static_cast<size_t>(ax), pre + static_cast<size_t>(toX), pre + static_cast<size_t>(by), pre + static_cast<size_t>(toY) });
    };
    for (const auto& mt : match)
    {
        gap(mt.first, mt.second);
        ax = mt.first + 1; by = mt.second + 1;
    }
    gap(n, m);
    return out;
}

// byte range of tokens [t0, t1)
size_t startOf(const std::vector<Tok>& t, size_t i, size_t textLen) { return i < t.size() ? t[i].pos : textLen; }

void append(std::string& out, const std::string& s, const std::vector<Tok>& t, size_t t0, size_t t1)
{
    if (t1 <= t0) return;
    const size_t a = startOf(t, t0, s.size()), b = startOf(t, t1, s.size());
    out.append(s, a, b - a);
}

bool continuation(const std::string& s, size_t i) { return i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80; }

// the line end the text uses most ("\r\n" when unsure)
std::string eolOf(const std::string& s)
{
    size_t crlf = 0, lf = 0, cr = 0;
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '\r') { if (i + 1 < s.size() && s[i + 1] == '\n') { ++crlf; ++i; } else ++cr; }
        else if (s[i] == '\n') ++lf;
    }
    if (lf > crlf && lf >= cr) return "\n";
    if (cr > crlf && cr > lf) return "\r";
    return "\r\n";
}

bool endsWithEol(const std::string& s) { return !s.empty() && (s.back() == '\n' || s.back() == '\r'); }

// both versions of a clashing place: theirs, then mine on a line of its own
std::string both(const std::string& theirs, const std::string& mine, const std::string& eol)
{
    std::string out = theirs;
    if (!out.empty() && !mine.empty() && !endsWithEol(out)) out += eol;
    return out + mine;
}

struct Side {
    const std::string* text;
    std::vector<Tok> toks;
    std::vector<int> ids;
};

// the side's version of base tokens [r0, r1), given its hunks inside that range
std::string version(const Side& base, const Side& side, const std::vector<Hunk>& hunks, size_t r0, size_t r1)
{
    std::string out;
    size_t pos = r0;
    for (const Hunk& h : hunks)
    {
        append(out, *base.text, base.toks, pos, h.a0);
        append(out, *side.text, side.toks, h.b0, h.b1);
        pos = h.a1;
    }
    append(out, *base.text, base.toks, pos, r1);
    return out;
}

// do changes x and y (of base ranges) touch the same base text?
bool clash(size_t x0, size_t x1, size_t y0, size_t y1)
{
    if (x0 < y1 && y0 < x1) return true;                  // both change some of the same tokens
    if (x0 == x1 && y0 == y1) return x0 == y0;            // two insertions at the same place
    if (x0 == x1) return y0 < x0 && x0 < y1;              // an insertion inside the other's range
    if (y0 == y1) return x0 < y0 && y0 < x1;
    return false;
}

Result mergeTokens(const std::string& b, const std::string& m, const std::string& t, bool byLines);

size_t commonPrefix(const std::string& x, const std::string& y)
{
    const size_t n = std::min(x.size(), y.size());
    size_t i = 0;
    while (i < n && x[i] == y[i]) ++i;
    return i;
}

size_t commonSuffix(const std::string& x, const std::string& y, size_t limit)
{
    size_t i = 0;
    while (i < limit && x[x.size() - 1 - i] == y[y.size() - 1 - i]) ++i;
    return i;
}

// The whole lines all the texts share at the start and at the end (so big files only work on the part that changed):
// *pre bytes at the start, *suf at the end, both ending or starting at a line start.
void sharedLines(const std::vector<const std::string*>& texts, size_t* pre, size_t* suf)
{
    const std::string& x = *texts[0];
    size_t p = x.size(), shortest = x.size();
    for (const std::string* y : texts) { p = std::min(p, commonPrefix(x, *y)); shortest = std::min(shortest, y->size()); }
    while (p > 0 && x[p - 1] != '\n') --p;
    size_t q = shortest - p;
    for (const std::string* y : texts) q = std::min(q, commonSuffix(x, *y, shortest - p));
    auto startsLine = [&](size_t n) {
        for (const std::string* y : texts) if (y->size() > n && (*y)[y->size() - n - 1] != '\n') return false;
        return true;
    };
    while (q > 0 && !startsLine(q)) --q;   // the shared end starts a line in every text
    *pre = p;
    *suf = q;
}

// One clash: lines both sides changed differently. A word-by-word merge of them; if that clashes too, both versions.
std::string resolve(const std::string& base, const std::string& mine, const std::string& theirs, const std::string& eol, int* conflicts)
{
    const size_t kMaxFine = 1 << 16;
    if (base.size() <= kMaxFine && mine.size() <= kMaxFine && theirs.size() <= kMaxFine)
    {
        Result fine = mergeTokens(base, mine, theirs, false);
        if (fine.conflicts == 0) return fine.text;
    }
    ++*conflicts;
    return both(theirs, mine, eol);
}

Result mergeTokens(const std::string& b, const std::string& m, const std::string& t, bool byLines)
{
    Result r;
    if (m == t) { r.text = m; return r; }
    if (b == m) { r.text = t; return r; }
    if (b == t) { r.text = m; return r; }
    Ids ids;
    auto make = [&](const std::string& s) { Side x{ &s, byLines ? lines(s) : words(s), {} }; x.ids = ids.of(s, x.toks); return x; };
    const Side base = make(b), mine = make(m), theirs = make(t);
    const std::vector<Hunk> hm = diffSeq(base.ids, mine.ids), ht = diffSeq(base.ids, theirs.ids);
    const std::string eol = eolOf(b.empty() ? m : b);

    struct Tagged { Hunk h; bool mine; };
    std::vector<Tagged> all;
    for (const Hunk& h : hm) all.push_back({ h, true });
    for (const Hunk& h : ht) all.push_back({ h, false });
    std::stable_sort(all.begin(), all.end(), [](const Tagged& x, const Tagged& y) { return x.h.a0 != y.h.a0 ? x.h.a0 < y.h.a0 : x.h.a1 < y.h.a1; });

    size_t cursor = 0;
    for (size_t i = 0; i < all.size();)
    {
        size_t r0 = all[i].h.a0, r1 = all[i].h.a1;
        std::vector<Hunk> gm, gt;
        size_t j = i;
        for (; j < all.size(); ++j)
        {
            if (j > i && !clash(r0, r1, all[j].h.a0, all[j].h.a1)) break;
            r0 = std::min(r0, all[j].h.a0);
            r1 = std::max(r1, all[j].h.a1);
            (all[j].mine ? gm : gt).push_back(all[j].h);
        }
        i = j;
        append(r.text, b, base.toks, cursor, r0);
        cursor = r1;
        if (gt.empty()) { r.text += version(base, mine, gm, r0, r1); continue; }
        if (gm.empty()) { r.text += version(base, theirs, gt, r0, r1); continue; }
        const std::string vm = version(base, mine, gm, r0, r1), vt = version(base, theirs, gt, r0, r1);
        if (vm == vt) { r.text += vm; continue; }
        if (!byLines) { ++r.conflicts; r.text += vt; continue; }   // reported up: the caller keeps both lines
        std::string vb;
        append(vb, b, base.toks, r0, r1);
        r.text += resolve(vb, vm, vt, eol, &r.conflicts);
    }
    append(r.text, b, base.toks, cursor, base.toks.size());
    return r;
}

} // namespace

std::vector<Edit> diff(const std::string& a, const std::string& b)
{
    std::vector<Edit> out;
    if (a == b) return out;
    size_t pre = 0, suf = 0;
    sharedLines({ &a, &b }, &pre, &suf);
    if (pre || suf)
    {
        out = diff(a.substr(pre, a.size() - pre - suf), b.substr(pre, b.size() - pre - suf));
        for (Edit& e : out) e.pos += pre;
        return out;
    }
    Ids ids;
    const std::vector<Tok> ta = lines(a), tb = lines(b);
    for (const Hunk& h : diffSeq(ids.of(a, ta), ids.of(b, tb)))
    {
        const size_t as = startOf(ta, h.a0, a.size()), ae = startOf(ta, h.a1, a.size());
        const size_t bs = startOf(tb, h.b0, b.size()), be = startOf(tb, h.b1, b.size());
        const size_t la = ae - as, lb = be - bs;
        // trim what the two still share at both ends, never cutting a character or a \r\n in two
        size_t p = 0;
        while (p < la && p < lb && a[as + p] == b[bs + p]) ++p;
        while (p > 0 && (continuation(a, as + p) || continuation(b, bs + p) ||
                         (a[as + p - 1] == '\r' && ((as + p < a.size() && a[as + p] == '\n') || (bs + p < b.size() && b[bs + p] == '\n')))))
            --p;
        size_t s = 0;
        while (s < la - p && s < lb - p && a[ae - 1 - s] == b[be - 1 - s]) ++s;
        while (s > 0 && (continuation(a, ae - s) || continuation(b, be - s) ||
                         (a[ae - s] == '\n' && ((ae - s > as && a[ae - s - 1] == '\r') || (be - s > bs && b[be - s - 1] == '\r')))))
            --s;
        if (la - p - s == 0 && lb - p - s == 0) continue;
        out.push_back({ as + p, la - p - s, b.substr(bs + p, lb - p - s) });
    }
    return out;
}

std::string applyEdits(const std::string& a, const std::vector<Edit>& edits)
{
    std::string out;
    size_t pos = 0;
    for (const Edit& e : edits)
    {
        out.append(a, pos, e.pos - pos);
        out += e.text;
        pos = e.pos + e.len;
    }
    out.append(a, pos, std::string::npos);
    return out;
}

Result merge3(const std::string& base, const std::string& mine, const std::string& theirs)
{
    size_t pre = 0, suf = 0;
    sharedLines({ &base, &mine, &theirs }, &pre, &suf);
    if (!pre && !suf) return mergeTokens(base, mine, theirs, true);
    auto mid = [&](const std::string& x) { return x.substr(pre, x.size() - pre - suf); };
    Result r = mergeTokens(mid(base), mid(mine), mid(theirs), true);
    r.text = base.substr(0, pre) + r.text + base.substr(base.size() - suf);
    return r;
}

Result unite(const std::string& mine, const std::string& theirs)
{
    Result r;
    if (mine == theirs) { r.text = mine; return r; }
    Ids ids;
    const std::vector<Tok> tt = lines(theirs), tm = lines(mine);
    const std::string eol = eolOf(theirs);
    size_t cursor = 0;
    for (const Hunk& h : diffSeq(ids.of(theirs, tt), ids.of(mine, tm)))
    {
        append(r.text, theirs, tt, cursor, h.a0);
        std::string t, m;
        append(t, theirs, tt, h.a0, h.a1);
        append(m, mine, tm, h.b0, h.b1);
        if (!t.empty() && !m.empty()) ++r.conflicts;
        r.text += both(t, m, eol);
        cursor = h.a1;
    }
    append(r.text, theirs, tt, cursor, tt.size());
    return r;
}

} // namespace kex::merge
