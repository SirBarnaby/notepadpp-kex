// DocSync.cpp - "A file open in several windows is the same everywhere".
//
// Each desktop has its own Notepad++ (DesktopSync.cpp), so the same file can be open in several windows at once, each
// with its own copy of the text. Without this, a save in one window makes the others ask "reload and lose your
// changes?", and either answer loses someone's edits; a window that was asleep or busy overwrites newer text with older.
//
// With it, every window with a file open keeps that file's text the same as the others, as it is typed:
//   - One shared state per file (%TEMP%\KEX-Notepad++\sync\<id>.kexsync, id = the settings folder and the path):
//     the text everybody agrees on, its revision, the revision that is on disk and the file's time then, and the
//     file's token styles. A named mutex per file guards it; every window that has the file open holds it, so the
//     first window to open the file (the mutex is new) knows the state left from before is stale and starts it afresh.
//   - Each window remembers the revision its text came from and that text (its base). Synchronising a file is one
//     step, under the mutex: if the shared revision is the window's own, its edits since (if any) become the next
//     revision; if another window moved it on, the window takes that text, after a three-way merge with its own
//     edits since its base when it has some (TextMerge.cpp: edits to different places both stay; the same words
//     changed differently keep both lines, so nothing is ever lost, and the window says so).
//   - It runs a moment after an edit, when another window posts that it changed something, before a save, on close,
//     and once a second (so a window that was asleep or hung catches up on its own). While no other live window has
//     the file open (each holds a named "slot" mutex), typing and the poll do nothing: the edits stay marked and go
//     out the moment another window opens it, so a file open in one window costs nothing.
//   - A save sets the revision that is on disk. Another window at that revision marks its copy saved too, and the core
//     asks before offering to reload a changed file (kexsuite::fileChangedOnDisk): a save by another window with the
//     same text is no change at all, so there is no question and no reload.
//   - Token styles (colours, bold, italic: TokenStyles.cpp) go with the text the same way, the last change winning.
#include "KexSuite.h"
#include "TextMerge.h"
#include <map>
#include <cstring>
#include <cwchar>

namespace kex {

namespace {

const size_t kMaxBytes = 32u << 20;          // larger files are not kept in step (logged)
const DWORD kLockMs = 1500;                  // waiting for another window holding a file's state
const UINT_PTR TIMER_SOON = 1, TIMER_POLL = 2;
const UINT kSoonMs = 120, kPollMs = 1000;
const char kMagic[8] = { 'K', 'E', 'X', 'S', 'Y', 'N', 'C', '1' };
const wchar_t kWindowName[] = L"KexDocSync";
const UINT WM_DOCSYNC_CHANGED = WM_APP + 90;   // posted by another window that changed a shared file

// the start of a file's shared state, followed by the text and the styles (UTF-8, TokenStyles' store format)
struct Header {
    char magic[8];
    unsigned long long rev, cleanRev, diskStamp, stylesRev;   // cleanRev: the revision on disk (0: none), diskStamp its file time
    unsigned long long textLen, stylesLen;
    unsigned codePage, encoding, writer, sum;
};

struct Shared {
    Header h{};
    std::string text, styles;
};

unsigned fnv(const char* p, size_t n, unsigned h = 2166136261u)
{
    for (size_t i = 0; i < n; ++i) { h ^= static_cast<unsigned char>(p[i]); h *= 16777619u; }
    return h;
}
unsigned fnv(const std::string& a) { return fnv(a.data(), a.size()); }
unsigned fnv(const std::string& a, const std::string& b) { return fnv(b.data(), b.size(), fnv(a)); }

unsigned long long fnv64(const std::wstring& s)
{
    unsigned long long h = 1469598103934665603ull;
    for (wchar_t c : s) { h ^= static_cast<unsigned long long>(c); h *= 1099511628211ull; }
    return h;
}

std::string utf8(const std::wstring& w)
{
    if (w.empty()) return std::string();
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring wide(const std::string& s)
{
    if (s.empty()) return std::wstring();
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

unsigned long long fileStamp(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA a{};
    return ::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) ? fileTimeValue(a.ftLastWriteTime) : 0;
}

DocSyncStats s_stats;

const std::wstring& syncFolder()
{
    static const std::wstring d = [] { std::wstring f = kexTempFolder() + L"\\sync"; ::CreateDirectoryW(f.c_str(), nullptr); return f; }();
    return d;
}

std::wstring mutexName(const std::wstring& id) { return L"Local\\KEX-Notepad++-sync-" + id; }
// A window with the file open holds one of these; a name exists only while some live window holds it, so a window
// that crashed or ended is never counted.
const int kSlots = 32;
std::wstring slotName(const std::wstring& id, int n) { return mutexName(id) + L"-w" + std::to_wstring(n); }

// ---- reading and writing a file's shared state ----

bool readAll(HANDLE f, void* buf, size_t n)
{
    auto* p = static_cast<char*>(buf);
    while (n)
    {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(n, 1u << 24));
        if (!::ReadFile(f, p, want, &got, nullptr) || got == 0) return false;
        p += got; n -= got;
    }
    return true;
}

HANDLE openShared(const std::wstring& file)
{
    return ::CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool readHeader(const std::wstring& file, Header& h)
{
    HANDLE f = openShared(file);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool ok = readAll(f, &h, sizeof(h)) && !memcmp(h.magic, kMagic, sizeof(kMagic));
    ::CloseHandle(f);
    return ok;
}

// false: missing or damaged (a window that ended while writing it): the reader starts it again from its own text
bool readShared(const std::wstring& file, Shared& s)
{
    HANDLE f = openShared(file);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = readAll(f, &s.h, sizeof(s.h)) && !memcmp(s.h.magic, kMagic, sizeof(kMagic)) && s.h.textLen <= kMaxBytes && s.h.stylesLen <= kMaxBytes;
    if (ok)
    {
        s.text.assign(static_cast<size_t>(s.h.textLen), '\0');
        s.styles.assign(static_cast<size_t>(s.h.stylesLen), '\0');
        ok = (s.text.empty() || readAll(f, &s.text[0], s.text.size())) && (s.styles.empty() || readAll(f, &s.styles[0], s.styles.size()))
             && fnv(s.text, s.styles) == s.h.sum;
    }
    ::CloseHandle(f);
    return ok;
}

// written whole to a new file that then takes the old one's place, so a reader never sees half of it
bool writeShared(const std::wstring& file, Shared& s)
{
    memcpy(s.h.magic, kMagic, sizeof(kMagic));
    s.h.textLen = s.text.size();
    s.h.stylesLen = s.styles.size();
    s.h.writer = ::GetCurrentProcessId();
    s.h.sum = fnv(s.text, s.styles);
    const std::wstring tmp = file + L"." + std::to_wstring(::GetCurrentProcessId());
    HANDLE f = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    auto put = [&](const void* p, size_t n) {
        const char* c = static_cast<const char*>(p);
        while (ok && n)
        {
            DWORD done = 0;
            const DWORD want = static_cast<DWORD>(std::min<size_t>(n, 1u << 24));
            ok = ::WriteFile(f, c, want, &done, nullptr) && done == want;
            c += done; n -= done;
        }
    };
    put(&s.h, sizeof(s.h));
    put(s.text.data(), s.text.size());
    put(s.styles.data(), s.styles.size());
    ::CloseHandle(f);
    for (int i = 0; ok && i < 20; ++i)
    {
        if (::MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) { ++s_stats.writes; return true; }
        ::Sleep(5);   // a reader has it open for a moment
    }
    ::DeleteFileW(tmp.c_str());
    return false;
}

// ---- a document's text in this window ----

HWND g_hidden = nullptr;   // a Scintilla of our own, for documents no view shows

sptr_t docOfBuffer(intptr_t buffer) { return static_cast<sptr_t>(nppMsg(NPPM_KEX_GETBUFFERDOC, static_cast<WPARAM>(buffer), 0)); }

// f(h) with a Scintilla that has the document: a view showing it, or our hidden one
template <class F> bool withDoc(sptr_t doc, F f)
{
    if (!doc) return false;
    for (int v = 0; v < views.count(); ++v)
    {
        HWND h = views.sci(v);
        if (h && static_cast<sptr_t>(::SendMessageW(h, SCI_GETDOCPOINTER, 0, 0)) == doc) { f(h); return true; }
    }
    if (!g_hidden) g_hidden = ::CreateWindowExW(0, L"Scintilla", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hInst, nullptr);
    if (!g_hidden) return false;
    ::SendMessageW(g_hidden, SCI_SETDOCPOINTER, 0, doc);
    f(g_hidden);
    ::SendMessageW(g_hidden, SCI_SETDOCPOINTER, 0, 0);
    return true;
}

struct DocText { std::string text; bool modified = false; int codePage = 0; bool ok = false, tooBig = false; };

DocText readDoc(intptr_t buffer)
{
    DocText t;
    withDoc(docOfBuffer(buffer), [&](HWND h)
    {
        const SciDirect s(h);
        const size_t len = static_cast<size_t>(s(SCI_GETLENGTH));
        if (len > kMaxBytes) { t.tooBig = true; return; }
        const char* p = reinterpret_cast<const char*>(s(SCI_GETCHARACTERPOINTER));
        if (!p && len) return;
        t.text.assign(p ? p : "", len);
        t.codePage = static_cast<int>(s(SCI_GETCODEPAGE));
        t.ok = true;
    });
    // Notepad++'s own unsaved flag, not Scintilla's: a tab restored from Notepad++'s backup is unsaved at Scintilla's save point
    t.modified = (nppMsg(NPPM_KEX_SYNCEDBUFFER, static_cast<WPARAM>(buffer), 0) & 2) != 0;
    return t;
}

// a fingerprint of the text (the same as fnv(text)), 0 when it is longer than maxLen
unsigned docSum(intptr_t buffer, size_t maxLen)
{
    unsigned sum = 0;
    withDoc(docOfBuffer(buffer), [&](HWND h)
    {
        const SciDirect s(h);
        const size_t len = static_cast<size_t>(s(SCI_GETLENGTH));
        const char* p = len <= maxLen ? reinterpret_cast<const char*>(s(SCI_GETCHARACTERPOINTER)) : nullptr;
        if (p || !len) sum = fnv(p ? p : "", len);
    });
    return sum;
}

// the file time of the text Notepad++ last loaded or saved for this buffer
unsigned long long bufferStamp(intptr_t buffer)
{
    return static_cast<unsigned long long>(nppMsg(NPPM_KEX_SYNCEDBUFFER, static_cast<WPARAM>(buffer), KEX_SYNCED_GETTIME));
}

// ---- the files of this window ----

struct Doc {
    intptr_t buffer = 0;
    std::wstring path, id, file;    // the file's path, its id, its shared state's file
    HANDLE mutex = nullptr;         // held while the file is open here
    HANDLE slot = nullptr;          // this window's mark that it has the file open: one of kSlots named mutexes
    int slotNo = -1;
    bool joined = false, skip = false;
    unsigned long long rev = 0;     // the shared revision this window's text came from
    std::string base;               // that text
    unsigned baseSum = 0;
    unsigned long long cleanRev = 0;   // the revision on disk, as last seen
    unsigned long long stylesRev = 0;
    std::wstring styles;            // the styles as of stylesRev
    bool edited = false;            // edited here since the last sync
    bool stylesTouched = false;
    double lastLog = -1e9;
};

std::map<intptr_t, Doc> g_docs;
bool g_running = false;
bool g_paused = false;          // self-test
bool g_applying = false;        // putting another window's text or styles in: not an edit of ours
HWND g_wnd = nullptr;

void schedule(UINT ms) { if (g_wnd) ::SetTimer(g_wnd, TIMER_SOON, ms, nullptr); }

// the other windows' DocSync, by their message windows' name: a shared file changed, have a look
void notifyOthers()
{
    for (HWND h = nullptr; (h = ::FindWindowExW(HWND_MESSAGE, h, nullptr, kWindowName)) != nullptr;)
        if (h != g_wnd) ::PostMessageW(h, WM_DOCSYNC_CHANGED, 0, 0);
}

class Lock {
public:
    // owned: the mutex was just created owned by this thread
    Lock(HANDLE m, bool owned) : _m(m)
    {
        const DWORD r = owned ? WAIT_OBJECT_0 : m ? ::WaitForSingleObject(m, kLockMs) : WAIT_FAILED;
        _held = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;   // abandoned: a window ended while holding it; the state is whole anyway
    }
    ~Lock() { if (_held) ::ReleaseMutex(_m); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    bool held() const { return _held; }
private:
    HANDLE _m;
    bool _held = false;
};

void logDoc(Doc& d, const wchar_t* what, bool always = false)
{
    const double now = nowMs();
    if (!always && now - d.lastLog < 5000) return;
    d.lastLog = now;
    log(L"same file in several windows: %ls %ls", what, d.path.c_str());
}

// what this window's buffer is after taking text: saved when it is the revision on disk, else unsaved
void settleState(Doc& d, const Header& h)
{
    if (h.cleanRev && h.cleanRev == d.rev && fileStamp(d.path) == h.diskStamp)
    {
        withDoc(docOfBuffer(d.buffer), [](HWND s) { ::SendMessageW(s, SCI_SETSAVEPOINT, 0, 0); });
        nppMsg(NPPM_KEX_SYNCEDBUFFER, static_cast<WPARAM>(d.buffer), KEX_SYNCED_ONDISK | KEX_SYNCED_SETDIRTY);
        logDoc(d, L"saved in another window, so saved here too:", true);
    }
    else nppMsg(NPPM_KEX_SYNCEDBUFFER, static_cast<WPARAM>(d.buffer), KEX_SYNCED_SETDIRTY | KEX_SYNCED_DIRTY);
}

// this window's buffer becomes `to` (it is `from` now), in few small replacements, as one undo step
void applyText(Doc& d, const std::string& from, const std::string& to)
{
    const std::vector<merge::Edit> edits = merge::diff(from, to);
    if (edits.empty()) return;
    g_applying = true;
    withDoc(docOfBuffer(d.buffer), [&](HWND h)
    {
        const SciDirect s(h);
        const bool ro = s(SCI_GETREADONLY) != 0;
        if (ro) s(SCI_SETREADONLY, 0);
        s(SCI_BEGINUNDOACTION);
        for (auto e = edits.rbegin(); e != edits.rend(); ++e)   // from the end, so the positions before stay right
        {
            s(SCI_SETTARGETRANGE, static_cast<uptr_t>(e->pos), static_cast<sptr_t>(e->pos + e->len));
            s(SCI_REPLACETARGET, static_cast<uptr_t>(e->text.size()), reinterpret_cast<sptr_t>(e->text.data()));
        }
        s(SCI_ENDUNDOACTION);
        if (ro) s(SCI_SETREADONLY, 1);
    });
    g_applying = false;
    
}

void keepBase(Doc& d, unsigned long long rev, const std::string& text)
{
    d.rev = rev;
    d.base = text;
    d.baseSum = fnv(text);
    d.edited = false;
}

// This window's buffer is saved (as Notepad++ sees it) and has the shared text: that revision is the one on disk.
bool claimClean(Shared& out, intptr_t buffer, const DocText& mine)
{
    if (mine.modified || mine.text != out.text) return false;
    const unsigned long long stamp = bufferStamp(buffer);
    if (!stamp || (out.h.cleanRev == out.h.rev && out.h.diskStamp == stamp)) return false;
    out.h.cleanRev = out.h.rev;
    out.h.diskStamp = stamp;
    return true;
}

void conflictNote(Doc& d, int conflicts)
{
    s_stats.conflicts += conflicts;
    logDoc(d, (std::to_wstring(conflicts) + L" place(s) changed in two windows at once, both versions kept:").c_str(), true);
    showNote(L"KEX: " + fileNameOf(d.path) + L" was changed in two windows at once. Where both changed the same words, both versions are kept.", 9000);
}

// The text everyone should have, from the shared state and this window's text, when this window joins a file that is
// open elsewhere already. Without a common revision the file on disk tells who has edits.
std::string joinText(Doc& d, const Shared& sh, const DocText& mine, int* conflicts)
{
    if (mine.text == sh.text) return mine.text;
    const bool sharedOnDisk = sh.h.cleanRev == sh.h.rev && sh.h.diskStamp == fileStamp(d.path);
    if (!mine.modified && sh.h.cleanRev == sh.h.rev && !sharedOnDisk) return mine.text;   // the file changed since: this is newer
    if (!mine.modified) return sh.text;                       // the others have edits not saved yet
    if (sharedOnDisk) return mine.text;                       // the others have the file as saved; these edits are on top
    const merge::Result r = merge::unite(mine.text, sh.text); // both have edits and nothing in common is known
    *conflicts = r.conflicts;
    return r.text;
}

void takeSlot(Doc& d)
{
    for (int n = 0; n < kSlots && !d.slot; ++n)
    {
        HANDLE h = ::CreateMutexW(nullptr, FALSE, slotName(d.id, n).c_str());
        if (h && ::GetLastError() == ERROR_ALREADY_EXISTS) { ::CloseHandle(h); continue; }
        d.slot = h;
        d.slotNo = n;
    }
}

// no other live window has the file open (with every slot taken, some other window has)
bool alone(const Doc& d)
{
    if (!d.slot) return false;
    for (int n = 0; n < kSlots; ++n)
    {
        if (n == d.slotNo) continue;
        HANDLE h = ::OpenMutexW(SYNCHRONIZE, FALSE, slotName(d.id, n).c_str());
        if (h) { ::CloseHandle(h); return false; }
    }
    return true;
}

// One file: this window and the shared state agree afterwards (or it tries again later). Returns true if it wrote
// or joined (the others have a look).
bool syncDoc(Doc& d)
{
    if (d.skip || g_paused || !docOfBuffer(d.buffer)) return false;
    bool created = false;
    if (!d.mutex)
    {
        d.mutex = ::CreateMutexW(nullptr, TRUE, mutexName(d.id).c_str());
        if (!d.mutex) { d.skip = true; return false; }
        created = ::GetLastError() != ERROR_ALREADY_EXISTS;   // no other window has this file open: what is stored is stale
        takeSlot(d);
    }
    const Lock lock(d.mutex, created);
    if (!lock.held()) return false;   // another window is busy with it: the next round

    const DocText mine = readDoc(d.buffer);
    if (!mine.ok)
    {
        if (mine.tooBig) { d.skip = true; logDoc(d, L"too large to keep in step (over 32 MB), left as it is:", true); }
        return false;
    }
    const unsigned encoding = static_cast<unsigned>(nppMsg(NPPM_GETBUFFERENCODING, static_cast<WPARAM>(d.buffer), 0));
    Shared sh;
    const bool have = !created && readShared(d.file, sh);
    if (have && (sh.h.codePage != static_cast<unsigned>(mine.codePage) || sh.h.encoding != encoding))
    {
        d.skip = true;
        logDoc(d, L"open with another encoding in another window, so not kept in step:", true);
        return false;
    }
    const bool stylesOn = tokenSyncOn();

    if (!have)
    {
        // the first window with this file (or the state was lost): it starts the state from its own text. Revisions
        // start from the time, so they never repeat one a window still remembers.
        Shared out;
        out.h.rev = nowTime();
        out.h.codePage = static_cast<unsigned>(mine.codePage);
        out.h.encoding = encoding;
        out.text = mine.text;
        claimClean(out, d.buffer, mine);
        if (stylesOn) { out.styles = utf8(tokenSyncSnapshot(d.buffer)); out.h.stylesRev = out.h.rev; }
        if (!writeShared(d.file, out)) return false;
        keepBase(d, out.h.rev, out.text);
        d.cleanRev = out.h.cleanRev;
        d.stylesRev = out.h.stylesRev;
        d.styles = wide(out.styles);
        d.stylesTouched = false;
        if (!d.joined) { d.joined = true; logDoc(d, L"kept in step with other windows:", true); }
        return true;
    }

    std::string target;
    int conflicts = 0;
    const bool joining = !d.joined;
    if (joining)
    {
        target = joinText(d, sh, mine, &conflicts);
        d.joined = true;
        logDoc(d, L"joined the other window(s) with this file:", true);
    }
    else if (sh.h.rev == d.rev)
        target = mine.text;   // nobody else changed it: this window's edits (if any) are the next revision
    else if (mine.text == d.base)
        target = sh.text;     // only the others changed it
    else
    {
        const merge::Result r = merge::merge3(d.base, mine.text, sh.text);
        target = r.text;
        conflicts = r.conflicts;
        
        logDoc(d, L"merged edits made in two windows at once:", true);
    }

    Shared out = sh;
    bool wrote = false;
    if (target != sh.text)
    {
        out.text = target;
        out.h.rev = sh.h.rev + 1;
        wrote = true;
        
    }
    const bool took = target != mine.text;
    if (took) { applyText(d, mine.text, target); logDoc(d, L"took the other window's edits:"); }

    // styles: a change here goes out, else the others' come in
    if (stylesOn)
    {
        const std::wstring now = (d.stylesTouched || d.stylesRev != sh.h.stylesRev) ? tokenSyncSnapshot(d.buffer) : d.styles;
        const std::wstring theirs = wide(sh.styles);
        if (d.stylesTouched && now != d.styles && now != theirs)
        {
            out.styles = utf8(now);
            out.h.stylesRev = sh.h.stylesRev + 1;
            wrote = true;
            
        }
        else if (sh.h.stylesRev != d.stylesRev && now != theirs)
        {
            g_applying = true;
            tokenSyncApply(d.buffer, theirs);
            g_applying = false;
            
        }
    }
    if (!took && claimClean(out, d.buffer, mine)) wrote = true;

    if (wrote && !writeShared(d.file, out))
    {
        // not shared: this window's text (with the others' in it) goes out next round, from the shared text as base
        keepBase(d, sh.h.rev, sh.text);
        d.edited = true;
        return false;
    }
    keepBase(d, out.h.rev, target);
    d.cleanRev = out.h.cleanRev;
    d.stylesTouched = false;
    d.stylesRev = out.h.stylesRev;
    d.styles = wide(out.styles);
    if (took || (mine.modified && out.h.cleanRev == d.rev)) settleState(d, out.h);
    if (conflicts) conflictNote(d, conflicts);
    return wrote || joining;
}

void syncAndNotify(Doc& d) { if (syncDoc(d)) notifyOthers(); }

std::wstring idOf(const std::wstring& path)
{
    std::wstring key = settings.dir() + L"|" + path;
    ::CharLowerBuffW(&key[0], static_cast<DWORD>(key.size()));
    wchar_t hex[20];
    swprintf(hex, 20, L"%016llx", fnv64(key));
    return hex;
}

bool isFile(const std::wstring& path) { return path.find(L'\\') != std::wstring::npos || path.find(L'/') != std::wstring::npos; }

void leave(Doc& d)
{
    if (!d.mutex) return;
    if (d.slot) { ::CloseHandle(d.slot); d.slot = nullptr; d.slotNo = -1; }
    ::CloseHandle(d.mutex);
    d.mutex = nullptr;
    // the last window with the file: its state goes (a window opening it in the meantime starts it again)
    HANDLE still = ::OpenMutexW(SYNCHRONIZE, FALSE, mutexName(d.id).c_str());
    if (still) ::CloseHandle(still);
    else ::DeleteFileW(d.file.c_str());
}

// this window has the buffer open: keep it in step (a file, not an untitled tab)
Doc* track(intptr_t buffer)
{
    if (!buffer) return nullptr;
    const std::wstring path = bufferPath(buffer);
    auto it = g_docs.find(buffer);
    if (it != g_docs.end())
    {
        if (it->second.path == path) return &it->second;
        leave(it->second);   // saved under another name: it is another file now
        g_docs.erase(it);
    }
    if (!isFile(path)) return nullptr;
    Doc& d = g_docs[buffer];
    d.buffer = buffer;
    d.path = path;
    d.id = idOf(path);
    d.file = syncFolder() + L"\\" + d.id + L".kexsync";
    s_stats.files = static_cast<int>(g_docs.size());
    return &d;
}

void untrack(intptr_t buffer)
{
    auto it = g_docs.find(buffer);
    if (it == g_docs.end()) return;
    leave(it->second);
    g_docs.erase(it);
    s_stats.files = static_cast<int>(g_docs.size());
}

void trackAllOpen()
{
    for (int v = 0; v < views.count(); ++v)
        for (int i = 0, n = views.nbFiles(v); i < n; ++i)
            if (Doc* d = track(views.bufferId(v, i))) syncDoc(*d);
}

// every file: those edited here, those another window moved on, those whose text changed without us seeing it
void syncAll(bool everything)
{
    static bool busy = false;
    if (busy) { schedule(15); return; }
    struct Busy { Busy() { busy = true; } ~Busy() { busy = false; } } guard;
    bool wrote = false;
    for (auto& kv : g_docs)
    {
        Doc& d = kv.second;
        if (d.skip || (!everything && d.joined && alone(d))) continue;   // its edits stay marked until another window has it
        bool due = everything || d.edited || d.stylesTouched || !d.joined;
        if (!due)
        {
            Header h{};
            due = !readHeader(d.file, h) || h.rev != d.rev || h.stylesRev != d.stylesRev || h.cleanRev != d.cleanRev;
        }
        if (!due)   // an edit no notification told us about (Replace All in All Opened Documents, a reload)
        {
            const unsigned sum = docSum(d.buffer, 4u << 20);
            due = sum && sum != d.baseSum;
        }
        if (due && syncDoc(d)) wrote = true;
    }
    if (wrote) notifyOthers();
}

// old states nobody holds any more (left by windows that ended without closing their files), older than a day
void sweep()
{
    const std::wstring dir = syncFolder();
    WIN32_FIND_DATAW fd;
    HANDLE f = ::FindFirstFileW((dir + L"\\*.kexsync*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    const unsigned long long dayAgo = nowTime() - 864000000000ull;
    do
    {
        if (fileTimeValue(fd.ftLastWriteTime) > dayAgo) continue;
        const std::wstring name = fd.cFileName;
        HANDLE m = ::OpenMutexW(SYNCHRONIZE, FALSE, mutexName(name.substr(0, 16)).c_str());
        if (m) { ::CloseHandle(m); continue; }
        ::DeleteFileW((dir + L"\\" + name).c_str());
    } while (::FindNextFileW(f, &fd));
    ::FindClose(f);
}

class DocSync : public Module, public MsgWindow {
public:
    const wchar_t* key() const override { return L"DocSync"; }
    const wchar_t* title() const override { return L"Same file in several windows: one text"; }

    bool selfCheck(std::wstring& why) override
    {
        if (!views.patched()) { why = L"needs the KEX Notepad++"; return false; }
        return true;
    }

    bool enable() override
    {
        if (!createMsgWindow(kWindowName)) return false;
        g_wnd = hwnd();
        g_running = true;
        sweep();
        trackAllOpen();
        notifyOthers();
        ::SetTimer(g_wnd, TIMER_POLL, kPollMs, nullptr);
        return true;
    }

    void disable() override
    {
        if (g_running) { try { syncAll(true); } catch (...) { log(L"same file in several windows: exception in the last sync"); } }
        g_running = false;
        for (auto& kv : g_docs) leave(kv.second);
        g_docs.clear();
        s_stats.files = 0;
        if (g_wnd) { ::KillTimer(g_wnd, TIMER_SOON); ::KillTimer(g_wnd, TIMER_POLL); }
        g_wnd = nullptr;
        destroyMsgWindow();
        if (g_hidden) { ::DestroyWindow(g_hidden); g_hidden = nullptr; }
    }

    void onNotify(SCNotification* n) override
    {
        const intptr_t buffer = static_cast<intptr_t>(n->nmhdr.idFrom);
        switch (n->nmhdr.code)
        {
        case SCN_MODIFIED:
            if (!g_applying && (n->modificationType & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT)))
            {
                const int v = views.viewOf(static_cast<HWND>(n->nmhdr.hwndFrom));
                auto it = v >= 0 ? g_docs.find(views.bufferId(v, views.currentIndex(v))) : g_docs.end();
                if (it != g_docs.end() && !it->second.edited)
                {
                    // a moment after typing stops; longer for a big file, whose whole text is shared each time
                    const LRESULT len = ::SendMessageW(static_cast<HWND>(n->nmhdr.hwndFrom), SCI_GETLENGTH, 0, 0);
                    it->second.edited = true;
                    schedule(kSoonMs + static_cast<UINT>(std::min<LRESULT>(len / 16384, 3000)));
                }
            }
            break;
        case NPPN_FILEOPENED:
        case NPPN_BUFFERACTIVATED:
        case NPPN_FILERENAMED:
            if (Doc* d = track(buffer)) if (!d->joined) syncAndNotify(*d);
            break;
        case NPPN_FILEBEFORESAVE:   // the others' latest edits go into what is saved
        case NPPN_FILESAVED:        // its revision is the one on disk now (syncDoc notes that when it is saved and in step)
        case NPPN_FILEBEFORECLOSE:
            if (Doc* d = track(buffer)) syncAndNotify(*d);
            break;
        case NPPN_FILECLOSED:
            untrack(buffer);
            break;
        case NPPN_BEFORESHUTDOWN:
            syncAll(true);
            break;
        default:
            break;
        }
    }

protected:
    LRESULT onMessage(UINT m, WPARAM w, LPARAM l) override
    {
        if (m == WM_TIMER && (w == TIMER_SOON || w == TIMER_POLL))
        {
            if (w == TIMER_SOON) ::KillTimer(hwnd(), TIMER_SOON);
            try { syncAll(false); } catch (...) { log(L"same file in several windows: exception while syncing"); }
            return 0;
        }
        if (m == WM_DOCSYNC_CHANGED)   // at once: a timer waits while the window has anything else to do, painting included
        {
            try { syncAll(false); } catch (...) { log(L"same file in several windows: exception while syncing"); }
            return 0;
        }
        return MsgWindow::onMessage(m, w, l);
    }
};

} // namespace

Module* createDocSync() { return new DocSync(); }

void docSyncStylesChanged(sptr_t doc)
{
    if (!g_running || g_applying || !doc) return;
    for (auto& kv : g_docs)
        if (docOfBuffer(kv.first) == doc) { kv.second.stylesTouched = true; schedule(kSoonMs); }
}

DocSyncStats docSyncStats() { return s_stats; }
void docSyncTestPause(bool on) { g_paused = on; if (!on) schedule(1); }
void docSyncNow() { if (g_running) syncAll(true); }

} // namespace kex

// The core, before it offers to reload a file that changed on disk (KexSuiteHost.h).
bool kexsuite::fileChangedOnDisk(void* bufferId)
{
    using namespace kex;
    if (!g_running || g_paused || !bufferId) return false;
    try
    {
        auto it = g_docs.find(reinterpret_cast<intptr_t>(bufferId));
        if (it == g_docs.end() || it->second.skip) return false;
        Doc& d = it->second;
        syncAndNotify(d);
        Header h{};
        if (!d.joined || !readHeader(d.file, h) || !h.cleanRev || h.diskStamp != fileStamp(d.path)) return false;
        // a window with this file saved it: this window has that revision (or its own edits merged on top of it)
        ++s_stats.reloadsSaved;
        logDoc(d, L"changed on disk by another window with it open, nothing to reload:", true);
        return true;
    }
    catch (...) { return false; }
}
