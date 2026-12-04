// DesktopSync.cpp - "a Notepad++ for each desktop".
//
// Notepad++ runs once: a second notepad++.exe finds the running window (winmain.cpp), brings it to the
// front and hands it its files, and Windows then switches the user to whichever virtual desktop that
// window is on. With this feature a second notepad++.exe started on a desktop that has no Notepad++
// window becomes a new Notepad++ on that desktop instead (as Notepad++'s own -multiInst does), and it
// opens with a copy of the first window's tabs: the same files in the same views, the same active tabs,
// carets and scroll positions, and a copy of every untitled tab. The core writes and reads that copy
// (NPPM_KEX_SAVEDESKTOPCOPY / NPPM_KEX_LOADDESKTOPCOPY); windows never move between desktops.
// That window keeps its own session and backups for its desktop (session-desktop-<id>.xml and
// backup\desktop-<id>\ in the settings folder): unsaved text in it is backed up like in the first window,
// and the next Notepad++ started on that desktop reopens its tabs instead of copying them again.
//
// Tabs follow their window: a window can be moved to another desktop (Win+Tab), so a session belongs to its
// window, not to the desktop it was started on. Each window notes in kex.ini ([SessionDesktops]) the desktop it
// is on whenever that changes and when it closes, and holds a named mutex while its session is open. A Notepad++
// started on a desktop then opens the closed session last used there, wherever it was started; only a desktop
// without one gets a new session (with a copy of the first window's tabs). KEX > Tabs in Other Windows
// (OtherWindows.cpp) shows the unsaved tabs of every other session, by desktop, and brings them over.
#include "KexSuite.h"
#include <objbase.h>
#include <shobjidl.h>
#include <algorithm>
#include <cwchar>

namespace kex {

namespace {

const ULONG_PTR COPYDATA_KEX_TABS = 0x4B455854;   // 'KEXT': "write a copy of your tabs into this folder"
std::wstring g_pendingCopy;     // set in a new instance by desktopHandOff: the folder to open at startup
std::wstring g_handOffNote;     // what desktopHandOff did, logged once the suite is set up
std::wstring g_logName = L"kex.log";   // a window for another desktop logs to its own file
DesktopStats s_stats;

BOOL CALLBACK collectNpp(HWND h, LPARAM l)
{
    wchar_t cls[32] = {};
    if (::IsWindowVisible(h) && ::GetClassNameW(h, cls, 31) && !wcscmp(cls, L"Notepad++"))
        reinterpret_cast<std::vector<HWND>*>(l)->push_back(h);
    return TRUE;
}

ULONGLONG processStartTime(HWND h)
{
    DWORD pid = 0;
    ::GetWindowThreadProcessId(h, &pid);
    ULONGLONG t = ~0ull;
    if (HANDLE p = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid))
    {
        FILETIME c, e, k, u;
        if (::GetProcessTimes(p, &c, &e, &k, &u)) t = fileTimeValue(c);
        ::CloseHandle(p);
    }
    return t;
}

std::wstring imagePath(DWORD pid)
{
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = MAX_PATH * 2 - 1;
    HANDLE p = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"";
    if (!::QueryFullProcessImageNameW(p, 0, buf, &n)) buf[0] = 0;
    ::CloseHandle(p);
    return buf;
}

// %TEMP%\KEX-Notepad++\desktop-copy-<pid of the new instance>
std::wstring copyRoot() { return kexTempFolder() + L"\\desktop-copy-"; }

// Is one of these windows on the desktop the user is looking at? -1: cannot tell (no virtual desktop
// API, as under Wine). The self-test sets KEX_SELFTEST_OTHER_DESKTOP to 1 (none here) or 0 (all here).
int onCurrentDesktop(const std::vector<HWND>& wins, HWND* here)
{
    wchar_t env[8] = {};
    if (::GetEnvironmentVariableW(L"KEX_SELFTEST_OTHER_DESKTOP", env, 8))
    {
        *here = env[0] == L'0' ? wins.front() : nullptr;
        return *here ? 1 : 0;
    }
    HRESULT init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int result = -1;
    IVirtualDesktopManager* vdm = nullptr;
    if (SUCCEEDED(::CoCreateInstance(kCLSID_VirtualDesktopManager, nullptr, CLSCTX_ALL, kIID_IVirtualDesktopManager, reinterpret_cast<void**>(&vdm))) && vdm)
    {
        for (HWND h : wins)
        {
            BOOL on = FALSE;
            if (FAILED(vdm->IsWindowOnCurrentVirtualDesktop(h, &on))) continue;
            result = 0;
            if (on) { *here = h; result = 1; break; }
        }
        vdm->Release();
    }
    if (SUCCEEDED(init)) ::CoUninitialize();
    return result;
}

// "desktop-<id>": how kex.ini, the session files and the backup folders name a desktop
std::wstring desktopKeyOf(const GUID& id)
{
    wchar_t text[40] = {};
    swprintf(text, 40, L"%08lx-%04hx-%04hx-%02x%02x-%02x%02x%02x%02x%02x%02x", id.Data1, id.Data2, id.Data3, id.Data4[0], id.Data4[1],
             id.Data4[2], id.Data4[3], id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
    return std::wstring(L"desktop-") + text;
}


// "desktop-<id of the virtual desktop the user is on>", empty when Windows doesn't say. Explorer keeps the
// current desktop's id in the registry (per logon session on Windows 10); the foreground window's desktop
// is the fallback. The self-test names its fake desktops with KEX_SELFTEST_DESKTOP_ID.
std::wstring currentDesktopKey()
{
    wchar_t env[48] = {};
    if (::GetEnvironmentVariableW(L"KEX_SELFTEST_DESKTOP_ID", env, 48)) return std::wstring(L"desktop-") + env;
    GUID id{};
    bool found = false;
    DWORD session = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session);
    const std::wstring keys[] = {
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\SessionInfo\\" + std::to_wstring(session) + L"\\VirtualDesktops",
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VirtualDesktops" };
    for (const std::wstring& k : keys)
    {
        DWORD size = sizeof(id);
        if (::RegGetValueW(HKEY_CURRENT_USER, k.c_str(), L"CurrentVirtualDesktop", RRF_RT_REG_BINARY, nullptr, &id, &size) == ERROR_SUCCESS
            && size == sizeof(id) && id != GUID_NULL) { found = true; break; }
    }
    if (!found)
    {
        HRESULT init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IVirtualDesktopManager* vdm = nullptr;
        if (SUCCEEDED(::CoCreateInstance(kCLSID_VirtualDesktopManager, nullptr, CLSCTX_ALL, kIID_IVirtualDesktopManager, reinterpret_cast<void**>(&vdm))) && vdm)
        {
            if (HWND fg = ::GetForegroundWindow())
                found = SUCCEEDED(vdm->GetWindowDesktopId(fg, &id)) && id != GUID_NULL;
            vdm->Release();
        }
        if (SUCCEEDED(init)) ::CoUninitialize();
    }
    return found ? desktopKeyOf(id) : std::wstring();
}

// a session file with at least one tab in it (read until the first one)
bool hasSavedTabs(const std::wstring& sessionFile)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, sessionFile.c_str(), L"rb") != 0 || !f) return false;
    std::string text;
    char chunk[4096];
    bool found = false;
    for (size_t n, read = 0; !found && read < (4u << 20) && (n = fread(chunk, 1, sizeof(chunk), f)) > 0; read += n)
    {
        text.erase(0, text.size() > 5 ? text.size() - 5 : 0);   // a tag cut between two chunks
        text.append(chunk, n);
        found = text.find("<File ") != std::string::npos;
    }
    fclose(f);
    return found;
}

bool perDesktopEnabled(const wchar_t* settingsDir)
{
    std::wstring ini = std::wstring(settingsDir) + L"\\kex.ini";
    return ::GetPrivateProfileIntW(L"PerDesktop", L"Enabled", 1, ini.c_str()) != 0;
}

// ---- which window a session belongs to ----

const wchar_t kPlaces[] = L"SessionDesktops";   // kex.ini: <session key>=<desktop key> <time, hex FILETIME>
std::wstring g_settingsDir;     // set before the suite is (desktopFirstSession / desktopHandOff)
std::wstring g_ownKey;          // this window's session: "main" or "desktop-<id>[-n]"; empty: none (-nosession, -multiInst)
std::wstring g_placeWritten;    // the desktop this window last wrote

std::wstring mutexName(const std::wstring& key) { return L"Local\\KEX-Notepad++-session-" + key; }

bool isOpen(const std::wstring& key)
{
    HANDLE h = ::OpenMutexW(SYNCHRONIZE, FALSE, mutexName(key).c_str());
    if (!h) return false;
    ::CloseHandle(h);
    return true;
}

// this process has the session: the mutex stays until it ends
void claim(const std::wstring& key)
{
    static HANDLE held = nullptr;
    if (held) return;
    held = ::CreateMutexW(nullptr, FALSE, mutexName(key).c_str());
    g_ownKey = key;
    g_logName = key == L"main" ? L"kex.log" : L"kex-" + key + L".log";
}

std::wstring sessionPath(const std::wstring& dir, const std::wstring& key)
{
    return dir + (key == L"main" ? std::wstring(L"\\session.xml") : L"\\session-" + key + L".xml");
}

std::vector<SessionPlace> readPlaces(const std::wstring& dir)
{
    std::vector<SessionPlace> out;
    std::vector<wchar_t> buf(32768);
    const std::wstring ini = dir + L"\\kex.ini";
    DWORD n = ::GetPrivateProfileSectionW(kPlaces, buf.data(), static_cast<DWORD>(buf.size()), ini.c_str());
    for (const wchar_t* line = buf.data(); n && *line; line += wcslen(line) + 1)
    {
        const wchar_t* eq = wcschr(line, L'=');
        if (!eq) continue;
        SessionPlace p;
        p.key.assign(line, eq);
        std::wstring v = eq + 1;
        const size_t sp = v.find(L' ');
        p.desktop = v.substr(0, sp);
        if (sp != std::wstring::npos) p.time = wcstoull(v.c_str() + sp + 1, nullptr, 16);
        if (p.key == L"main" || p.key.compare(0, 8, L"desktop-") == 0) out.push_back(p);
    }
    return out;
}

void writePlace(const std::wstring& dir, const std::wstring& key, const std::wstring& desktop)
{
    wchar_t v[96];
    swprintf(v, 96, L"%ls %016llx", desktop.c_str(), nowTime());
    ::WritePrivateProfileStringW(kPlaces, key.c_str(), v, (dir + L"\\kex.ini").c_str());
}

// The closed session last used on this desktop ("main" or a desktop session), empty when there is none.
// A desktop's own session from before sessions followed their window counts for it when no window claimed it.
std::wstring lastClosedSessionOn(const std::wstring& dir, const std::wstring& desktop)
{
    std::wstring best;
    ULONGLONG bestTime = 0;
    bool legacyKnown = false;
    for (const SessionPlace& p : readPlaces(dir))
    {
        if (p.key == desktop) legacyKnown = true;
        if (p.desktop != desktop || (!best.empty() && p.time <= bestTime)) continue;
        if (isOpen(p.key) || !hasSavedTabs(sessionPath(dir, p.key))) continue;
        best = p.key;
        bestTime = p.time;
    }
    if (best.empty() && !legacyKnown && !isOpen(desktop) && hasSavedTabs(sessionPath(dir, desktop))) best = desktop;
    return best;
}

// a session name for a new window on this desktop: its desktop's own name, or that name and a number when
// another window (moved away, or open) has it
std::wstring newSessionOn(const std::wstring& dir, const std::wstring& desktop)
{
    for (int n = 1; n < 100; ++n)
    {
        const std::wstring key = n == 1 ? desktop : desktop + L"-" + std::to_wstring(n);
        if (!isOpen(key) && !hasSavedTabs(sessionPath(dir, key))) return key;
    }
    return std::wstring();
}

class DesktopSync : public Module {
public:
    const wchar_t* key() const override { return L"PerDesktop"; }
    const wchar_t* title() const override { return L"A Notepad++ for each desktop"; }

    bool selfCheck(std::wstring& why) override
    {
        wchar_t cls[64] = {};
        ::GetClassNameW(npp._nppHandle, cls, 63);
        // a second notepad++.exe finds Notepad++ with FindWindow(L"Notepad++") (winmain.cpp)
        if (wcscmp(cls, L"Notepad++")) { why = L"unexpected main window class"; return false; }
        DesktopProvider* p = desktopProvider();
        if (!p || !p->ok()) { why = p ? p->error() : L"no virtual desktop support"; return false; }
        return true;
    }

    bool enable() override
    {
        // state of the earlier design (one window that followed the user), no longer used
        for (const std::wstring& s : settings.sectionNames())
            if (s.compare(0, 8, L"Desktop.") == 0) settings.deleteSection(s.c_str());
        return true;
    }

    void disable() override {}
};

} // namespace

Module* createDesktopSync() { return new DesktopSync(); }

DesktopStats desktopStats() { return s_stats; }

ULONGLONG fileTimeValue(const FILETIME& ft) { return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; }

ULONGLONG nowTime()
{
    FILETIME ft;
    ::GetSystemTimeAsFileTime(&ft);
    return fileTimeValue(ft);
}

std::wstring kexTempFolder()
{
    wchar_t tmp[MAX_PATH] = {};
    ::GetTempPathW(MAX_PATH, tmp);
    std::wstring d = tmp;
    if (!d.empty() && d.back() == L'\\') d.pop_back();
    d += L"\\KEX-Notepad++";
    ::CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

void removeFolder(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE f = ::FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ::DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        } while (::FindNextFileW(f, &fd));
        ::FindClose(f);
    }
    ::RemoveDirectoryW(dir.c_str());
}

const std::wstring& logFileName() { return g_logName; }
std::wstring desktopSessionKey() { return g_ownKey == L"main" ? std::wstring() : g_ownKey; }

// The window notes the desktop it is on (READY, activation, a move, closing), so that its session reopens there.
void desktopTrackWindow(bool closing)
{
    if (g_ownKey.empty() || g_settingsDir.empty()) return;
    DesktopProvider* p = desktopProvider();
    GUID id{};
    if (!p || !p->ok() || !p->windowDesktop(npp._nppHandle, &id) || id == GUID_NULL) return;
    const std::wstring desktop = desktopKeyOf(id);
    if (!closing && desktop == g_placeWritten) return;
    writePlace(g_settingsDir, g_ownKey, desktop);
    if (desktop != g_placeWritten) log(L"per-desktop: session %ls is on %ls", g_ownKey.c_str(), desktop.c_str());
    g_placeWritten = desktop;
}

std::wstring settingsFolder() { return g_settingsDir.empty() ? settings.dir() : g_settingsDir; }
std::wstring sessionFileOf(const std::wstring& key) { return sessionPath(settingsFolder(), key); }
bool sessionIsOpen(const std::wstring& key) { return key == g_ownKey || isOpen(key); }
std::wstring desktopNow() { return currentDesktopKey(); }

// every session but this window's, with the desktop it was last on (empty when unknown) and whether it is open
std::vector<SessionPlace> otherSessions()
{
    const std::wstring dir = settingsFolder();
    std::vector<SessionPlace> out = readPlaces(dir);
    // sessions no window has noted yet: the main one, and desktop sessions from before
    auto known = [&out](const std::wstring& k) { return std::any_of(out.begin(), out.end(), [&k](const SessionPlace& p) { return p.key == k; }); };
    if (!known(L"main")) out.push_back({ L"main", L"", 0 });
    WIN32_FIND_DATAW fd;
    HANDLE f = ::FindFirstFileW((dir + L"\\session-desktop-*.xml").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE)
    {
        do
        {
            std::wstring k = fd.cFileName;
            k = k.substr(8, k.size() - 12);   // session-<k>.xml
            if (!known(k))
            {
                // a desktop session nobody noted: it was started on its own desktop, "desktop-<id>"
                out.push_back({ k, k.substr(0, 44), fileTimeValue(fd.ftLastWriteTime) });
            }
        } while (::FindNextFileW(f, &fd));
        ::FindClose(f);
    }
    out.erase(std::remove_if(out.begin(), out.end(), [](const SessionPlace& p) { return p.key == g_ownKey; }), out.end());
    for (SessionPlace& p : out) p.open = isOpen(p.key);
    return out;
}

// At NPPN_READY, before the features start: a new instance opens the copy of the first window's tabs.
void desktopLoadPendingCopy()
{
    if (!g_handOffNote.empty()) log(L"per-desktop: %ls", g_handOffNote.c_str());
    if (g_pendingCopy.empty()) return;
    s_stats.newWindow = true;
    s_stats.copiedTabs = static_cast<int>(nppMsg(NPPM_KEX_LOADDESKTOPCOPY, 0, reinterpret_cast<LPARAM>(g_pendingCopy.c_str())));
    log(L"per-desktop: opened %d copied tab(s) from %ls", s_stats.copiedTabs, g_pendingCopy.c_str());
    tokenImportCopy(g_pendingCopy);   // their bold, italic and colours
    removeFolder(g_pendingCopy);
    g_pendingCopy.clear();
}

// In the running instance (main-window subclass): a new instance on another desktop asks for the tabs.
// Returns tabs + 1, 0 when refused.
LRESULT desktopServeCopy(HWND sender, const COPYDATASTRUCT* cds)
{
    if (!cds || !cds->lpData || cds->cbData < sizeof(wchar_t) || cds->cbData > 4096) return 0;
    std::wstring dir(static_cast<const wchar_t*>(cds->lpData), cds->cbData / sizeof(wchar_t));
    while (!dir.empty() && dir.back() == L'\0') dir.pop_back();
    // only another process of this same notepad++.exe, and only into our own temporary folder
    DWORD pid = 0;
    if (!sender || !::GetWindowThreadProcessId(sender, &pid) || pid == ::GetCurrentProcessId()) return 0;
    std::wstring self = imagePath(::GetCurrentProcessId()), other = imagePath(pid);
    if (self.empty() || _wcsicmp(self.c_str(), other.c_str())) return 0;
    const std::wstring root = copyRoot();
    if (dir.size() <= root.size() || _wcsnicmp(dir.c_str(), root.c_str(), root.size())
        || dir.find_first_not_of(L"0123456789", root.size()) != std::wstring::npos)
        return 0;
    int n = static_cast<int>(nppMsg(NPPM_KEX_SAVEDESKTOPCOPY, 0, reinterpret_cast<LPARAM>(dir.c_str())));
    if (n >= 0) tokenExportCopy(dir);
    ++s_stats.served;
    s_stats.lastAction = L"copied " + std::to_wstring(n) + L" tab(s) for a new window on another desktop";
    log(L"per-desktop: %ls (pid %lu)", s_stats.lastAction.c_str(), pid);
    return n < 0 ? 0 : n + 1;
}

} // namespace kex

// Called by a second notepad++.exe from winmain.cpp, before the suite is set up (KexSuiteHost.h).
HWND kexsuite::desktopHandOff(HWND running, const wchar_t* settingsDir, wchar_t* desktopKey, int keyLen)
{
    using namespace kex;
    if (desktopKey && keyLen > 0) desktopKey[0] = 0;
    if (!running || !settingsDir || !perDesktopEnabled(settingsDir)) return running;
    std::vector<HWND> wins;
    ::EnumWindows(collectNpp, reinterpret_cast<LPARAM>(&wins));
    if (wins.empty()) return running;   // hidden in the tray: Notepad++ brings it back as usual
    HWND here = nullptr;
    int on = onCurrentDesktop(wins, &here);
    if (on < 0) return running;          // cannot tell: Notepad++'s usual behaviour
    if (on > 0) return here;             // one on this desktop: it gets the files

    // Notepad++ is open only on other desktops: this process becomes a new Notepad++ here, with the closed
    // session last used on this desktop ("main" when that is the first window's). When there is none, it gets
    // a new session of its own and starts with a copy of the first window's tabs.
    const std::wstring desktop = currentDesktopKey();
    g_settingsDir = settingsDir;
    std::wstring key = desktop.empty() ? std::wstring() : lastClosedSessionOn(g_settingsDir, desktop);
    const bool reopened = !key.empty();
    if (!reopened && !desktop.empty()) key = newSessionOn(g_settingsDir, desktop);
    if (!key.empty() && desktopKey && static_cast<int>(key.size()) < keyLen)
    {
        claim(key);
        wcscpy_s(desktopKey, keyLen, key.c_str());
        if (reopened)
        {
            g_handOffNote = L"no Notepad++ on this desktop: new window with its own session, last used here (" + key + L")";
            return nullptr;
        }
    }
    else g_logName = L"kex-" + (desktop.empty() ? std::wstring(L"desktop") : desktop) + L".log";
    HWND source = wins.front();
    ULONGLONG oldest = processStartTime(source);
    for (HWND h : wins)
    {
        ULONGLONG t = processStartTime(h);
        if (t < oldest) { oldest = t; source = h; }
    }
    std::wstring dir = copyRoot() + std::to_wstring(::GetCurrentProcessId());
    ::CreateDirectoryW(dir.c_str(), nullptr);
    // the receiver checks the sender is this same notepad++.exe, as Notepad++ does for its own WM_COPYDATA
    HWND sender = ::CreateWindowExW(0, L"Static", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    COPYDATASTRUCT cds{};
    cds.dwData = COPYDATA_KEX_TABS;
    cds.cbData = static_cast<DWORD>((dir.size() + 1) * sizeof(wchar_t));
    cds.lpData = const_cast<wchar_t*>(dir.c_str());
    DWORD_PTR result = 0;
    LRESULT sent = ::SendMessageTimeoutW(source, WM_COPYDATA, reinterpret_cast<WPARAM>(sender), reinterpret_cast<LPARAM>(&cds),
                                         SMTO_ABORTIFHUNG | SMTO_BLOCK, 10000, &result);
    if (sender) ::DestroyWindow(sender);
    DWORD pid = 0;
    ::GetWindowThreadProcessId(source, &pid);
    if (sent && result > 0)
    {
        g_pendingCopy = dir;
        g_handOffNote = L"no Notepad++ on this desktop: new window with " + std::to_wstring(static_cast<long long>(result) - 1)
                      + L" tab(s) copied from pid " + std::to_wstring(pid) + L" (session " + (key.empty() ? std::wstring(L"none") : key) + L")";
    }
    else
    {
        removeFolder(dir);
        g_handOffNote = L"no Notepad++ on this desktop: new window; pid " + std::to_wstring(pid) + L" sent no tabs";
    }
    return nullptr;
}

// Called by the first notepad++.exe from winmain.cpp, before it loads its session (KexSuiteHost.h).
bool kexsuite::desktopFirstSession(const wchar_t* settingsDir, wchar_t* key, int keyLen)
{
    using namespace kex;
    if (!settingsDir || !key || keyLen <= 0) return false;
    key[0] = 0;
    g_settingsDir = settingsDir;
    std::wstring chosen;
    if (perDesktopEnabled(settingsDir))
    {
        const std::wstring desktop = currentDesktopKey();
        if (!desktop.empty()) chosen = lastClosedSessionOn(g_settingsDir, desktop);
    }
    if (chosen.empty() || static_cast<int>(chosen.size()) >= keyLen) chosen = L"main";
    claim(chosen);
    if (chosen == L"main") return false;
    wcscpy_s(key, keyLen, chosen.c_str());
    g_handOffNote = L"first window: the session last used on this desktop (" + chosen + L")";
    return true;
}
