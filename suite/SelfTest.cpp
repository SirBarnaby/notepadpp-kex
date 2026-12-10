// SelfTest.cpp - scripted self-test, run only with -pluginMessage="KexSuite_selftest=1".
//
// Timer-driven steps (like the feasibility spike). Every result is logged as PASS/FAIL/INFO to
// <testdir>\selftest-log.txt. "SHOT n name" lines ask the harness (test/run-selftest.sh) for a
// screenshot; the step machine waits for <testdir>\ackN before going on.
// Optional argument: KexSuite_testdir=C:\path (default: <plugin config dir>\KexSuite-selftest).
// KexSuite_demo=all (or scene names) records the README's GIFs instead of testing (see addDemoSteps).
#include "Overlay.h"
#include "Effects.h"
#include "KexSuiteRes.h"
#include "KexScintilla.h"
#include "preference_rc.h"
#include "SciLexer.h"
#include <functional>
#include <cstdio>
#include <cstdarg>
#include <cwchar>
#include <cmath>
#include <utility>
#include <atomic>

namespace kex {

namespace {

FILE* g_tlog = nullptr;
std::wstring g_dir;
int g_pass = 0, g_fail = 0, g_shotN = 0, g_waitAck = 0;
std::vector<std::function<int()>> g_steps;
size_t g_idx = 0;
double g_nextAt = 0;
bool g_inStep = false, g_done = false;
std::function<bool()> g_until;
double g_untilDeadline = 0;
bool g_untilOk = false;
int g_globalModified = 0;

HWND g_testWnd = nullptr;        // helper window: "another program" hotkey owner, menu tracking
PROCESS_INFORMATION g_other{};    // Wine's notepad.exe, the "previously active window"
HWND g_otherWnd = nullptr;
std::string g_noteText;           // the quick note's text, put back after the indentation test
RECT g_noteGlideMid{};             // where the note was partway through its glide back to the middle
bool g_noteGlided = false;
HWND g_testShell = nullptr;        // a stand-in for Explorer's desktop window under Wine

// A plain window registered as the shell's desktop window, at the bottom of the windows, as Progman is.
HWND makeTestShell()
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"KexTestShell";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BACKGROUND + 1);
    ::RegisterClassW(&wc);
    HWND h = ::CreateWindowExW(0, wc.lpszClassName, L"Program Manager", WS_POPUP, 0, 0, ::GetSystemMetrics(SM_CXSCREEN),
                               ::GetSystemMetrics(SM_CYSCREEN), nullptr, nullptr, wc.hInstance, nullptr);
    using SetShell = BOOL(WINAPI*)(HWND);
    auto setShell = reinterpret_cast<SetShell>(reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SetShellWindow")));
    if (!h || !setShell || !setShell(h)) { if (h) ::DestroyWindow(h); return nullptr; }
    ::SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return h;
}
PROCESS_INFORMATION g_second{};   // second notepad++.exe
const UINT WM_TEST_TRACKMENU = WM_APP + 501;
int g_origCaretWidth = 1;

void tlog(const wchar_t* fmt, ...)
{
    wchar_t buf[4096];
    va_list ap; va_start(ap, fmt); _vsnwprintf(buf, 4095, fmt, ap); va_end(ap); buf[4095] = 0;
    if (g_tlog) { fwprintf(g_tlog, L"%ls\n", buf); fflush(g_tlog); }
}

void check(bool ok, const wchar_t* id, const wchar_t* fmt, ...)
{
    wchar_t buf[3000];
    va_list ap; va_start(ap, fmt); _vsnwprintf(buf, 2999, fmt, ap); va_end(ap); buf[2999] = 0;
    if (ok) ++g_pass; else ++g_fail;
    tlog(L"%ls %ls %ls", ok ? L"PASS" : L"FAIL", id, buf);
}

int shot(const wchar_t* name)
{
    g_waitAck = ++g_shotN;
    tlog(L"SHOT %d %ls", g_shotN, name);
    return 0;
}

int until(std::function<bool()> cond, int timeoutMs)
{
    g_until = cond;
    g_untilDeadline = nowMs() + timeoutMs;
    g_untilOk = false;
    return 0;
}

void pump(int ms)
{
    double end = nowMs() + ms;
    while (nowMs() < end)
    {
        MSG m;
        // everything waiting is handled, but a view that keeps asking to be painted never holds the step up for long
        const double cap = nowMs() + 2000;
        while (nowMs() < cap && ::PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
        {
            // as Notepad++'s own loop: a dialog's keys go to the dialog, the rest through Notepad++'s shortcuts
            HWND active = ::GetActiveWindow();
            const bool dialog = active && active != npp._nppHandle && ::IsDialogMessageW(active, &m);
            if (!dialog && !nppMsg(NPPM_KEX_TRANSLATEACCEL, 0, reinterpret_cast<LPARAM>(&m)))
            {
                ::TranslateMessage(&m);
                ::DispatchMessageW(&m);
            }
        }
        ::Sleep(2);
    }
}
// waits inside a step, letting messages through (until() is for a step's end)
bool waitFor(std::function<bool()> cond, int timeoutMs)
{
    const double end = nowMs() + timeoutMs;
    while (!cond())
    {
        if (nowMs() >= end) return false;
        pump(15);
    }
    return true;
}

HWND curSci() { return views.sci(views.current()); }

void key(WORD vk, bool down)
{
    INPUT in{}; in.type = INPUT_KEYBOARD; in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    if (!down) in.ki.dwFlags |= KEYEVENTF_KEYUP;
    switch (vk) { case VK_DELETE: case VK_INSERT: case VK_HOME: case VK_END: case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
                  case VK_PRIOR: case VK_NEXT: in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY; break; }
    ::SendInput(1, &in, sizeof(in));
}
void tap(WORD vk) { key(vk, true); key(vk, false); }
void chord(std::initializer_list<WORD> mods, WORD vk)
{
    for (WORD m : mods) key(m, true);
    tap(vk);
    for (auto it = mods.end(); it != mods.begin();) key(*--it, false);
}
void clickAt(int x, int y)
{
    ::SetCursorPos(x, y);
    INPUT in[2] = {};
    in[0].type = INPUT_MOUSE; in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    in[1].type = INPUT_MOUSE; in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    ::SendInput(2, in, sizeof(INPUT));
}

void writeFile(const std::wstring& p, const std::string& text)
{
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (f) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
}
bool fileExists(const std::wstring& p) { return ::GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
std::wstring path(const wchar_t* name) { return g_dir + L"\\" + name; }
void open(const wchar_t* name) { nppMsg(NPPM_DOOPEN, 0, reinterpret_cast<LPARAM>(path(name).c_str())); }
void switchTo(const wchar_t* name) { nppMsg(NPPM_SWITCHTOFILE, 0, reinterpret_cast<LPARAM>(path(name).c_str())); }
std::wstring curName() { return fileNameOf(bufferPath(static_cast<intptr_t>(nppMsg(NPPM_GETCURRENTBUFFERID)))); }

void focusEditor()
{
    ::SetForegroundWindow(npp._nppHandle);
    HWND s = curSci();
    if (s) ::SetFocus(s);
}

intptr_t posOf(HWND s, int line, int col) { return sci(s, SCI_FINDCOLUMN, line, col); }

int visibleNonBlank(HWND s, intptr_t a, intptr_t b)
{
    // independent count of what should fall: visible, non-blank characters in [a, b)
    RECT rc; ::GetClientRect(s, &rc);
    int margins = 0;
    for (int i = 0; i < static_cast<int>(sci(s, SCI_GETMARGINS)); ++i) margins += static_cast<int>(sci(s, SCI_GETMARGINWIDTHN, i));
    int n = 0;
    for (intptr_t p = a; p < b; p = sci(s, SCI_POSITIONAFTER, p))
    {
        int c = static_cast<int>(sci(s, SCI_GETCHARAT, p)) & 0xFF;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        int x = static_cast<int>(sci(s, SCI_POINTXFROMPOSITION, 0, p)), y = static_cast<int>(sci(s, SCI_POINTYFROMPOSITION, 0, p));
        if (x >= margins - 2 && x < rc.right && y >= -40 && y < rc.bottom) ++n;
    }
    return n;
}

std::wstring rectStr(const RECT& r)
{
    wchar_t b[96]; swprintf(b, 96, L"(%ld,%ld)-(%ld,%ld)", r.left, r.top, r.right, r.bottom); return b;
}

int g_caretStyle = -1;   // Notepad++'s caret style in view 1 when the caret tests start

struct EnumCtx { DWORD pid; HWND found; };
BOOL CALLBACK findTop(HWND h, LPARAM p)
{
    auto* c = reinterpret_cast<EnumCtx*>(p);
    DWORD pid = 0; ::GetWindowThreadProcessId(h, &pid);
    if (pid == c->pid && ::IsWindowVisible(h) && !::GetWindow(h, GW_OWNER)) { c->found = h; return FALSE; }
    return TRUE;
}

int countNppWindows()
{
    int n = 0; HWND h = nullptr;
    while ((h = ::FindWindowExW(nullptr, h, L"Notepad++", nullptr)) != nullptr) ++n;
    return n;
}

HWND findReplaceDlg()
{
    HWND h = nullptr;
    while ((h = ::FindWindowExW(nullptr, h, L"#32770", nullptr)) != nullptr)
    {
        DWORD pid = 0; ::GetWindowThreadProcessId(h, &pid);
        if (pid == ::GetCurrentProcessId() && ::GetDlgItem(h, 1609) && ::IsWindowVisible(h)) return h;   // IDREPLACEALL
    }
    return nullptr;
}

// ---- a Notepad++ for each desktop ------------------------------------------------------------------
const char* const kDeskNote = "desk note\r\nsecond line";
std::wstring g_deskNote;               // the untitled tab's name
intptr_t g_deskNoteBuf = 0;
int g_deskNoteView = -1, g_deskNoteIndex = -1;   // where the copy should have it
int g_deskTabs[4] = {}, g_deskActive[4] = {}, g_deskView = 0;
std::vector<std::wstring> g_deskNames[4];
intptr_t g_deskCaret = 0;
HWND g_secondWnd = nullptr;

std::wstring windowTitle(HWND w)
{
    wchar_t t[512] = {};
    if (w) ::GetWindowTextW(w, t, 511);
    return t;
}

// ---- the app's name and icon -----------------------------------------------------------------
std::wstring exeVersionString(const wchar_t* name)
{
    wchar_t exe[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
    DWORD unused = 0, size = ::GetFileVersionInfoSizeW(exe, &unused);
    std::vector<BYTE> buf(size);
    if (!size || !::GetFileVersionInfoW(exe, 0, size, buf.data())) return L"";
    wchar_t* value = nullptr; UINT len = 0;
    std::wstring key = std::wstring(L"\\StringFileInfo\\040904b0\\") + name;
    if (!::VerQueryValueW(buf.data(), key.c_str(), reinterpret_cast<void**>(&value), &len) || !value) return L"";
    return value;
}

// the colour of the class icon at 32 px, at (x, y), drawn on white
COLORREF iconPixel(HICON icon, int x, int y)
{
    HDC screen = ::GetDC(nullptr), dc = ::CreateCompatibleDC(screen);
    HBITMAP bmp = ::CreateCompatibleBitmap(screen, 32, 32);
    HGDIOBJ old = ::SelectObject(dc, bmp);
    RECT r{ 0, 0, 32, 32 };
    ::FillRect(dc, &r, static_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH)));
    ::DrawIconEx(dc, 0, 0, icon, 32, 32, 0, nullptr, DI_NORMAL);
    COLORREF c = ::GetPixel(dc, x, y);
    ::SelectObject(dc, old); ::DeleteObject(bmp); ::DeleteDC(dc); ::ReleaseDC(nullptr, screen);
    return c;
}

const int kAboutBitnessId = 1707;   // IDC_VERSION_BIT in Notepad++'s resource.h: the About box's bitness label
HWND g_about = nullptr;
BOOL CALLBACK findAbout(HWND w, LPARAM)
{
    if (::IsWindowVisible(w) && ::GetDlgItem(w, kAboutBitnessId)) { g_about = w; return FALSE; }
    return TRUE;
}

// The tabs a copy holds: every tab except empty untitled ones (Notepad++'s own sessions leave those out).
void recordDeskLayout()
{
    int active[4];
    for (int v = 0; v < views.count(); ++v) active[v] = views.currentIndex(v);
    const int focus = views.current();
    for (int v = 0; v < views.count(); ++v)
    {
        g_deskNames[v].clear();
        g_deskActive[v] = -1;
        for (int i = 0; views.visible(v) && i < views.nbFiles(v); ++i)
        {
            views.activate(v, i);
            const intptr_t id = views.bufferId(v, i);
            const std::wstring p = bufferPath(id);
            const bool untitled = p.find(L'\\') == std::wstring::npos;
            if (untitled && sci(views.sci(v), SCI_GETLENGTH) == 0) continue;
            if (i == active[v]) g_deskActive[v] = static_cast<int>(g_deskNames[v].size());
            if (id == g_deskNoteBuf) { g_deskNoteView = v; g_deskNoteIndex = static_cast<int>(g_deskNames[v].size()); }
            g_deskNames[v].push_back(fileNameOf(p));
        }
        g_deskTabs[v] = static_cast<int>(g_deskNames[v].size());
    }
    for (int v = 0; v < views.count(); ++v)
        if (views.visible(v) && active[v] >= 0) views.activate(v, active[v]);
    views.activate(focus, active[focus]);
    g_deskView = views.current();
    g_deskCaret = static_cast<intptr_t>(sci(curSci(), SCI_GETCURRENTPOS));
}

std::wstring deskLayoutText()
{
    std::wstring t;
    for (int v = 0; v < views.count(); ++v)
    {
        t += L" view" + std::to_wstring(v + 1) + L"[";
        for (size_t i = 0; i < g_deskNames[v].size(); ++i)
            t += (i ? L"," : L"") + std::wstring(static_cast<int>(i) == g_deskActive[v] ? L"*" : L"") + g_deskNames[v][i];
        t += L"]";
    }
    return t + L" focus view" + std::to_wstring(g_deskView + 1);
}

// The new window has the recorded tabs (plus `extraInMain` files opened from its command line).
bool sameDeskLayout(HWND w, int extraInMain, std::wstring* why)
{
    if (!w) { *why = L": no window"; return false; }
    bool ok = true;
    std::wstring got;
    for (int v = 0; v < views.count(); ++v)
    {
        const bool vis = ::SendMessageW(w, NPPM_KEX_ISVIEWVISIBLE, v, 0) != 0;
        const int n = vis ? static_cast<int>(::SendMessageW(w, NPPM_KEX_GETNBVIEWFILES, v, 0)) : 0;
        const int a = vis ? static_cast<int>(::SendMessageW(w, NPPM_KEX_GETVIEWCURRENTINDEX, v, 0)) : -1;
        const int want = g_deskTabs[v] + (v == 0 ? extraInMain : 0);
        got += L" view" + std::to_wstring(v + 1) + L":" + std::to_wstring(n) + L"/" + std::to_wstring(want) + L" active " + std::to_wstring(a + 1);
        if (n != want) ok = false;
        if (extraInMain == 0 && want > 0 && g_deskActive[v] >= 0 && a != g_deskActive[v]) ok = false;
    }
    const int focus = static_cast<int>(::SendMessageW(w, NPPM_KEX_GETCURRENTVIEW, 0, 0));
    if (extraInMain == 0 && focus != g_deskView) ok = false;
    got += L", focus view " + std::to_wstring(focus + 1);
    *why = L" (" + got + L")";
    return ok;
}

// %TEMP%\KEX-Notepad++\desktop-copy-<pid of the second process>
std::wstring deskCopyFolder()
{
    wchar_t tmp[MAX_PATH] = {};
    ::GetTempPathW(MAX_PATH, tmp);
    std::wstring d = tmp;
    if (!d.empty() && d.back() != L'\\') d += L'\\';
    return d + L"KEX-Notepad++\\desktop-copy-" + std::to_wstring(g_second.dwProcessId);
}

// fake desktop ids for the second notepad++.exe: its session file and backup folder are named after them
const wchar_t kDeskA[] = L"00000000-0000-0000-0000-0000000000a1";
const wchar_t kDeskB[] = L"00000000-0000-0000-0000-0000000000b2";
const char kDeskTyped[] = "typed on desktop A, then Notepad++ crashed";

// notepad++.exe [file]; KEX_SELFTEST_OTHER_DESKTOP tells it whether this window is on its desktop,
// KEX_SELFTEST_DESKTOP_ID which desktop it is on
void launchSecond(const wchar_t* otherDesktop, const std::wstring& file, const wchar_t* desktopId = kDeskA)
{
    wchar_t exe[MAX_PATH];
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + exe + L"\"";
    if (!file.empty()) cmd += L" \"" + file + L"\"";
    ::SetEnvironmentVariableW(L"KEX_SELFTEST_OTHER_DESKTOP", otherDesktop);
    ::SetEnvironmentVariableW(L"KEX_SELFTEST_DESKTOP_ID", desktopId);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    g_second = PROCESS_INFORMATION{};
    g_secondWnd = nullptr;
    BOOL ok = ::CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &g_second);
    ::SetEnvironmentVariableW(L"KEX_SELFTEST_OTHER_DESKTOP", nullptr);
    ::SetEnvironmentVariableW(L"KEX_SELFTEST_DESKTOP_ID", nullptr);
    tlog(L"INFO started notepad++.exe%ls%ls with KEX_SELFTEST_OTHER_DESKTOP=%ls (pid %lu): %d", file.empty() ? L"" : L" ",
         fileNameOf(file).c_str(), otherDesktop, g_second.dwProcessId, ok);
}

// the second process's Notepad++ window is up and shows the copied tabs (its title names the active file)
bool deskCopyReady(const wchar_t* activeName, int mainTabs)
{
    if (!g_second.hProcess || ::WaitForSingleObject(g_second.hProcess, 0) == WAIT_OBJECT_0) return true;   // gone: fail in the check
    HWND h = nullptr;
    g_secondWnd = nullptr;
    while ((h = ::FindWindowExW(nullptr, h, L"Notepad++", nullptr)) != nullptr)
    {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(h, &pid);
        if (pid == g_second.dwProcessId && ::IsWindowVisible(h)) g_secondWnd = h;
    }
    if (!g_secondWnd || windowTitle(g_secondWnd).find(activeName) == std::wstring::npos) return false;
    // ready once the copy is open (it opens in one go at startup)
    return static_cast<int>(::SendMessageW(g_secondWnd, NPPM_KEX_GETNBVIEWFILES, 0, 0)) >= mainTabs;
}

std::string asciiOf(const wchar_t* w)
{
    std::string a;
    for (; *w; ++w) a += static_cast<char>(*w);
    return a;
}

std::wstring deskSessionFile(const wchar_t* id) { return settings.dir() + L"\\session-desktop-" + id + L".xml"; }
std::wstring deskBackupDir(const wchar_t* id) { return settings.dir() + L"\\backup\\desktop-" + id; }

std::string readAll(const std::wstring& p)
{
    std::string text;
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f) return text;
    char chunk[4096];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0; ) text.append(chunk, n);
    fclose(f);
    return text;
}

int filesIn(const std::wstring& dir)
{
    int n = 0;
    WIN32_FIND_DATAW fd;
    HANDLE f = ::FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ++n; } while (::FindNextFileW(f, &fd));
    ::FindClose(f);
    return n;
}

// the typed text is in a backup file of that desktop, and its session names that file (a session saved before the
// text was backed up would bring back the window without it)
bool deskTypedSaved(const wchar_t* id)
{
    const std::wstring dir = deskBackupDir(id);
    const std::string session = readAll(deskSessionFile(id));
    WIN32_FIND_DATAW fd;
    HANDLE f = ::FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        found = readAll(dir + L"\\" + fd.cFileName).find(kDeskTyped) != std::string::npos && session.find(asciiOf(fd.cFileName)) != std::string::npos;
    } while (!found && ::FindNextFileW(f, &fd));
    ::FindClose(f);
    return found;
}

void removeDeskSession(const wchar_t* id)
{
    ::DeleteFileW(deskSessionFile(id).c_str());
    const std::wstring dir = deskBackupDir(id);
    WIN32_FIND_DATAW fd;
    HANDLE f = ::FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE)
    {
        do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ::DeleteFileW((dir + L"\\" + fd.cFileName).c_str()); } while (::FindNextFileW(f, &fd));
        ::FindClose(f);
    }
    ::RemoveDirectoryW(dir.c_str());
}

POINT g_hoverPoint{};   // a point on the first tab while F12 shows the tab bar
int g_slideDir = 0, g_slideBefore = 0, g_slideFrames = 0;   // the tab slide steps
TabMotionStats g_motion;    // the tab fold and save glint steps
int g_slideCloses = 0, g_closedIdx = -1;
int g_fadeSlides = 0;       // core slides counted before a tab is closed
int g_swipeIdx = 0;                        // the tab the swipe steps start from
SwipeStats g_swipeBefore;

// a two-finger swipe as Windows sends it: WM_MOUSEHWHEEL over the view (or its tab bar), in small steps.
// units > 0 move toward the tab on the right with Windows' default touchpad setting (the content follows
// the fingers, so the fingers moving right scroll left: a negative delta).
// Windows' touchpad setting "Scrolling direction" (as TabSwipe.cpp reads it): by default fingers moving right send
// a negative WM_MOUSEHWHEEL. -1 then, +1 where the user turned it round.
int fingersRightSign()
{
    DWORD v = 0, size = sizeof(v);
    if (::RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad", L"ScrollDirection",
                       RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS)
        return -1;
    return v == 0 ? -1 : 1;
}
void swipeBy(HWND target, int units, int step = 40, int gapMs = 4)
{
    RECT r; ::GetWindowRect(target, &r);
    const POINT pt{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    for (int done = 0; done < std::abs(units);)
    {
        const int d = std::min(step, std::abs(units) - done);
        done += d;
        const short delta = static_cast<short>((units > 0 ? d : -d) * fingersRightSign());
        ::SendMessageW(target, WM_MOUSEHWHEEL, MAKEWPARAM(0, static_cast<WORD>(delta)), MAKELPARAM(pt.x, pt.y));
        pump(gapMs);
    }
}
// the same over the active tab of view 0's tab bar, where the pointer would be
std::wstring g_underTab;
void swipeOverTab(int units)
{
    HWND bar = views.tabBar(0);
    RECT r{};
    ::SendMessageW(bar, TCM_GETITEMRECT, ::SendMessageW(bar, TCM_GETCURSEL, 0, 0), reinterpret_cast<LPARAM>(&r));
    ::MapWindowPoints(bar, nullptr, reinterpret_cast<POINT*>(&r), 2);
    const POINT pt{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    wchar_t cls[64] = {};
    ::GetClassNameW(kexsuite::windowFromPoint(pt), cls, 63);
    g_underTab = cls;
    for (int done = 0; done < std::abs(units); done += 40)
    {
        const short delta = static_cast<short>((units > 0 ? 40 : -40) * fingersRightSign());
        ::SendMessageW(bar, WM_MOUSEHWHEEL, MAKEWPARAM(0, static_cast<WORD>(delta)), MAKELPARAM(pt.x, pt.y));
        pump(4);
    }
}
MotionStats g_motionBefore;   // the editor's motion counts before a step
RECT g_rgWindow{};            // Notepad++'s window before a regression step made it narrow
HotkeyStats g_zoomBefore;     // the quick note's zoom counts before a step
std::string g_flashText;   // a.cpp before the flash steps edit it
bool g_flashModified = false;

// the text of the second window's tab that holds `want` ("" when none does)
std::wstring findTextInSecond(HWND w, const std::wstring& want)
{
    for (int v = 0; v < 4; ++v)
    {
        const int n = static_cast<int>(::SendMessageW(w, NPPM_KEX_GETNBVIEWFILES, v, 0));
        for (int i = 0; i < n; ++i)
        {
            if (!::SendMessageW(w, NPPM_KEX_ACTIVATEDOC, v, i)) continue;
            HWND s = reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, v, 0));
            wchar_t t[512] = {};
            ::SendMessageW(s, WM_GETTEXT, 511, reinterpret_cast<LPARAM>(t));
            if (std::wstring(t).find(want) != std::wstring::npos) return t;
        }
    }
    return L"";
}

void closeSecond(bool kill)
{
    if (!g_second.hProcess) return;
    if (kill && ::WaitForSingleObject(g_second.hProcess, 0) != WAIT_OBJECT_0)
    {
        ::TerminateProcess(g_second.hProcess, 0);
        ::WaitForSingleObject(g_second.hProcess, 5000);
    }
    ::CloseHandle(g_second.hProcess);
    ::CloseHandle(g_second.hThread);
    g_second = PROCESS_INFORMATION{};
    g_secondWnd = nullptr;
}

// ---- speed --------------------------------------------------------------------------------------
struct Perf { double keyMs = 0; double idleCpu = 0; double caretRedraws = 0; double idleRedraws = 0; double paints = 0;
             double caretWork = 0; };

int g_sciPaints = 0;
LRESULT CALLBACK countPaints(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR)
{
    if (m == WM_PAINT) ++g_sciPaints;
    return ::DefSubclassProc(h, m, w, l);
}

double processCpuMs()
{
    FILETIME c, e, k, u;
    ::GetProcessTimes(::GetCurrentProcess(), &c, &e, &k, &u);
    auto ms = [](const FILETIME& f) { return ((static_cast<ULONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 10000.0; };
    return ms(k) + ms(u);
}

void drainMessages()
{
    MSG m;
    while (::PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
        if (!nppMsg(NPPM_KEX_TRANSLATEACCEL, 0, reinterpret_cast<LPARAM>(&m))) { ::TranslateMessage(&m); ::DispatchMessageW(&m); }
}

// Typing: keys posted the way the keyboard delivers them (through the message loop and its hooks),
// each one painted before the next. Idle: waiting for messages for two seconds, as Notepad++ does.
Perf measurePerf()
{
    Perf r;
    HWND s = curSci();
    if (!s) return r;
    sci(s, SCI_GOTOLINE, 1500);
    sci(s, SCI_LINEEND);
    drainMessages();
    const int keys = 200;
    sci(s, SCI_BEGINUNDOACTION);
    const int p0 = caretStats().pushes;
    const CaretStats cs0 = caretStats();
    ::SetWindowSubclass(s, countPaints, 0x4B455050, 0);
    g_sciPaints = 0;
    const double t0 = nowMs();
    for (int i = 0; i < keys; ++i)
    {
        ::PostMessageW(s, WM_CHAR, static_cast<WPARAM>(i % 20 == 19 ? ' ' : 'a' + i % 26), 0);
        drainMessages();
        ::UpdateWindow(s);
    }
    r.keyMs = (nowMs() - t0) / keys;
    r.caretRedraws = static_cast<double>(caretStats().pushes - p0) / keys;
    r.paints = static_cast<double>(g_sciPaints) / keys;
    const CaretStats cs1 = caretStats();
    r.caretWork = (cs1.workMs - cs0.workMs) / keys;
    ::RemoveWindowSubclass(s, countPaints, 0x4B455050);
    sci(s, SCI_ENDUNDOACTION);
    sci(s, SCI_UNDO);
    drainMessages();
    ::UpdateWindow(s);
    const int i0 = caretStats().pushes;
    const double c0 = processCpuMs(), w0 = nowMs();
    for (;;)
    {
        const double left = 2000 - (nowMs() - w0);
        if (left <= 0) break;
        ::MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(left) + 1, QS_ALLINPUT);
        drainMessages();
    }
    r.idleCpu = 100.0 * (processCpuMs() - c0) / (nowMs() - w0);
    r.idleRedraws = 1000.0 * (caretStats().pushes - i0) / (nowMs() - w0);
    return r;
}

LRESULT CALLBACK testWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_TEST_TRACKMENU)
    {
        ::SetForegroundWindow(npp._nppHandle);
        ::TrackPopupMenuEx(reinterpret_cast<HMENU>(w), TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_NONOTIFY,
            static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)), npp._nppHandle, nullptr);
        return 0;
    }
    return ::DefWindowProcW(h, m, w, l);
}

const char* kCpp =
    "// KEX Suite self-test: falling letters keep their syntax colours\r\n"
    "#include <cstdio>\r\n"
    "#include <string>\r\n"
    "\r\n"
    "struct Particle { float x, y, vx, vy; };\r\n"
    "\r\n"
    "static int gravity = 2200;   /* px per second squared */\r\n"
    "\r\n"
    "int main(int argc, char** argv)\r\n"
    "{\r\n"
    "    std::string message = \"Deleted text falls off the screen\";\r\n"
    "    for (int i = 0; i < 10; ++i)\r\n"
    "        printf(\"%d %s\\n\", i * gravity, message.c_str());\r\n"
    "    return argc > 1 ? 0 : 42;\r\n"
    "}\r\n"
    "\r\n"
    "class SmoothCaret { public: double glideMs = 80.0; bool fade = true; };\r\n"
    "\r\n"
    "// line 19 ------------------------\r\n"
    "// line 20 ------------------------\r\n"
    "// line 21 ------------------------\r\n"
    "// line 22 ------------------------\r\n"
    "// line 23 ------------------------\r\n"
    "// line 24\r\n"
    "// line 25: B keeps its caret here\r\n"
    "// line 26\r\n"
    "// line 27\r\n"
    "// line 28\r\n"
    "// line 29\r\n";

std::string bigText()
{
    std::string s;
    for (int i = 0; i < 3000; ++i)
    {
        char b[160];
        snprintf(b, sizeof b, "%04d The quick brown fox jumps over the lazy dog; KEX Suite huge delete line.\r\n", i);
        s += b;
    }
    return s;
}

int pressHotkey()
{
    // Real key events through SendInput; if this Windows/Wine does not turn them into WM_HOTKEY
    // for us, drive the same handler directly. Returns 1 when WM_HOTKEY was delivered.
    int presses = hotkeyStats().presses;
    chord({ VK_CONTROL, VK_MENU }, 'M');
    pump(450);
    if (hotkeyStats().presses > presses) return 1;
    hotkeyPress();
    pump(400);
    return 0;
}

// The on/off tick of a feature on its KEX Settings page, clicked the way the user does it.
const int kEnableBox[M_COUNT] = { IDC_L_EN, IDC_C_EN, IDC_H_EN, IDC_T_EN, IDC_D_EN, IDC_S_EN, IDC_J_EN, IDC_G_EN, IDC_K_EN, IDC_E_EN, IDC_W_EN, IDC_P_EN, IDC_SW_EN,
                                  IDC_F_EN, IDC_GL_EN, IDC_M_EN, IDC_WC_EN, IDC_SF_EN, IDC_DS_EN };
HWND enableBox(int module)
{
    if (!prefPage(pageOfModule(module))) { openSettings(); pump(300); }
    HWND p = prefPage(pageOfModule(module));
    return p ? ::GetDlgItem(p, kEnableBox[module]) : nullptr;
}
void clickEnable(int module)
{
    HWND b = enableBox(module);
    if (!b) return;
    ::SendMessageW(b, BM_SETCHECK, ::SendMessageW(b, BM_GETCHECK, 0, 0) == BST_CHECKED ? BST_UNCHECKED : BST_CHECKED, 0);
    ::SendMessageW(::GetParent(b), WM_COMMAND, MAKEWPARAM(kEnableBox[module], BN_CLICKED), reinterpret_cast<LPARAM>(b));
}
bool enableTicked(int module) { HWND b = enableBox(module); return b && ::SendMessageW(b, BM_GETCHECK, 0, 0) == BST_CHECKED; }
HWND prefDialog() { return settingsDialog(); }
// a page of the KEX Settings window picked in its list, as the user does (the window opens first if it isn't)
void showPrefPage(const wchar_t* name)
{
    if (!settingsDialog()) { openSettings(); pump(300); }
    HWND d = settingsDialog();
    if (!d) return;
    HWND list = ::GetDlgItem(d, IDC_KEX_PAGELIST);
    LRESULT i = ::SendMessageW(list, LB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(name));
    ::SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(i), 0);
    ::SendMessageW(d, WM_COMMAND, MAKEWPARAM(IDC_KEX_PAGELIST, LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
}
std::wstring itemText(HWND page, int id) { wchar_t t[256] = {}; if (page) ::GetDlgItemTextW(page, id, t, 255); return t; }

std::string selText(HWND s)
{
    intptr_t a = sci(s, SCI_GETSELECTIONSTART), b = sci(s, SCI_GETSELECTIONEND);
    if (b <= a) return std::string();
    const char* p = reinterpret_cast<const char*>(sci(s, SCI_GETRANGEPOINTER, a, b - a));
    return p ? std::string(p, static_cast<size_t>(b - a)) : std::string();
}

// what picking an item in a drop-down list does
void pickCombo(HWND page, int id, int index)
{
    HWND cb = ::GetDlgItem(page, id);
    ::SendMessageW(cb, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
    ::SendMessageW(page, WM_COMMAND, MAKEWPARAM(id, CBN_SELCHANGE), reinterpret_cast<LPARAM>(cb));
}
std::string lineText(HWND s, intptr_t line)
{
    intptr_t a = sci(s, SCI_POSITIONFROMLINE, line), b = sci(s, SCI_GETLINEENDPOSITION, line);
    if (a < 0 || b <= a) return std::string();
    const char* p = reinterpret_cast<const char*>(sci(s, SCI_GETRANGEPOINTER, a, b - a));
    return p ? std::string(p, static_cast<size_t>(b - a)) : std::string();
}

// ---- real mouse input for tab drags --------------------------------------------------------------
void mouseTo(int x, int y)
{
    INPUT in{}; in.type = INPUT_MOUSE;
    const int sw = std::max(1, ::GetSystemMetrics(SM_CXSCREEN) - 1), sh = std::max(1, ::GetSystemMetrics(SM_CYSCREEN) - 1);
    in.mi.dx = ::MulDiv(x, 65535, sw); in.mi.dy = ::MulDiv(y, 65535, sh);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    ::SendInput(1, &in, sizeof(in));
}
// horizontal wheel input, as a touchpad's driver sends it for a sideways swipe: count messages of delta each
void sendHWheel(int delta, int count, int gapMs)
{
    for (int i = 0; i < count; ++i)
    {
        INPUT in{}; in.type = INPUT_MOUSE; in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        in.mi.mouseData = static_cast<DWORD>(delta);
        ::SendInput(1, &in, sizeof(in));
        pump(gapMs);
    }
}
void mouseButton(bool down)
{
    INPUT in{}; in.type = INPUT_MOUSE; in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    ::SendInput(1, &in, sizeof(in));
}
RECT screenRectOf(HWND h) { RECT r{}; if (h) ::GetWindowRect(h, &r); return r; }
RECT viewRect(int v) { return screenRectOf(views.tabBar(v)); }   // the tab control spans the whole pane
bool rectNear(const RECT& a, const RECT& b, int tol)
{
    return std::abs(a.left - b.left) <= tol && std::abs(a.top - b.top) <= tol && std::abs(a.right - b.right) <= tol && std::abs(a.bottom - b.bottom) <= tol;
}
int viewOfFile(const std::wstring& name)
{
    for (int v = 0; v < views.count(); ++v)
        for (int i = 0; views.visible(v) && i < views.nbFiles(v); ++i)
            if (fileNameOf(bufferPath(views.bufferId(v, i))) == name) return v;
    return -1;
}
std::wstring g_dragFile;   // the file whose tab is being dragged
// press on the active tab of view v and pull it off the tab strip
void dragStart(int v)
{
    HWND tab = views.tabBar(v);
    int idx = views.currentIndex(v);
    g_dragFile = fileNameOf(bufferPath(views.bufferId(v, idx)));
    RECT r{};
    ::SendMessageW(tab, TCM_GETITEMRECT, static_cast<WPARAM>(idx), reinterpret_cast<LPARAM>(&r));
    ::MapWindowPoints(tab, nullptr, reinterpret_cast<POINT*>(&r), 2);
    const int x = r.left + 14, y = (r.top + r.bottom) / 2;
    mouseTo(x, y); pump(80);
    POINT c{}; ::GetCursorPos(&c);
    wchar_t cls[64] = {}; ::GetClassNameW(::WindowFromPoint(c), cls, 63);
    mouseButton(true); pump(120);
    // a few small moves on the tab itself start the drag (Windows' tab control captures the mouse
    // on the press; under Wine the tab bar only takes it once it is dragging), then pull it away
    for (int i = 1; i <= 4; ++i) { mouseTo(x + 3 * i, y); pump(40); }
    for (int i = 1; i <= 4; ++i) { mouseTo(x + 12, y + 12 * i); pump(30); }
    wchar_t cap[64] = {}; if (::GetCapture()) ::GetClassNameW(::GetCapture(), cap, 63);
    tlog(L"INFO drag %ls from view %d: tab %d at (%d,%d), cursor (%ld,%ld) over %ls, capture %ls, current view %d",
        g_dragFile.c_str(), v + 1, idx, x, y, c.x, c.y, cls, cap, views.current() + 1);
}
void dragTo(int x, int y)
{
    POINT c{}; ::GetCursorPos(&c);
    for (int i = 1; i <= 6; ++i) { mouseTo(c.x + (x - c.x) * i / 6, c.y + (y - c.y) * i / 6); pump(30); }
    pump(300);   // the preview glides in about 120 ms
}
void dragEnd()
{
    mouseButton(false); pump(400);
    std::wstring where;
    for (int v = 0; v < views.count(); ++v)
    {
        wchar_t b[96]; swprintf(b, 96, L" view%d:%ls%d", v + 1, views.visible(v) ? L"" : L"hidden/", views.visible(v) ? views.nbFiles(v) : 0);
        where += b;
    }
    tlog(L"INFO after drop: %ls in view %d;%ls", g_dragFile.c_str(), viewOfFile(g_dragFile) + 1, where.c_str());
}

// ---- glass text area -----------------------------------------------------------------------------
COLORREF g_glassBack[4] = {};
int g_glassTech[4] = {}, g_glassQuality[4] = {};
const UINT WM_UPDATESCINTILLAS_ = WM_USER + 5000 + 1;   // WordStyleDlg.h: Style Configurator's "apply"
HWND catcherTitled(HWND host, const wchar_t* title)
{
    HWND h = nullptr;
    while ((h = ::FindWindowExW(nullptr, h, L"KexGlassCatcher", title)) != nullptr)
        if (reinterpret_cast<HWND>(::GetWindowLongPtrW(h, GWLP_USERDATA)) == host) return h;
    return nullptr;
}
HWND glassCatcherOf(HWND host) { return catcherTitled(host, L"KEX glass"); }
HWND glassBlurCatcherOf(HWND host) { return catcherTitled(host, L"KEX glass (moving)"); }   // acrylic: the plain blur that moves instead
int viewCount()
{
    int n = 0;
    for (int v = 0; v < views.count(); ++v) if (views.sci(v)) ++n;
    return n;
}
bool keyedWith(HWND w, COLORREF* key)
{
    if (!(::GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_LAYERED)) return false;
    COLORREF k = 0; BYTE a = 0; DWORD f = 0;
    if (!::GetLayeredWindowAttributes(w, &k, &a, &f)) return false;
    if (key) *key = k;
    return (f & LWA_COLORKEY) != 0;
}
int stylesWithBack(HWND s, COLORREF c)
{
    int n = 0;
    for (int st = 0; st < 256; ++st)
        if (st != STYLE_CALLTIP && static_cast<COLORREF>(sci(s, SCI_STYLEGETBACK, st)) == c) ++n;
    return n;
}
RECT clientOnScreen(HWND h)
{
    RECT r{}; ::GetClientRect(h, &r);
    ::MapWindowPoints(h, nullptr, reinterpret_cast<POINT*>(&r), 2);
    return r;
}
HWND nextVisible(HWND h)
{
    HWND n = ::GetWindow(h, GW_HWNDNEXT);
    while (n && !::IsWindowVisible(n)) n = ::GetWindow(n, GW_HWNDNEXT);
    return n;
}
bool viewsKeyed(COLORREF key)
{
    for (int v = 0; v < views.count(); ++v)
        if (HWND s = views.sci(v))
            if (static_cast<COLORREF>(sci(s, SCI_STYLEGETBACK, STYLE_DEFAULT)) != key) return false;
    return true;
}
// a screen point on the glass: well right of the end of a short line of view 0
POINT glassPoint(int line)
{
    HWND s = views.sci(0);
    intptr_t end = sci(s, SCI_GETLINEENDPOSITION, line);
    POINT pt{ static_cast<int>(sci(s, SCI_POINTXFROMPOSITION, 0, end)) + 80,
              static_cast<int>(sci(s, SCI_POINTYFROMPOSITION, 0, end)) + static_cast<int>(sci(s, SCI_TEXTHEIGHT, line)) / 2 };
    ::ClientToScreen(s, &pt);
    return pt;
}
LPARAM glassLParam(HWND catcher, POINT screenPt)
{
    ::ScreenToClient(catcher, &screenPt);
    return MAKELPARAM(screenPt.x, screenPt.y);
}
std::wstring classOf(HWND h) { wchar_t c[64] = {}; if (h) ::GetClassNameW(h, c, 63); return c; }

// ---- live token styles ------------------------------------------------------------------------------
const int kTokValue = 0x4B54;    // TokenStyles.cpp: the indicator value of its runs
const char* kTokCpp =
    "// token test\r\n"
    "int alpha = 1;\r\n"
    "int beta = alpha + 2; // alpha in a comment\r\n"
    "/* block alpha */\r\n"
    "void gamma() { return; }\r\n"
    "int alphabet = 3; // not a whole word\r\n";

std::string docText(HWND s)
{
    const char* p = reinterpret_cast<const char*>(sci(s, SCI_GETCHARACTERPOINTER));
    return p ? std::string(p, static_cast<size_t>(sci(s, SCI_GETLENGTH))) : std::string();
}
// whole-word occurrences, found independently of Scintilla
std::vector<intptr_t> wordsIn(HWND s, const std::string& w)
{
    std::vector<intptr_t> out;
    const std::string t = docText(s);
    auto wordc = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
    for (size_t p = t.find(w); p != std::string::npos; p = t.find(w, p + 1))
        if ((p == 0 || !wordc(t[p - 1])) && (p + w.size() >= t.size() || !wordc(t[p + w.size()]))) out.push_back(static_cast<intptr_t>(p));
    return out;
}
bool tokOurs(HWND s, int ind, intptr_t a, intptr_t n)
{
    return sci(s, SCI_INDICATORVALUEAT, ind, a) == kTokValue && sci(s, SCI_INDICATOREND, ind, a) >= a + n;
}
int tokRuns(HWND s, int ind)
{
    int n = 0;
    const intptr_t len = sci(s, SCI_GETLENGTH);
    for (intptr_t p = 0; p < len;)
    {
        intptr_t e = sci(s, SCI_INDICATOREND, ind, p);
        if (e <= p) break;
        if (sci(s, SCI_INDICATORVALUEAT, ind, p) == kTokValue) ++n;
        p = e;
    }
    return n;
}
int allOurs(HWND s, int ind, const std::vector<intptr_t>& at, intptr_t n)
{
    int k = 0;
    for (intptr_t a : at) if (tokOurs(s, ind, a, n)) ++k;
    return k;
}
// SCI_GETSTYLEAT hands styles above 127 back negative (a signed char)
int styleAt(HWND s, intptr_t pos) { return static_cast<int>(sci(s, SCI_GETSTYLEAT, pos)) & 0xFF; }
// every character of the occurrences drawn with a bold/italic variant of `base` (-1: any base)
bool styledAs(HWND s, const std::vector<intptr_t>& at, intptr_t n, int flags, int base, std::wstring* why)
{
    for (intptr_t a : at)
        for (intptr_t i = a; i < a + n; ++i)
        {
            const int st = styleAt(s, i);
            int f = 0;
            const int b = tokenVariantBase(s, st, &f);
            const bool ok = flags ? (b >= 0 && f == flags && (base < 0 || b == base)) : b < 0;
            if (!ok)
            {
                if (why) { wchar_t w[160]; swprintf(w, 160, L"position %d: style %d (base %d, flags %d)", static_cast<int>(i), st, b, f); *why = w; }
                return false;
            }
        }
    return true;
}
// what a failed restore step saw
std::wstring tokDiag(HWND s)
{
    const std::vector<intptr_t> be = wordsIn(s, "beta"), ga = wordsIn(s, "gamma");
    int f = 0;
    const int gs = ga.empty() ? -1 : styleAt(s, ga[0]);
    const int gb = ga.empty() ? -1 : tokenVariantBase(s, gs, &f);
    wchar_t w[400];
    swprintf(w, 400, L"[%ls, %d rules, wrapped %d, beta x%d value %d, gamma x%d style %d base %d flags %d, lexed to %d of %d]", curName().c_str(), tokenRuleCount(s),
             tokenDocWrapped(s) ? 1 : 0, static_cast<int>(be.size()), be.empty() ? -1 : static_cast<int>(sci(s, SCI_INDICATORVALUEAT, 24, be[0])),
             static_cast<int>(ga.size()), gs, gb, f, static_cast<int>(sci(s, SCI_GETENDSTYLED)), static_cast<int>(sci(s, SCI_GETLENGTH)));
    return w;
}
void caretOn(HWND s, intptr_t pos) { sci(s, SCI_SETEMPTYSELECTION, pos + 1); }
void tokCommand(UINT id) { ::SendMessageW(npp._nppHandle, WM_COMMAND, id, 0); }
// let the views paint (that is when Scintilla lexes) and the posted work run
void settle(int ms = 250) { for (int v = 0; v < views.count(); ++v) if (HWND s = views.sci(v)) ::UpdateWindow(s); pump(ms); }
bool menuHasId(HMENU m, UINT id) { return m && ::GetMenuState(m, id, MF_BYCOMMAND) != static_cast<UINT>(-1); }
HMENU subWith(HMENU m, UINT id)
{
    if (!m) return nullptr;
    for (int i = 0, n = ::GetMenuItemCount(m); i < n; ++i)
        if (::GetMenuItemID(m, i) == id) return m;
    for (int i = 0, n = ::GetMenuItemCount(m); i < n; ++i)
        if (HMENU r = subWith(::GetSubMenu(m, i), id)) return r;
    return nullptr;
}
std::vector<int> g_tokBase;    // the lexer's styles of k.cpp before any bold/italic
std::vector<int> stylesOf(HWND s)
{
    std::vector<int> v;
    for (intptr_t i = 0, n = sci(s, SCI_GETLENGTH); i < n; ++i) v.push_back(styleAt(s, i));
    return v;
}

using StepAdder = std::function<void(std::function<int()>)>;   // adds one step
void addRegressionSteps(const StepAdder& add);
void addSwipeSteps(const StepAdder& add);
void addDocSyncSteps(const StepAdder& add);
void addMotionCostSteps(const StepAdder& add);

// More tabs than the tab bar has room for: it shows its scroll arrows.
std::wstring overflowTabName(int i)
{
    wchar_t n[64]; swprintf(n, 64, L"a-tab-with-a-rather-long-name-%02d.txt", i);
    return n;
}
void openOverflowTabs()
{
    for (int i = 1; i <= 16; ++i)
    {
        const std::wstring n = overflowTabName(i);
        writeFile(path(n.c_str()), "overflow\r\n");
        open(n.c_str());
    }
}
bool tabArrowsShown(HWND bar)
{
    HWND ud = ::FindWindowExW(bar, nullptr, UPDOWN_CLASSW, nullptr);
    return ud && ::IsWindowVisible(ud);
}
// the current view's tab motion at 10, 30, 50, 70 and 90 %, saved for a look at it (frame-<what>-N0.bmp); then held half-way
void saveTabFrames(const wchar_t* what)
{
    for (int k = 1; k <= 9; k += 2)
    {
        tabMotionTestFreeze(k / 10.0);
        pump(60);
        wchar_t n[64]; swprintf(n, 64, L"frame-%ls-%d0.bmp", what, k);
        tabMotionTestSave(views.tabBar(views.viewOf(curSci())), path(n));
    }
    tabMotionTestFreeze(0.5);
    pump(60);
}

// a number typed into a box of a KEX Settings page (or the window), taken as it is half a second after the last keystroke
void typeNumber(HWND page, int id, int value)
{
    if (!page) return;
    ::SetDlgItemInt(page, id, static_cast<UINT>(value), FALSE);
    ::SendMessageW(page, WM_TIMER, 1, 0);
}

// The animations that followed only the speed for all until each got a speed box of its own.
struct SpeedBox { int module; int id; };
const SpeedBox kOwnSpeeds[] = { { M_LETTERS, IDC_L_SPEED }, { M_CARET, IDC_C_FADE }, { M_SNAP, IDC_S_SPEED }, { M_SWIPE, IDC_SW_MS },
                                { M_HOTKEY, IDC_H_FADEMS }, { M_HOTKEY, IDC_H_GLIDEMS }, { M_FLASH, IDC_E_MS }, { M_SPLASH, IDC_P_MS } };
bool g_ownSpeedTurnedOn[M_COUNT] = {};   // the features the steps switched on for them
// typed into every one of those boxes, a page at a time (taking one page's boxes fills every page again)
void typeOwnSpeeds(int percent)
{
    for (int page : { PAGE_EDITING, PAGE_TABS, PAGE_NOTE, PAGE_EFFECTS })
    {
        HWND p = prefPage(page);
        if (!p) continue;
        for (const SpeedBox& b : kOwnSpeeds)
            if (pageOfModule(b.module) == page) ::SetDlgItemInt(p, b.id, static_cast<UINT>(percent), FALSE);
        ::SendMessageW(p, WM_TIMER, 1, 0);
    }
}
// their times now (ms), as the features use them
struct OwnTimes {
    int caretFade, snapGlide, swipeSettle, noteFade, noteGlide;
    bool operator==(const OwnTimes&) const = default;
};
OwnTimes ownTimes()
{
    const HotkeyStats hs = hotkeyStats();
    return OwnTimes{ caretStats().fadeMs, snapStats().glideMs, swipeStats().settleMs, hs.fadeMs, hs.glideMs };
}

void buildSteps()
{
    auto add = [](std::function<int()> f) { g_steps.push_back(std::move(f)); };

    // ---- setup ---------------------------------------------------------------------------
    add([] {
        writeFile(path(L"a.cpp"), kCpp);
        writeFile(path(L"b.py"),
            "# Python sample\r\nimport os\r\n\r\ndef falling(letters, gravity=9.81):\r\n    \"\"\"Return letters that fall.\"\"\"\r\n"
            "    return [c for c in letters if not c.isspace()]\r\n\r\nprint(falling('KEX Suite'))\r\n");
        writeFile(path(L"c.txt"), "c.txt - plain text\r\nsecond line of c\r\nthird line of c\r\n");
        writeFile(path(L"d.txt"), "d.txt - plain text\r\nanother file\r\n");
        writeFile(path(L"big.txt"), bigText());
        ::MoveWindow(npp._nppHandle, 20, 16, 960, 660, TRUE);
        tlog(L"INFO Notepad++ version word 0x%08lx; views: %ls, count %d; Wine: %ls",
            static_cast<long>(nppMsg(NPPM_GETNPPVERSION, 1, 0)), views.patched() ? L"KEX patched" : L"standard (NPPM_KEX_GETINFO returned 0)",
            views.count(), underWine ? L"yes" : L"no");
        if (views.patched())
            check(views.count() == 4, L"S1", L"KEX-patched Notepad++: NPPM_KEX_GETINFO reports %d views, using the four-view API", views.count());
        else
            check(views.count() == 2, L"S1", L"unpatched Notepad++: NPPM_KEX_GETINFO=0, using the two-view API");
        int ok = 0;
        for (int i = 0; i < M_COUNT; ++i)
        {
            tlog(L"INFO self-check %ls: %ls", modules[i]->title(), modules[i]->_checkMsg.c_str());
            if (modules[i]->_checkOk) ++ok;
        }
        check(ok == M_COUNT, L"S2", L"startup self-check: KEX Suite: %d/%d features OK (the desktop feature uses fake desktops in self-test mode)", ok, M_COUNT);
        DesktopProvider* real = createRealDesktopProvider();
        tlog(L"INFO real IVirtualDesktopManager here: %ls", real->ok() ? L"available" : real->error().c_str());
        check(true, L"S3", L"real virtual-desktop provider degrades without crashing (available=%d)", real->ok() ? 1 : 0);
        for (int i = 0; i < M_COUNT; ++i)
            check(modules[i]->isEnabled() == modules[i]->defaultOn(), L"S4", L"%ls %ls at startup, its default", modules[i]->title(), modules[i]->defaultOn() ? L"on" : L"off");
        // the microinteractions get their own steps (near the end); before them, tab switches and edits show at once
        setModuleEnabled(M_SLIDE, false, false);
        setModuleEnabled(M_FLASH, false, false);
        setModuleEnabled(M_SPLASH, false, false);
        open(L"d.txt"); open(L"c.txt"); open(L"b.py"); open(L"a.cpp");
        g_origCaretWidth = static_cast<int>(sci(views.sci(0), SCI_GETCARETWIDTH));
        return 600;
    });

    // ---- the KEX menu in the menu bar, and the KEX Settings window ---------------------------------
    add([] {
        HMENU mm = reinterpret_cast<HMENU>(nppMsg(NPPM_GETMENUHANDLE, NPPMAINMENU, 0));
        HMENU km = kexMenu();
        int at = -1;
        for (int i = 0, n = ::GetMenuItemCount(mm); i < n; ++i) if (km && ::GetSubMenu(mm, i) == km) at = i;
        wchar_t top[64] = {}, plugins[64] = {}, window[64] = {};
        ::GetMenuStringW(mm, at, top, 63, MF_BYPOSITION);
        ::GetMenuStringW(mm, at - 1, plugins, 63, MF_BYPOSITION);
        ::GetMenuStringW(mm, at + 1, window, 63, MF_BYPOSITION);
        check(at == 11 && wcscmp(top, L"&KEX") == 0 && ::GetSubMenu(mm, at - 1) == reinterpret_cast<HMENU>(nppMsg(NPPM_GETMENUHANDLE, NPPPLUGINMENU, 0))
              && wcscmp(window, L"&Window") == 0 && menuHasId(::GetSubMenu(mm, at + 1), IDM_WINDOW_WINDOWS), L"M1",
              L"the menu bar has its own KEX menu, item %d, between \"%ls\" and \"%ls\"", at + 1, plugins, window);
        const int n = km ? ::GetMenuItemCount(km) : 0;
        // the pages, a line, Tabs in Other Windows, a line, Settings...
        wchar_t other[64] = {};
        if (km) ::GetMenuStringW(km, PAGE_COUNT + 1, other, 63, MF_BYPOSITION);
        bool group = n == PAGE_COUNT + 4 && (::GetMenuState(km, PAGE_COUNT, MF_BYPOSITION) & MF_SEPARATOR)
                     && ::GetSubMenu(km, PAGE_COUNT + 1) && wcscmp(other, L"Tabs in Other &Windows") == 0
                     && (::GetMenuState(km, PAGE_COUNT + 2, MF_BYPOSITION) & MF_SEPARATOR) && ::GetMenuItemID(km, n - 1) == IDM_SETTING_KEX;
        std::wstring names, items;
        for (int p = 0; p < PAGE_COUNT && group; ++p)
        {
            wchar_t t[64] = {};
            ::GetMenuStringW(km, p, t, 63, MF_BYPOSITION);
            HMENU sub = ::GetSubMenu(km, p);
            int switches = 0, onPage = 0;
            for (int i = 0; i < M_COUNT; ++i)
                if (pageOfModule(i) == p) { ++onPage; if (menuHasId(sub, settingsSwitchId(i))) ++switches; }
            const int last = sub ? ::GetMenuItemCount(sub) - 1 : -1;
            if (!sub || sub != settingsSubmenu(p) || wcscmp(t, pageTitle(p)) || switches != onPage
                || ::GetMenuItemID(sub, last) != settingsPreferencesId(p)) group = false;
            names += (p ? L", " : L"") + std::wstring(t);
            items += (p ? L" / " : L"") + std::to_wstring(switches) + L"+1";
        }
        check(group, L"M1a", L"the KEX menu: %ls (feature switches + Settings...: %ls), a line, %ls, a line, Settings...", names.c_str(), items.c_str(), other);
        HMENU sm = subWith(mm, IDM_SETTING_PREFERENCE);
        int import = -1, kexInSettings = 0;
        for (int i = 0, c = sm ? ::GetMenuItemCount(sm) : 0; i < c; ++i)
        {
            if (HMENU sub = ::GetSubMenu(sm, i)) if (menuHasId(sub, IDM_SETTING_IMPORTPLUGIN)) import = i;
            wchar_t t[64] = {}; ::GetMenuStringW(sm, i, t, 63, MF_BYPOSITION);
            if (wcsstr(t, L"KEX")) ++kexInSettings;
        }
        check(import == 4 && kexInSettings == 0 && !menuHasId(sm, IDM_SETTING_KEX), L"M1b",
              L"Notepad++'s Settings menu is as upstream again: Import is item %d, nothing KEX in it", import + 1);
        HMENU pm = reinterpret_cast<HMENU>(nppMsg(NPPM_GETMENUHANDLE, NPPPLUGINMENU, 0));
        bool inPlugins = false;
        for (int i = 0, c = ::GetMenuItemCount(pm); i < c; ++i)
        {
            wchar_t p[128] = {}; ::GetMenuStringW(pm, i, p, 127, MF_BYPOSITION);
            if (wcsstr(p, L"KEX")) inPlugins = true;
        }
        check(!inPlugins, L"M2", L"nothing KEX left in the Plugins menu (the suite is built in)");
        focusEditor();
        ::PostMessageW(npp._nppHandle, WM_SYSCOMMAND, SC_KEYMENU, 'k');   // open KEX from the menu bar (Alt+K)
        return 500;
    });
    add([] { tap(VK_DOWN); tap(VK_DOWN); tap(VK_RIGHT); return 500; });   // down to Windows, and open it
    add([] { return shot(L"menu-kex"); });
    add([] { ::EndMenu(); return 300; });
    add([] {
        // Notepad++'s own Preferences: no KEX pages any more
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_SETTING_PREFERENCE);
        pump(400);
        HWND pref = nullptr;
        for (HWND w = ::GetWindow(::GetDesktopWindow(), GW_CHILD); w && !pref; w = ::GetWindow(w, GW_HWNDNEXT))
        {
            wchar_t t[64] = {};
            if (::GetWindow(w, GW_OWNER) == npp._nppHandle && ::GetWindowTextW(w, t, 63) && wcscmp(t, L"Preferences") == 0) pref = w;
        }
        HWND list = pref ? ::GetDlgItem(pref, IDC_LIST_DLGTITLE) : nullptr;
        const int c = list ? static_cast<int>(::SendMessageW(list, LB_GETCOUNT, 0, 0)) : 0;
        int kexPages = 0;
        for (int i = 0; i < c; ++i)
        {
            wchar_t t[128] = {};
            if (::SendMessageW(list, LB_GETTEXTLEN, i, 0) < 127) ::SendMessageW(list, LB_GETTEXT, i, reinterpret_cast<LPARAM>(t));
            if (wcsstr(t, L"KEX")) ++kexPages;
        }
        check(pref && c > 10 && kexPages == 0, L"M1c", L"Settings > Preferences is Notepad++'s own again: %d pages, none of them KEX", c);
        if (pref) ::SendMessageW(pref, WM_COMMAND, IDCANCEL, 0);
        focusEditor();
        return 300;
    });
    add([] {
        // the switches show what runs; picking one switches the feature and stores it, as the Preferences tick does
        bool marks = true;
        for (int p = 0; p < PAGE_COUNT; ++p)
        {
            HMENU sub = settingsSubmenu(p);
            ::SendMessageW(npp._nppHandle, WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(sub), MAKELPARAM(0, FALSE));
            for (int i = 0; i < M_COUNT; ++i)
                if (pageOfModule(i) == p && ((::GetMenuState(sub, settingsSwitchId(i), MF_BYCOMMAND) & MF_CHECKED) != 0) != modules[i]->isEnabled())
                    marks = false;
        }
        check(marks, L"M3", L"each feature's switch in the KEX menu is ticked exactly when the feature runs");
        const bool was = modules[M_CARET]->isEnabled();
        ::SendMessageW(npp._nppHandle, WM_COMMAND, settingsSwitchId(M_CARET), 0);
        const bool flipped = modules[M_CARET]->isEnabled() != was;
        const int stored = settings.getInt(modules[M_CARET]->key(), L"Enabled", -1);
        ::SendMessageW(npp._nppHandle, WM_COMMAND, settingsSwitchId(M_CARET), 0);
        const int back = settings.getInt(modules[M_CARET]->key(), L"Enabled", -1);
        check(flipped && stored == (was ? 0 : 1) && modules[M_CARET]->isEnabled() == was && back == (was ? 1 : 0), L"M4",
              L"KEX > Editing > Smooth caret switches it %ls and back, and remembers it (stored %d, then %d)", was ? L"off" : L"on", stored, back);
        ::SendMessageW(npp._nppHandle, WM_COMMAND, settingsPreferencesId(PAGE_TABS), 0);
        pump(300);
        HWND d = prefDialog(), p = prefPage(PAGE_TABS);
        wchar_t cap[64] = {};
        if (d) ::GetWindowTextW(d, cap, 63);
        check(d && ::IsWindowVisible(d) && p && ::IsWindowVisible(p) && wcscmp(cap, L"KEX Settings") == 0 && ::GetWindow(d, GW_OWNER) == npp._nppHandle
              && ::SendDlgItemMessageW(d, IDC_KEX_PAGELIST, LB_GETCURSEL, 0, 0) == PAGE_TABS, L"M5",
              L"KEX > Tabs > Settings... opens the \"%ls\" window on its \"Tabs\" page", cap);
        ::SendMessageW(d, WM_COMMAND, IDCANCEL, 0);
        pump(200);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_SETTING_KEX);
        pump(300);
        check(prefDialog() && prefPage(PAGE_TABS) && ::IsWindowVisible(prefPage(PAGE_TABS)), L"M6",
              L"KEX > Settings... opens it again on the page shown last");
        ::SendMessageW(prefDialog(), WM_COMMAND, IDCANCEL, 0);
        focusEditor();
        return 300;
    });
    // ---- the name "Notepad++ KEX" and the KEX icon -------------------------------------------
    add([] {
        wchar_t cls[32] = {};
        ::GetClassNameW(npp._nppHandle, cls, 31);
        const std::wstring title = windowTitle(npp._nppHandle);
        check(title.find(L" - Notepad++ KEX") != std::wstring::npos && !wcscmp(cls, L"Notepad++"), L"B1",
              L"the title bar says \"%ls\"; the window class stays \"%ls\" for tools that look for Notepad++", title.c_str(), cls);
        const std::wstring desc = exeVersionString(L"FileDescription"), product = exeVersionString(L"ProductName");
        check(desc == L"Notepad++ KEX" && product == L"Notepad++ KEX", L"B2",
              L"notepad++.exe describes itself as \"%ls\" (product \"%ls\"), the name the taskbar and Task Manager show", desc.c_str(), product.c_str());
        // the KEX logo: at 32 px Notepad++'s own icon has a dark "N" at (9,9) where the KEX logo's page is white,
        // and the corner at (21,27) is the logo's green grass (the old badge there was violet-blue)
        HICON icon = reinterpret_cast<HICON>(::GetClassLongPtrW(npp._nppHandle, GCLP_HICON));
        const COLORREF page = icon ? iconPixel(icon, 9, 9) : 0, grass = icon ? iconPixel(icon, 21, 27) : 0;
        const int pr = GetRValue(page), pg = GetGValue(page), pb = GetBValue(page);
        const int gr = GetRValue(grass), gg = GetGValue(grass), gb = GetBValue(grass);
        check(icon && std::min({ pr, pg, pb }) > 220 && gg > gr + 60 && gg > gb + 60, L"B3",
              L"the app icon is the KEX logo (32 px icon: page at 9,9 rgb %d,%d,%d; grass at 21,27 rgb %d,%d,%d)", pr, pg, pb, gr, gg, gb);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_ABOUT);
        return 600;
    });
    add([] {
        g_about = nullptr;
        ::EnumThreadWindows(::GetCurrentThreadId(), findAbout, 0);
        std::wstring text;
        RECT vr{}, br{};
        int width = 0;
        for (HWND c = g_about ? ::GetWindow(g_about, GW_CHILD) : nullptr; c; c = ::GetWindow(c, GW_HWNDNEXT))
        {
            wchar_t t[64] = {};
            ::GetWindowTextW(c, t, 63);
            if (wcsncmp(t, L"Notepad++", 9)) continue;
            text = t;
            ::GetWindowRect(c, &vr);
            HDC dc = ::GetDC(c);
            HGDIOBJ of = ::SelectObject(dc, reinterpret_cast<HFONT>(::SendMessageW(c, WM_GETFONT, 0, 0)));
            SIZE sz{}; ::GetTextExtentPoint32W(dc, t, static_cast<int>(wcslen(t)), &sz);
            ::SelectObject(dc, of); ::ReleaseDC(c, dc);
            width = sz.cx;
            break;
        }
        if (g_about) ::GetWindowRect(::GetDlgItem(g_about, kAboutBitnessId), &br);
        check(text.compare(0, 15, L"Notepad++ KEX v") == 0 && br.left >= vr.left + width, L"B4",
              L"the About box says \"%ls\", with the bitness after it (text ends at %ld, bitness starts at %ld)", text.c_str(), vr.left + width, br.left);
        return 300;
    });
    add([] { return shot(L"about-kex"); });
    add([] {
        if (g_about) ::SendMessageW(g_about, WM_COMMAND, IDCANCEL, 0);
        focusEditor();
        return 300;
    });
    add([] {
        ::SendMessageW(npp._nppHandle, WM_COMMAND, settingsPreferencesId(PAGE_EDITING), 0);
        pump(300);
        HWND p = prefPage(0), d = prefDialog();
        bool ticks = true;
        for (int i = 0; i < M_COUNT; ++i) if (enableTicked(i) != modules[i]->isEnabled()) ticks = false;
        check(d && ::IsWindowVisible(d) && p && ::IsWindowVisible(p) && !::IsWindowVisible(prefPage(PAGE_TABS)), L"P1",
              L"KEX > Editing > Settings... shows the \"Editing\" page");
        check(ticks, L"P2", L"the on/off ticks on both pages match the running features");
        tlog(L"INFO page summary: \"%ls\"", itemText(p, IDC_SUMMARY).c_str());
        return 300;
    });
    add([] { return shot(L"preferences-kex-editing"); });
    add([] {
        showPrefPage(L"Quick Note");
        pump(200);
        HWND p = prefPage(PAGE_NOTE);
        std::wstring k = itemText(p, IDC_H_KEYSTATUS);
        check(p && ::IsWindowVisible(p) && !::IsWindowVisible(prefPage(PAGE_EDITING)), L"P3", L"\"Quick Note\" page shows when picked in the list");
        check(k.find(L"works") != std::wstring::npos, L"P4", L"the page reports the quick note hotkey: \"%ls\"", k.c_str());
        return 300;
    });
    add([] { return shot(L"preferences-kex-quicknote"); });
    add([] {
        showPrefPage(L"Tabs");
        pump(200);
        HWND p = prefPage(PAGE_TABS);
        check(p && ::IsWindowVisible(p) && !::IsWindowVisible(prefPage(PAGE_NOTE)) && ::IsDlgButtonChecked(p, IDC_S_EN) == BST_CHECKED,
            L"P3b", L"\"Tabs\" page shows tab snapping (on) and F12 hover tabs: \"%ls\"", itemText(p, IDC_S_STATUS).c_str());
        return 300;
    });
    add([] { return shot(L"preferences-kex-tabs"); });
    add([] {
        // "another program" owns Ctrl+Alt+M: drop ours, take it with a foreign window, start ours again
        setModuleEnabled(M_HOTKEY, false, false);
        BOOL got = ::RegisterHotKey(g_testWnd, 77, MOD_CONTROL | MOD_ALT, 'M');
        tlog(L"INFO helper window took Ctrl+Alt+M: %d", got);
        setModuleEnabled(M_HOTKEY, true, false);
        HotkeyStats hs = hotkeyStats();
        check(!hs.registered && hs.lastError == ERROR_HOTKEY_ALREADY_REGISTERED, L"P5",
            L"taken hotkey detected: registered=%d error=%lu", hs.registered ? 1 : 0, hs.lastError);
        std::wstring k = itemText(prefPage(PAGE_NOTE), IDC_H_KEYSTATUS);
        check(k.find(L"taken") != std::wstring::npos, L"P6", L"the page shows: \"%ls\"", k.c_str());
        return 400;
    });
    add([] { return shot(L"preferences-hotkey-taken"); });
    add([] {
        ::UnregisterHotKey(g_testWnd, 77);
        clickEnable(M_HOTKEY);   // off
        clickEnable(M_HOTKEY);   // and on again
        std::wstring k = itemText(prefPage(PAGE_NOTE), IDC_H_KEYSTATUS);
        check(hotkeyStats().registered && k.find(L"works") != std::wstring::npos, L"P7",
            L"after the other program lets go, switching the quick note off and on takes the key back: \"%ls\"", k.c_str());
        HWND p1 = prefPage(PAGE_TABS);
        ::SetDlgItemInt(p1, IDC_T_DELAY, 420, FALSE);   // typed number: applied half a second later
        pump(800);
        check(settings.getInt(modules[M_TABS]->key(), L"HideDelayMs", 0) == 420 && modules[M_TABS]->isEnabled(), L"P8",
            L"a number typed on the page is saved and the feature restarted with it");
        ::SetDlgItemInt(p1, IDC_T_DELAY, 350, FALSE);
        pump(800);
        ::SendMessageW(prefDialog(), WM_COMMAND, IDCANCEL, 0);
        pump(200);
        check(!prefDialog(), L"P9", L"the KEX Settings window closes");
        focusEditor();
        return 300;
    });

    // ---- falling letters -----------------------------------------------------------------------
    add([] {
        switchTo(L"a.cpp");
        focusEditor();
        HWND s = curSci();
        sci(views.sci(0), SCI_SETCARETWIDTH, 2);   // a wider caret shows up better in screenshots
        sci(views.sci(1), SCI_SETCARETWIDTH, 2);
        intptr_t a = posOf(s, 10, 4), b = sci(s, SCI_GETLINEENDPOSITION, 10);
        sci(s, SCI_SETSEL, a, b);
        int expect = visibleNonBlank(s, a, b);
        tlog(L"INFO deleting the selection on line 11 (%lld chars, %d visible non-blank)", static_cast<long long>(b - a), expect);
        lettersFreezeAfter(230);
        int before = lettersStats().totalSpawned;
        tap(VK_DELETE);   // real keyboard input
        pump(150);
        LettersStats st = lettersStats();
        check(st.totalSpawned - before == expect && expect > 0, L"F1",
            L"Delete key on a selection: %d letters spawned, expected %d", st.totalSpawned - before, expect);
        return 500;
    });
    add([] {
        LettersStats st = lettersStats();
        RECT nr; ::GetWindowRect(npp._nppHandle, &nr);
        check(st.overlayVisible && st.live > 0, L"F2", L"overlay alive with %d letters, bounding box %ls (Notepad++ window %ls)",
            st.live, rectStr(st.overlay).c_str(), rectStr(nr).c_str());
        HWND ov = ::FindWindowW(L"KexSuiteOverlay", L"KEX effects");
        LONG_PTR ex = ov ? ::GetWindowLongPtrW(ov, GWL_EXSTYLE) : 0;
        check(ov && (ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED) && (ex & WS_EX_NOACTIVATE) && (ex & WS_EX_TOPMOST), L"F3",
            L"overlay is layered, click-through, non-activating, topmost (exstyle 0x%lx)", static_cast<long>(ex));
        check(::GetForegroundWindow() == npp._nppHandle && views.viewOf(::GetFocus()) >= 0, L"F4", L"focus stays in the editor while letters fall");
        return shot(L"falling-letters-selection");
    });
    add([] {
        lettersFreezeAfter(-1);
        return until([] { return lettersStats().live == 0 && !lettersStats().overlayVisible; }, 6000);
    });
    add([] {
        check(g_untilOk, L"F5", L"all letters fell off the screen and the overlay hid itself (frames rendered so far: %d)", lettersStats().frames);
        HWND s = curSci();
        sci(s, SCI_GOTOPOS, posOf(s, 6, 18));   // after "gravity" on line 7
        focusEditor();
        lettersFreezeAfter(160);
        int before = lettersStats().totalSpawned;
        tap(VK_BACK); tap(VK_BACK); tap(VK_BACK);
        pump(120);
        check(lettersStats().totalSpawned - before == 3, L"F6", L"Backspace x3: %d letters spawned", lettersStats().totalSpawned - before);
        return 300;
    });
    add([] { return shot(L"falling-letters-backspace"); });
    add([] {
        lettersFreezeAfter(-1);
        pump(50);
        HWND s = curSci();
        intptr_t a = posOf(s, 4, 7), b = posOf(s, 4, 15);   // "Particle"
        sci(s, SCI_SETSEL, a, b);
        int before = lettersStats().totalSpawned;
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_EDIT_CUT);
        pump(80);
        check(lettersStats().totalSpawned - before == 8, L"F7", L"Edit > Cut of \"Particle\": %d letters spawned", lettersStats().totalSpawned - before);
        int su = lettersStats().skippedUndo;
        sci(s, SCI_DOCUMENTEND);
        sci(s, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>("UNDO_ME"));
        before = lettersStats().totalSpawned;
        sci(s, SCI_UNDO);
        pump(50);
        check(lettersStats().totalSpawned == before && lettersStats().skippedUndo > su, L"F8",
            L"undo of typed text does not rain letters (skipped undo deletes: %d)", lettersStats().skippedUndo - su);
        sci(s, SCI_GOTOPOS, 0);
        return 200;
    });
    add([] {
        open(L"big.txt");
        HWND s = curSci();
        focusEditor();
        sci(s, SCI_SETFIRSTVISIBLELINE, 0);
        sci(s, SCI_SETSEL, posOf(s, 2500, 0), posOf(s, 2502, 0));
        sci(s, SCI_SETFIRSTVISIBLELINE, 0);
        int before = lettersStats().totalSpawned;
        sci(s, SCI_CLEAR);
        pump(50);
        check(lettersStats().totalSpawned == before && lettersStats().lastCandidates == 0, L"F9", L"deleting off-screen lines spawns nothing");
        sci(s, SCI_SELECTALL);
        sci(s, SCI_SETFIRSTVISIBLELINE, 100);
        lettersFreezeAfter(260);
        before = lettersStats().totalSpawned;
        double t0 = nowMs();
        tap(VK_DELETE);
        pump(200);
        LettersStats st = lettersStats();
        check(st.lastCandidates > 200 && st.lastSpawned > 0 && st.lastSpawned <= 200, L"F10",
            L"Select All + Delete of 3000 lines: %d visible letters grouped into %d falling pieces (cap 200); total time incl. 200 ms wait %.0f ms",
            st.lastCandidates, st.lastSpawned, nowMs() - t0);
        return 300;
    });
    add([] { return shot(L"falling-letters-huge-delete"); });
    add([] {
        lettersFreezeAfter(-1);
        HWND s = curSci();
        sci(s, SCI_SETSAVEPOINT);   // so closing big.txt does not ask
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(100);
        switchTo(L"b.py");
        focusEditor();
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_SEARCH_REPLACE);
        return 700;
    });
    add([] {
        // Replace All: Notepad++ switches SCN_MODIFIED off during it and reports NPPN_GLOBALMODIFIED
        HWND dlg = findReplaceDlg();
        if (!dlg) { check(false, L"F11", L"Replace dialog not found"); return 100; }
        ::SetWindowTextW(::GetDlgItem(dlg, 1601), L"letters");   // IDFINDWHAT
        ::SetWindowTextW(::GetDlgItem(dlg, 1602), L"glyphs");    // IDREPLACEWITH
        int before = lettersStats().totalSpawned, gm = g_globalModified;
        ::SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(1609, BN_CLICKED), reinterpret_cast<LPARAM>(::GetDlgItem(dlg, 1609)));
        pump(300);
        std::string txt(static_cast<size_t>(sci(curSci(), SCI_GETLENGTH)) + 1, '\0');
        sci(curSci(), SCI_GETTEXT, txt.size(), reinterpret_cast<LPARAM>(&txt[0]));
        bool replaced = txt.find("glyphs") != std::string::npos;
        check(replaced && lettersStats().totalSpawned == before, L"F11",
            L"Replace All (%ls) spawned %d letters; NPPN_GLOBALMODIFIED seen %d time(s)", replaced ? L"text replaced" : L"NOT replaced",
            lettersStats().totalSpawned - before, g_globalModified - gm);
        ::SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
        ::ShowWindow(dlg, SW_HIDE);
        return 300;
    });
    add([] {
        BOOL was = TRUE;
        ::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &was, 0);
        BOOL setOk = ::SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0, reinterpret_cast<PVOID>(static_cast<INT_PTR>(FALSE)), 0);
        BOOL now = TRUE;
        ::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &now, 0);
        HWND s = curSci();
        focusEditor();
        sci(s, SCI_SETSEL, posOf(s, 0, 2), posOf(s, 0, 8));
        int before = lettersStats().totalSpawned, sk = lettersStats().skippedAnimOff;
        tap(VK_DELETE);
        pump(80);
        if (setOk && !now)
            check(lettersStats().totalSpawned == before && lettersStats().skippedAnimOff > sk, L"F12", L"Windows animation effects off: no letters (respected by default)");
        else
            tlog(L"SKIP F12 this system cannot switch SPI_SETCLIENTAREAANIMATION (set=%d, value now=%d)", setOk, now);
        ::SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0, reinterpret_cast<PVOID>(static_cast<INT_PTR>(was)), 0);
        lettersFreezeAfter(-1);
        pump(100);
        switchTo(L"c.txt");
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_VIEW_CLONE_TO_ANOTHER_VIEW);
        pump(200);
        HWND s2 = views.sci(1);
        check(views.current() == 1 && views.visible(1), L"F13a", L"c.txt cloned into the second view");
        ::SetFocus(s2);
        sci(s2, SCI_SETSEL, posOf(s2, 1, 0), posOf(s2, 1, 11));
        lettersFreezeAfter(200);
        before = lettersStats().totalSpawned;
        tap(VK_DELETE);
        pump(120);
        check(lettersStats().totalSpawned - before == 10, L"F13", L"second view: %d letters spawned from \"second line\"", lettersStats().totalSpawned - before);
        return 300;
    });
    add([] { return shot(L"falling-letters-second-view"); });
    add([] {
        lettersFreezeAfter(-1);
        return until([] { return lettersStats().live == 0; }, 6000);
    });

    // ---- smooth caret --------------------------------------------------------------------------
    add([] {
        bool ok = true;
        std::wstring detail;
        for (int v = 0; v < 2; ++v)
        {
            HWND s = views.sci(v);
            int cur = static_cast<int>(sci(s, SCI_GETCARETSTYLE));
            wchar_t b[96]; swprintf(b, 96, L"view%d on=%d style=0x%x; ", v + 1, smoothCaretOn(s) ? 1 : 0, cur);
            detail += b;
            // Scintilla draws the smooth caret itself: Notepad++'s caret setting is left as it is
            if (!smoothCaretOn(s) || (cur & CARETSTYLE_INS_MASK) == CARETSTYLE_INVISIBLE) ok = false;
        }
        g_caretStyle = static_cast<int>(sci(views.sci(0), SCI_GETCARETSTYLE));
        check(ok, L"C1", L"smooth caret on in Scintilla in both views, Notepad++'s caret style untouched (%ls)", detail.c_str());
        switchTo(L"a.cpp");
        focusEditor();
        ::SetFocus(views.sci(0));
        caretTestFreeze(-1, true);   // solid (no blink) so screenshots always catch it
        HWND s = views.sci(0);
        sci(s, SCI_GOTOPOS, posOf(s, 2, 0));
        pump(150);
        return 100;
    });
    add([] {
        HWND s = views.sci(0);
        CaretStats a = caretStats();
        intptr_t target = posOf(s, 8, 14);
        float tx = static_cast<float>(sci(s, SCI_POINTXFROMPOSITION, 0, target));
        float ty = static_cast<float>(sci(s, SCI_POINTYFROMPOSITION, 0, target));
        sci(s, SCI_GOTOPOS, target);
        std::wstring traj;
        double t0 = nowMs();
        int between = 0;
        while (nowMs() - t0 < 160)
        {
            pump(12);
            CaretStats c = caretStats();
            wchar_t b[64]; swprintf(b, 64, L"%.0fms:(%.1f,%.1f) ", nowMs() - t0, c.mainX, c.mainY);
            traj += b;
            if (c.mainY > a.mainY + 0.5f && c.mainY < ty - 0.5f) ++between;
        }
        CaretStats e = caretStats();
        tlog(L"INFO caret glide from (%.1f,%.1f) to (%.1f,%.1f): %ls", a.mainX, a.mainY, tx, ty, traj.c_str());
        check(between >= 2 && std::fabs(e.mainX - std::round(tx - 0.51f)) <= 1.0f && std::fabs(e.mainY - ty) < 0.5f, L"C2",
            L"caret glides through %d intermediate positions and lands on the target (%.1f,%.1f)", between, e.mainX, e.mainY);
        caretTestFreeze(0.45, true);
        sci(s, SCI_GOTOPOS, posOf(s, 2, 0));
        pump(120);
        return 200;
    });
    add([] { return shot(L"caret-glide-frozen-midway"); });
    add([] {
        caretTestFreeze(-1, true);
        HWND s = views.sci(0);
        sci(s, SCI_GOTOPOS, posOf(s, 10, 30));
        pump(200);
        CaretStats c = caretStats();
        check(c.visible && c.carets == 1, L"C3", L"smooth caret visible at (%.0f,%.0f), %.0f px high", c.mainX, c.mainY, c.mainH);
        return 100;
    });
    add([] { return shot(L"caret-normal"); });
    add([] {
        HWND s = views.sci(0);
        sci(s, SCI_SETSELECTIONMODE, SC_SEL_RECTANGLE);
        sci(s, SCI_SETRECTANGULARSELECTIONANCHOR, posOf(s, 18, 3));
        sci(s, SCI_SETRECTANGULARSELECTIONCARET, posOf(s, 22, 8));
        pump(200);
        CaretStats c = caretStats();
        check(c.carets == 5, L"C4", L"rectangular selection over 5 lines: %d carets drawn", c.carets);
        return 100;
    });
    add([] { return shot(L"caret-rectangular-selection"); });
    add([] {
        HWND s = views.sci(0);
        sci(s, SCI_CANCEL);
        sci(s, SCI_SETSELECTIONMODE, SC_SEL_STREAM);
        sci(s, SCI_GOTOPOS, posOf(s, 6, 4));
        sci(s, SCI_SETOVERTYPE, 1);
        pump(200);
        CaretStats c = caretStats();
        check(c.block && c.carets == 1, L"C5", L"overtype mode: block caret");
        return 100;
    });
    add([] { return shot(L"caret-overtype-block"); });
    add([] {
        HWND s = views.sci(0);
        sci(s, SCI_SETOVERTYPE, 0);
        int z0 = static_cast<int>(sci(s, SCI_GETZOOM));
        sci(s, SCI_SETZOOM, z0 + 5);
        pump(200);
        CaretStats c = caretStats();
        float lh = static_cast<float>(sci(s, SCI_TEXTHEIGHT, 6));
        check(std::fabs(c.mainH - lh) < 0.5f, L"C6", L"zoom +5: caret height %.0f = line height %.0f", c.mainH, lh);
        sci(s, SCI_SETZOOM, z0);
        pump(150);
        sci(s, SCI_GOTOPOS, posOf(s, 12, 4));
        pump(150);
        CaretStats b = caretStats();
        sci(s, SCI_LINESCROLL, 0, 3);
        pump(30);
        CaretStats a = caretStats();
        float lh2 = static_cast<float>(sci(s, SCI_TEXTHEIGHT, 0));
        check(std::fabs((b.mainY - a.mainY) - 3 * lh2) < 0.5f, L"C7", L"scroll by 3 lines: caret moved %.0f px at once (3 lines = %.0f px)", b.mainY - a.mainY, 3 * lh2);
        sci(s, SCI_LINESCROLL, 0, -3);
        HWND other = ::FindWindowExW(npp._nppHandle, nullptr, L"ReBarWindow32", nullptr);
        ::SetFocus(other ? other : npp._nppHandle);
        pump(80);
        bool hid = !caretStats().visible;
        ::SetFocus(s);
        pump(150);
        check(hid && caretStats().visible, L"C8", L"caret hides on focus loss and comes back on focus");
        HWND s2 = views.sci(1);
        ::SetFocus(s2);
        pump(150);
        check(caretStats().target == s2 && caretStats().visible, L"C9", L"second view focused: caret drawn in view 2");
        ::SetFocus(s);
        pump(100);
        return 100;
    });
    add([] {
        // Notepad++'s caret setting (Preferences > Editing) changes the smooth caret too: a block caret
        HWND s = views.sci(0);
        const int orig = static_cast<int>(sci(s, SCI_GETCARETSTYLE));
        sci(s, SCI_SETCARETSTYLE, CARETSTYLE_BLOCK);
        sci(s, SCI_GOTOPOS, posOf(s, 3, 0));
        pump(150);
        const CaretStats b = caretStats();
        check(b.visible && b.block, L"C10", L"caret style set to block in Notepad++: the smooth caret is a block too (%.0f px high)", b.mainH);
        sci(s, SCI_SETCARETSTYLE, orig);   // the user's real value again
        sci(s, SCI_GOTOPOS, posOf(s, 3, 2));
        pump(150);
        clickEnable(M_CARET);   // its tick on the KEX Editing page
        const int r0 = static_cast<int>(sci(views.sci(0), SCI_GETCARETSTYLE));
        check(!modules[M_CARET]->isEnabled() && !smoothCaretOn(views.sci(0)) && !smoothCaretOn(views.sci(1)) && r0 == orig && orig == g_caretStyle, L"C11",
            L"caret off from Preferences: Scintilla's own caret again in both views, caret style untouched (0x%x)", r0);
        return 300;
    });
    add([] { return shot(L"caret-disabled-scintilla-caret-back"); });
    add([] {
        clickEnable(M_CARET);
        focusEditor();
        pump(100);
        check(modules[M_CARET]->isEnabled() && smoothCaretOn(views.sci(0)) && smoothCaretOn(views.sci(1)), L"C12",
            L"caret back on from Preferences");
        caretTestFreeze(-1, false);
        return 100;
    });

    add([] {
        // how the caret blinks (KEX Editing > Smooth caret > Blink): fades, on and off as Notepad++'s, or not at all
        HWND page = prefPage(PAGE_EDITING);
        HWND s = views.sci(0);
        const int period = static_cast<int>(sci(s, SCI_GETCARETPERIOD));
        const int was = settings.getInt(modules[M_CARET]->key(), L"Blink", 0);
        float lo[3] = {}, hi[3] = {};
        int mid[3] = {};
        for (int k = 2; k >= 0; --k)
        {
            pickCombo(page, IDC_C_BLINK, k);
            ::SetFocus(s);
            sci(s, SCI_GOTOPOS, posOf(s, 2, k + 1));
            lo[k] = 2; hi[k] = -1;
            const double end = nowMs() + 1600;
            while (nowMs() < end)
            {
                ::InvalidateRect(s, nullptr, FALSE);
                ::UpdateWindow(s);
                const CaretStats c = caretStats();
                if (c.visible)
                {
                    lo[k] = std::min(lo[k], c.alpha); hi[k] = std::max(hi[k], c.alpha);
                    if (c.alpha > 0.02f && c.alpha < 0.98f) ++mid[k];
                }
                pump(12);
            }
        }
        const int saved = settings.getInt(modules[M_CARET]->key(), L"Blink", -1);
        if (period > 0)
        {
            check(lo[2] == 1.0f && hi[2] == 1.0f, L"C13", L"Blink \"Never\": the caret stays fully on (%.2f..%.2f over 1.6 s)", lo[2], hi[2]);
            check(lo[1] == 0.0f && hi[1] == 1.0f && mid[1] == 0, L"C14", L"Blink \"On and off\": hard on and off as Notepad++'s caret (%d frames in between)", mid[1]);
            check(lo[0] == 0.0f && hi[0] == 1.0f && mid[0] > 0, L"C15", L"Blink \"Fade\" (the default): fades in and out (%d frames in between)", mid[0]);
        }
        else
            tlog(L"SKIP C13-C15 Notepad++'s caret doesn't blink here (period %d)", period);
        check(saved == 0 && ::SendDlgItemMessageW(page, IDC_C_BLINK, CB_GETCURSEL, 0, 0) == 0, L"C16", L"the choice is remembered (Blink=%d)", saved);
        if (was != 0) pickCombo(page, IDC_C_BLINK, was);
        return 100;
    });

    // ---- a Notepad++ for each desktop: a second notepad++.exe ---------------------------------------
    add([] {
        DesktopStats d = desktopStats();
        check(modules[M_DESKTOP]->isEnabled() && !d.newWindow, L"D1", L"per-desktop windows on; this is the first window");
        removeDeskSession(kDeskA);
        removeDeskSession(kDeskB);
        // what a copy must reproduce: a.cpp active with its caret, the other views, and an untitled tab with text
        switchTo(L"c.txt");
        if (views.current() == 1 && views.nbFiles(1) > 1) nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);   // the clone in view 2
        views.activate(0, 0);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_NEW);
        sci(curSci(), SCI_SETTEXT, 0, reinterpret_cast<LPARAM>(kDeskNote));
        sci(curSci(), SCI_GOTOPOS, 12);
        g_deskNote = curName();
        g_deskNoteBuf = static_cast<intptr_t>(nppMsg(NPPM_GETCURRENTBUFFERID));
        {
            // its styles go along: a colour on one occurrence, a coloured token made bold, one italic word
            HWND ns = curSci();
            sci(ns, SCI_SETSEL, 5, 9);     // "note"
            tokCommand(IDM_SEARCH_MARKONEEXT4);
            sci(ns, SCI_SETSEL, 18, 22);   // "line"
            tokCommand(IDM_SEARCH_MARKALLEXT1);
            tokCommand(static_cast<UINT>(tokenCommandId(0)));   // Bold
            sci(ns, SCI_SETSEL, 11, 17);   // "second"
            tokCommand(static_cast<UINT>(tokenCommandId(4)));   // Style One Token > Italic
            sci(ns, SCI_GOTOPOS, 12);
            settle(200);
        }
        switchTo(L"a.cpp");
        focusEditor();
        sci(curSci(), SCI_GOTOPOS, posOf(curSci(), 4, 2));
        pump(150);
        recordDeskLayout();
        tlog(L"INFO desktop copy expected:%ls", deskLayoutText().c_str());
        // a second notepad++.exe that finds this window on its own desktop hands it its file, as Notepad++ always did
        writeFile(path(L"d1.txt"), "handed over\r\n");
        launchSecond(L"0", path(L"d1.txt"));
        return until([] { return !g_second.hProcess || ::WaitForSingleObject(g_second.hProcess, 0) == WAIT_OBJECT_0; }, 20000);
    });
    add([] {
        DWORD code = 0;
        if (g_second.hProcess) ::GetExitCodeProcess(g_second.hProcess, &code);
        closeSecond(false);
        pump(300);
        check(g_untilOk && countNppWindows() == 1 && curName() == L"d1.txt", L"D2",
              L"notepad++.exe d1.txt with this window on the same desktop: it exited (code %lu) and this window opened d1.txt (%ls)", code, curName().c_str());
        if (curName() == L"d1.txt") nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        switchTo(L"a.cpp");
        pump(150);
        // the same, started on a desktop without Notepad++
        launchSecond(L"1", L"");
        return until([] { return deskCopyReady(L"a.cpp", g_deskTabs[0]); }, 30000);
    });
    add([] { return shot(L"desktop-new-window"); });
    add([] {
        HWND w = g_secondWnd;
        std::wstring why;
        const bool layout = sameDeskLayout(w, 0, &why);
        check(g_untilOk && w && ::IsWindowVisible(w) && countNppWindows() == 2 && ::IsWindow(npp._nppHandle), L"D3",
              L"notepad++.exe on a desktop without Notepad++: a new Notepad++ window (pid %lu) opened there, this one stayed", g_second.dwProcessId);
        check(layout, L"D4", L"the new window has the same tabs in every view, the same active tabs and the same active view%ls", why.c_str());
        HWND s = reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, g_deskView, 0));
        const intptr_t caret = s ? static_cast<intptr_t>(::SendMessageW(s, SCI_GETCURRENTPOS, 0, 0)) : -1;
        check(caret == g_deskCaret, L"D5", L"a.cpp's caret is where it was in the first window (%lld, expected %lld)",
              static_cast<long long>(caret), static_cast<long long>(g_deskCaret));
        // the untitled tab: a copy of its text, caret and name, unmodified so closing that window does not ask to save it
        std::wstring text;
        intptr_t noteCaret = -1;
        LRESULT modified = -1;
        if (g_deskNoteView >= 0 && ::SendMessageW(w, NPPM_KEX_ACTIVATEDOC, g_deskNoteView, g_deskNoteIndex))
        {
            HWND ns = reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, g_deskNoteView, 0));
            wchar_t t[256] = {};
            ::SendMessageW(ns, WM_GETTEXT, 255, reinterpret_cast<LPARAM>(t));
            text = t;
            noteCaret = static_cast<intptr_t>(::SendMessageW(ns, SCI_GETCURRENTPOS, 0, 0));
            modified = ::SendMessageW(ns, SCI_GETMODIFY, 0, 0);
        }
        if (g_deskNoteView >= 0)
            ::SendMessageW(reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, g_deskNoteView, 0)), SCI_COLOURISE, 0, -1);
        pump(300);
        {
            // the note's styles came along
            HWND ns = g_deskNoteView >= 0 ? reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, g_deskNoteView, 0)) : nullptr;
            auto styleOf = [ns](int pos) { return static_cast<int>(::SendMessageW(ns, SCI_GETSTYLEAT, pos, 0)) & 0xFF; };
            const LRESULT note = ns ? ::SendMessageW(ns, SCI_INDICATORVALUEAT, 22, 5) : -1;
            const LRESULT line = ns ? ::SendMessageW(ns, SCI_INDICATORVALUEAT, 25, 18) : -1;
            const LRESULT lineBold = ns ? ::SendMessageW(ns, SCI_STYLEGETWEIGHT, styleOf(19), 0) : -1;
            const LRESULT secondItalic = ns ? ::SendMessageW(ns, SCI_STYLEGETITALIC, styleOf(12), 0) : -1;
            const LRESULT deskPlain = ns ? (::SendMessageW(ns, SCI_STYLEGETITALIC, styleOf(1), 0) == 0 && ::SendMessageW(ns, SCI_STYLEGETWEIGHT, styleOf(1), 0) < SC_WEIGHT_BOLD) : 0;
            check(note == 1 && line == kTokValue && lineBold >= SC_WEIGHT_BOLD && secondItalic && deskPlain, L"D6b",
                  L"the untitled tab's styles came along: \"note\" coloured (%d), \"line\" a bold token (%d, weight %d), \"second\" italic (%d)",
                  static_cast<int>(note), static_cast<int>(line), static_cast<int>(lineBold), static_cast<int>(secondItalic));
        }
        const std::wstring title = windowTitle(w);
        check(text == L"desk note\r\nsecond line" && noteCaret == 12 && modified == 0 && title.find(g_deskNote) != std::wstring::npos, L"D6",
              L"untitled tab %ls copied: text \"%ls\", caret %lld, unmodified (%d), title \"%ls\"", g_deskNote.c_str(),
              text.substr(0, 9).c_str(), static_cast<long long>(noteCaret), static_cast<int>(modified), title.c_str());
        // text typed in that window is backed up into its own folder, as in the first window
        if (g_deskNoteView >= 0)
        {
            ::SendMessageW(w, NPPM_MENUCOMMAND, 0, IDM_FILE_NEW);
            HWND ns = reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, g_deskNoteView, 0));
            const std::wstring typed(kDeskTyped, kDeskTyped + sizeof(kDeskTyped) - 1);
            for (wchar_t c : typed) ::SendMessageW(ns, WM_CHAR, c, 1);   // typed, as Scintilla's WM_SETTEXT takes 8-bit text
        }
        return until([] { return deskTypedSaved(kDeskA); }, 25000);
    });
    add([] {
        const bool backedUp = g_untilOk;
        const int backups = filesIn(deskBackupDir(kDeskA));
        const std::wstring leftover = deskCopyFolder();
        closeSecond(true);   // as if it crashed: it isn't closed, its process ends
        pump(300);
        check(!fileExists(leftover) && countNppWindows() == 1 && curName() == L"a.cpp", L"D7",
              L"the copy's temporary folder was removed (%ls) and this window kept a.cpp active", leftover.c_str());
        check(backedUp, L"D7b", L"the new window backed up typed text into its own folder (%d file(s) in backup\\desktop-%ls) and saved its own session",
              backups, kDeskA);
        // a file opened on a desktop without Notepad++: the copied tabs, then that file, active
        writeFile(path(L"d2.txt"), "opened on desktop 2\r\n");
        launchSecond(L"1", path(L"d2.txt"), kDeskB);
        return until([] { return deskCopyReady(L"d2.txt", g_deskTabs[0] + 1); }, 30000);
    });
    add([] {
        HWND w = g_secondWnd;
        std::wstring why;
        const bool layout = sameDeskLayout(w, 1, &why);
        const int n = w ? static_cast<int>(::SendMessageW(w, NPPM_KEX_GETNBVIEWFILES, 0, 0)) : 0;
        const int active = w ? static_cast<int>(::SendMessageW(w, NPPM_KEX_GETVIEWCURRENTINDEX, 0, 0)) : -2;
        check(g_untilOk && layout && n == g_deskTabs[0] + 1 && active == n - 1 && windowTitle(w).find(L"d2.txt") != std::wstring::npos, L"D8",
              L"notepad++.exe d2.txt on a desktop without Notepad++: the copied tabs, then d2.txt last and active (%d of %d)%ls", active + 1, n, why.c_str());
        closeSecond(true);
        pump(300);
        // tidy up: the untitled tab goes without a question
        for (int v = 0; v < views.count(); ++v)
            for (int i = 0; views.visible(v) && i < views.nbFiles(v); ++i)
                if (views.bufferId(v, i) == g_deskNoteBuf)
                {
                    views.activate(v, i);
                    sci(curSci(), SCI_SETSAVEPOINT);
                    nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
                    v = views.count();
                    break;
                }
        switchTo(L"a.cpp");
        focusEditor();
        pump(150);
        return 100;
    });
    add([] {
        // Notepad++ started again on desktop A, whose window crashed: it comes back with that desktop's own
        // tabs, including the typed text from its backup, instead of a new copy of this window's tabs
        launchSecond(L"1", L"", kDeskA);
        return until([] {
            if (!g_second.hProcess || ::WaitForSingleObject(g_second.hProcess, 0) == WAIT_OBJECT_0) return true;
            HWND h = nullptr;
            g_secondWnd = nullptr;
            while ((h = ::FindWindowExW(nullptr, h, L"Notepad++", nullptr)) != nullptr)
            {
                DWORD pid = 0;
                ::GetWindowThreadProcessId(h, &pid);
                if (pid == g_second.dwProcessId && ::IsWindowVisible(h)) g_secondWnd = h;
            }
            return g_secondWnd && ::SendMessageW(g_secondWnd, NPPM_KEX_GETNBVIEWFILES, 0, 0) > 0;
        }, 30000);
    });
    add([] {
        HWND w = g_secondWnd;
        if (!g_untilOk || !w)
        {
            DWORD code = 0;
            if (g_second.hProcess) ::GetExitCodeProcess(g_second.hProcess, &code);
            tlog(L"INFO D9 the window on that desktop: ready %d, window %p, process %ls (exit code %lu), %d Notepad++ window(s)",
                 g_untilOk ? 1 : 0, static_cast<void*>(w), code == STILL_ACTIVE ? L"running" : L"ended", code, countNppWindows());
        }
        pump(500);
        const std::wstring typed(kDeskTyped, kDeskTyped + sizeof(kDeskTyped) - 1);
        const std::wstring found = (g_untilOk && w) ? findTextInSecond(w, typed) : L"";
        if (found.empty() && w)
            for (int v = 0; v < 4; ++v)
                for (int i = 0, n = static_cast<int>(::SendMessageW(w, NPPM_KEX_GETNBVIEWFILES, v, 0)); i < n; ++i)
                    if (::SendMessageW(w, NPPM_KEX_ACTIVATEDOC, v, i))
                    {
                        HWND s = reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, v, 0));
                        wchar_t t[64] = {};
                        ::SendMessageW(s, WM_GETTEXT, 63, reinterpret_cast<LPARAM>(t));
                        tlog(L"INFO   view %d tab %d: %ls | %ls", v + 1, i + 1, windowTitle(w).c_str(), t);
                    }
        check(!found.empty() && countNppWindows() == 2, L"D9",
              L"Notepad++ started again on that desktop: its own session came back with the backed-up text (\"%ls\")", found.substr(0, 26).c_str());
        const std::string own = readAll(settings.dir() + L"\\kex-desktop-" + kDeskA + L".log");
        check(own.find("own session") != std::string::npos, L"D10",
              L"that window logs to its own kex-desktop-<id>.log (%d bytes), so it doesn't overwrite kex.log", static_cast<int>(own.size()));
        closeSecond(true);
        pump(300);
        removeDeskSession(kDeskA);
        removeDeskSession(kDeskB);
        ::DeleteFileW((settings.dir() + L"\\kex-desktop-" + kDeskA + L".log").c_str());
        ::DeleteFileW((settings.dir() + L"\\kex-desktop-" + kDeskB + L".log").c_str());
        switchTo(L"a.cpp");
        focusEditor();
        return 100;
    });
    addDocSyncSteps(add);

    // ---- global hotkey ---------------------------------------------------------------------------
    add([] {
        check(hotkeyStats().registered, L"H1", L"global hotkey %ls registered", hotkeyStats().text.c_str());
        STARTUPINFOW si{}; si.cb = sizeof(si);
        wchar_t cmd[] = L"notepad.exe";
        BOOL ok = ::CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &g_other);
        tlog(L"INFO started notepad.exe as 'another program': %d", ok);
        return until([] { EnumCtx c{ g_other.dwProcessId, nullptr }; ::EnumWindows(findTop, reinterpret_cast<LPARAM>(&c)); g_otherWnd = c.found; return g_otherWnd != nullptr; }, 15000);
    });
    add([] {
        if (g_otherWnd) ::MoveWindow(g_otherWnd, 340, 220, 620, 420, TRUE);
        ::DeleteFileW(quickNoteFile().c_str());
        ::ShowWindow(npp._nppHandle, SW_MINIMIZE);
        pump(200);
        if (g_otherWnd) ::SetForegroundWindow(g_otherWnd);
        ::SetCursorPos(420, 300);
        pump(250);
        tlog(L"INFO Notepad++ minimized=%d, foreground is the other program: %d", ::IsIconic(npp._nppHandle), ::GetForegroundWindow() == g_otherWnd);
        int delivered = pressHotkey();
        tlog(L"INFO SendInput Ctrl+Alt+M -> WM_HOTKEY delivered: %ls", delivered ? L"yes" : L"no (handler driven directly)");
        HWND q = quickNoteWindow();
        RECT r{}; if (q) ::GetWindowRect(q, &r);
        POINT pt{ 420, 300 };
        MONITORINFO mi{ sizeof(mi) }; ::GetMonitorInfoW(::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
        int dx = (r.left + r.right) / 2 - (mi.rcWork.left + mi.rcWork.right) / 2, dy = (r.top + r.bottom) / 2 - (mi.rcWork.top + mi.rcWork.bottom) / 2;
        check(q && ::IsWindowVisible(q) && std::abs(dx) <= 2 && std::abs(dy) <= 2, L"Q1",
            L"hotkey from another program while Notepad++ is minimized: quick note %ls centred on the screen (off by %d,%d; WM_HOTKEY from real key events: %ls)",
            rectStr(r).c_str(), dx, dy, delivered ? L"yes" : L"no");
        check(q && ::GetForegroundWindow() == q && ::GetFocus() == quickNoteEditor() && ::IsIconic(npp._nppHandle), L"Q2",
            L"the note is in front with the typing focus; Notepad++ stays minimized");
        tap('N'); tap('O'); tap('T'); tap('E');
        return 300;
    });
    add([] { return shot(L"quick-note"); });
    add([] {
        HWND ed = quickNoteEditor();
        char buf[64] = {};
        if (ed) sci(ed, SCI_GETTEXT, sizeof(buf), reinterpret_cast<LPARAM>(buf));
        check(strcmp(buf, "note") == 0, L"Q3", L"typing goes into the note: \"%hs\"", buf);
        int delivered = pressHotkey();
        pump(200);
        std::string saved;
        if (FILE* f = _wfopen(quickNoteFile().c_str(), L"rb")) { char b[64] = {}; size_t n = fread(b, 1, sizeof(b) - 1, f); fclose(f); saved.assign(b, n); }
        check(!quickNoteWindow() && !::FindWindowW(L"KexQuickNote", nullptr) && ::GetForegroundWindow() == g_otherWnd && saved == "note", L"Q4",
            L"hotkey again: note gone, focus back to the other program, text saved to %ls (\"%hs\"; WM_HOTKEY: %ls)",
            quickNoteFile().c_str(), saved.c_str(), delivered ? L"yes" : L"no");
        return 200;
    });
    add([] {
        pressHotkey();
        HWND ed = quickNoteEditor();
        char buf[64] = {};
        if (ed) sci(ed, SCI_GETTEXT, sizeof(buf), reinterpret_cast<LPARAM>(buf));
        check(ed && strcmp(buf, "note") == 0 && sci(ed, SCI_GETCURRENTPOS) == 4, L"Q5", L"reopened with the text kept, caret at the end: \"%hs\"", buf);
        tap(VK_ESCAPE);
        pump(300);
        check(!quickNoteWindow() && ::GetForegroundWindow() == g_otherWnd, L"Q6", L"Esc hides the note and gives the focus back");
        return 100;
    });
    add([] {
        pressHotkey();
        ::SetForegroundWindow(g_otherWnd);
        pump(250);
        HWND q = quickNoteWindow();
        bool lostFocus = ::GetForegroundWindow() == g_otherWnd;
        pressHotkey();
        pump(200);
        check(q && lostFocus && !quickNoteWindow() && !::FindWindowW(L"KexQuickNote", nullptr) && ::GetForegroundWindow() == g_otherWnd, L"Q7",
            L"clicked away, note still on screen: one press hides it and the other program keeps the focus");
        // "Always on top" off and the note fully covered: the press brings it back instead
        const wchar_t* k = modules[M_HOTKEY]->key();
        settings.setInt(k, L"OnTop", 0); modules[M_HOTKEY]->loadOptions();
        pressHotkey();
        q = quickNoteWindow();
        RECT nr{}; if (q) ::GetWindowRect(q, &nr);
        RECT orig{}; ::GetWindowRect(g_otherWnd, &orig);
        ::SetWindowPos(g_otherWnd, HWND_TOP, nr.left - 30, nr.top - 30, nr.right - nr.left + 60, nr.bottom - nr.top + 60, 0);
        ::SetForegroundWindow(g_otherWnd);
        pump(250);
        pressHotkey();
        bool broughtBack = q && quickNoteWindow() == q && ::GetForegroundWindow() == q;
        pressHotkey();
        pump(200);
        check(broughtBack && !quickNoteWindow(), L"Q8", L"covered by another window: a press brings it to front, the next hides it");
        settings.setInt(k, L"OnTop", 1); modules[M_HOTKEY]->loadOptions();
        ::MoveWindow(g_otherWnd, orig.left, orig.top, orig.right - orig.left, orig.bottom - orig.top, TRUE);
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        focusEditor();
        pump(200);
        return 200;
    });
    add([] {
        // the options: line numbers, no wrapping, current line, open where it was left
        const wchar_t* k = modules[M_HOTKEY]->key();
        settings.setInt(k, L"LineNumbers", 1); settings.setInt(k, L"WordWrap", 0); settings.setInt(k, L"CurrentLine", 1); settings.setInt(k, L"RememberPlace", 1);
        modules[M_HOTKEY]->loadOptions();
        pressHotkey();
        pump(200);
        HWND q = quickNoteWindow(), ed = quickNoteEditor();
        const LONG_PTR st = q ? ::GetWindowLongPtrW(q, GWL_STYLE) : 0;
        check(q && ed && !(st & WS_CAPTION) && sci(ed, SCI_GETMARGINWIDTHN, 0) > 0 && sci(ed, SCI_GETWRAPMODE) == SC_WRAP_NONE && sci(ed, SCI_GETCARETLINEVISIBLE),
              L"Q9", L"no title bar; line numbers %d px wide, no wrapping, current line shown", q && ed ? static_cast<int>(sci(ed, SCI_GETMARGINWIDTHN, 0)) : -1);
        RECT r{}; if (q) ::GetWindowRect(q, &r);
        auto hit = [&](int x, int y) { return static_cast<int>(::SendMessageW(q, WM_NCHITTEST, 0, MAKELPARAM(x, y))); };
        const int top = hit((r.left + r.right) / 2, r.top + 2), corner = hit(r.right - 2, r.bottom - 2), left = hit(r.left + 2, (r.top + r.bottom) / 2),
                  mid = hit((r.left + r.right) / 2, (r.top + r.bottom) / 2);
        check(top == HTCAPTION && corner == HTBOTTOMRIGHT && left == HTLEFT && mid == HTCLIENT, L"Q10",
              L"its edge: top moves it (%d), corner and sides resize it (%d, %d), the middle is text (%d)", top, corner, left, mid);
        if (q) ::SetWindowPos(q, nullptr, 60, 50, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        pressHotkey();
        pump(250);
        pressHotkey();
        pump(200);
        RECT r2{}; if (quickNoteWindow()) ::GetWindowRect(quickNoteWindow(), &r2);
        check(quickNoteWindow() && r2.left == 60 && r2.top == 50, L"Q11", L"\"Open where I left it\": it comes back at %ls", rectStr(r2).c_str());
        pressHotkey();
        pump(200);
        settings.setInt(k, L"LineNumbers", 0); settings.setInt(k, L"WordWrap", 1); settings.setInt(k, L"CurrentLine", 0); settings.setInt(k, L"RememberPlace", 0);
        modules[M_HOTKEY]->loadOptions();
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        focusEditor();
        pump(200);
        return 200;
    });

    add([] {
        // a chosen file as the note's text (KEX Quick Note > Note file), with its own line endings
        const std::wstring f = path(L"chosen-note.txt");
        writeFile(f, "chosen text\nsecond line\n");
        settings.setStr(modules[M_HOTKEY]->key(), L"NoteFile", f);
        modules[M_HOTKEY]->loadOptions();
        pressHotkey();
        pump(300);
        HWND ed = quickNoteEditor();
        const std::string text = ed ? docText(ed) : std::string();
        check(ed && text == "chosen text\nsecond line\n" && sci(ed, SCI_GETEOLMODE) == SC_EOL_LF && quickNoteFile() == f && quickNoteFileError().empty(), L"Q12",
              L"\"Note file\" set: the note shows that file's text with its Unix line endings (\"%hs\")", text.substr(0, 11).c_str());
        check(ed && smoothCaretOn(ed), L"Q13", L"the note has the smooth caret, as the views do");
        // deleting there rains letters, as in the views
        lettersFreezeAfter(160);
        const int before = lettersStats().totalSpawned;
        if (ed) { ::SetFocus(ed); sci(ed, SCI_SETSEL, 0, 6); }   // "chosen"
        tap(VK_DELETE);
        pump(200);
        check(lettersStats().totalSpawned - before == 6, L"Q14", L"deleting \"chosen\" in the note: %d letters fall", lettersStats().totalSpawned - before);
        return shot(L"quick-note-letters");
    });
    add([] {
        lettersFreezeAfter(-1);
        tap('K');
        pump(100);
        pressHotkey();   // hides it, and saves
        pump(300);
        const std::string saved = readAll(path(L"chosen-note.txt"));
        check(!quickNoteWindow() && saved == "k text\nsecond line\n", L"Q15", L"hidden again: the chosen file now reads \"%hs\", line endings kept",
              saved.substr(0, 6).c_str());
        settings.setStr(modules[M_HOTKEY]->key(), L"NoteFile", L"");
        modules[M_HOTKEY]->loadOptions();
        check(quickNoteFile() == settings.dir() + L"\\kex-quicknote.txt", L"Q16", L"\"Note file\" emptied: back to the note's own file");
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        focusEditor();
        return until([] { return lettersStats().live == 0; }, 6000);
    });
    add([] {
        // Enter keeps the indentation of the line above, tabs as tabs and spaces as spaces
        tlog(L"INFO Notepad++ auto-indent on: %d", static_cast<int>(nppMsg(NPPM_ISAUTOINDENTON, 0, 0)));
        pressHotkey();
        pump(250);
        HWND ed = quickNoteEditor();
        if (!ed) { check(false, L"Q17", L"the note opens for the indentation test"); return 100; }
        g_noteText = docText(ed);
        sci(ed, SCI_SETEOLMODE, SC_EOL_LF);
        sci(ed, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>("\tabc"));
        sci(ed, SCI_DOCUMENTEND);
        const int before = hotkeyStats().indents;
        tap(VK_RETURN);
        tap('X');
        pump(100);
        sci(ed, SCI_NEWLINE);   // the path Notepad++'s own Enter takes, as a second way in
        pump(100);
        const std::string tabs = docText(ed);
        sci(ed, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>("    def f():"));
        sci(ed, SCI_DOCUMENTEND);
        tap(VK_RETURN);
        pump(100);
        const std::string spaces = docText(ed);
        // Enter in the middle of the blanks: the new line gets the line above's indentation, not more
        sci(ed, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>("\t\tx"));
        sci(ed, SCI_GOTOPOS, 1);
        tap(VK_RETURN);
        pump(100);
        const std::string middle = docText(ed);
        check(tabs == "\tabc\n\tx\n\t" && spaces == "    def f():\n    " && middle == "\t\n\tx" && hotkeyStats().indents - before == 4, L"Q17",
              L"Enter in the note keeps the line above's indentation: tabs %ls, spaces %ls, from inside the blanks %ls (%d kept)",
              tabs == "\tabc\n\tx\n\t" ? L"ok" : L"WRONG", spaces == "    def f():\n    " ? L"ok" : L"WRONG", middle == "\t\n\tx" ? L"ok" : L"WRONG",
              hotkeyStats().indents - before);
        sci(ed, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>(g_noteText.c_str()));
        return 100;
    });
    add([] {
        // the pin on the top strip: pins the note where it is; pinned, it sends it back to the middle
        const wchar_t* k = modules[M_HOTKEY]->key();
        HWND q = quickNoteWindow();
        if (!q) { check(false, L"Q18", L"the note is open for the pin test"); return 100; }
        ::SetWindowPos(q, nullptr, 80, 70, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        pump(50);
        const RECT pin = quickNotePinRect();
        RECT r{}; ::GetWindowRect(q, &r);
        const POINT pc{ (pin.left + pin.right) / 2, (pin.top + pin.bottom) / 2 };
        const int onPin = static_cast<int>(::SendMessageW(q, WM_NCHITTEST, 0, MAKELPARAM(pc.x, pc.y)));
        const int strip = static_cast<int>(::SendMessageW(q, WM_NCHITTEST, 0, MAKELPARAM(pin.left - 20, pc.y)));
        check(pin.right > pin.left && pin.right <= r.right && pin.top >= r.top && pin.bottom - r.top <= 30 && onPin == HTCLIENT && strip == HTCAPTION, L"Q18",
              L"the pin sits on the top strip at the right %ls: a button there (%d), the strip beside it still moves the note (%d)",
              rectStr(pin).c_str(), onPin, strip);
        const int pins = hotkeyStats().pins;
        // what the click lands on (for the log when it misses)
        HWND under = ::WindowFromPoint(pc);
        wchar_t underCls[64] = {};
        if (under) ::GetClassNameW(under, underCls, 63);
        // every visible top-level window over that point, top first (one may take the click though it lets WindowFromPoint through)
        static std::wstring s_over;
        s_over.clear();
        static POINT s_pc;
        s_pc = pc;
        ::EnumWindows([](HWND w, LPARAM) -> BOOL {
            RECT wr{};
            if (::IsWindowVisible(w) && ::GetWindowRect(w, &wr) && ::PtInRect(&wr, s_pc))
            {
                wchar_t c[64] = {}; ::GetClassNameW(w, c, 63);
                s_over += std::wstring(s_over.empty() ? L"" : L" > ") + c;
            }
            return TRUE;
        }, 0);
        // the pointer comes onto the pin first, as a hand does, and the note sees it there before the click
        mouseTo(pc.x, pc.y);
        pump(100);
        clickAt(pc.x, pc.y);
        waitFor([pins] { return hotkeyStats().pins != pins; }, 1500);   // letters may still be falling from Q14: the click can take a while
        pump(50);
        wchar_t focusCls[64] = {};
        if (::GetFocus()) ::GetClassNameW(::GetFocus(), focusCls, 63);
        check(hotkeyStats().pins == pins + 1 && settings.getInt(k, L"RememberPlace", 0) == 1 && settings.getInt(k, L"X", 0) == 80 &&
              settings.getInt(k, L"Y", 0) == 70 && ::GetFocus() == quickNoteEditor(), L"Q19",
              L"clicking the pin pins the note at 80,70 (\"Open where I left it\" on), the typing focus stays in the note (pins +%d, under the pin: %ls; windows there: %ls; focus %ls)",
              hotkeyStats().pins - pins, underCls, s_over.c_str(), focusCls);
        return shot(L"quick-note-pinned");
    });
    add([] {
        pressHotkey();
        pump(250);
        pressHotkey();
        pump(250);
        HWND q = quickNoteWindow();
        RECT r{}; if (q) ::GetWindowRect(q, &r);
        check(q && r.left == 80 && r.top == 70, L"Q20", L"pinned: hidden and shown again, it comes back at %ls", rectStr(r).c_str());
        const int resets = hotkeyStats().resets;
        const RECT pin = quickNotePinRect();
        clickAt((pin.left + pin.right) / 2, (pin.top + pin.bottom) / 2);
        pump(80);
        RECT mid{}; if (q) ::GetWindowRect(q, &mid);
        g_noteGlideMid = mid;
        g_noteGlided = quickNoteGliding();
        return until([] { return !quickNoteGliding(); }, 2000);
    });
    add([] {
        const wchar_t* k = modules[M_HOTKEY]->key();
        HWND q = quickNoteWindow();
        RECT r{}; if (q) ::GetWindowRect(q, &r);
        MONITORINFO mi{ sizeof(mi) }; ::GetMonitorInfoW(::MonitorFromWindow(q, MONITOR_DEFAULTTONEAREST), &mi);
        const int cx = (mi.rcWork.left + mi.rcWork.right) / 2 - (r.left + r.right) / 2, cy = (mi.rcWork.top + mi.rcWork.bottom) / 2 - (r.top + r.bottom) / 2;
        const bool between = g_noteGlideMid.left > 80 && g_noteGlideMid.left < r.left;
        check(q && g_untilOk && g_noteGlided && between && std::abs(cx) <= 1 && std::abs(cy) <= 1 && hotkeyStats().resets >= 1 &&
              settings.getInt(k, L"RememberPlace", 1) == 0, L"Q21",
              L"clicking it again: the note glides back to the middle (at %d px partway, off by %d,%d at the end) and is unpinned",
              g_noteGlideMid.left, cx, cy);
        pressHotkey();
        pump(250);
        pressHotkey();
        pump(250);
        RECT r2{}; if (quickNoteWindow()) ::GetWindowRect(quickNoteWindow(), &r2);
        check(quickNoteWindow() && r2.left == r.left && r2.top == r.top, L"Q22", L"unpinned: it opens in the middle again, %ls", rectStr(r2).c_str());
        pressHotkey();
        pump(250);
        return 100;
    });
    add([] {
        // Virtual desktops (fake ones here). The note is a tool window, shown on every desktop, so handing
        // the focus to a window of another desktop would make Windows switch there. Every window open now
        // is on desktop 1 (index 0); the user goes to desktop 2, where nothing is open.
        EnumWindows([](HWND h, LPARAM) -> BOOL { if (::IsWindowVisible(h)) fakeWindowDesktop(h); return TRUE; }, 0);
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        std::wstring report;
        bool ok = true;
        // Windows' desktop window (Explorer's Progman) is on every desktop; Wine's virtual desktop has none,
        // so a stand-in is made here, at the bottom of the windows
        if (!::GetShellWindow()) g_testShell = makeTestShell();
        const HWND shell = ::GetShellWindow();
        tlog(L"INFO shell window %p (%ls)", shell, g_testShell ? L"a stand-in for Explorer's" : L"Explorer's");
        for (HWND stale : { g_otherWnd, npp._nppHandle })
        {
            fakeSwitchTo(0);
            ::SetForegroundWindow(stale);
            pump(200);
            fakeSwitchTo(1);   // Windows can still name the window of the desktop that was left as the foreground
            const HotkeyStats a = hotkeyStats();
            pressHotkey();
            pump(250);
            const bool opened = quickNoteWindow() && ::GetForegroundWindow() == quickNoteWindow();
            pressHotkey();
            pump(300);
            const HotkeyStats b = hotkeyStats();
            const HWND fg = ::GetForegroundWindow();
            const bool good = opened && !quickNoteWindow() && b.otherDesktopFg == a.otherDesktopFg + 1 && b.focusFallbacks == a.focusFallbacks + 1 &&
                              b.lastFocusTo != g_otherWnd && b.lastFocusTo != npp._nppHandle && shell && b.lastFocusTo == shell &&
                              fg != g_otherWnd && fg != npp._nppHandle;
            ok = ok && good;
            wchar_t line[160];
            swprintf(line, 160, L"%ls %ls on desktop 1, focus then to %p (%ls); ", good ? L"ok" : L"WRONG",
                     stale == g_otherWnd ? L"another program" : L"Notepad++", b.lastFocusTo, b.lastFocusTo == shell ? L"the desktop" : L"a window");
            report += line;
        }
        check(ok, L"Q23", L"on an empty desktop 2 with the last window of desktop 1 still named the foreground: the note opens here and, hidden, "
                          L"hands the focus to the desktop, never to desktop 1: %ls", report.c_str());
        return 100;
    });
    add([] {
        // the window you were in is on this desktop: the focus goes back to it, as on one desktop
        DesktopProvider* p = desktopProvider();
        if (p) p->moveWindow(g_otherWnd, fakeDesktopGuid(1));
        ::SetForegroundWindow(g_otherWnd);
        pump(200);
        const HotkeyStats a = hotkeyStats();
        pressHotkey();
        pump(250);
        pressHotkey();
        pump(300);
        const HotkeyStats b = hotkeyStats();
        check(b.otherDesktopFg == a.otherDesktopFg && b.focusFallbacks == a.focusFallbacks && b.lastFocusTo == g_otherWnd && ::GetForegroundWindow() == g_otherWnd,
              L"Q24", L"a program open on desktop 2 too: hidden, the note gives the focus back to it");
        // the user moves to desktop 3 while the note is open, then hides it (the hotkey, then Esc)
        std::wstring how;
        bool ok = true;
        for (int esc = 0; esc < 2; ++esc)
        {
            fakeSwitchTo(1);
            ::SetForegroundWindow(g_otherWnd);
            pump(150);
            pressHotkey();
            pump(250);
            fakeSwitchTo(2);
            const HotkeyStats c = hotkeyStats();
            if (esc) tap(VK_ESCAPE); else pressHotkey();
            pump(300);
            const HotkeyStats d = hotkeyStats();
            const bool good = !quickNoteWindow() && d.focusFallbacks == c.focusFallbacks + 1 && d.lastFocusTo != g_otherWnd && ::GetForegroundWindow() != g_otherWnd;
            ok = ok && good;
            how += esc ? (good ? L"Esc ok" : L"Esc WRONG") : (good ? L"hotkey ok, " : L"hotkey WRONG, ");
        }
        check(ok, L"Q25", L"opened on desktop 2, hidden after a move to desktop 3: the focus stays on desktop 3 (%ls)", how.c_str());
        fakeSwitchTo(0);
        if (p) p->moveWindow(g_otherWnd, fakeDesktopGuid(0));
        if (g_testShell) { ::DestroyWindow(g_testShell); g_testShell = nullptr; }
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        focusEditor();
        return 200;
    });
    add([] {
        // "Zoom in as it opens" (off by default): a picture of the note grows from 94 % into place as it fades in
        check(settings.getInt(modules[M_HOTKEY]->key(), L"ZoomOpen", 0) == 0, L"Q26", L"the quick note's zoom is off by default");
        settings.setInt(modules[M_HOTKEY]->key(), L"ZoomOpen", 1);
        modules[M_HOTKEY]->loadOptions();
        g_zoomBefore = hotkeyStats();
        quickNoteZoomFreeze(0.3);
        hotkeyPress();
        pump(250);
        const HotkeyStats h = hotkeyStats();
        HWND ov = ::FindWindowW(L"KexSuiteOverlay", L"KEX quick note zoom");
        check(h.noteOpen && h.zooms == g_zoomBefore.zooms + 1 && h.zoomLive && h.zoomOpening && h.zoomScale > 0.94f && h.zoomScale < 1.0f
              && h.zoomAlpha > 0.0f && h.zoomAlpha < 1.0f && ov && ::IsWindowVisible(ov), L"Q27",
              L"switched on: the note zooms in (held at %.1f %% of its size, %.0f %% opaque)", h.zoomScale * 100.0, h.zoomAlpha * 100.0);
        return shot(L"quick-note-zoom-in");
    });
    add([] {
        // typing ends it: the note is there at once
        HWND e = quickNoteEditor();
        if (e) ::SendMessageW(e, WM_KEYDOWN, VK_RIGHT, 0);
        pump(80);
        const HotkeyStats h = hotkeyStats();
        check(!h.zoomLive && !::FindWindowW(L"KexSuiteOverlay", L"KEX quick note zoom"), L"Q28", L"a key pressed while it zooms: the note is there at once");
        // hiding it: the picture shrinks a little as it fades out
        g_zoomBefore = h;
        hotkeyPress();
        pump(150);
        const HotkeyStats c = hotkeyStats();
        check(!c.noteOpen && c.zooms == g_zoomBefore.zooms + 1 && c.zoomLive && !c.zoomOpening && c.zoomScale < 1.0f && c.zoomScale > 0.95f, L"Q29",
              L"hidden: it zooms out (%.1f %%) as it fades", c.zoomScale * 100.0);
        quickNoteZoomFreeze(-1);
        return until([] { return !hotkeyStats().zoomLive; }, 2000);
    });
    add([] {
        check(g_untilOk && !::FindWindowW(L"KexSuiteOverlay", L"KEX quick note zoom"), L"Q30", L"the zoom's picture goes when it is done");
        settings.setInt(modules[M_HOTKEY]->key(), L"ZoomOpen", 0);
        modules[M_HOTKEY]->loadOptions();
        focusEditor();
        return 100;
    });

    // ---- F12 hover tabs --------------------------------------------------------------------------
    add([] {
        if (!isPostItMode()) nppMsg(NPPM_MENUCOMMAND, 0, IDM_VIEW_POSTIT);
        pump(300);
        check(isPostItMode(), L"T0", L"in F12 post-it mode");
        switchTo(L"b.py");
        HWND s = curSci();
        sci(s, SCI_DOCUMENTEND);
        sci(s, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>("\r\n# unsaved edit"));
        switchTo(L"a.cpp");
        RECT r; ::GetWindowRect(npp._nppHandle, &r);
        RECT sr; ::GetWindowRect(curSci(), &sr);
        ::SetCursorPos((sr.left + sr.right) / 2, r.top + 2);
        return until([] { return tabsStats().stripVisible; }, 2000);
    });
    add([] {
        TabsStats t = tabsStats();
        int nb = views.nbFiles(views.current()), cur = views.currentIndex(views.current());
        int dirtyCount = 0; for (int d : t.dirty) dirtyCount += d;
        check(g_untilOk && t.tabCount == nb && t.activeIndex == cur, L"T1", L"hovering the top edge shows the tab bar %ls: %d tabs (view has %d), active tab %d",
            rectStr(t.strip).c_str(), t.tabCount, nb, t.activeIndex);
        check(dirtyCount >= 1, L"T2", L"unsaved marker shown on %d tab(s)", dirtyCount);
        RECT sr = t.strip; RECT sc; ::GetWindowRect(curSci(), &sc);
        check(sr.top <= sc.top + 2 && sr.bottom > sc.top, L"T3", L"tab bar over the text; the editor is not pushed down (editor top %ld, tab bar %ld..%ld)", sc.top, sr.top, sr.bottom);
        // Notepad++'s own tab bar, on top: the window under the first tab is that view's tab control
        HWND under = nullptr;
        if (!t.tabRects.empty())
        {
            const RECT r0 = t.tabRects[0];
            g_hoverPoint = POINT{ (r0.left + r0.right) / 2, (r0.top + r0.bottom) / 2 };
            under = ::WindowFromPoint(g_hoverPoint);
        }
        check(under && under == views.tabBar(views.current()), L"T3b", L"it is Notepad++'s real tab bar (window under the first tab %p, tab bar %p)",
              under, views.tabBar(views.current()));
        return 100;
    });
    add([] { return shot(L"f12-hover-tabs"); });
    add([] {
        TabsStats t = tabsStats();
        int target = -1;
        for (int i = 0; i < t.tabCount; ++i) if (i != t.activeIndex) { target = i; break; }
        if (target >= 0)
        {
            RECT r = t.tabRects[target];
            clickAt((r.left + r.right) / 2, (r.top + r.bottom) / 2);
            pump(300);
            bool viaMouse = views.currentIndex(views.current()) == target;
            if (!viaMouse) { tabsTestClick(target); pump(200); }
            check(views.currentIndex(views.current()) == target, L"T4", L"click on tab %d switched the document to %ls (%ls)",
                target, curName().c_str(), viaMouse ? L"real mouse click" : L"direct call");
        }
        ::SetCursorPos(500, 500);
        return until([] { return !tabsStats().stripVisible; }, 3000);
    });
    add([] {
        HWND under = ::WindowFromPoint(g_hoverPoint);
        check(g_untilOk && under == curSci(), L"T5", L"the tab bar hides when the mouse leaves, under the view again (window there %p, view %p)", under, curSci());
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_VIEW_POSTIT);   // leave post-it
        pump(300);
        RECT r; ::GetWindowRect(npp._nppHandle, &r);
        ::SetCursorPos((r.left + r.right) / 2, r.top + 2);
        pump(400);
        check(!isPostItMode() && !tabsStats().stripVisible, L"T6", L"outside post-it mode the hot zone does nothing");
        ::SetCursorPos(600, 700);
        return 100;
    });

    // ---- microinteractions: tab slide, copy / cut / delete flashes, paint splash ----------------
    add([] {
        setModuleEnabled(M_SLIDE, true, false);
        setModuleEnabled(M_FLASH, true, false);
        setModuleEnabled(M_SPLASH, true, false);
        check(modules[M_SLIDE]->isEnabled() && modules[M_FLASH]->isEnabled() && modules[M_SPLASH]->isEnabled(), L"W0",
              L"tab slide, flashes and paint splash on");
        switchTo(L"b.py");
        switchTo(L"a.cpp");
        focusEditor();
        pump(300);
        // stop the slide half-way, so its frame can be checked and photographed
        slideTestFreeze(0.5);
        HWND s = curSci();
        const int from = views.currentIndex(views.current());
        const SlideStats before = slideStats(s);
        switchTo(L"b.py");
        const int to = views.currentIndex(views.current());
        g_slideDir = to > from ? 1 : -1;
        g_slideBefore = before.started;
        g_slideFrames = before.frames;
        settle(250);
        return 100;
    });
    add([] {
        HWND s = curSci();
        const SlideStats st = slideStats(s);
        check(curName() == L"b.py" && st.started == g_slideBefore + 1 && st.active && st.frames > g_slideFrames && std::fabs(st.fraction - 0.5f) < 0.01f
              && st.lastDir == g_slideDir, L"W1",
              L"switching tabs slides the new document in from the %ls (started %d, %d frames, held at %.2f; active %d, pictures %d, stopped early %d, technology %d)",
              g_slideDir > 0 ? L"right" : L"left", st.started - g_slideBefore, st.frames - g_slideFrames, st.fraction, st.active ? 1 : 0, st.captures, st.cancelled,
              static_cast<int>(sci(s, SCI_GETTECHNOLOGY)));
        return shot(L"tab-slide-half-way");
    });
    add([] {
        slideTestFreeze(-1);
        ::InvalidateRect(curSci(), nullptr, FALSE);
        return until([] { return !slideStats(curSci()).active; }, 3000);
    });
    add([] {
        const SlideStats st = slideStats(curSci());
        check(g_untilOk && std::fabs(st.fraction - 1.0f) < 0.001f, L"W2", L"the slide ends with the new document in place (last frame at %.2f)", st.fraction);
        // and back: the other way
        const int from = views.currentIndex(views.current());
        switchTo(L"a.cpp");
        const int to = views.currentIndex(views.current());
        settle(100);
        const SlideStats st2 = slideStats(curSci());
        check(st2.started == st.started + 1 && st2.lastDir == (to > from ? 1 : -1) && st2.lastDir == -g_slideDir, L"W3",
              L"switching back slides the other way (%ls)", st2.lastDir > 0 ? L"from the right" : L"from the left");
        // Windows' "Animation effects" off: no slide
        BOOL was = TRUE;
        ::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &was, 0);
        BOOL setOk = ::SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0, reinterpret_cast<PVOID>(static_cast<INT_PTR>(FALSE)), 0);
        waitFor([] { return !slideStats(curSci()).active; }, 2000);
        const SlideStats st3 = slideStats(curSci());
        switchTo(L"b.py");
        const SlideStats st4 = slideStats(curSci());
        if (setOk)
            check(st4.started == st3.started && st4.skipped == st3.skipped + 1 && !st4.active, L"W4", L"Windows animation effects off: tabs switch at once (respected by default)");
        else
            tlog(L"SKIP W4 this system cannot switch SPI_SETCLIENTAREAANIMATION");
        ::SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0, reinterpret_cast<PVOID>(static_cast<INT_PTR>(was)), 0);
        switchTo(L"a.cpp");
        focusEditor();
        return until([] { return !slideStats(curSci()).active; }, 2000);
    });
    // ---- tab close and open, save glint -------------------------------------------------------------
    add([] {
        check(modules[M_TABFOLD]->isEnabled() && modules[M_GLINT]->isEnabled(), L"TF0", L"tab fold and save glint on by default");
        writeFile(path(L"f1.txt"), "fold one\r\n");
        writeFile(path(L"f2.txt"), "fold two\r\n");
        writeFile(path(L"f3.txt"), "fold three\r\n");
        writeFile(path(L"sv.txt"), "save me\r\n");
        views.activate(0, 0);
        switchTo(L"a.cpp");
        focusEditor();
        pump(200);
        g_motion = tabMotionStats();
        tabMotionTestFreeze(0.5);
        open(L"f1.txt");
        return 200;
    });
    add([] {
        const TabMotionStats st = tabMotionStats();
        check(curName() == L"f1.txt" && st.unfolds == g_motion.unfolds + 1 && st.overlayShown && std::fabs(st.lastFraction - 0.5f) < 0.01f && st.lastDx > 0
              && st.foldFrames > g_motion.foldFrames && st.lastDrop > 0 && st.lastWidth > st.lastDx * 0.9f, L"TF1",
              L"opening f1.txt: the tabs on its right have made room (%.1f of %d px) and the tab rises into it (%d px still to go; held at %.2f, skipped %d)",
              st.lastWidth, st.lastDx, st.lastDrop, st.lastFraction, st.foldSkipped - g_motion.foldSkipped);
        saveTabFrames(L"tab-open");
        return shot(L"tab-unfold-half-way");
    });
    add([] {
        tabMotionTestFreeze(-1);
        slideTestFreeze(-1);
        return until([] { return !tabMotionStats().overlayShown && !slideStats(curSci()).active; }, 3000);
    });
    add([] {
        check(g_untilOk, L"TF2", L"the unfold ends and its window goes: the real tab bar shows again");
        // closing it: the tab sinks (never squeezed, never faded), the tabs on its right close the gap; the document
        // that takes its place is simply there (only the tab moves)
        g_motion = tabMotionStats();
        g_fadeSlides = slideStats(curSci()).slides;
        g_slideCloses = slideStats(curSci()).afterClose;
        g_closedIdx = views.currentIndex(views.viewOf(curSci()));
        tabMotionTestFreeze(0.5);
        slideTestFreeze(0.5);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        return 200;
    });
    add([] {
        const TabMotionStats st = tabMotionStats();
        const SlideStats sl = slideStats(curSci());
        // half-way: the gap has been closing on a spring since 20 % of the time; the tab has sunk most of the way
        const double u = (0.5 - 0.2) / 0.8;
        const float expect = static_cast<float>(st.lastDx * (1.0 + 7.43 * u) * std::exp(-7.43 * u));
        check(curName() != L"f1.txt" && st.folds == g_motion.folds + 1 && st.overlayShown && std::fabs(st.lastWidth - expect) < 1.0f && st.lastDrop > 0, L"TF3",
              L"closing f1.txt: its tab sinks into the bar (%d px down, no fade), the tabs on its right gliding over (%.1f of %d px left half-way)",
              st.lastDrop, st.lastWidth, st.lastDx);
        check(!sl.active && sl.slides == g_fadeSlides && sl.afterClose == g_slideCloses + 1, L"TF3b",
              L"%ls takes the closed tab's place at once: the document neither slides nor fades, only the tab moves", curName().c_str());
        saveTabFrames(L"tab-close");
        return shot(L"tab-close-fold");
    });
    add([] {
        tabMotionTestFreeze(-1);
        slideTestFreeze(-1);
        ::InvalidateRect(curSci(), nullptr, FALSE);
        return until([] { return !tabMotionStats().overlayShown && !slideStats(curSci()).active; }, 3000);
    });
    add([] {
        check(g_untilOk, L"TF4", L"the collapse and the slide end: the bar and the document as they are");
        // several tabs in one go (a session, Close All): they just change. In view 2, which has room for them
        // (a bar with scroll arrows never folds)
        views.activate(1, 0);
        pump(150);
        g_motion = tabMotionStats();
        open(L"f2.txt");
        open(L"f3.txt");
        pump(300);
        const TabMotionStats st = tabMotionStats();
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(300);
        const TabMotionStats st2 = tabMotionStats();
        check(st.foldBulk == g_motion.foldBulk + 1 && st.unfolds == g_motion.unfolds && st2.foldBulk == st.foldBulk + 1 && st2.folds == st.folds
              && !st2.overlayShown, L"TF5", L"two tabs opened in one go, then two closed: no folding, they just change (in one go %d and %d, folds %d, skipped %d)",
              st.foldBulk - g_motion.foldBulk, st2.foldBulk - st.foldBulk, st.unfolds - g_motion.unfolds + st2.folds - st.folds, st2.foldSkipped - g_motion.foldSkipped);
        switchTo(L"a.cpp");
        return until([] { return !slideStats(curSci()).active; }, 2000);
    });
    add([] {
        // saving: a glint across the tab
        open(L"sv.txt");
        focusEditor();
        pump(150);
        HWND s = curSci();
        sci(s, SCI_DOCUMENTEND);
        sci(s, SCI_ADDTEXT, 1, reinterpret_cast<LPARAM>("!"));
        g_motion = tabMotionStats();
        tabMotionTestFreeze(0.5);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_SAVE);
        return 200;
    });
    add([] {
        const TabMotionStats st = tabMotionStats();
        check(st.saves == g_motion.saves + 1 && st.glints == g_motion.glints + 2 && st.glintLines == g_motion.glintLines + 1 && st.overlayShown
              && st.glintFrames > g_motion.glintFrames && sci(curSci(), SCI_GETMODIFY) == 0, L"TF6",
              L"saving sv.txt sends a glint across its tab and along the top of its view");
        check(std::fabs(st.lineAtCross - st.tabMiddle) < 3.0f && (st.tabGlintDelay < 1.0 || st.lineGlintDelay < 1.0) && st.tabGlintDelay >= 0 && st.lineGlintDelay >= 0,
              L"TF6b", L"... as one light: the line's band is under the tab (x %.0f, the tab's middle %.0f) just as the tab's band crosses it (tab starts %.0f ms, line %.0f ms after the save)",
              st.lineAtCross, st.tabMiddle, st.tabGlintDelay, st.lineGlintDelay);
        tabMotionTestSave(views.tabBar(views.viewOf(curSci())), path(L"frame-glint-half.bmp"));
        tabMotionTestSave(curSci(), path(L"frame-glint-half-line.bmp"));
        return shot(L"save-glint-half-way");
    });
    add([] {
        tabMotionTestFreeze(-1);
        return until([] { return !tabMotionStats().overlayShown; }, 2000);
    });
    add([] {
        check(g_untilOk, L"TF7", L"the glint passes and its window goes");
        // a bar with more tabs than room (scroll arrows): the glint still goes across the tab, not along the view
        views.activate(0, 0);
        openOverflowTabs();
        pump(400);
        HWND bar = views.tabBar(0);
        const bool arrows = tabArrowsShown(bar);
        HWND s = curSci();
        sci(s, SCI_DOCUMENTEND);
        sci(s, SCI_ADDTEXT, 1, reinterpret_cast<LPARAM>("!"));
        g_motion = tabMotionStats();
        tabMotionTestFreeze(0.5);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_SAVE);
        pump(150);
        const TabMotionStats st = tabMotionStats();
        check(arrows && st.glints == g_motion.glints + 2 && st.glintLines == g_motion.glintLines + 1 && st.overlayShown, L"TF7b",
              L"a bar with scroll arrows (%ls): saving %ls sends the glint across its tab and the top of the view, as everywhere else",
              arrows ? L"shown" : L"NOT shown", curName().c_str());
        pump(250);   // to half way
        tabMotionTestSave(bar, path(L"frame-glint-scroll-arrows.bmp"));
        return shot(L"save-glint-scroll-arrows");
    });
    add([] {
        tabMotionTestFreeze(-1);
        waitFor([] { return !tabMotionStats().overlayShown; }, 2000);
        for (int i = 1; i <= 16; ++i)
        {
            const std::wstring n = overflowTabName(i);
            switchTo(n.c_str());
            if (curName() == n) nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        }
        views.activate(1, 0);
        switchTo(L"sv.txt");
        return until([] { return !tabMotionStats().overlayShown; }, 2000);
    });
    add([] {
        // the tab bar hidden: a line of light along the top of the view
        nppMsg(NPPM_HIDETABBAR, 0, TRUE);
        pump(200);
        HWND s = curSci();
        g_motion = tabMotionStats();
        sci(s, SCI_ADDTEXT, 1, reinterpret_cast<LPARAM>("!"));
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_SAVE);
        pump(100);
        const TabMotionStats st = tabMotionStats();
        check(st.glints == g_motion.glints + 1 && st.glintLines == g_motion.glintLines + 1, L"TF8", L"with the tab bar hidden the glint runs along the top of the view");
        nppMsg(NPPM_HIDETABBAR, 0, FALSE);
        waitFor([] { return !tabMotionStats().overlayShown; }, 2000);
        // their switches
        setModuleEnabled(M_GLINT, false, false);
        setModuleEnabled(M_TABFOLD, false, false);
        const TabMotionStats b2 = tabMotionStats();
        sci(s, SCI_ADDTEXT, 1, reinterpret_cast<LPARAM>("!"));
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_SAVE);
        open(L"f1.txt");
        pump(150);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        const TabMotionStats st2 = tabMotionStats();
        check(st2.glints == b2.glints && st2.unfolds == b2.unfolds && st2.folds == b2.folds && !st2.overlayShown, L"TF9",
              L"tab fold and save glint off: tabs and saves change at once");
        setModuleEnabled(M_GLINT, true, false);
        setModuleEnabled(M_TABFOLD, true, false);
        switchTo(L"sv.txt");
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        switchTo(L"a.cpp");
        focusEditor();
        return until([] { return !tabMotionStats().overlayShown && !slideStats(curSci()).active; }, 2000);
    });
    addSwipeSteps(add);
    add([] {
        // copy: the selection flashes once
        HWND s = curSci();
        focusEditor();
        g_flashText = docText(s);
        g_flashModified = sci(s, SCI_GETMODIFY) != 0;
        lettersFreezeAfter(40);   // hold the effects at their brightest
        sci(s, SCI_SETSEL, posOf(s, 1, 0), posOf(s, 1, 8));
        const FlashStats before = flashStats();
        tokCommand(IDM_EDIT_COPY);
        waitFor([before] { return flashStats().copies > before.copies; }, 1500);
        pump(120);
        const FlashStats st = flashStats();
        HWND ov = ::FindWindowW(L"KexSuiteOverlay", L"KEX effects");
        check(st.copies == before.copies + 1 && st.lastRects == 1 && st.spawned == before.spawned + 1 && st.live >= 1
              && ov && ::IsWindowVisible(ov), L"X1", L"Edit > Copy: the selection flashes (%d rectangle, %d live)", st.lastRects, st.live);
        // over three lines: a rectangle per line, as the selection is drawn
        sci(s, SCI_SETSEL, posOf(s, 0, 2), posOf(s, 2, 3));
        tokCommand(IDM_EDIT_COPY);
        waitFor([st] { return flashStats().copies > st.copies; }, 1500);
        check(flashStats().lastRects == 3, L"X2", L"copying three lines flashes %d rectangles", flashStats().lastRects);
        return 100;
    });
    add([] {
        // ---- editing motion (EditMotion.cpp, drawn by Scintilla: SCI_KEX_SETMOTIONS) ----
        // a.cpp as it was after the copies; the motions get a file of their own
        lettersFreezeAfter(-1);
        HWND a = curSci();
        if (docText(a) != g_flashText)
        {
            sci(a, SCI_TARGETWHOLEDOCUMENT);
            sci(a, SCI_REPLACETARGET, static_cast<WPARAM>(g_flashText.size()), reinterpret_cast<LPARAM>(g_flashText.c_str()));
        }
        if (!g_flashModified) sci(a, SCI_SETSAVEPOINT);
        std::string text = "// KEX motion test\r\nint alpha = 1;\r\nint beta = 2;\r\nint gamma = 3;\r\nvoid fold_me()\r\n{\r\n"
                           "    int a = 1; // alpha\r\n    int b = 2;\r\n    int c = 3;\r\n}\r\nzeta\r\neta\r\ntheta\r\niota\r\nkappa\r\n";
        for (int i = 15; i < 200; ++i)
        {
            char b[64];
            snprintf(b, sizeof(b), i == 180 ? "int needle = %d;\r\n" : "// filler %03d ----------------\r\n", i);
            text += b;
        }
        writeFile(path(L"mo.cpp"), text);
        open(L"mo.cpp");
        focusEditor();
        HWND s = curSci();
        sci(s, SCI_COLOURISE, 0, -1);
        // out of the box: every motion at the speed the user tuned it to, "editing fast" within 50 ms
        auto tunedMs = [](int k) { return std::min(kMotionMaxMs, animMs(kMotionDefs[k].speed.baseMs, kMotionDefs[k].speed.defPercent)); };
        int tuned = 0;
        for (int k = 0; k < kMotionCount; ++k)
            if (motionMs(k) == tunedMs(k)) ++tuned;
        const int rapidDefault = settings.getInt(modules[M_MOTION]->key(), L"RapidMs", -1);
        // the steps run at the designed times (100 %) and come quickly: each its own motion
        for (const MotionDef& d : kMotionDefs) settings.setInt(modules[M_MOTION]->key(), d.speed.key, 100);
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", 0);
        modules[M_MOTION]->loadOptions();
        settle(200);
        const MotionStats st = motionStats(s);
        check(modules[M_MOTION]->isEnabled() && !st.active && tuned == kMotionCount && rapidDefault == -1, L"MO0",
              L"editing motion on by default (%d motions so far), %d of %d at their default speeds (Cut %d ms, Paste %d ms), editing fast within %d ms",
              st.total, tuned, kMotionCount, tunedMs(0), tunedMs(3), kMotionRapidMs);
        return 100;
    });
    add([] {
        // cut: picked up (lifted, a soft shadow), then gone while the rest of the line closes up; not a copy flash
        HWND s = curSci();
        focusEditor();
        sci(s, SCI_SETSEL, posOf(s, 2, 4), posOf(s, 2, 8));
        g_motionBefore = motionStats(s);
        const FlashStats fb = flashStats();
        slideTestFreeze(0.5);
        tokCommand(IDM_EDIT_CUT);
        pump(200);
        const MotionStats m = motionStats(s);
        check(m.active && m.started[0] == g_motionBefore.started[0] + 1 && m.lastKind == 0 && m.style == 1 && m.gap > 0.1f && m.gap < 0.9f
              && flashStats().copies == fb.copies, L"MO1", L"Edit > Cut: the text is picked up, then the line closes up (%.0f %% of the way to go, %d frames); no copy flash",
              m.gap * 100.0, m.frames - g_motionBefore.frames);
        return shot(L"motion-cut-half-way");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        const MotionStats m = motionStats(s);
        check(!m.active && m.ended == g_motionBefore.ended && m.gap < 0.01f, L"MO1b", L"... and it settles by itself (gap %.3f)", m.gap);
        sci(s, SCI_UNDO);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // Delete on a selection within a line: wiped away from its end back to the caret
        focusEditor();
        sci(s, SCI_SETSEL, posOf(s, 2, 4), posOf(s, 2, 8));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.5);
        tap(VK_DELETE);
        pump(200);
        const MotionStats d = motionStats(s);
        check(d.active && d.started[1] == g_motionBefore.started[1] + 1 && d.style == 2 && d.gap > 0.1f && d.gap < 1.0f, L"MO2",
              L"Delete on a selection in a line: wiped away (%.0f %% to go)", d.gap * 100.0);
        return shot(L"motion-delete-wipe-half-way");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        sci(s, SCI_UNDO);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // across three lines: it fades where it was while the lines below glide up
        focusEditor();
        sci(s, SCI_SETSEL, posOf(s, 1, 4), posOf(s, 3, 4));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.5);
        tap(VK_DELETE);
        pump(200);
        const MotionStats d = motionStats(s);
        check(d.active && d.started[2] == g_motionBefore.started[2] + 1 && d.style == 3 && d.gap > 0.0f && d.gap < 0.9f, L"MO3",
              L"Delete across three lines: the text fades, the lines below glide up (%.0f %% to go)", d.gap * 100.0);
        return shot(L"motion-delete-lines-half-way");
    });
    add([] {
        // typing during a motion ends it at once: the editor never waits for an animation
        HWND s = curSci();
        g_motionBefore = motionStats(s);
        focusEditor();
        tap('Q');
        pump(100);
        const MotionStats m = motionStats(s);
        check(!m.active && m.ended == g_motionBefore.ended + 1, L"MO4", L"a key pressed during the motion ends it at once (ended %d)", m.ended - g_motionBefore.ended);
        slideTestFreeze(-1);
        sci(s, SCI_UNDO);
        sci(s, SCI_UNDO);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // typing over a selection, deleting single characters: no motion
        const MotionStats b = motionStats(s);
        sci(s, SCI_SETSEL, posOf(s, 2, 4), posOf(s, 2, 8));
        tap('X');
        pump(80);
        sci(s, SCI_SETEMPTYSELECTION, posOf(s, 2, 5));
        tap(VK_DELETE);
        tap(VK_BACK);
        pump(100);
        check(motionStats(s).total == b.total, L"MO5", L"typing over a selection and deleting single characters: no motion");
        sci(s, SCI_UNDO);
        sci(s, SCI_UNDO);
        sci(s, SCI_UNDO);
        return until([s] { return !motionStats(s).active; }, 2000);
    });
    add([] {
        // paste: the text after the caret makes room and the pasted text is uncovered, lit for a moment
        HWND s = curSci();
        sci(s, SCI_SETSEL, posOf(s, 1, 0), posOf(s, 3, 0));
        tokCommand(IDM_EDIT_COPY);
        pump(100);
        sci(s, SCI_SETEMPTYSELECTION, posOf(s, 10, 0));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.2);
        tokCommand(IDM_EDIT_PASTE);
        pump(200);
        const MotionStats m = motionStats(s);
        check(m.active && m.started[3] == g_motionBefore.started[3] + 1 && m.style == 4 && m.gap > 0.0f && m.gap < 1.0f, L"MO6",
              L"Edit > Paste: room is made, the pasted lines are uncovered and lit (%.0f %% to go)", m.gap * 100.0);
        return shot(L"motion-paste");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // undo shows what goes (the pasted lines close up), redo what comes back
        g_motionBefore = motionStats(s);
        tokCommand(IDM_EDIT_UNDO);
        pump(60);
        const MotionStats u = motionStats(s);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        tokCommand(IDM_EDIT_REDO);
        pump(60);
        const MotionStats r = motionStats(s);
        check(u.started[4] == g_motionBefore.started[4] + 1 && u.style == 3 && r.started[4] == u.started[4] + 1 && r.style == 4, L"MO7",
              L"undo: the pasted lines close up (style %d); redo: they come back, uncovered (style %d)", u.style, r.style);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        tokCommand(IDM_EDIT_UNDO);
        return until([s] { return !motionStats(s).active; }, 2000);
    });
    add([] {
        // move line: the line and the one it passes slide past each other
        HWND s = curSci();
        sci(s, SCI_SETEMPTYSELECTION, posOf(s, 11, 1));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.3);
        tokCommand(IDM_EDIT_LINE_DOWN);
        pump(200);
        const MotionStats m = motionStats(s);
        check(m.active && m.started[5] == g_motionBefore.started[5] + 1 && m.lines == 1 && m.gap > 0.0f && m.gap < 1.0f
              && lineText(s, 12) == "eta" && lineText(s, 11) == "theta", L"MO8", L"Ctrl+Shift+Down: \"eta\" slides down past \"theta\" (%.0f %% to go)", m.gap * 100.0);
        return shot(L"motion-move-line");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        tokCommand(IDM_EDIT_LINE_UP);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // indent: several lines glide to their new indentation
        sci(s, SCI_SETSEL, posOf(s, 10, 0), posOf(s, 13, 2));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.3);
        sci(s, SCI_TAB);
        pump(200);
        const MotionStats m = motionStats(s);
        check(m.active && m.started[7] == g_motionBefore.started[7] + 1 && m.lines == 4 && m.gap > 0.0f && m.gap < 1.0f, L"MO9",
              L"Tab on four lines: they glide to their new indentation (%d lines, %.0f %% to go)", m.lines, m.gap * 100.0);
        return shot(L"motion-indent");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        sci(s, SCI_BACKTAB);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // duplicate: the copy slides out from under the line
        sci(s, SCI_SETEMPTYSELECTION, posOf(s, 12, 2));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.2);
        tokCommand(IDM_EDIT_DUP_LINE);
        pump(200);
        const MotionStats m = motionStats(s);
        check(m.active && m.started[8] == g_motionBefore.started[8] + 1 && m.style == 5 && lineText(s, 13) == "theta", L"MO10",
              L"Ctrl+D: the copy of \"theta\" slides out from under it");
        return shot(L"motion-duplicate");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        sci(s, SCI_UNDO);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // fold: the lines below slide up over the folded ones, and down again
        const intptr_t header = sci(s, SCI_GETFOLDPARENT, 7);
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.3);
        sci(s, SCI_TOGGLEFOLD, header);
        pump(200);
        const MotionStats m = motionStats(s);
        check(header >= 0 && m.active && m.started[10] == g_motionBefore.started[10] + 1 && m.lines >= 3 && m.gap > 0.0f, L"MO11",
              L"folding fold_me() (line %d): the lines below slide up over %d hidden lines", static_cast<int>(header) + 1, m.lines);
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        sci(s, SCI_TOGGLEFOLD, header);
        pump(60);
        const MotionStats e = motionStats(s);
        check(e.started[10] == m.started[10] + 1, L"MO11b", L"... unfolding: they slide down again");
        return until([s] { return !motionStats(s).active; }, 2000);
    });
    add([] {
        // sort: each line glides to its new place
        HWND s = curSci();
        sci(s, SCI_SETSEL, posOf(s, 10, 0), posOf(s, 14, 5));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.3);
        tokCommand(IDM_EDIT_SORTLINES_LEXICOGRAPHIC_ASCENDING);
        pump(200);
        const MotionStats m = motionStats(s);
        check(m.active && m.started[11] == g_motionBefore.started[11] + 1 && m.lines == 5 && lineText(s, 10) == "eta" && lineText(s, 14) == "zeta", L"MO12",
              L"sorting zeta..kappa: each of the %d lines glides to its new place", m.lines);
        return shot(L"motion-sort");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        sci(s, SCI_UNDO);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // find: a ring closes onto the match (Select and Find Next, Ctrl+F3)
        sci(s, SCI_SETSEL, posOf(s, 1, 4), posOf(s, 1, 9));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.3);
        tokCommand(IDM_SEARCH_SETANDFINDNEXT);
        pump(200);
        const MotionStats m = motionStats(s);
        const intptr_t line = sci(s, SCI_LINEFROMPOSITION, sci(s, SCI_GETSELECTIONSTART));
        check(m.started[6] == g_motionBefore.started[6] + 1 && m.ringFrames > g_motionBefore.ringFrames && line == 6, L"MO13",
              L"Select and Find Next: a ring closes onto \"alpha\" on line %d (%d frames)", static_cast<int>(line) + 1, m.ringFrames - g_motionBefore.ringFrames);
        return shot(L"motion-find-ring");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        pump(700);
        // a far jump slides the page there, then a band marks the caret's line
        sci(s, SCI_SETEMPTYSELECTION, 0);
        sci(s, SCI_SETFIRSTVISIBLELINE, 0);
        pump(100);
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.15);
        sci(s, SCI_GOTOLINE, 180);
        pump(200);
        const MotionStats m = motionStats(s);
        check(m.active && m.started[9] == g_motionBefore.started[9] + 1 && m.jumpLines > 20 && m.gap > 0.0f && m.gap < 1.0f, L"MO14",
              L"go to line 181: the page slides down %d lines (%.0f %% to go)", m.jumpLines, m.gap * 100.0);
        return shot(L"motion-jump");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        // scrolling a little does nothing; a document just switched to shows where it was left, without a slide
        g_motionBefore = motionStats(s);
        sci(s, SCI_GOTOLINE, 176);
        pump(100);
        switchTo(L"a.cpp");
        pump(50);
        switchTo(L"mo.cpp");
        sci(s, SCI_GOTOLINE, 2);
        pump(100);
        check(motionStats(s).started[9] == g_motionBefore.started[9], L"MO15", L"small scrolls and a document just switched to: no jump slide");
        waitFor([s] { return !motionStats(s).active; }, 2000);
        pump(600);
        return 50;
    });
    add([] {
        // each has its own switch; and "editing fast": a motion right after another is skipped
        HWND s = curSci();
        focusEditor();
        sci(s, SCI_GOTOLINE, 0);
        pump(600);
        settings.setInt(modules[M_MOTION]->key(), L"Cut", 0);
        modules[M_MOTION]->loadOptions();
        g_motionBefore = motionStats(s);
        sci(s, SCI_SETSEL, posOf(s, 2, 4), posOf(s, 2, 8));
        tokCommand(IDM_EDIT_CUT);
        pump(150);
        const MotionStats off = motionStats(s);
        sci(s, SCI_UNDO);
        pump(80);
        settings.setInt(modules[M_MOTION]->key(), L"Cut", 1);
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", 400);
        modules[M_MOTION]->loadOptions();
        waitFor([s] { return !motionStats(s).active; }, 2000);
        pump(450);
        focusEditor();
        const MotionStats b = motionStats(s);
        const SlideStats sb = slideStats(s);
        const bool focused = ::GetFocus() == s;
        const intptr_t len0 = sci(s, SCI_GETLENGTH);
        sci(s, SCI_SETSEL, posOf(s, 2, 4), posOf(s, 2, 8));
        tokCommand(IDM_EDIT_CUT);
        pump(100);   // the cut's motion has its first frames
        const MotionStats cut = motionStats(s);
        const intptr_t len1 = sci(s, SCI_GETLENGTH);
        sci(s, SCI_SETSEL, posOf(s, 3, 4), posOf(s, 3, 8));
        tap(VK_DELETE);
        pump(100);
        const MotionStats fast = motionStats(s);
        const intptr_t len2 = sci(s, SCI_GETLENGTH);
        check(off.started[0] == g_motionBefore.started[0] && fast.started[0] == b.started[0] + 1 && fast.started[1] == b.started[1] && fast.skipped == b.skipped + 1,
              L"MO16", L"\"Cut\" unticked: no motion (%d); a Delete 100 ms after a cut (within \"editing fast\", 400 ms): skipped, the text just goes (cuts %d, deletes %d, skipped %d)",
              off.started[0] - g_motionBefore.started[0], fast.started[0] - b.started[0], fast.started[1] - b.started[1], fast.skipped - b.skipped);
        if (fast.started[0] != b.started[0] + 1)
            tlog(L"INFO MO16: before the cut motion %d slide %d (stop %d), focus %d; cut: -%d chars, refused +%d skipped +%d last %d; delete: -%d chars, refused +%d",
                 b.active, sb.active, sb.stopReason, focused, static_cast<int>(len0 - len1), cut.refused - b.refused, cut.skipped - b.skipped, cut.lastKind,
                 static_cast<int>(len1 - len2), fast.refused - cut.refused);
        sci(s, SCI_UNDO);
        sci(s, SCI_UNDO);
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", 0);
        modules[M_MOTION]->loadOptions();
        return until([s] { return !motionStats(s).active; }, 2000);
    });
    add([] {
        // the KEX menu's Motion submenu: a switch for each, ticked as set; the Motion page: a tick and a time for each
        HMENU sub = settingsSubmenu(PAGE_MOTION);
        ::SendMessageW(npp._nppHandle, WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(sub), MAKELPARAM(0, FALSE));
        int marked = 0;
        for (int k = 0; k < kMotionCount; ++k)
            if (menuHasId(sub, settingsMotionId(k)) && ((::GetMenuState(sub, settingsMotionId(k), MF_BYCOMMAND) & MF_CHECKED) != 0) == motionOn(k)) ++marked;
        ::SendMessageW(npp._nppHandle, WM_COMMAND, settingsMotionId(11), 0);
        const bool flipped = !motionOn(11) && settings.getInt(modules[M_MOTION]->key(), L"Sort", -1) == 0;
        ::SendMessageW(npp._nppHandle, WM_COMMAND, settingsMotionId(11), 0);
        check(marked == kMotionCount && flipped && motionOn(11), L"MO17", L"KEX > Motion: %d of %d switches, each ticked as set; picking one switches it and stores it",
              marked, kMotionCount);
        openSettings(PAGE_MOTION);
        pump(300);
        HWND p = prefPage(PAGE_MOTION);
        int boxes = 0;
        for (int k = 0; p && k < kMotionCount; ++k)
        {
            BOOL ok = FALSE;
            const UINT ms = ::GetDlgItemInt(p, IDC_M_MS0 + k, &ok, FALSE);
            if ((::IsDlgButtonChecked(p, IDC_M_ON0 + k) == BST_CHECKED) == motionOn(k) && ok && ms == 100 && motionMs(k) == kMotionDefs[k].speed.baseMs) ++boxes;
        }
        check(boxes == kMotionCount, L"MO18", L"KEX Settings > Motion: %d of %d motions with their tick and speed (100 %%: the designed time)", boxes, kMotionCount);
        return shot(L"settings-motion-page");
    });
    add([] {
        // a speed typed on the page reaches the editor: Sort at 200 % takes half its time; all animations at 200 %
        // (the box at the bottom of the window) halve it again, and every other animation's time with it
        HWND p = prefPage(PAGE_MOTION);
        typeNumber(p, IDC_M_MS0 + 11, 200);
        pump(100);
        const int sortMs = motionMs(11);
        HWND d = settingsDialog();
        typeNumber(d, IDC_KEX_SPEED, 200);
        pump(100);
        const int sortAll = motionMs(11), cutAll = motionMs(0);
        typeNumber(p, IDC_M_MS0 + 11, 900);   // more than the most: 400
        pump(100);
        const int capped = settings.getInt(modules[M_MOTION]->key(), L"SortSpeed", -1);
        check(capped == 400 && sortMs == 170 && sortAll == 85 && cutAll == 160 && animSpeedAll() == 200,
              L"MO19", L"Sort at 200 %% on the Motion page: %d ms (designed 340); all animations at 200 %%: %d ms, Cut %d ms (designed 320); 900 %% typed is kept at %d %%",
              sortMs, sortAll, cutAll, capped);
        typeNumber(p, IDC_M_MS0 + 11, 100);
        typeNumber(d, IDC_KEX_SPEED, 100);
        if (d) ::SendMessageW(d, WM_CLOSE, 0, 0);
        HWND s = curSci();
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", kMotionRapidMs);
        modules[M_MOTION]->loadOptions();
        // mo.cpp goes without asking
        sci(s, SCI_SETSAVEPOINT);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        switchTo(L"a.cpp");
        if (!g_flashModified) sci(curSci(), SCI_SETSAVEPOINT);
        return until([] { return flashStats().live == 0 && !motionStats(curSci()).active; }, 3000);
    });
    add([] {
        // paint splash: Style All Occurrences of Token splashes every new occurrence
        waitFor([] { return lettersStats().live == 0; }, 6000);
        writeFile(path(L"s.txt"), "paint the town red\r\nred paint, red ink\r\nred\r\n");
        open(L"s.txt");
        focusEditor();
        HWND s = curSci();
        settle(200);
        const std::vector<intptr_t> red = wordsIn(s, "red");
        caretOn(s, red.empty() ? 0 : red[0]);
        const SplashStats before = splashStats();
        lettersFreezeAfter(60);
        tokCommand(IDM_SEARCH_MARKALLEXT2);
        pump(150);
        const SplashStats st = splashStats();
        check(red.size() == 4 && st.splashes == before.splashes + 1 && st.lastTokens == 4 && st.spawned == before.spawned + 4 * 8 && st.live > 0, L"P1",
              L"Style All Occurrences of Token: \"red\" splashes paint at its %d occurrences (%d drops and washes)", st.lastTokens, st.spawned - before.spawned);
        return shot(L"paint-splash");
    });
    add([] {
        HWND s = curSci();
        lettersFreezeAfter(-1);
        // "red" is a live token style now: typing it again splashes too, once the word is finished
        const SplashStats bt = splashStats();
        sci(s, SCI_DOCUMENTEND);
        for (char c : std::string("red ")) { ::SendMessageW(s, WM_CHAR, static_cast<WPARAM>(c), 1); pump(30); }
        waitFor([bt] { return splashStats().typed > bt.typed; }, 1500);
        check(splashStats().typed == bt.typed + 1 && splashStats().lastTokens == 1, L"P1b",
              L"typing \"red\" (a live token style): it splashes once, when the word is finished (%d)", splashStats().typed - bt.typed);
        sci(s, SCI_SETSAVEPOINT);
        waitFor([] { return splashStats().live == 0; }, 3000);
        // the same again: nothing new is coloured, nothing splashes
        const SplashStats before = splashStats();
        const std::vector<intptr_t> red = wordsIn(s, "red");
        tokCommand(IDM_SEARCH_MARKALLEXT2);
        pump(100);
        const bool still = !red.empty() && sci(s, SCI_INDICATORVALUEAT, 24, red[0]) != 0;
        if (still) check(splashStats().splashes == before.splashes, L"P2", L"styling a token that already has that colour splashes nothing");
        else tlog(L"INFO P2 this Notepad++ takes the style off again on a second Style All");
        // Style One Token: only that occurrence
        const std::vector<intptr_t> pa = wordsIn(s, "paint");
        sci(s, SCI_SETSEL, pa.empty() ? 0 : pa[0], pa.empty() ? 0 : pa[0] + 5);
        const SplashStats b2 = splashStats();
        tokCommand(IDM_SEARCH_MARKONEEXT3);
        pump(100);
        const SplashStats st = splashStats();
        check(st.splashes == b2.splashes + 1 && st.lastTokens == 1, L"P3", L"Style One Token: one splash, on that occurrence only (%d)", st.lastTokens);
        // its switch
        setModuleEnabled(M_SPLASH, false, false);
        const std::vector<intptr_t> ink = wordsIn(s, "ink");
        sci(s, SCI_SETSEL, ink.empty() ? 0 : ink[0], ink.empty() ? 0 : ink[0] + 3);
        tokCommand(IDM_SEARCH_MARKONEEXT1);
        pump(100);
        check(splashStats().spawned == st.spawned, L"P4", L"paint splash off: colouring splashes nothing");
        setModuleEnabled(M_SPLASH, true, false);
        tokCommand(IDM_SEARCH_CLEARALLMARKS);
        sci(s, SCI_SETEMPTYSELECTION, 0);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(150);
        // the Effects page: a line on how the effects are drawn and how fast
        showPrefPage(L"Effects");
        const std::wstring info = itemText(prefPage(PAGE_EFFECTS), IDC_E_INFO);
        check(prefPage(PAGE_EFFECTS) && !info.empty(), L"P5", L"KEX Effects page: \"%ls\"", info.c_str());
        switchTo(L"a.cpp");
        focusEditor();
        return until([] { return splashStats().live == 0 && flashStats().live == 0; }, 4000);
    });

    // ---- every feature off and on again from Preferences ----------------------------------------
    add([] {
        for (int i = 0; i < M_COUNT; ++i)
        {
            if (!modules[i]->defaultOn()) continue;   // off by default: its own tests switch it on and off
            int origStyle0 = static_cast<int>(sci(views.sci(0), SCI_GETCARETSTYLE));
            clickEnable(i);
            pump(100);
            bool off = !modules[i]->isEnabled();
            bool unchecked = !enableTicked(i) && settings.getInt(modules[i]->key(), L"Enabled", 1) == 0;
            std::wstring extra;
            bool restored = true;
            switch (i)
            {
            case M_LETTERS:
                if (!modules[M_FLASH]->isEnabled() && !modules[M_SPLASH]->isEnabled())
                { restored = ::FindWindowW(L"KexSuiteOverlay", L"KEX effects") == nullptr; extra = L"render thread and overlay gone"; }
                else { restored = lettersStats().live == 0; extra = L"no letters left (the flashes and splashes keep the overlay)"; }
                break;
            case M_FLASH: restored = flashStats().live == 0; extra = L"no flashes left"; break;
            case M_SPLASH: restored = splashStats().live == 0; extra = L"no paint left"; break;
            case M_SLIDE: restored = !slideStats(views.sci(0)).active && !slideStats(views.sci(1)).active; extra = L"no slide running"; break;
            case M_TABFOLD: restored = !tabMotionStats().overlayShown; extra = L"tab bars unhooked, no fold window"; break;
            case M_GLINT: restored = !tabMotionStats().overlayShown; extra = L"no glint window"; break;
            case M_SWIPE: restored = !swipeStats().active && !swipeStats().rawRegistered && !slideStats(views.sci(0)).active; extra = L"touchpad reports released, no slide held"; break;
            case M_CARET:
            {
                int now = static_cast<int>(sci(views.sci(0), SCI_GETCARETSTYLE));
                restored = now == origStyle0 && !smoothCaretOn(views.sci(0)) && !smoothCaretOn(views.sci(1));
                wchar_t b[96]; swprintf(b, 96, L"Scintilla's own caret again, caret style 0x%x (was 0x%x)", now, origStyle0); extra = b;
                break;
            }
            case M_HOTKEY:
            {
                BOOL free = ::RegisterHotKey(g_testWnd, 78, MOD_CONTROL | MOD_ALT, 'M');
                if (free) ::UnregisterHotKey(g_testWnd, 78);
                restored = free != FALSE; extra = L"Ctrl+Alt+M released";
                break;
            }
            case M_TABS: restored = ::FindWindowW(L"KexSuiteTabStrip", nullptr) == nullptr; extra = L"strip window destroyed"; break;
            case M_DESKTOP:
            {
                wchar_t ini[16] = {};
                ::GetPrivateProfileStringW(L"PerDesktop", L"Enabled", L"", ini, 15, settings.path().c_str());
                restored = !wcscmp(ini, L"0"); extra = L"a second notepad++.exe will hand its files to this window again";
                break;
            }
            case M_SNAP: restored = ::FindWindowW(L"KexSuiteSnapPreview", nullptr) == nullptr && !kexsuite::tabSnapOn(); extra = L"preview window destroyed, the core is back to the drop menu"; break;
            }
            check(off && unchecked && restored, L"E1", L"%ls off from Preferences: unticked and remembered, %ls", modules[i]->title(), extra.c_str());
            clickEnable(i);
            pump(100);
            bool on = modules[i]->isEnabled() && enableTicked(i) && settings.getInt(modules[i]->key(), L"Enabled", 0) == 1;
            check(on, L"E2", L"%ls back on from Preferences", modules[i]->title());
        }
        DWORD_PTR r = 0;
        check(::SendMessageTimeoutW(npp._nppHandle, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 2000, &r) != 0, L"E3", L"Notepad++ still responsive");
        int ok = 0; for (int i = 0; i < M_COUNT; ++i) ok += modules[i]->_checkOk ? 1 : 0;
        tlog(L"INFO final summary: KEX: %d/%d features OK", ok, M_COUNT);
        sci(views.sci(0), SCI_SETCARETWIDTH, g_origCaretWidth);
        sci(views.sci(1), SCI_SETCARETWIDTH, g_origCaretWidth);
        return 100;
    });
    // ---- views 3 and 4 of a KEX-patched Notepad++, and snapped-out windows ----
    add([] {
        if (!views.patched()) { tlog(L"SKIP K1-K4: Notepad++ is not KEX-patched"); return 50; }
        switchTo(L"c.txt");
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_VIEW + 907);   // IDM_KEX_DOC_CLONE_TO_VIEW3
        pump(200);
        HWND s3 = views.sci(2);
        check(views.current() == 2 && views.visible(2), L"K1", L"c.txt cloned into view 3 (bottom left)");
        ::SetFocus(s3);
        sci(s3, SCI_SETFIRSTVISIBLELINE, 0);
        intptr_t a = posOf(s3, 0, 0), b = sci(s3, SCI_GETLINEENDPOSITION, 0);
        int expect = visibleNonBlank(s3, a, b);
        sci(s3, SCI_SETSEL, a, b);
        lettersFreezeAfter(200);
        int before = lettersStats().totalSpawned;
        tap(VK_DELETE);
        pump(150);
        check(expect > 0 && lettersStats().totalSpawned - before == expect, L"K2", L"view 3: deleting a line spawned %d letters (expected %d)",
            lettersStats().totalSpawned - before, expect);
        pump(100);
        check(caretStats().target == s3 && caretStats().visible, L"K3", L"view 3 focused: smooth caret drawn there (target %p, view 3 %p, visible %d, focus %p, carets %d, main %.0f,%.0f)",
            caretStats().target, s3, caretStats().visible, ::GetFocus(), caretStats().carets, caretStats().mainX, caretStats().mainY);
        return 300;
    });
    add([] { return views.patched() ? shot(L"kex-view3-letters") : 0; });
    add([] {
        if (!views.patched()) return 0;
        lettersFreezeAfter(-1);
        if (!isPostItMode()) nppMsg(NPPM_MENUCOMMAND, 0, IDM_VIEW_POSTIT);
        pump(300);
        // F12 can still be laying the window out on a slow machine: the mouse follows view 3's top edge until the strip shows
        return until([] {
            RECT r; ::GetWindowRect(views.sci(2), &r);
            ::SetCursorPos((r.left + r.right) / 2, r.top + 2);
            return tabsStats().stripVisible;
        }, 4000);
    });
    add([] {
        if (!views.patched()) return 0;
        TabsStats t = tabsStats();
        RECT r; ::GetWindowRect(views.sci(2), &r);
        if (!g_untilOk)
        {
            POINT pt; ::GetCursorPos(&pt);
            HWND under = kexsuite::windowFromPoint(pt);
            HWND root = under ? ::GetAncestor(under, GA_ROOT) : nullptr;
            wchar_t uc[64] = {}, rc[64] = {}, rt[128] = {};
            if (under) ::GetClassNameW(under, uc, 63);
            if (root) { ::GetClassNameW(root, rc, 63); ::GetWindowTextW(root, rt, 127); }
            RECT rr{}; if (root) ::GetWindowRect(root, &rr);
            tlog(L"INFO K5 mouse (%ld,%ld) over %ls, top window %p %ls \"%ls\" %ls (main %p), F12 %d, visible %d",
                 pt.x, pt.y, uc, static_cast<void*>(root), rc, rt, rectStr(rr).c_str(), static_cast<void*>(npp._nppHandle),
                 isPostItMode() ? 1 : 0, ::IsWindowVisible(npp._nppHandle) ? 1 : 0);
        }
        check(g_untilOk && t.view == 2 && t.strip.top >= r.top - 2 && t.strip.top <= r.top + 4 && t.strip.left >= r.left - 2 && t.strip.right <= r.right + 2, L"K5",
            L"F12: hovering the top of view 3 shows view 3's tabs over view 3 (strip %ls, view 3 %ls, view %d)", rectStr(t.strip).c_str(), rectStr(r).c_str(), t.view + 1);
        return 100;
    });
    add([] { return views.patched() ? shot(L"kex-view3-hover-tabs") : 0; });
    add([] {
        if (!views.patched()) return 0;
        ::SetCursorPos(10, 10);
        pump(600);
        if (isPostItMode()) nppMsg(NPPM_MENUCOMMAND, 0, IDM_VIEW_POSTIT);
        pump(300);
        return 100;
    });
    add([] {
        if (!views.patched()) return 0;
        lettersFreezeAfter(-1);
        HWND s3 = views.sci(2);
        nppMsg(NPPM_KEX_TEAROUTVIEW, 2, TRUE);
        pump(250);
        HWND host = reinterpret_cast<HWND>(nppMsg(NPPM_KEX_GETVIEWHOSTWINDOW, 2));
        ::SetForegroundWindow(host);
        ::SetFocus(s3);
        sci(s3, SCI_GOTOPOS, posOf(s3, 1, 3));
        pump(250);
        RECT cr; ::GetClientRect(s3, &cr);
        CaretStats cs = caretStats();
        bool inside = cs.mainX >= cr.left && cs.mainX < cr.right && cs.mainY >= cr.top && cs.mainY + cs.mainH <= cr.bottom;
        check(host != npp._nppHandle && cs.target == s3 && cs.visible && inside, L"K4", L"view 3 snapped out: caret drawn in its own window at (%.0f,%.0f), inside view 3 %ls",
            cs.mainX, cs.mainY, rectStr(cr).c_str());
        return 200;
    });
    add([] { return views.patched() ? shot(L"kex-view3-snapped-out-caret") : 0; });
    add([] {
        if (!views.patched()) return 0;
        sci(views.sci(2), SCI_UNDO);
        nppMsg(NPPM_KEX_TEAROUTVIEW, 2, FALSE);
        pump(200);
        return 100;
    });
    // ---- JetBrains shortcuts ----------------------------------------------------------------------
    add([] {
        writeFile(path(L"j.cpp"), "int value = 1;\r\nint other = value + value;\r\ncall(alpha, \"a string here\", beta);\r\n// fourth line\r\n");
        open(L"j.cpp");
        pump(200);
        if (!modules[M_KEYS]->isEnabled()) setModuleEnabled(M_KEYS, true, false);
        focusEditor();
        HWND s = curSci();
        sci(s, SCI_GOTOPOS, 6);   // inside "value"
        pump(100);
        chord({ VK_MENU }, 'J'); pump(150);
        std::string first = selText(s);
        chord({ VK_MENU }, 'J'); pump(150);
        chord({ VK_MENU }, 'J'); pump(150);
        int n = static_cast<int>(sci(s, SCI_GETSELECTIONS));
        check(first == "value" && n == 3, L"J1", L"Alt+J from the caret selects the word, then each next occurrence: \"%hs\", %d selections", first.c_str(), n);
        chord({ VK_SHIFT, VK_MENU }, 'J'); pump(150);
        n = static_cast<int>(sci(s, SCI_GETSELECTIONS));
        GUITHREADINFO gi{}; gi.cbSize = sizeof(gi);
        ::GetGUIThreadInfo(::GetCurrentThreadId(), &gi);
        check(n == 2 && !(gi.flags & GUI_INMENUMODE), L"J2", L"Shift+Alt+J drops the last one (%d left); releasing Alt does not open the menu bar", n);
        sci(s, SCI_GOTOPOS, 6); pump(50);
        chord({ VK_CONTROL, VK_SHIFT, VK_MENU }, 'J'); pump(150);
        n = static_cast<int>(sci(s, SCI_GETSELECTIONS));
        check(n == 3, L"J3", L"Ctrl+Shift+Alt+J selects all %d occurrences", n);
        sci(s, SCI_GOTOPOS, 6);
        return 100;
    });
    add([] {
        HWND s = curSci();
        intptr_t l2 = sci(s, SCI_POSITIONFROMLINE, 2);
        sci(s, SCI_GOTOPOS, l2 + 16);   // inside "string"
        pump(50);
        const char* expect[] = { "string", "a string here", "\"a string here\"", "alpha, \"a string here\", beta", "(alpha, \"a string here\", beta)",
                                 "call(alpha, \"a string here\", beta)", "call(alpha, \"a string here\", beta);" };
        bool ok = true;
        std::string got;
        for (const char* e : expect)
        {
            chord({ VK_CONTROL }, 'W'); pump(120);
            got = selText(s);
            if (got != e) { ok = false; break; }
        }
        check(ok, L"J4", L"Ctrl+W extends the selection word > string > quotes > brackets > call > line (stopped at \"%hs\")", got.c_str());
        chord({ VK_CONTROL, VK_SHIFT }, 'W'); pump(120);
        got = selText(s);
        check(got == "call(alpha, \"a string here\", beta)", L"J5", L"Ctrl+Shift+W shrinks it back: \"%hs\"", got.c_str());
        check(::IsWindow(s) && curName() == L"j.cpp", L"J6", L"Ctrl+W no longer closes the tab while JetBrains keys are on");
        return 100;
    });
    add([] {
        HWND s = curSci();
        intptr_t lines = sci(s, SCI_GETLINECOUNT);
        sci(s, SCI_GOTOPOS, sci(s, SCI_POSITIONFROMLINE, 3));
        chord({ VK_CONTROL }, 'Y'); pump(150);
        bool deleted = sci(s, SCI_GETLINECOUNT) == lines - 1 && lineText(s, 3).empty();
        chord({ VK_CONTROL }, 'Z'); pump(150);
        check(deleted && sci(s, SCI_GETLINECOUNT) == lines, L"J7", L"Ctrl+Y deletes the line (Ctrl+Z brings it back)");
        sci(s, SCI_GOTOPOS, 0);
        chord({ VK_CONTROL }, VK_OEM_2); pump(150);
        std::string commented = lineText(s, 0);
        chord({ VK_CONTROL }, VK_OEM_2); pump(150);
        check(commented.rfind("//", 0) == 0 && lineText(s, 0) == "int value = 1;", L"J8", L"Ctrl+/ comments the line and uncomments it: \"%hs\"", commented.c_str());
        sci(s, SCI_GOTOPOS, 2);
        chord({ VK_SHIFT, VK_MENU }, VK_DOWN); pump(150);
        bool moved = lineText(s, 1) == "int value = 1;" && lineText(s, 0) == "int other = value + value;";
        chord({ VK_SHIFT, VK_MENU }, VK_UP); pump(150);
        check(moved && lineText(s, 0) == "int value = 1;", L"J9", L"Shift+Alt+Down / Up move the line");
        sci(s, SCI_GOTOPOS, 4);
        chord({ VK_SHIFT }, VK_RETURN); pump(150);
        intptr_t caretLine = sci(s, SCI_LINEFROMPOSITION, sci(s, SCI_GETCURRENTPOS));
        bool newLine = lineText(s, 0) == "int value = 1;" && caretLine == 1 && lineText(s, 1).empty();
        chord({ VK_CONTROL }, 'Z'); pump(150);
        check(newLine, L"J10", L"Shift+Enter starts a new line below without splitting this one");
        std::wstring before = curName();
        chord({ VK_MENU }, VK_RIGHT); pump(200);
        std::wstring after = curName();
        chord({ VK_MENU }, VK_LEFT); pump(200);
        check(after != before && curName() == before, L"J11", L"Alt+Right / Alt+Left switch tabs (%ls > %ls > %ls)", before.c_str(), after.c_str(), curName().c_str());
        return 100;
    });
    add([] {
        // keeping Notepad++'s own keys: Ctrl+Y is redo again, Alt+J still works
        settings.setInt(L"JetBrainsKeys", L"AlsoNotepadKeys", 0);
        setModuleEnabled(M_KEYS, false, false); setModuleEnabled(M_KEYS, true, false);
        focusEditor();
        HWND s = curSci();
        sci(s, SCI_EMPTYUNDOBUFFER);   // so Notepad++'s redo has nothing to redo
        intptr_t lines = sci(s, SCI_GETLINECOUNT);
        sci(s, SCI_GOTOPOS, sci(s, SCI_POSITIONFROMLINE, 3));
        chord({ VK_CONTROL }, 'Y'); pump(150);
        bool kept = sci(s, SCI_GETLINECOUNT) == lines;
        sci(s, SCI_GOTOPOS, 6);
        chord({ VK_MENU }, 'J'); pump(150);
        check(kept && selText(s) == "value", L"J12", L"\"Also the keys Notepad++ uses\" off: Ctrl+Y left to Notepad++, Alt+J still works");
        settings.setInt(L"JetBrainsKeys", L"AlsoNotepadKeys", 1);
        setModuleEnabled(M_KEYS, false, false);
        sci(s, SCI_GOTOPOS, sci(s, SCI_POSITIONFROMLINE, 3));
        chord({ VK_MENU }, 'J'); pump(150);
        bool inert = sci(s, SCI_GETSELECTIONEMPTY) != 0;
        ::EndMenu(); tap(VK_ESCAPE); pump(100);
        setModuleEnabled(M_KEYS, true, false);
        check(inert && modules[M_KEYS]->isEnabled(), L"J13", L"switched off, Alt+J does nothing; back on afterwards (%d keys handled in all)", jetBrainsStats().handled);
        return 100;
    });
    add([] {
        // the keys are Notepad++ commands of KEX's: in Settings > KEX Editing > JetBrains Commands and in
        // Shortcut Mapper (plugin "KEX"); switched off, the menu shows them without keys
        auto menuText = [](UINT id) { wchar_t t[128] = {}; ::GetMenuStringW(settingsSubmenu(PAGE_EDITING), id, t, 128, MF_BYCOMMAND); return std::wstring(t); };
        HMENU edit = settingsSubmenu(PAGE_EDITING);
        HMENU sub = nullptr;
        for (int i = 0, n = edit ? ::GetMenuItemCount(edit) : 0; i < n; ++i)
        {
            wchar_t t[64] = {};
            ::GetMenuStringW(edit, i, t, 64, MF_BYPOSITION);
            if (std::wstring(t) == L"JetBrains Commands") sub = ::GetSubMenu(edit, i);
        }
        const UINT next = static_cast<UINT>(jetBrainsCommandId(0));
        ShortcutKey sk{};
        const bool mapped = next && nppMsg(NPPM_GETSHORTCUTBYCMDID, next, reinterpret_cast<LPARAM>(&sk)) && sk._key == 'J' && sk._isAlt && !sk._isCtrl && !sk._isShift;
        const std::wstring on = menuText(next);
        setModuleEnabled(M_KEYS, false, false);
        const std::wstring off = menuText(next);
        setModuleEnabled(M_KEYS, true, false);
        const std::wstring back = menuText(next);
        check(sub && ::GetMenuItemCount(sub) == 27 && mapped && on == L"Select Next Occurrence\tAlt+J" && off == L"Select Next Occurrence" && back == on, L"J14",
              L"Settings > KEX Editing > JetBrains Commands has the 27 commands, Shortcut Mapper has Alt+J for \"%ls\"; off: \"%ls\"", on.c_str(), off.c_str());
        return 100;
    });
    // ---- tab snapping: drag a tab to the edge of a view ------------------------------------------
    add([] {
        if (!views.patched()) { tlog(L"SKIP N1-N9: Notepad++ is not KEX-patched"); return 50; }
        // start from one view: every tab back in the main view
        for (int v = 1; v < views.count(); ++v)
            for (int guard = 0; views.visible(v) && views.nbFiles(v) > 0 && guard < 20; ++guard)
            {
                views.activate(v, views.nbFiles(v) - 1);
                pump(50);
                nppMsg(NPPM_MENUCOMMAND, 0, IDM_KEX_DOC_TO_VIEW1);
                pump(80);
            }
        // the KEX Settings window, open from the steps before, would sit over the places the tabs are dropped
        if (HWND d = settingsDialog()) ::SendMessageW(d, WM_COMMAND, IDCANCEL, 0);
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        ::MoveWindow(npp._nppHandle, 20, 16, 960, 660, TRUE);
        ::SetForegroundWindow(npp._nppHandle);
        switchTo(L"b.py");
        pump(300);
        check(views.visible(0) && !views.visible(1) && !views.visible(2) && !views.visible(3) && views.nbFiles(0) >= 4, L"N0",
            L"one view with %d tabs to drag from", views.nbFiles(0));
        return 200;
    });
    add([] {
        if (!views.patched()) return 0;
        RECT rv = viewRect(0);
        const int w = rv.right - rv.left;
        dragStart(0);
        dragTo(rv.right - w / 10, (rv.top + rv.bottom) / 2);
        SnapStats st = snapStats();
        const int mid = rv.left + w / 2;
        bool rightHalf = st.target.left > mid - 12 && st.target.left < mid + 12 && std::abs(st.target.right - rv.right) <= 3
                      && std::abs(st.target.top - rv.top) <= 3 && std::abs(st.target.bottom - rv.bottom) <= 3;
        bool inside = st.window.left >= st.target.left && st.window.right <= st.target.right && st.window.top >= st.target.top && st.window.bottom <= st.target.bottom;
        if (!st.visible)
        {
            // what the pointer is over, as the core's hit test sees it
            POINT at; ::GetCursorPos(&at);
            HWND hit = kexsuite::windowFromPoint(at);
            wchar_t cls[64] = L"", rootCls[64] = L"", rootTitle[96] = L"";
            HWND root = hit ? ::GetAncestor(hit, GA_ROOT) : nullptr;
            if (hit) ::GetClassNameW(hit, cls, 64);
            if (root) { ::GetClassNameW(root, rootCls, 64); ::GetWindowTextW(root, rootTitle, 96); }
            LONG_PTR hex = root ? ::GetWindowLongPtrW(root, GWL_EXSTYLE) : 0;
            tlog(L"INFO no preview: cursor (%d,%d) over %ls, root %ls \"%ls\" (exstyle %llx, ours %d), lmb %d ctrl %d",
                 at.x, at.y, cls, rootCls, rootTitle, static_cast<unsigned long long>(hex), root == npp._nppHandle,
                 (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0, (::GetKeyState(VK_LCONTROL) & 0x8000) != 0);
        }
        check(st.visible && rightHalf && inside, L"N1", L"dragging %ls to the right edge previews the right half: %ls (view %ls, preview window %ls)",
            g_dragFile.c_str(), rectStr(st.target).c_str(), rectStr(rv).c_str(), rectStr(st.window).c_str());
        HWND pw = ::FindWindowW(L"KexSuiteSnapPreview", nullptr);
        LONG_PTR ex = pw ? ::GetWindowLongPtrW(pw, GWL_EXSTYLE) : 0;
        check(pw && ::IsWindowVisible(pw) && (ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED) && (ex & WS_EX_NOACTIVATE), L"N2",
            L"the preview is a click-through layered window that never takes focus");
        POINT c; ::GetCursorPos(&c);
        HWND lw = ::FindWindowW(L"KexSuiteTabLift", nullptr);
        LONG_PTR lex = lw ? ::GetWindowLongPtrW(lw, GWL_EXSTYLE) : 0;
        check(st.lifted && st.lifts >= 1 && ::PtInRect(&st.lift, c) && lw && ::IsWindowVisible(lw) && (lex & WS_EX_TRANSPARENT) && (lex & WS_EX_LAYERED),
            L"N12", L"the dragged tab is lifted off the bar and follows the mouse: %ls around the cursor (%ld,%ld), click-through", rectStr(st.lift).c_str(), c.x, c.y);
        return 50;
    });
    add([] { return views.patched() ? shot(L"tab-snap-preview-right") : 0; });
    add([] {
        if (!views.patched()) return 0;
        RECT predicted = snapStats().target;
        dragEnd();
        RECT r1 = viewRect(1);
        check(views.visible(1) && viewOfFile(g_dragFile) == 1 && views.nbFiles(1) == 1 && views.current() == 1 && !snapStats().visible && !snapStats().lifted, L"N3",
            L"dropped there: %ls opened in a new view on the right, preview and lifted tab gone", g_dragFile.c_str());
        check(rectNear(r1, predicted, 6), L"N4", L"the new view sits where the preview was: %ls vs preview %ls", rectStr(r1).c_str(), rectStr(predicted).c_str());
        return 200;
    });
    add([] {
        if (!views.patched()) return 0;
        // two views side by side: the bottom of the left one opens a view below it (a quarter)
        switchTo(L"c.txt");
        pump(150);
        RECT rv = viewRect(0);
        const int h = rv.bottom - rv.top;
        dragStart(0);
        dragTo((rv.left + rv.right) / 2, rv.bottom - h / 10);
        SnapStats st = snapStats();
        const int mid = rv.top + h / 2;
        bool bottomHalf = st.visible && st.target.top > mid - 14 && st.target.top < mid + 14 && std::abs(st.target.bottom - rv.bottom) <= 3
                       && std::abs(st.target.left - rv.left) <= 3 && std::abs(st.target.right - rv.right) <= 3;
        check(bottomHalf, L"N5", L"the bottom edge of the left view previews its bottom half: %ls (view %ls)", rectStr(st.target).c_str(), rectStr(rv).c_str());
        return 50;
    });
    add([] { return views.patched() ? shot(L"tab-snap-preview-quarter") : 0; });
    add([] {
        if (!views.patched()) return 0;
        RECT predicted = snapStats().target;
        dragEnd();
        RECT r3 = viewRect(2);
        check(views.visible(2) && viewOfFile(g_dragFile) == 2 && rectNear(r3, predicted, 6), L"N6",
            L"dropped: %ls opened bottom left at %ls (preview %ls)", g_dragFile.c_str(), rectStr(r3).c_str(), rectStr(predicted).c_str());
        return 200;
    });
    add([] {
        if (!views.patched()) return 0;
        // the middle of another view: the tab moves into it, the preview covers that view
        switchTo(L"d.txt");
        pump(150);
        RECT r1 = viewRect(1);
        int before = views.nbFiles(1);
        dragStart(viewOfFile(L"d.txt"));
        dragTo((r1.left + r1.right) / 2, (r1.top + r1.bottom) / 2);
        SnapStats st = snapStats();
        check(st.visible && rectNear(st.target, r1, 3), L"N7", L"over the middle of the right view the preview covers it: %ls (view %ls)",
            rectStr(st.target).c_str(), rectStr(r1).c_str());
        dragEnd();
        check(viewOfFile(L"d.txt") == 1 && views.nbFiles(1) == before + 1, L"N8", L"dropped: d.txt moved into the right view");
        return 200;
    });
    add([] {
        if (!views.patched()) return 0;
        // Esc while dragging cancels: nothing moves
        switchTo(L"a.cpp");
        pump(150);
        const int from = viewOfFile(L"a.cpp");
        RECT r1 = viewRect(1);
        int cancels = snapStats().cancels;
        dragStart(from);
        dragTo((r1.left + r1.right) / 2, r1.bottom - (r1.bottom - r1.top) / 10);
        bool shown = snapStats().visible;
        key(VK_ESCAPE, true); pump(200); key(VK_ESCAPE, false); pump(100);
        bool hidden = !snapStats().visible && snapStats().cancels == cancels + 1;
        dragEnd();
        check(shown && hidden && viewOfFile(L"a.cpp") == from && !views.visible(3), L"N9",
            L"Esc during a drag hides the preview and drops nothing (a.cpp still in view %d)", viewOfFile(L"a.cpp") + 1);
        return 200;
    });
    add([] {
        if (!views.patched()) return 0;
        // a quick pull straight down from the tab's label, out of the tab bar at once, still drags the tab
        switchTo(L"a.cpp");
        pump(150);
        const int from = viewOfFile(L"a.cpp");
        HWND tab = views.tabBar(from);
        const int idx = views.currentIndex(from);
        RECT r{};
        ::SendMessageW(tab, TCM_GETITEMRECT, static_cast<WPARAM>(idx), reinterpret_cast<LPARAM>(&r));
        ::MapWindowPoints(tab, nullptr, reinterpret_cast<POINT*>(&r), 2);
        const int x = (r.left + r.right) / 2, y = r.bottom - 4;   // on the label, near the bottom edge
        const int lifts = snapStats().lifts;
        mouseTo(x, y); pump(80);
        mouseButton(true); pump(60);
        mouseTo(x, y + 40); pump(30);
        mouseTo(x, y + 90); pump(250);
        SnapStats st = snapStats();
        POINT c; ::GetCursorPos(&c);
        check(st.lifts == lifts + 1 && st.lifted && ::PtInRect(&st.lift, c), L"N13",
            L"pressing a tab's label and pulling straight down out of the tab bar starts the drag at once (lifted tab at %ls)", rectStr(st.lift).c_str());
        mouseTo(x, (r.top + r.bottom) / 2); pump(100);   // back onto its own tab
        dragEnd();
        check(viewOfFile(L"a.cpp") == from && !snapStats().lifted && !snapStats().visible, L"N14",
            L"dropped back on its own tab: nothing moved, the lifted tab is gone");
        return 200;
    });
    add([] {
        if (!views.patched()) return 0;
        // switched off: no preview, the classic drop handling (a drop on another view still moves it)
        setModuleEnabled(M_SNAP, false, false);
        switchTo(L"a.cpp");
        pump(150);
        const int from = viewOfFile(L"a.cpp");
        const int to = (from == 1) ? 0 : 1;
        RECT rt = viewRect(to);
        int shows = snapStats().shows;
        dragStart(from);
        dragTo((rt.left + rt.right) / 2, (rt.top + rt.bottom) / 2);
        bool noPreview = !snapStats().visible && snapStats().shows == shows;
        dragEnd();
        check(noPreview && viewOfFile(L"a.cpp") == to, L"N10", L"tab snapping off: no preview, dropping on another view still moves the tab (view %d)", viewOfFile(L"a.cpp") + 1);
        setModuleEnabled(M_SNAP, true, false);
        check(kexsuite::tabSnapOn(), L"N11", L"tab snapping back on");
        return 200;
    });
    // ---- glass text area: colour key, click catcher, theme changes, off again ---------------------
    add([] {
        // Wine has no DWM blur, so the test engine keys the views and places the catcher without it
        settings.setStr(L"Glass", L"Engine", L"keyonly");
        std::string text;
        for (int i = 1; i <= 300; ++i) text += "glass line " + std::to_string(i) + "\r\n";
        writeFile(path(L"g.txt"), text);
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        ::MoveWindow(npp._nppHandle, 20, 16, 960, 660, TRUE);
        views.activate(0, 0);
        pump(100);
        open(L"g.txt");
        focusEditor();
        if (views.sci(1)) sci(views.sci(1), SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DIRECTWRITE);   // a Direct2D view, if this Wine has Direct2D
        pump(200);
        for (int v = 0; v < views.count(); ++v)
        {
            HWND s = views.sci(v);
            g_glassBack[v] = s ? static_cast<COLORREF>(sci(s, SCI_STYLEGETBACK, STYLE_DEFAULT)) : 0;
            g_glassTech[v] = s ? static_cast<int>(sci(s, SCI_GETTECHNOLOGY)) : -1;
            g_glassQuality[v] = s ? static_cast<int>(sci(s, SCI_GETFONTQUALITY)) : -1;
        }
        tlog(L"INFO glass: g.txt in view %d, theme background %06lx, renderers %d %d %d %d", viewOfFile(L"g.txt") + 1,
             static_cast<unsigned long>(g_glassBack[0]), g_glassTech[0], g_glassTech[1], g_glassTech[2], g_glassTech[3]);
        clickEnable(M_GLASS);
        pump(400);
        ::SendMessageW(prefDialog(), WM_COMMAND, IDCANCEL, 0);
        pump(200);
        GlassStats g = glassStats();
        COLORREF key = 0;
        const bool keyed = keyedWith(npp._nppHandle, &key);
        check(modules[M_GLASS]->isEnabled() && g.active && keyed && key == (g_glassBack[0] ^ 0x010001) && settings.getInt(L"Glass", L"Enabled", 0) == 1, L"G1",
              L"glass on from Preferences: the main window is colour-keyed with %06lx (theme background %06lx)", static_cast<unsigned long>(key), static_cast<unsigned long>(g_glassBack[0]));
        int left = 0;
        for (int v = 0; v < views.count(); ++v) if (HWND s = views.sci(v)) left += stylesWithBack(s, g_glassBack[v]);
        HWND s0 = views.sci(0);
        check(viewsKeyed(key) && left == 0 && static_cast<COLORREF>(sci(s0, SCI_STYLEGETBACK, STYLE_LINENUMBER)) == key, L"G2",
              L"all four views' backgrounds and the line-number margin are the key (%d styles left on the old background)", left);
        bool tech = true;
        std::wstring ts;
        for (int v = 0; v < views.count(); ++v)
        {
            HWND s = views.sci(v);
            if (!s) continue;
            const int o = g_glassTech[v], now = static_cast<int>(sci(s, SCI_GETTECHNOLOGY));
            const int want = (o == SC_TECHNOLOGY_DIRECTWRITE || o == SC_TECHNOLOGY_DIRECTWRITERETAIN || o == SC_TECHNOLOGY_DIRECT_WRITE_1) ? SC_TECHNOLOGY_DIRECTWRITEDC : o;
            if (now != want) tech = false;
            ts += std::to_wstring(o) + L">" + std::to_wstring(now) + L" ";
        }
        check(tech, L"G3", L"Direct2D window renderers drawn through a DC while the glass is on (view renderers %ls)", ts.c_str());
        // each view's text goes on a see-through layer of its own (DirectComposition); where there is none (Wine has
        // only stubs) the view draws through a DC without smoothing, so letters get no outline
        bool sharp = true;
        for (int v = 0; v < views.count(); ++v)
            if (HWND s = views.sci(v)) sharp = sharp && sci(s, SCI_GETFONTQUALITY) == SC_EFF_QUALITY_NON_ANTIALIASED;
        const int nv = viewCount();
        if (underWine)
            check(g.fallbackViews == nv && g.layerViews == 0 && sharp, L"G16",
                  L"no see-through layer under Wine: all %d views fall back to text without smoothing (Notepad++ had quality %d, layer error 0x%08lx)",
                  nv, g_glassQuality[0], g.layerError);
        else
            check(g.layerViews == nv && g.fallbackViews == 0, L"G16", L"all %d views draw their text on a see-through layer (%d fell back, error 0x%08lx)",
                  nv, g.fallbackViews, g.layerError);
        HWND c = glassCatcherOf(npp._nppHandle);
        RECT cr = clientOnScreen(npp._nppHandle), kr = screenRectOf(c);
        check(c && ::IsWindowVisible(c) && ::EqualRect(&cr, &kr) && nextVisible(npp._nppHandle) == c && g.hosts >= 1, L"G4",
              L"a click catcher %ls sits directly behind the window, over its client area %ls", rectStr(kr).c_str(), rectStr(cr).c_str());
        return 200;
    });
    add([] { return shot(L"glass-on"); });
    add([] {
        HWND s = views.sci(0);
        HWND c = glassCatcherOf(npp._nppHandle);
        sci(s, SCI_SETFIRSTVISIBLELINE, 0);
        sci(s, SCI_GOTOPOS, 0);
        const int line = 3;
        POINT pt = glassPoint(line);
        const int clicks = glassStats().clicks;
        ::SendMessageW(c, WM_LBUTTONDOWN, MK_LBUTTON, glassLParam(c, pt));
        ::SendMessageW(c, WM_LBUTTONUP, 0, glassLParam(c, pt));
        pump(150);
        const intptr_t caret = sci(s, SCI_GETCURRENTPOS), end = sci(s, SCI_GETLINEENDPOSITION, line);
        check(caret == end && glassStats().clicks == clicks + 1 && glassStats().lastTarget == s && ::GetFocus() == s, L"G5",
              L"a click on the glass right of line %d goes to the view under it: caret %d, line end %d", line + 1, static_cast<int>(caret), static_cast<int>(end));
        HWND real = ::WindowFromPoint(pt);
        check(kexsuite::windowFromPoint(pt) == s, L"G6", L"the core's windowFromPoint finds the view there (plain WindowFromPoint gives %ls)", classOf(real).c_str());
        const int wheels = glassStats().wheels;
        ::SendMessageW(c, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-3 * WHEEL_DELTA)), MAKELPARAM(pt.x, pt.y));
        pump(150);
        const intptr_t first = sci(s, SCI_GETFIRSTVISIBLELINE);
        check(first > 0 && glassStats().wheels == wheels + 1, L"G7", L"the mouse wheel on the glass scrolls the view under it (first line %d)", static_cast<int>(first) + 1);
        sci(s, SCI_SETFIRSTVISIBLELINE, 0);
        pt = glassPoint(line);
        ::PostMessageW(c, WM_RBUTTONDOWN, MK_RBUTTON, glassLParam(c, pt));
        ::PostMessageW(c, WM_RBUTTONUP, 0, glassLParam(c, pt));
        return 500;
    });
    add([] {
        HWND menu = ::FindWindowW(L"#32768", nullptr);
        const bool shown = menu && ::IsWindowVisible(menu);
        ::EndMenu();
        check(shown, L"G8", L"a right-click on the glass opens the editor's context menu");
        return 300;
    });
    add([] {
        COLORREF key = glassStats().key;
        int remaps = glassStats().remaps;
        ::SendMessageW(npp._nppHandle, WM_UPDATESCINTILLAS_, FALSE, 0);
        int left = stylesWithBack(views.sci(0), g_glassBack[0]);
        check(viewsKeyed(key) && left == 0 && glassStats().remaps > remaps, L"G9",
              L"Notepad++ re-applying the theme (Style Configurator) keeps the glass (%d styles left on the old background)", left);
        focusEditor();
        nppMsg(NPPM_SETCURRENTLANGTYPE, 0, L_PYTHON);
        pump(100);
        left = stylesWithBack(views.sci(0), g_glassBack[0]);
        bool lang = viewsKeyed(key) && left == 0;
        nppMsg(NPPM_SETCURRENTLANGTYPE, 0, L_TEXT);
        pump(100);
        check(lang && viewsKeyed(key), L"G10", L"switching g.txt to Python and back keeps the glass (%d styles left)", left);
        glassTestDragEnter();
        const bool solid = !keyedWith(npp._nppHandle, nullptr) && glassStats().dragSolidNow;
        check(solid, L"G11", L"dragging something over the glass turns it solid, so the view's own drop handling gets the drop");
        return 400;
    });
    add([] {
        check(keyedWith(npp._nppHandle, nullptr) && !glassStats().dragSolidNow, L"G12", L"the glass comes back once the mouse button is up");
        HWND c = glassCatcherOf(npp._nppHandle);
        if (g_otherWnd && ::IsWindow(g_otherWnd)) { ::SetForegroundWindow(g_otherWnd); pump(250); }
        ::SetForegroundWindow(npp._nppHandle);
        pump(250);
        ::MoveWindow(npp._nppHandle, 60, 40, 900, 640, TRUE);
        pump(400);
        RECT cr = clientOnScreen(npp._nppHandle), kr = screenRectOf(c);
        check(nextVisible(npp._nppHandle) == c && ::EqualRect(&cr, &kr), L"G13",
              L"after another program was in front and the window moved, the catcher is still right behind it at %ls", rectStr(kr).c_str());
        openSettings();
        pump(300);
        showPrefPage(L"Windows");
        pump(200);
        HWND p = prefPage(PAGE_WINDOWS);
        std::wstring st = itemText(p, IDC_G_STATUS), info = itemText(p, IDC_G_INFO), tint = itemText(p, IDC_G_TINT);
        std::wstring style = itemText(p, IDC_G_STYLE), edges = itemText(p, IDC_G_EDGES);
        check(st == L"Running" && info.rfind(L"On:", 0) == 0 && tint == L"40" && style == L"Blur" && edges == L"Smooth"
              && ::IsDlgButtonChecked(p, IDC_G_SMOOTHMOVE) == BST_CHECKED, L"G14",
              L"KEX Windows page: \"%ls\", \"%ls\", style %ls, tint %ls%%, text edges %ls", st.c_str(), info.c_str(), style.c_str(), tint.c_str(), edges.c_str());
        return 200;
    });
    add([] { return shot(L"preferences-kex-windows-glass"); });
    add([] {
        HWND p = prefPage(PAGE_WINDOWS);
        pickCombo(p, IDC_G_EDGES, 1);   // Sharp
        pump(300);
        const GlassStats g = glassStats();
        bool sharp = true;
        for (int v = 0; v < views.count(); ++v)
            if (HWND s = views.sci(v)) sharp = sharp && (g.layerViews > 0 || sci(s, SCI_GETFONTQUALITY) == SC_EFF_QUALITY_NON_ANTIALIASED);
        check(g.active && sharp && settings.getInt(L"Glass", L"Edges", 0) == 1 && g.layerViews + g.fallbackViews == viewCount(), L"G17",
              L"Text edges Sharp is remembered and the glass restarts with it (%d views on a layer, %d without)", g.layerViews, g.fallbackViews);
        pickCombo(p, IDC_G_EDGES, 0);
        pickCombo(p, IDC_G_STYLE, 1);   // acrylic: the test engine has no blur, the setting must still be taken
        pump(200);
        check(glassStats().active && settings.getInt(L"Glass", L"Style", 0) == 1, L"G18", L"Style Acrylic is remembered and the glass restarts with it");
        // acrylic lags behind a moving window, a plain blur doesn't: during a drag the plain blur moves instead
        HWND host = npp._nppHandle, cat = glassCatcherOf(host), blur = glassBlurCatcherOf(host);
        if (!blur) { tlog(L"SKIP G21-G22 no acrylic on this Windows (build below 1803)"); return 100; }
        const GlassStats g0 = glassStats();
        ::SendMessageW(host, WM_ENTERSIZEMOVE, 0, 0);
        const bool under = ::IsWindowVisible(blur) && ::IsWindowVisible(cat) && nextVisible(cat) == blur;
        RECT wr; ::GetWindowRect(host, &wr);
        RECT cr = clientOnScreen(host);
        ::OffsetRect(&wr, 30, 20);
        ::OffsetRect(&cr, 30, 20);
        ::SendMessageW(host, WM_MOVING, WMSZ_LEFT, reinterpret_cast<LPARAM>(&wr));
        RECT br = screenRectOf(blur);
        const bool swapped = glassStats().swaps == g0.swaps + 1 && ::IsWindowVisible(blur) && !::IsWindowVisible(cat) && nextVisible(host) == blur && ::EqualRect(&br, &cr);
        ::SendMessageW(host, WM_EXITSIZEMOVE, 0, 0);
        const bool back = glassStats().swapsBack == g0.swapsBack + 1 && ::IsWindowVisible(cat) && nextVisible(host) == cat;
        check(under && swapped && back, L"G21",
              L"a drag with acrylic: the plain blur waits under it (%d), takes over on the first move at %ls (%d), the acrylic comes back when the drag ends (%d)",
              under ? 1 : 0, rectStr(br).c_str(), swapped ? 1 : 0, back ? 1 : 0);
        return 400;
    });
    add([] {
        HWND blur = glassBlurCatcherOf(npp._nppHandle);
        if (blur) check(!::IsWindowVisible(blur) && ::IsWindowVisible(glassCatcherOf(npp._nppHandle)), L"G22", L"the plain blur goes once the acrylic is back");
        HWND p = prefPage(PAGE_WINDOWS);
        pickCombo(p, IDC_G_STYLE, 0);
        pump(300);
        check(!glassBlurCatcherOf(npp._nppHandle), L"G23", L"Style Blur: no second catcher (nothing to swap)");
        return 100;
    });
    add([] {
        // the text layer as Scintilla draws it (into a bitmap, so it can be counted): the key colour comes out
        // see-through, the text stays; Smooth gives soft edges, Sharp hard ones
        const COLORREF key = glassStats().key;
        HWND s = views.sci(viewOfFile(L"g.txt") >= 0 ? viewOfFile(L"g.txt") : 0);
        const int tech = static_cast<int>(sci(s, SCI_GETTECHNOLOGY)), quality = static_cast<int>(sci(s, SCI_GETFONTQUALITY));
        if (tech == SC_TECHNOLOGY_DEFAULT) sci(s, SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DIRECTWRITEDC);
        if (sci(s, SCI_GETTECHNOLOGY) == SC_TECHNOLOGY_DEFAULT) { tlog(L"SKIP G19-G20 no Direct2D in this Wine"); return 50; }
        sci(s, SCI_SETFONTQUALITY, SC_EFF_QUALITY_ANTIALIASED);
        KexGlassTest smooth{}, hard{};
        smooth.key = hard.key = static_cast<int>(key);
        hard.sharp = 1;
        const LRESULT ok1 = sci(s, SCI_KEX_GLASSTEST, 0, reinterpret_cast<LPARAM>(&smooth));
        const LRESULT ok2 = sci(s, SCI_KEX_GLASSTEST, 0, reinterpret_cast<LPARAM>(&hard));
        sci(s, SCI_SETFONTQUALITY, quality);
        if (tech == SC_TECHNOLOGY_DEFAULT) sci(s, SCI_SETTECHNOLOGY, tech);
        tlog(L"INFO glass layer test: smooth %d clear, %d solid, %d soft, %d key (0x%08x); sharp %d clear, %d solid, %d soft, %d key (0x%08x)",
             smooth.clear, smooth.solid, smooth.partial, smooth.keyLeft, static_cast<unsigned>(smooth.error), hard.clear, hard.solid, hard.partial, hard.keyLeft,
             static_cast<unsigned>(hard.error));
        check(ok1 && ok2 && smooth.clear > 0 && smooth.keyLeft == 0 && hard.keyLeft == 0 && smooth.solid + smooth.partial > 0, L"G19",
              L"the text layer: the key comes out see-through (%d clear pixels, %d of the key left), the text stays (%d solid, %d soft)",
              smooth.clear, smooth.keyLeft, smooth.solid, smooth.partial);
        if (underWine && smooth.partial == 0 && hard.partial == 0)
            tlog(L"SKIP G20 Wine's Direct2D draws text without smoothing, so soft edges can only be counted on Windows");
        else
            check(smooth.partial > hard.partial, L"G20", L"Smooth text edges are soft on the layer (%d partly see-through pixels), Sharp ones hard (%d)",
                  smooth.partial, hard.partial);
        return 100;
    });
    add([] {
        clickEnable(M_GLASS);
        pump(300);
        ::SendMessageW(prefDialog(), WM_COMMAND, IDCANCEL, 0);
        pump(200);
        const bool layered = (::GetWindowLongPtrW(npp._nppHandle, GWL_EXSTYLE) & WS_EX_LAYERED) != 0;
        bool back = true, tech = true;
        for (int v = 0; v < views.count(); ++v)
            if (HWND s = views.sci(v))
            {
                if (static_cast<COLORREF>(sci(s, SCI_STYLEGETBACK, STYLE_DEFAULT)) != g_glassBack[v]) back = false;
                if (static_cast<int>(sci(s, SCI_GETTECHNOLOGY)) != g_glassTech[v]) tech = false;
                if (static_cast<int>(sci(s, SCI_GETFONTQUALITY)) != g_glassQuality[v]) tech = false;
            }
        check(!modules[M_GLASS]->isEnabled() && !layered && back && tech && !glassCatcherOf(npp._nppHandle) && settings.getInt(L"Glass", L"Enabled", 1) == 0, L"G15",
              L"glass off: the window is not layered, the theme's backgrounds, renderers and text smoothing are back, the catcher is gone");
        if (views.sci(1)) sci(views.sci(1), SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DEFAULT);
        return 200;
    });
    // ---- live token styles: Style All Occurrences of Token that follows the text, bold/italic, menus -----
    add([] {
        writeFile(path(L"k.cpp"), kTokCpp);
        ::DeleteFileW(tokenStoreFile().c_str());
        views.activate(0, 0);
        pump(100);
        open(L"k.cpp");
        focusEditor();
        pump(300);
        HWND s = curSci();
        TokenStats ts = tokenStats();
        check(modules[M_TOKENS]->isEnabled() && ts.menuKeyOn && tokenDocWrapped(s) && ts.wrapperCalls > 0, L"L1",
              L"live token styles on by default; k.cpp's lexer goes through the suite (%d lexers wrapped, %d alive)", ts.wrapperCalls, ts.liveWrappers);
        std::vector<intptr_t> al = wordsIn(s, "alpha");
        caretOn(s, al[0]);
        tokCommand(IDM_SEARCH_MARKALLEXT1);   // Search > Style All Occurrences of Token > Using 1st Style
        settle();
        check(al.size() == 4 && allOurs(s, 25, al, 5) == 4 && tokRuns(s, 25) == 4 && tokenRuleCount(s) == 1, L"L2",
              L"Style All Occurrences > 1st style on \"alpha\": %d of %d whole-word occurrences styled live (not \"alphabet\"), %d runs",
              allOurs(s, 25, al, 5), static_cast<int>(al.size()), tokRuns(s, 25));
        return 200;
    });
    add([] {
        HWND s = curSci();
        sci(s, SCI_DOCUMENTEND);
        sci(s, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>("int delta = alpha * 2;\r\n"));
        pump(300);   // painting lexes the new line
        std::vector<intptr_t> al = wordsIn(s, "alpha");
        check(al.size() == 5 && tokOurs(s, 25, al.back(), 5), L"L3", L"an \"alpha\" typed later is styled too (%d of %d)",
              allOurs(s, 25, al, 5), static_cast<int>(al.size()));
        // edit the first one into "alphx": it loses the style
        intptr_t a = al[0];
        sci(s, SCI_SETTARGETRANGE, a + 4, a + 5);
        sci(s, SCI_REPLACETARGET, 1, reinterpret_cast<LPARAM>("x"));
        settle();
        check(!tokOurs(s, 25, a, 4) && sci(s, SCI_INDICATORVALUEAT, 25, a) == 0 && tokRuns(s, 25) == 4, L"L4",
              L"an occurrence edited into \"alphx\" loses the style; the other %d keep it", tokRuns(s, 25));
        sci(s, SCI_SETTARGETRANGE, a + 4, a + 5);
        sci(s, SCI_REPLACETARGET, 1, reinterpret_cast<LPARAM>("a"));
        settle();
        g_tokBase = stylesOf(s);
        return 100;
    });
    add([] {
        HWND s = curSci();
        std::vector<intptr_t> al = wordsIn(s, "alpha");
        caretOn(s, al[1]);
        tokCommand(static_cast<UINT>(tokenCommandId(0)));   // Bold
        settle(400);
        const intptr_t code = al[1];
        const int st = styleAt(s, code);
        int f = 0;
        const int base = tokenVariantBase(s, st, &f);
        check(base == SCE_C_IDENTIFIER && f == 1 && sci(s, SCI_STYLEGETWEIGHT, st) >= SC_WEIGHT_BOLD &&
              sci(s, SCI_STYLEGETFORE, st) == sci(s, SCI_STYLEGETFORE, SCE_C_IDENTIFIER) && sci(s, SCI_STYLEGETSIZEFRACTIONAL, st) == sci(s, SCI_STYLEGETSIZEFRACTIONAL, SCE_C_IDENTIFIER),
              L"L5", L"Bold: \"alpha\" in code is drawn with style %d, a bold copy of the identifier style %d (weight %d)", st, base, static_cast<int>(sci(s, SCI_STYLEGETWEIGHT, st)));
        std::wstring why;
        const bool all = styledAs(s, al, 5, 1, -1, &why);
        int fc = 0, fb = 0;
        const int bc = tokenVariantBase(s, styleAt(s, al[2]), &fc);
        const int bb = tokenVariantBase(s, styleAt(s, al[3]), &fb);
        // apart from the swapped styles, the lexer's output is exactly what it was
        std::vector<int> now = stylesOf(s);
        int diff = -1;
        for (size_t i = 0; i < now.size() && i < g_tokBase.size(); ++i)
        {
            const int b = tokenVariantBase(s, now[i], nullptr);
            if ((b >= 0 ? b : now[i]) != g_tokBase[i]) { diff = static_cast<int>(i); break; }
        }
        check(all && bc == SCE_C_COMMENTLINE && bb == SCE_C_COMMENT && now.size() == g_tokBase.size() && diff < 0,
              L"L6", L"all 5 are bold, each on its own lexer style (comment line %d, block comment %d); every other character keeps the lexer's style (first difference: %d) %ls", bc, bb, diff, why.c_str());
        return 200;
    });
    add([] { return shot(L"tokens-live"); });
    add([] {
        HWND s = curSci();
        sci(s, SCI_DOCUMENTEND);
        sci(s, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>("// more alpha here\r\n"));
        settle(400);
        std::vector<intptr_t> al = wordsIn(s, "alpha");
        std::wstring why;
        check(al.size() == 6 && styledAs(s, std::vector<intptr_t>{ al.back() }, 5, 1, SCE_C_COMMENTLINE, &why) && tokOurs(s, 25, al.back(), 5), L"L7",
              L"a new \"alpha\" typed in a comment comes out bold and coloured straight away (%d found) %ls", static_cast<int>(al.size()), why.c_str());
        caretOn(s, al[1]);
        tokCommand(static_cast<UINT>(tokenCommandId(1)));   // Italic
        settle(400);
        const int st = styleAt(s, al[1]);
        check(styledAs(s, al, 5, 3, -1, &why) && sci(s, SCI_STYLEGETITALIC, st) && sci(s, SCI_STYLEGETWEIGHT, st) >= SC_WEIGHT_BOLD, L"L8",
              L"Italic too: style %d is bold italic %ls", st, why.c_str());
        ::SendMessageW(npp._nppHandle, WM_UPDATESCINTILLAS_, FALSE, 0);   // Style Configurator's apply
        settle(400);
        const int st2 = styleAt(s, al[1]);
        check(sci(s, SCI_STYLEGETITALIC, st2) && sci(s, SCI_STYLEGETWEIGHT, st2) >= SC_WEIGHT_BOLD && tokOurs(s, 25, al[1], 5), L"L9",
              L"after Notepad++ applies the theme again, the bold italic and the colour are still there (style %d)", st2);
        nppMsg(NPPM_SETCURRENTLANGTYPE, 0, L_PYTHON);
        settle(300);
        nppMsg(NPPM_SETCURRENTLANGTYPE, 0, L_CPP);
        settle(400);
        al = wordsIn(s, "alpha");
        const size_t vp = docText(s).find("void");
        const int vs = styleAt(s, static_cast<intptr_t>(vp)), vb = vp < g_tokBase.size() ? g_tokBase[vp] : -1;
        check(styledAs(s, al, 5, 3, -1, &why) && vs == vb && vs != 0, L"L10",
              L"switching the language to Python and back keeps them bold italic, and C++ colouring is back (\"void\" style %d, was %d) %ls (%d variants made, %d lexer collisions)",
              vs, vb, why.c_str(), tokenStats().variantsMade, tokenStats().collisions);
        return 200;
    });
    add([] {
        HWND s = curSci();
        caretOn(s, wordsIn(s, "beta")[0]);
        focusEditor();
        pump(100);
        chord({ VK_CONTROL, VK_SHIFT }, 'H');
        return 600;
    });
    add([] {
        HWND menu = ::FindWindowW(L"#32768", nullptr);
        check(menu && ::IsWindowVisible(menu) && tokenStats().menus >= 1, L"L11", L"Ctrl+Shift+H in the editor pops the token menu up at the caret");
        return shot(L"tokens-menu");
    });
    add([] {
        tap('2');     // "&2nd style"
        return 500;
    });
    add([] {
        HWND s = curSci();
        std::vector<intptr_t> be = wordsIn(s, "beta");
        check(!::FindWindowW(L"#32768", nullptr) && be.size() == 1 && tokOurs(s, 24, be[0], 4) && tokenRuleCount(s) == 2, L"L12",
              L"picking \"2nd style\" there styles \"beta\" with Mark Style 2 (%d tokens styled now)", tokenRuleCount(s));
        caretOn(s, be[0]);
        ::PostMessageW(npp._nppHandle, WM_CONTEXTMENU, reinterpret_cast<WPARAM>(s), MAKELPARAM(-1, -1));
        return 500;
    });
    add([] {
        HWND menu = ::FindWindowW(L"#32768", nullptr);
        HMENU top = menu ? reinterpret_cast<HMENU>(::SendMessageW(menu, MN_GETHMENU, 0, 0)) : nullptr;
        HMENU sub = subWith(top, IDM_SEARCH_MARKALLEXT1);
        if (sub) ::SendMessageW(npp._nppHandle, WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(sub), 0);   // as Windows does when it opens
        const bool bold = menuHasId(sub, static_cast<UINT>(tokenCommandId(0))) && menuHasId(sub, static_cast<UINT>(tokenCommandId(1))) && menuHasId(sub, static_cast<UINT>(tokenCommandId(2)));
        const bool checked = sub && (::GetMenuState(sub, IDM_SEARCH_MARKALLEXT2, MF_BYCOMMAND) & MF_CHECKED) && !(::GetMenuState(sub, IDM_SEARCH_MARKALLEXT1, MF_BYCOMMAND) & MF_CHECKED);
        ::EndMenu();
        check(menu && sub && bold && checked, L"L13", L"right-click > Style All Occurrences of Token has Bold, Italic and Clear This Token, with \"Using 2nd Style\" ticked for \"beta\"");
        HMENU mm = reinterpret_cast<HMENU>(nppMsg(NPPM_GETMENUHANDLE, NPPMAINMENU, 0));
        HMENU msub = subWith(mm, IDM_SEARCH_MARKALLEXT1);
        if (msub) ::SendMessageW(npp._nppHandle, WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(msub), 0);
        check(menuHasId(msub, static_cast<UINT>(tokenCommandId(0))), L"L14", L"and so does Search > Style All Occurrences of Token");
        return 300;
    });
    add([] {
        HWND s = curSci();
        std::vector<intptr_t> al = wordsIn(s, "alpha");
        caretOn(s, al[2] + 2);
        tokCommand(static_cast<UINT>(tokenCommandId(2)));   // Clear This Token
        settle(400);
        al = wordsIn(s, "alpha");
        std::wstring why;
        check(tokRuns(s, 25) == 0 && styledAs(s, al, 5, 0, -1, &why) && tokenRuleCount(s) == 1 && tokOurs(s, 24, wordsIn(s, "beta")[0], 4), L"L15",
              L"Clear This Token takes the colour, bold and italic off every \"alpha\" and leaves \"beta\" %ls", why.c_str());
        // remembered per file: close k.cpp and open it again
        FILE* f = _wfopen(tokenStoreFile().c_str(), L"rb");
        char buf[2048] = {}; size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0; if (f) fclose(f);
        std::string stored(buf, n);
        check(stored.find("k.cpp") != std::string::npos && stored.find("\tbeta") != std::string::npos && stored.find("\talpha") == std::string::npos, L"L16",
              L"kex-tokens.txt remembers \"beta\" for k.cpp (%d bytes)", static_cast<int>(n));
        caretOn(s, wordsIn(s, "gamma")[0]);
        tokCommand(static_cast<UINT>(tokenCommandId(0)));   // gamma: bold, no colour
        settle(300);
        nppMsg(NPPM_SAVECURRENTFILE);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(300);
        open(L"k.cpp");
        settle(500);
        return 200;
    });
    add([] {
        HWND s = curSci();
        std::wstring why;
        const std::vector<intptr_t> ga = wordsIn(s, "gamma");
        check(curName() == L"k.cpp" && tokenRuleCount(s) == 2 && tokOurs(s, 24, wordsIn(s, "beta")[0], 4) && styledAs(s, ga, 5, 1, -1, &why), L"L17",
              L"closed and opened again, k.cpp has its styled tokens back: \"beta\" coloured, \"gamma\" bold %ls %ls", why.c_str(), tokDiag(s).c_str());
        openSettings();
        pump(300);
        showPrefPage(L"Highlighting");
        pump(200);
        HWND p = prefPage(PAGE_HIGHLIGHT);
        const std::wstring st = itemText(p, IDC_K_STATUS), info = itemText(p, IDC_K_INFO), key = itemText(p, IDC_K_KEY);
        wchar_t item[128] = {};
        ::GetMenuStringW(settingsSubmenu(PAGE_HIGHLIGHT), static_cast<UINT>(tokenMenuCommandId()), item, 128, MF_BYCOMMAND);
        check(p && ::IsWindowVisible(p) && st == L"Running" && key == L"Ctrl+Shift+H" && std::wstring(item) == L"Token Style Menu\tCtrl+Shift+H" && info.find(L"2 tokens") != std::wstring::npos,
              L"L18", L"KEX Highlighting page: \"%ls\", menu key %ls (KEX > Highlighting > \"%ls\"), \"%ls\"", st.c_str(), key.c_str(), item, info.c_str());
        return 200;
    });
    add([] { return shot(L"preferences-kex-highlighting"); });
    add([] {
        HWND s = curSci();
        clickEnable(M_TOKENS);   // off
        pump(300);
        settle(400);
        std::wstring why;
        const bool plain = styledAs(s, wordsIn(s, "gamma"), 5, 0, -1, &why);
        check(!modules[M_TOKENS]->isEnabled() && !tokenStats().menuKeyOn && tokRuns(s, 24) == 0 && plain && settings.getInt(L"TokenStyles", L"Enabled", 1) == 0, L"L19",
              L"switched off: the colours and the bold are gone %ls", why.c_str());
        clickEnable(M_TOKENS);   // on again: the file's tokens come back from kex-tokens.txt
        pump(300);
        ::SendMessageW(prefDialog(), WM_COMMAND, IDCANCEL, 0);
        settle(400);
        check(modules[M_TOKENS]->isEnabled() && tokOurs(s, 24, wordsIn(s, "beta")[0], 4) && styledAs(s, wordsIn(s, "gamma"), 5, 1, -1, &why), L"L20",
              L"and on again: k.cpp's tokens are back %ls %ls", why.c_str(), tokDiag(s).c_str());
        tokCommand(IDM_SEARCH_CLEARALLMARKS);   // Search > Clear Style > Clear all Styles
        settle(400);
        FILE* f = _wfopen(tokenStoreFile().c_str(), L"rb");
        char buf[2048] = {}; size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0; if (f) fclose(f);
        check(tokenRuleCount(s) == 0 && tokRuns(s, 24) == 0 && styledAs(s, wordsIn(s, "gamma"), 5, 0, -1, &why) && std::string(buf, n).find("k.cpp") == std::string::npos,
              L"L21", L"Clear all Styles clears the live tokens too, and k.cpp is forgotten %ls", why.c_str());
        focusEditor();
        return 200;
    });
    add([] {
        // plain text: its null lexer styles only the last character of a range, the rest needs the suite
        writeFile(path(L"t.txt"), "plain words here\r\nmore words: plain and plainer plain\r\n");
        open(L"t.txt");
        settle(300);
        HWND s = curSci();
        caretOn(s, wordsIn(s, "plain")[0]);
        tokCommand(IDM_SEARCH_MARKALLEXT3);
        settle();
        tokCommand(static_cast<UINT>(tokenCommandId(0)));   // Bold
        settle(400);
        sci(s, SCI_DOCUMENTEND);
        sci(s, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>("typed plain\r\n"));
        settle(400);
        std::wstring why;
        const std::vector<intptr_t> pl = wordsIn(s, "plain");
        const int st = pl.empty() ? -1 : styleAt(s, pl[0]);
        check(curName() == L"t.txt" && pl.size() == 4 && allOurs(s, 23, pl, 5) == 4 && styledAs(s, pl, 5, 1, -1, &why) && styledAs(s, wordsIn(s, "words"), 5, 0, -1, nullptr)
              && sci(s, SCI_STYLEGETWEIGHT, st) >= SC_WEIGHT_BOLD, L"L22",
              L"plain .txt: \"plain\" is coloured and bold, the one typed later too, \"plainer\" and the other words stay plain (style %d) %ls", st, why.c_str());
        return 100;
    });
    add([] {
        HWND s = curSci();
        caretOn(s, wordsIn(s, "plain")[1]);
        tokCommand(static_cast<UINT>(tokenCommandId(1)));   // Italic on
        settle(300);
        tokCommand(static_cast<UINT>(tokenCommandId(0)));   // Bold off
        settle(400);
        std::wstring why;
        const std::vector<intptr_t> pl = wordsIn(s, "plain");
        const bool italicOnly = styledAs(s, pl, 5, 2, -1, &why);
        tokCommand(static_cast<UINT>(tokenCommandId(2)));   // Clear This Token
        settle(400);
        std::wstring why2;
        const bool cleared = styledAs(s, pl, 5, 0, -1, &why2) && tokRuns(s, 23) == 0;
        check(italicOnly && cleared, L"L23", L"plain .txt: Bold off leaves it italic, Clear This Token makes it plain again %ls %ls", why.c_str(), why2.c_str());
        nppMsg(NPPM_SAVECURRENTFILE);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        focusEditor();
        return 200;
    });
    add([] {
        // Style One Token > Bold / Italic: only that occurrence
        writeFile(path(L"o.txt"), "one two one three one\r\nmore one here\r\n");
        open(L"o.txt");
        settle(300);
        HWND s = curSci();
        const std::vector<intptr_t> on = wordsIn(s, "one");
        if (on.size() != 4) { check(false, L"L24", L"o.txt has %d \"one\"", static_cast<int>(on.size())); return 100; }
        sci(s, SCI_SETSEL, on[1], on[1] + 3);
        tokCommand(IDM_SEARCH_MARKONEEXT2);   // Search > Style One Token > Using 2nd Style
        settle();
        tokCommand(static_cast<UINT>(tokenCommandId(3)));   // Style One Token > Bold
        settle(400);
        std::wstring why, why2;
        const bool bold = styledAs(s, { on[1] }, 3, 1, -1, &why) && tokenOneOffAt(s) == 1;
        const bool others = styledAs(s, { on[0], on[2], on[3] }, 3, 0, -1, &why2);
        const bool colour = sci(s, SCI_INDICATORVALUEAT, 24, on[1]) != 0 && sci(s, SCI_INDICATORVALUEAT, 24, on[0]) == 0;
        check(bold && others && colour, L"L24", L"Style One Token > Bold: only the second \"one\" is coloured and bold, the other three stay plain %ls %ls",
              why.c_str(), why2.c_str());
        tokCommand(static_cast<UINT>(tokenCommandId(4)));   // Style One Token > Italic
        settle(400);
        std::wstring why3;
        check(styledAs(s, { on[1] }, 3, 3, -1, &why3) && tokenOneOffAt(s) == 3 && styledAs(s, { on[0], on[2], on[3] }, 3, 0, -1, nullptr), L"L25",
              L"and Italic: that one is bold and italic %ls", why3.c_str());
        // a range that has no colour can be bold too
        sci(s, SCI_SETSEL, on[3], on[3] + 3);
        tokCommand(static_cast<UINT>(tokenCommandId(3)));
        settle(400);
        std::wstring why4;
        check(styledAs(s, { on[3] }, 3, 1, -1, &why4) && styledAs(s, { on[0], on[2] }, 3, 0, -1, nullptr), L"L26",
              L"bold on an uncoloured occurrence: only it %ls", why4.c_str());
        sci(s, SCI_SETEMPTYSELECTION, 0);
        nppMsg(NPPM_SAVECURRENTFILE);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        return 100;
    });
    add([] {
        const std::string store = readAll(tokenStoreFile());
        open(L"o.txt");
        settle(400);
        HWND s = curSci();
        const std::vector<intptr_t> on = wordsIn(s, "one");
        std::wstring why;
        const bool back = on.size() == 4 && styledAs(s, { on[1] }, 3, 3, -1, &why) && styledAs(s, { on[3] }, 3, 1, -1, nullptr)
                          && styledAs(s, { on[0], on[2] }, 3, 0, -1, nullptr) && sci(s, SCI_INDICATORVALUEAT, 24, on[1]) != 0;
        check(back && store.find("S\tO\t3\t") != std::string::npos, L"L27",
              L"closed and opened again: the single bold/italic ranges and the colour come back (kept in %ls) %ls", fileNameOf(tokenStoreFile()).c_str(), why.c_str());
        tokCommand(IDM_SEARCH_CLEARALLMARKS);   // Search > Clear Style > Clear all Styles
        settle(400);
        check(on.size() == 4 && styledAs(s, on, 3, 0, -1, nullptr) && sci(s, SCI_INDICATORVALUEAT, 24, on[1]) == 0, L"L28",
              L"Clear all Styles takes the single bold/italic ranges away too");
        nppMsg(NPPM_SAVECURRENTFILE);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        focusEditor();
        return 100;
    });
    // ---- the status bar: word counts and the folder button -----------------------------------------
    add([] {
        setModuleEnabled(M_WORDS, true, false);
        setModuleEnabled(M_FOLDER, true, false);
        writeFile(path(L"w.txt"), "one two three\r\nfour, don't e-mail \xE2\x80\x94 five\r\n");
        open(L"w.txt");
        settle(300);
        HWND bar = ::FindWindowExW(npp._nppHandle, nullptr, STATUSCLASSNAMEW, nullptr);
        auto part = [bar](int i) { wchar_t t[512] = {}; if (bar && LOWORD(::SendMessageW(bar, SB_GETTEXTLENGTHW, i, 0)) < 511) ::SendMessageW(bar, SB_GETTEXTW, i, reinterpret_cast<LPARAM>(t)); return std::wstring(t); };
        const std::wstring size = part(STATUSBAR_DOC_SIZE);
        check(size.find(L"words: 7") != std::wstring::npos, L"SB1", L"the status bar counts the document's words, a dash on its own none: \"%ls\"", size.c_str());
        HWND s = curSci();
        sci(s, SCI_SETSEL, 4, 13);   // "two three"
        settle(150);
        const std::wstring pos = part(STATUSBAR_CUR_POS);
        check(pos.find(L"| 2 words") != std::wstring::npos, L"SB2", L"and the selection's: \"%ls\"", pos.c_str());
        // the folder button: a seventh part at the right end, as wide as the button, drawn by the suite
        const FolderStats f = folderStats();
        const int parts = bar ? static_cast<int>(::SendMessageW(bar, SB_GETPARTS, 0, 0)) : 0;
        const int want = ::MulDiv(28, dpiOf(bar), 96);
        RECT last{}; if (bar) ::SendMessageW(bar, SB_GETRECT, STATUSBAR_TYPING_MODE, reinterpret_cast<LPARAM>(&last));
        ::MapWindowPoints(bar, nullptr, reinterpret_cast<POINT*>(&last), 2);
        check(f.on && parts == 7 && std::abs(static_cast<int>(f.part.right - f.part.left) - want) <= 2 && f.part.left >= last.right - 2 && f.paints > 0,
              L"SB3", L"a folder button at the right end of the status bar (part %d of %d, %ld px wide, drawn %d times)", STATUSBAR_KEX_FOLDER + 1, parts,
              f.part.right - f.part.left, f.paints);
        // its switch: off, the part has no width; on again, it is back
        setModuleEnabled(M_FOLDER, false, false);
        pump(100);
        RECT off{}; if (bar) ::SendMessageW(bar, SB_GETRECT, STATUSBAR_KEX_FOLDER, reinterpret_cast<LPARAM>(&off));
        setModuleEnabled(M_FOLDER, true, false);
        pump(100);
        check(off.right - off.left <= 2 && folderStats().part.right - folderStats().part.left > 2, L"SB4",
              L"folder button off: its part takes no room (%ld px); on again, it is back", off.right - off.left);
        sci(s, SCI_SETEMPTYSELECTION, 0);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        switchTo(L"a.cpp");
        focusEditor();
        return 100;
    });
    // ---- speed: what the features cost while typing and while idle --------------------------------
    add([] {
        std::string text;
        for (int i = 1; i <= 3000; ++i)
            text += "static int value" + std::to_string(i) + " = " + std::to_string(i * 7) + ";   // line " + std::to_string(i) + " of the speed test\r\n";
        writeFile(path(L"perf.cpp"), text);
        open(L"perf.cpp");
        focusEditor();
        pump(300);
        bool was[M_COUNT];
        for (int i = 0; i < M_COUNT; ++i) was[i] = modules[i]->isEnabled();
        const Perf on = measurePerf();
        for (int i = 0; i < M_COUNT; ++i) if (was[i]) setModuleEnabled(i, false, false);
        focusEditor();
        const Perf off = measurePerf();
        tlog(L"INFO PERF all KEX features on: %.3f ms per key, %.2f%% CPU idle; all off: %.3f ms per key, %.2f%% CPU idle",
             on.keyMs, on.idleCpu, off.keyMs, off.idleCpu);
        tlog(L"INFO PERF smooth caret: drawn in %.2f paints per key while typing, %.1f a second while idle (glide and blink fades)",
             on.caretRedraws, on.idleRedraws);
        tlog(L"INFO PERF text repaints per key: %.2f with the features on, %.2f with them off", on.paints, off.paints);
        tlog(L"INFO PERF smooth caret's own code in Scintilla per key: %.3f ms", on.caretWork);
        for (int i = 0; i < M_COUNT; ++i)
        {
            if (!was[i]) continue;
            setModuleEnabled(i, true, false);
            focusEditor();
            const Perf one = measurePerf();
            tlog(L"INFO PERF only %-34ls %.3f ms per key (%+.3f), %.2f%% CPU idle (%+.2f)", modules[i]->title(),
                 one.keyMs, one.keyMs - off.keyMs, one.idleCpu, one.idleCpu - off.idleCpu);
            setModuleEnabled(i, false, false);
        }
        for (int i = 0; i < M_COUNT; ++i) if (was[i]) setModuleEnabled(i, true, false);
        // The features' own work; the caret's extra paints are capped by its glide (80 ms at one frame
        // per 15 ms) and blink fade.
        const double ownKey = on.keyMs - off.keyMs;
        const double ownIdle = on.idleCpu - off.idleCpu;
        check(ownKey <= off.keyMs * 0.5 + 0.3 && ownIdle <= 1.5 && on.caretRedraws <= 8 && on.idleRedraws <= 25, L"PERF1",
              L"the features' own work adds %.3f ms per key and %.2f%% CPU while idle; caret redraws %.2f per key, %.1f a second idle (total %.3f vs %.3f ms per key, %.2f%% vs %.2f%% idle)",
              ownKey, ownIdle, on.caretRedraws, on.idleRedraws, on.keyMs, off.keyMs, on.idleCpu, off.idleCpu);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        return 100;
    });
    addRegressionSteps(add);
    add([] {
        if (g_other.hProcess) { ::TerminateProcess(g_other.hProcess, 0); ::CloseHandle(g_other.hProcess); ::CloseHandle(g_other.hThread); }
        tlog(L"RESULT %d passed, %d failed", g_pass, g_fail);
        tlog(L"DONE");
        g_done = true;
        return 0;
    });
}

// Every animation has a speed of its own, besides the speed for all (round 11b): the ones that had only the speed for all.
void addOwnSpeedSteps(const StepAdder& add)
{
    add([] {
        // ---- every animation has a speed of its own (the ones that followed only the speed for all before) ----
        // the box on its page shows 100 %; 200 % typed there halves its time; the speed for all at 200 % halves it again
        for (const SpeedBox& b : kOwnSpeeds)
            if (!modules[b.module]->isEnabled())
            {
                g_ownSpeedTurnedOn[b.module] = true;
                setModuleEnabled(b.module, true, false);
            }
        openSettings(PAGE_EDITING);
        pump(300);
        int shown = 0;
        for (const SpeedBox& b : kOwnSpeeds)
        {
            BOOL ok = FALSE;
            HWND p = prefPage(pageOfModule(b.module));
            if (p && ::GetDlgItem(p, b.id) && ::GetDlgItemInt(p, b.id, &ok, FALSE) == 100 && ok) ++shown;
        }
        const int boxes = static_cast<int>(std::size(kOwnSpeeds));
        check(shown == boxes, L"SP1", L"KEX Settings: %d of %d animations that had only the speed for all show a speed box of their own, at 100 %%",
              shown, boxes);
        typeOwnSpeeds(200);
        focusEditor();
        pump(150);
        const fx::Stats fs = fx::stats();
        const OwnTimes own = ownTimes();
        check(fs.speed[fx::K_LETTER] == 200 && fs.speed[fx::K_FLASH] == 200 && fs.speed[fx::K_DROP] == 200 && own == OwnTimes{ 70, 60, 110, 75, 160 },
              L"SP2", L"each at 200 %%: falling letters, copy flash and paint splash at %d/%d/%d %%; caret fade %d ms (designed 140), tab snapping %d ms (120), "
              L"swipe settle %d ms (220), quick note fade %d ms (150), glide to the middle %d ms (320)",
              fs.speed[fx::K_LETTER], fs.speed[fx::K_FLASH], fs.speed[fx::K_DROP], own.caretFade, own.snapGlide, own.swipeSettle, own.noteFade, own.noteGlide);
        HWND d = settingsDialog();
        typeNumber(d, IDC_KEX_SPEED, 200);
        focusEditor();
        pump(150);
        const OwnTimes all = ownTimes();
        check(animSpeedAll() == 200 && fx::stats().speed[fx::K_FLASH] == 200 && all == OwnTimes{ 35, 30, 55, 38, 80 },
              L"SP3", L"and all animations at 200 %%: caret fade %d ms, tab snapping %d ms, swipe settle %d ms, quick note fade %d ms, glide %d ms",
              all.caretFade, all.snapGlide, all.swipeSettle, all.noteFade, all.noteGlide);
        typeNumber(d, IDC_KEX_SPEED, 100);
        openSettings(PAGE_EFFECTS);   // in front again (Wine puts the window under Notepad++ when the editor takes the focus)
        return 300;
    });
    add([] { return shot(L"settings-effects-page"); });
    add([] {
        // the copy flash at its own speed: at 400 % it is gone long before its designed 300 ms, at 25 % still there after them
        open(L"rg.txt");
        HWND s = curSci();
        focusEditor();
        lettersFreezeAfter(-1);
        auto flashAt = [s](int percent, int waitMs) {
            typeNumber(prefPage(PAGE_EFFECTS), IDC_E_MS, percent);
            until([] { return flashStats().live == 0; }, 2000);
            sci(s, SCI_SETSEL, posOf(s, 1, 0), posOf(s, 1, 8));
            const FlashStats before = flashStats();
            tokCommand(IDM_EDIT_COPY);
            waitFor([before] { return flashStats().spawned > before.spawned; }, 1500);
            pump(waitMs);
            return flashStats();
        };
        const FlashStats fast = flashAt(400, 260);
        const FlashStats slow = flashAt(25, 500);
        check(fast.live == 0 && slow.live >= 1, L"SP4", L"copy flash at 400 %%: %d left after 260 ms; at 25 %%: %d still showing after 500 ms", fast.live, slow.live);
        typeOwnSpeeds(100);
        if (HWND d = settingsDialog()) ::SendMessageW(d, WM_CLOSE, 0, 0);
        for (int m = 0; m < M_COUNT; ++m)
            if (std::exchange(g_ownSpeedTurnedOn[m], false)) setModuleEnabled(m, false, false);
        return until([] { return flashStats().live == 0; }, 3000);
    });
}

// Motions that did not play on the user's PC (round 11): a line moved past or as a wrapped line, a tab closed and
// opened with the tab bar showing its scroll arrows, and the quick note opening where it was left.
// The touchpad tab swipe. Run alone with KexSuite_only=swipe (on Windows too, where the views draw as they do
// there): needs a.cpp and at least three tabs in the first view.
void addSwipeSteps(const StepAdder& add)
{
    // ---- touchpad tab swipe ---------------------------------------------------------------------
    add([] {
        setModuleEnabled(M_SWIPE, true, false);
        check(modules[M_SWIPE]->isEnabled(), L"SW0", L"touchpad tab swipe on (touchpad reports %ls)",
              swipeStats().rawRegistered ? L"registered" : L"not available here");
        views.activate(0, 0);
        focusEditor();
        pump(300);
        g_swipeIdx = views.currentIndex(0);
        g_swipeBefore = swipeStats();
        // two fingers down, half a swipe to the right
        swipeTestFingers(2);
        swipeBy(views.sci(0), 400);
        settle(150);
        return 100;
    });
    add([] {
        HWND s = views.sci(0);
        const SwipeStats st = swipeStats();
        const SlideStats sl = slideStats(s);
        check(st.holding && sl.active && std::fabs(sl.fraction - 0.5f) < 0.02f && views.currentIndex(0) == g_swipeIdx + 1 && st.lastDir == 1, L"SW1",
              L"half a swipe: the tab on the right follows the fingers half way in (at %.2f, tab %d -> %d)", sl.fraction, g_swipeIdx, views.currentIndex(0));
        return shot(L"tab-swipe-half-way");
    });
    add([] {
        pump(450);   // the fingers rest on the pad: no wheel messages, the slide stays
        const SlideStats sl = slideStats(views.sci(0));
        check(swipeStats().holding && sl.active && std::fabs(sl.fraction - 0.5f) < 0.02f, L"SW2",
              L"fingers resting: the slide holds where they left it (%.2f after 450 ms)", sl.fraction);
        // back to 0.3, then let go: it still switches
        swipeBy(views.sci(0), -160);
        settle(150);   // and rest there
        const float back = slideStats(views.sci(0)).fraction;
        swipeTestFingers(0);
        check(std::fabs(back - 0.3f) < 0.02f, L"SW3a", L"the slide follows the fingers back (%.2f)", back);
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        const SlideStats sl = slideStats(views.sci(0));
        check(g_untilOk && views.currentIndex(0) == g_swipeIdx + 1 && st.commits == g_swipeBefore.commits + 1 && st.cancels == g_swipeBefore.cancels
              && std::fabs(sl.fraction - 1.0f) < 0.001f, L"SW3",
              L"letting go part way never goes back: the tab on the right glides the rest of the way in (tab %d, last frame at %.2f, %d ms)",
              views.currentIndex(0), sl.fraction, st.lastSettleMs);
        check(st.lastSettleMs > 0 && st.lastSettleMs <= st.settleMs, L"SW3b", L"the rest of the way takes no longer than a whole swipe's time (%d of %d ms)",
              st.lastSettleMs, st.settleMs);
        // fingers that bring the slide all the way back before lifting: the tab stays as it was
        swipeTestFingers(0);
        pump(100);
        g_swipeBefore = swipeStats();
        swipeTestFingers(2);
        swipeBy(views.sci(0), -320);
        settle(40);
        swipeBy(views.sci(0), 300);
        settle(150);
        swipeTestFingers(0);
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        check(g_untilOk && views.currentIndex(0) == g_swipeIdx + 1 && st.cancels == g_swipeBefore.cancels + 1 && st.commits == g_swipeBefore.commits,
              L"SW4", L"fingers that bring the slide back to the start and lift: the tab stays (tab %d;%ls)", views.currentIndex(0), st.trace.c_str());
        // three quick flicks, each while the last still glides in: right, right, left
        views.activate(0, 0);
        pump(300);
        g_swipeBefore = swipeStats();
        const int units[] = { 80, 80, -80 };
        for (int u : units)
        {
            swipeTestFingers(2);
            swipeBy(views.sci(0), u, 40, 6);
            swipeTestFingers(0);
            pump(20);
        }
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        check(g_untilOk && views.currentIndex(0) == 1 && st.commits == g_swipeBefore.commits + 3 && st.cancels == g_swipeBefore.cancels, L"SW5",
              L"three quick flicks, each before the last one lands: three switches, none held back (tab %d;%ls)", views.currentIndex(0), st.trace.c_str());
        views.activate(0, 0);
        pump(300);
        // the first tab: there is nothing on the left
        const SwipeStats before = swipeStats();
        swipeTestFingers(2);
        swipeBy(views.sci(0), -480);
        const bool moved = slideStats(views.sci(0)).active;
        swipeTestFingers(0);
        pump(200);
        check(!moved && views.currentIndex(0) == 0 && swipeStats().edges == before.edges + 1 && swipeStats().slides == before.slides, L"SW6",
              L"swiping left on the first tab does nothing");
        // no precision touchpad (an older driver): a pause is letting go, and it still switches from part way
        swipeTestFingers(-1);
        pump(300);
        g_swipeBefore = swipeStats();
        swipeBy(views.sci(0), 240, 40, 35);
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        check(g_untilOk && views.currentIndex(0) == 1 && st.commits == g_swipeBefore.commits + 1 && st.cancels == g_swipeBefore.cancels, L"SW7",
              L"without touchpad reports a pause a third of the way lets go, and the switch finishes (tab %d;%ls)", views.currentIndex(0), st.trace.c_str());
        // a slow swipe, its wheel messages far apart but under the pause: one swipe, one tab
        pump(300);
        g_swipeBefore = swipeStats();
        swipeBy(views.sci(0), 560, 40, 60);
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 3000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        check(g_untilOk && views.currentIndex(0) == 2 && st.commits == g_swipeBefore.commits + 1, L"SW7b",
              L"without touchpad reports a slow swipe moves one tab (tab %d;%ls)", views.currentIndex(0), st.trace.c_str());
        // two quick swipes to the left, the second while the first glides in
        pump(300);
        g_swipeBefore = swipeStats();
        swipeBy(views.sci(0), -160, 40, 8);
        pump(200);
        swipeBy(views.sci(0), -160, 40, 8);
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        check(g_untilOk && views.currentIndex(0) == 0 && st.commits == g_swipeBefore.commits + 2, L"SW7c",
              L"without touchpad reports two quick swipes move two tabs (tab %d;%ls)", views.currentIndex(0), st.trace.c_str());
        // a mouse's tilt wheel: one notch, one tab
        pump(300);
        const SwipeStats before = swipeStats();
        HWND s = views.sci(0);
        RECT r; ::GetWindowRect(s, &r);
        const LPARAM at = MAKELPARAM((r.left + r.right) / 2, (r.top + r.bottom) / 2);
        ::SendMessageW(s, WM_MOUSEHWHEEL, MAKEWPARAM(0, WHEEL_DELTA), at);
        pump(50);
        check(views.currentIndex(0) == 1 && swipeStats().notches == before.notches + 1, L"SW8", L"tilt wheel right: the next tab at once (tab %d)", views.currentIndex(0));
        // two quick tilts: two tabs
        pump(150);
        ::SendMessageW(s, WM_MOUSEHWHEEL, MAKEWPARAM(0, WHEEL_DELTA), at);
        pump(150);
        ::SendMessageW(s, WM_MOUSEHWHEEL, MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), at);
        pump(50);
        check(views.currentIndex(0) == 1 && swipeStats().notches == before.notches + 3, L"SW8b", L"two quick tilts, right and left: both count (tab %d)", views.currentIndex(0));
        pump(300);
        // a long line that scrolls sideways: the swipe scrolls it
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_NEW);
        pump(150);
        s = views.sci(0);
        sci(s, SCI_SETWRAPMODE, SC_WRAP_NONE);
        std::string line(3000, 'x');
        sci(s, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>(line.c_str()));
        sci(s, SCI_GOTOPOS, 0);
        sci(s, SCI_SETXOFFSET, 0);
        settle(100);
        g_swipeIdx = views.currentIndex(0);
        g_swipeBefore = swipeStats();
        swipeTestFingers(2);
        swipeBy(s, -240);   // toward the left tab, which scrolls the text to the right
        settle(60);
        return 100;
    });
    add([] {
        HWND s = views.sci(0);
        const SwipeStats st = swipeStats();
        const intptr_t x = sci(s, SCI_GETXOFFSET);
        check(x > 0 && !slideStats(s).active && views.currentIndex(0) == g_swipeIdx && st.textScrolls == g_swipeBefore.textScrolls + 1, L"SW9",
              L"where the line scrolls sideways the swipe scrolls it (x offset %d), no tab moves", static_cast<int>(x));
        swipeTestFingers(0);
        pump(300);
        // over the tab bar it switches anyway
        swipeTestFingers(2);
        swipeOverTab(-560);
        swipeTestFingers(0);
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        check(g_untilOk && views.currentIndex(0) == g_swipeIdx - 1 && swipeStats().commits == g_swipeBefore.commits + 1, L"SW10",
              L"over the tab bar the swipe switches tabs even where the line could scroll (tab %d from %d, under the pointer: %ls;%ls)", views.currentIndex(0), g_swipeIdx, g_underTab.c_str(), swipeStats().trace.c_str());
        // the new tab goes again
        views.activate(0, g_swipeIdx);
        pump(100);
        HWND s = views.sci(0);
        sci(s, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>(""));
        sci(s, SCI_EMPTYUNDOBUFFER);
        sci(s, SCI_SETSAVEPOINT);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        // off: a swipe does what Notepad++ does without KEX
        setModuleEnabled(M_SWIPE, false, false);
        views.activate(0, 0);
        pump(100);
        const SwipeStats before = swipeStats();
        swipeTestFingers(2);
        swipeBy(views.sci(0), 560);
        pump(300);
        check(views.currentIndex(0) == 0 && !slideStats(views.sci(0)).active && swipeStats().gestures == before.gestures, L"SW11",
              L"touchpad tab swipe off: swiping does not switch tabs");
        setModuleEnabled(M_SWIPE, true, false);
        swipeTestFingers(-1);
        switchTo(L"a.cpp");
        focusEditor();
        return 200;
    });
    // The same through Windows' own input: wheel messages sent as input under the pointer, the way a touchpad's
    // driver sends them (Notepad++ hands them to the window under the pointer), with no touchpad reports.
    add([] {
        views.activate(0, 0);
        focusEditor();
        pump(300);
        RECT r; ::GetWindowRect(views.sci(0), &r);
        mouseTo((r.left + r.right) / 2, (r.top + r.bottom) / 2);
        pump(100);
        g_swipeBefore = swipeStats();
        sendHWheel(40 * fingersRightSign(), 6, 10);   // fingers right, a little over a quarter of a swipe
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        check(g_untilOk && views.currentIndex(0) == 1 && st.commits == g_swipeBefore.commits + 1, L"SW12",
              L"a swipe through Windows' input switches to the next tab (tab %d;%ls)", views.currentIndex(0), st.trace.c_str());
        // two quick ones, the second while the first glides in
        g_swipeBefore = swipeStats();
        sendHWheel(40 * fingersRightSign(), 4, 8);
        pump(200);
        sendHWheel(40 * fingersRightSign(), 4, 8);
        return until([] { return !swipeStats().active && !slideStats(views.sci(0)).active; }, 2000);
    });
    add([] {
        const SwipeStats st = swipeStats();
        check(g_untilOk && views.currentIndex(0) == 3 && st.commits == g_swipeBefore.commits + 2, L"SW12b",
              L"two quick swipes through Windows' input: two tabs on (tab %d;%ls)", views.currentIndex(0), st.trace.c_str());
        switchTo(L"a.cpp");
        focusEditor();
        return 200;
    });
}

void addRegressionSteps(const StepAdder& add)
{
    add([] {
        std::string text;
        for (int i = 0; i < 60; ++i) { char b[48]; snprintf(b, sizeof(b), "line %02d of the regression test\r\n", i); text += b; }
        writeFile(path(L"rg.txt"), text);
        open(L"rg.txt");
        focusEditor();
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", 0);
        modules[M_MOTION]->loadOptions();
        settle(200);
        return 100;
    });
    auto moveWrapped = [add](int line, const wchar_t* id, const wchar_t* what) {
        add([line, id, what] {
            HWND s = curSci();
            focusEditor();
            sci(s, SCI_SETWRAPMODE, SC_WRAP_WORD);
            if (line == 10)
            {
                std::string longLine;
                for (int i = 0; i < 40; ++i) longLine += "wrapped words ";
                sci(s, SCI_SETTARGETRANGE, posOf(s, 11, 0), sci(s, SCI_GETLINEENDPOSITION, 11));
                sci(s, SCI_REPLACETARGET, longLine.size(), reinterpret_cast<LPARAM>(longLine.c_str()));
            }
            sci(s, SCI_SETFIRSTVISIBLELINE, 0);
            settle(200);
            const int rows = static_cast<int>(std::max(sci(s, SCI_WRAPCOUNT, 10), sci(s, SCI_WRAPCOUNT, 11)));
            sci(s, SCI_SETEMPTYSELECTION, posOf(s, 10, 2));
            g_motionBefore = motionStats(s);
            slideTestFreeze(0.3);
            tokCommand(IDM_EDIT_LINE_DOWN);
            pump(200);
            const MotionStats m = motionStats(s);
            check(rows > 1 && m.started[5] == g_motionBefore.started[5] + 1 && m.frames > g_motionBefore.frames, id,
                  L"word wrap on: %ls slides (the long line takes %d rows; started %d, frames +%d, refused +%d, skipped +%d)", what, rows,
                  m.started[5] - g_motionBefore.started[5], m.frames - g_motionBefore.frames, m.refused - g_motionBefore.refused,
                  m.skipped - g_motionBefore.skipped);
            wchar_t n[64]; swprintf(n, 64, L"move-wrapped-%ls", id);
            return shot(n);
        });
        add([] {
            HWND s = curSci();
            slideTestFreeze(-1);
            waitFor([s] { return !motionStats(s).active; }, 2000);
            return 100;
        });
    };
    moveWrapped(10, L"RG1", L"a line moving down past a wrapped line");
    moveWrapped(11, L"RG2", L"the wrapped line itself moving down");
    add([] {
        HWND s = curSci();
        tokCommand(IDM_EDIT_UNDO);
        tokCommand(IDM_EDIT_UNDO);
        tokCommand(IDM_EDIT_UNDO);
        sci(s, SCI_SETWRAPMODE, SC_WRAP_NONE);
        settle(200);
        // the last line in sight moving down: the view scrolls by a line to keep it in sight, and it still slides
        const int rows = static_cast<int>(sci(s, SCI_LINESONSCREEN));
        const int last = std::min(55, std::max(30, rows + 5));
        sci(s, SCI_SETEMPTYSELECTION, posOf(s, last, 2));
        sci(s, SCI_SETFIRSTVISIBLELINE, last - rows + 1);
        settle(200);
        const int top = static_cast<int>(sci(s, SCI_GETFIRSTVISIBLELINE));
        g_motionBefore = motionStats(s);
        slideTestFreeze(0.3);
        tokCommand(IDM_EDIT_LINE_DOWN);
        pump(200);
        const MotionStats m = motionStats(s);
        const int scrolled = static_cast<int>(sci(s, SCI_GETFIRSTVISIBLELINE)) - top;
        check(scrolled > 0 && m.started[5] == g_motionBefore.started[5] + 1 && m.frames > g_motionBefore.frames, L"RG2b",
              L"the bottom line in sight moving down: the view scrolls by %d line(s) and the line slides (started %d, refused +%d)",
              scrolled, m.started[5] - g_motionBefore.started[5], m.refused - g_motionBefore.refused);
        return shot(L"move-line-at-edge");
    });
    add([] {
        HWND s = curSci();
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        tokCommand(IDM_EDIT_UNDO);
        settle(200);
        openOverflowTabs();
        settle(300);
        return 100;
    });
    auto tabStep = [add](const wchar_t* id, const wchar_t* what, const wchar_t* pics, const std::function<void()>& act, bool closing) {
        add([id, what, pics, act, closing] {
            const bool arrows = tabArrowsShown(views.tabBar(views.viewOf(curSci())));
            g_motion = tabMotionStats();
            tabMotionTestFreeze(0.5);
            act();
            pump(250);
            const TabMotionStats st = tabMotionStats();
            const int played = closing ? st.folds - g_motion.folds : st.unfolds - g_motion.unfolds;
            check(arrows && played == 1 && st.overlayShown && st.foldFrames > g_motion.foldFrames, id,
                  L"tab bar with scroll arrows (%ls): %ls plays (played %d, skipped +%d, in one go +%d; %.1f of %d px)", arrows ? L"shown" : L"NOT shown",
                  what, played, st.foldSkipped - g_motion.foldSkipped, st.foldBulk - g_motion.foldBulk, st.lastWidth, st.lastDx);
            saveTabFrames(pics);
            return shot(pics);
        });
        add([] {
            tabMotionTestFreeze(-1);
            return until([] { return !tabMotionStats().overlayShown; }, 3000);
        });
    };
    tabStep(L"RG3", L"closing the last tab", L"arrows-close-last", [] { nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE); }, true);
    tabStep(L"RG4", L"opening a file (the bar scrolls to its tab)", L"arrows-open", [] {
        writeFile(path(L"a-tab-opened-with-arrows.txt"), "new\r\n");
        open(L"a-tab-opened-with-arrows.txt");
    }, false);
    add([] {
        // the bar scrolled back to its start, on its second tab (closing it brings back the first, used before it)
        const int v = views.viewOf(curSci());
        views.activate(v, 0);
        settle(300);
        views.activate(v, 1);
        settle(300);
        return 100;
    });
    tabStep(L"RG5", L"closing the second tab (a hidden tab comes in from behind the arrows)", L"arrows-close-second",
            [] { nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE); }, true);
    add([] {
        // a narrow window: a new tab has to be scrolled to
        ::GetWindowRect(npp._nppHandle, &g_rgWindow);
        ::MoveWindow(npp._nppHandle, g_rgWindow.left, g_rgWindow.top, 520, g_rgWindow.bottom - g_rgWindow.top, TRUE);
        settle(300);
        return 100;
    });
    tabStep(L"RG4b", L"opening a file in a narrow window (the bar scrolls a long way to its tab)", L"arrows-open-narrow", [] {
        writeFile(path(L"a-tab-opened-narrow.txt"), "new\r\n");
        open(L"a-tab-opened-narrow.txt");
    }, false);
    add([] {
        ::MoveWindow(npp._nppHandle, g_rgWindow.left, g_rgWindow.top, g_rgWindow.right - g_rgWindow.left, g_rgWindow.bottom - g_rgWindow.top, TRUE);
        settle(300);
        return 100;
    });
    add([] {
        // the quick note opens where it was left: same lines at the top, same caret
        pressHotkey();
        pump(300);
        HWND ed = quickNoteEditor();
        if (!ed) { check(false, L"RG6", L"the quick note opens"); return 100; }
        std::string t;
        for (int i = 0; i < 300; ++i) { char b[32]; snprintf(b, sizeof(b), "note line %03d\n", i); t += b; }
        sci(ed, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>(t.c_str()));
        const LRESULT caret = posOf(ed, 130, 3);
        sci(ed, SCI_SETSEL, caret, caret);
        sci(ed, SCI_SETFIRSTVISIBLELINE, 120);
        pump(100);
        pressHotkey();   // hides it (and saves)
        pump(400);
        const bool gone = !quickNoteWindow();
        pressHotkey();
        pump(400);
        ed = quickNoteEditor();
        const int first = ed ? static_cast<int>(sci(ed, SCI_GETFIRSTVISIBLELINE)) : -1;
        const LRESULT pos = ed ? sci(ed, SCI_GETCURRENTPOS) : -1;
        check(gone && first == 120 && pos == caret, L"RG6", L"Ctrl+Alt+M hidden and shown again: the note shows line %d at the top (was 120), caret at %d (was %d)",
              first, static_cast<int>(pos), static_cast<int>(caret));
        pressHotkey();
        pump(400);
        ::SetForegroundWindow(npp._nppHandle);
        focusEditor();
        return 100;
    });
    // The caret in an edit motion (round 11b): it goes on top of each frame and moves only by its own glide. It used to
    // be painted into the picture of the text after the edit, so it glided and moved with that text as well: an undo
    // right after a paste threw the caret far to the right before it came back.
    auto caretRides = [add](const wchar_t* id, bool paste) {
        add([id, paste] {
            open(L"rg.txt");
            HWND s = curSci();
            focusEditor();
            sci(s, SCI_SETWRAPMODE, SC_WRAP_NONE);
            sci(s, SCI_SETFIRSTVISIBLELINE, 0);
            sci(s, SCI_SETXOFFSET, 0);   // the view may be a narrow one of four: nothing here scrolls it sideways
            const int line = paste ? 3 : 5;
            sci(s, SCI_SETEMPTYSELECTION, posOf(s, line, 4));
            settle(300);
            const float toX = caretStats().mainX;   // where the caret ends up after the edit
            if (paste)
            {
                const std::string clip = "PASTED words";
                sci(s, SCI_COPYTEXT, clip.size(), reinterpret_cast<LPARAM>(clip.c_str()));
                tokCommand(IDM_EDIT_PASTE);
                settle(800);
            }
            else
            {
                sci(s, SCI_SETSEL, posOf(s, line, 4), posOf(s, line, 18));   // selected rightwards: the caret at its end
                settle(300);
            }
            const float fromX = caretStats().mainX;   // and where it is before
            // the caret glides slowly (320 ms) and doesn't blink, the motion holds near its start
            settings.setInt(modules[M_CARET]->key(), L"GlideSpeed", 25);
            modules[M_CARET]->loadOptions();
            caretTestFreeze(-1, true);
            slideTestFreeze(0.05);
            g_motionBefore = motionStats(s);
            if (paste) tokCommand(IDM_EDIT_UNDO);
            else tap(VK_DELETE);
            pump(200);
            const MotionStats m = motionStats(s);
            const int kind = paste ? 4 : 1;
            check(m.active && m.started[kind] == g_motionBefore.started[kind] + 1 && m.caretX <= fromX + 1.5f && m.caretX >= toX - 1.5f, id,
                  L"%ls: the caret shows between where it was and where it goes, never past them (x %.0f, was %.0f, goes to %.0f; text %.0f %% to go)",
                  paste ? L"undo right after a paste" : L"Delete on a selection made rightwards", m.caretX, fromX, toX, m.gap * 100.0);
            return shot(paste ? L"undo-after-paste-caret" : L"delete-selection-caret");
        });
        add([paste] {
            HWND s = curSci();
            caretTestFreeze(-1, false);
            slideTestFreeze(-1);
            settings.setInt(modules[M_CARET]->key(), L"GlideSpeed", 100);
            modules[M_CARET]->loadOptions();
            waitFor([s] { return !motionStats(s).active; }, 2000);
            if (!paste) sci(s, SCI_UNDO);   // the deleted text back (the undone paste stays undone)
            return until([s] { return !motionStats(s).active; }, 2000);
        });
    };
    caretRides(L"RG7", true);
    caretRides(L"RG7b", false);
    add([] {
        // Scintilla's own caret (the smooth caret off) is held back from the motion's picture too: at its place, on top
        open(L"rg.txt");
        HWND s = curSci();
        focusEditor();
        const bool caretWas = modules[M_CARET]->isEnabled();
        if (caretWas) setModuleEnabled(M_CARET, false, false);
        const LRESULT period = sci(s, SCI_GETCARETPERIOD);
        sci(s, SCI_SETCARETPERIOD, 0);   // never blinks off
        sci(s, SCI_SETFIRSTVISIBLELINE, 0);
        sci(s, SCI_SETXOFFSET, 0);
        const intptr_t at = posOf(s, 3, 4);
        const std::string clip = "PASTED words";
        sci(s, SCI_COPYTEXT, clip.size(), reinterpret_cast<LPARAM>(clip.c_str()));
        sci(s, SCI_SETEMPTYSELECTION, at);
        settle(300);
        tokCommand(IDM_EDIT_PASTE);
        settle(800);
        slideTestFreeze(0.05);
        g_motionBefore = motionStats(s);
        tokCommand(IDM_EDIT_UNDO);
        pump(200);
        const MotionStats m = motionStats(s);
        const float place = static_cast<float>(sci(s, SCI_POINTXFROMPOSITION, 0, at));
        check(m.active && m.started[4] == g_motionBefore.started[4] + 1 && std::abs(m.caretX - place) <= 2.0f, L"RG7c",
              L"smooth caret off, undo right after a paste: Scintilla's own caret shows at its place over the moving text (x %.0f, its place %.0f; text %.0f %% to go)",
              m.caretX, place, m.gap * 100.0);
        slideTestFreeze(-1);
        waitFor([s] { return !motionStats(s).active; }, 2000);
        sci(s, SCI_SETCARETPERIOD, static_cast<WPARAM>(period));
        if (caretWas) setModuleEnabled(M_CARET, true, false);
        settle(200);
        return 100;
    });
    addOwnSpeedSteps(add);
    addMotionCostSteps(add);
}

// What an editing motion's frames cost (the speed pass after round 11): run in the focused mode and the full suite.
void addMotionCostSteps(const StepAdder& add)
{
    add([] {
        // an editing motion's frames: the view's picture is painted for its first frame (and again only when the view
        // changes), the others are put together from it; against painting it for every frame, as before
        std::string text;
        for (int i = 1; i <= 80; ++i) text += "static int value" + std::to_string(i) + " = " + std::to_string(i * 7) + ";   // a line of the motion speed test\r\n";
        writeFile(path(L"perf-motion.cpp"), text);
        open(L"perf-motion.cpp");
        focusEditor();
        HWND s = curSci();
        sci(s, SCI_COLOURISE, 0, -1);
        settings.setInt(modules[M_MOTION]->key(), L"PasteSpeed", 25);   // a long paste: about a second of frames
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", 0);
        modules[M_MOTION]->loadOptions();
        settle(200);
        struct Cost { int frames = 0, renders = 0; double ms = 0, renderMs = 0; };
        auto paste = [s](bool everyFrame) {
            motionTestEveryFrame(everyFrame);
            const std::string clip = "pasted words, pasted words\r\nand a second line of them\r\n";
            sci(s, SCI_COPYTEXT, clip.size(), reinterpret_cast<LPARAM>(clip.c_str()));
            sci(s, SCI_SETEMPTYSELECTION, posOf(s, 10, 0));
            settle(300);
            const MotionStats a = motionStats(s);
            tokCommand(IDM_EDIT_PASTE);
            waitFor([s] { return !motionStats(s).active; }, 4000);
            const MotionStats b = motionStats(s);
            Cost c;
            c.frames = b.renders + b.reuses - a.renders - a.reuses;
            c.renders = b.renders - a.renders;
            c.renderMs = (b.renderMs - a.renderMs) / std::max(1, c.frames);
            c.ms = c.renderMs + (b.presentMs - a.presentMs) / std::max(1, c.frames);
            tokCommand(IDM_EDIT_UNDO);
            waitFor([s] { return !motionStats(s).active; }, 4000);
            settle(200);
            return c;
        };
        const Cost every = paste(true);
        const Cost once = paste(false);
        motionTestEveryFrame(false);
        tlog(L"INFO PERF editing motion, a frame: %.2f ms with the view painted once (%d of %d frames painted it, %.2f ms of that), "
             L"%.2f ms painting it for every frame (%.2f ms of that)", once.ms, once.renders, once.frames, once.renderMs, every.ms, every.renderMs);
        check(once.frames >= 10 && once.renders * 4 <= once.frames && every.renders == every.frames && every.frames >= 10, L"PERF2",
              L"an editing motion paints the view once and puts its frames together from it: %d of %d frames painted it (%.2f ms a frame), "
              L"against %d of %d (%.2f ms a frame)", once.renders, once.frames, once.ms, every.renders, every.frames, every.ms);
        settings.setInt(modules[M_MOTION]->key(), L"PasteSpeed", 100);
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", kMotionRapidMs);
        modules[M_MOTION]->loadOptions();
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        return 100;
    });
}

// The views draw with DirectWrite, as Notepad++ does on Windows (under Wine it falls back to GDI by itself):
// the editing motion and the tab slide on that path. Run alone with KexSuite_only=directwrite.
void addDirectWriteSteps(const StepAdder& add)
{
    add([] {
        std::string text;
        for (int i = 0; i < 60; ++i) { char b[48]; snprintf(b, sizeof(b), "line %02d of the DirectWrite test\r\n", i); text += b; }
        writeFile(path(L"dw.txt"), text);
        writeFile(path(L"dw2.txt"), "the other document\r\n");
        open(L"dw2.txt");
        open(L"dw.txt");
        focusEditor();
        settings.setInt(modules[M_MOTION]->key(), L"RapidMs", 0);
        modules[M_MOTION]->loadOptions();
        for (int v = 0; v < views.count(); ++v)
            if (HWND s = views.sci(v)) sci(s, SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DIRECTWRITE);
        settle(300);
        const int tech = static_cast<int>(sci(curSci(), SCI_GETTECHNOLOGY));
        check(tech == SC_TECHNOLOGY_DIRECTWRITE, L"DW0", L"the views draw with DirectWrite, as on Windows (technology %d)", tech);
        return 100;
    });
    // (Edit > Cut is not tried here: Wine's Direct2D paints nothing and asks to paint again at once, so a held cut
    // would never let go. The full run tries it with GDI.)
    auto moveLine = [add](UINT cmd, const wchar_t* id, const wchar_t* what) {
        add([cmd, id, what] {
            HWND s = curSci();
            focusEditor();
            sci(s, SCI_SETEMPTYSELECTION, posOf(s, 10, 2));
            g_motionBefore = motionStats(s);
            slideTestFreeze(0.3);
            tokCommand(cmd);
            pump(200);
            const MotionStats m = motionStats(s);
            KexSlideInfo si{};
            sci(s, SCI_KEX_GETSLIDEINFO, 0, reinterpret_cast<LPARAM>(&si));
            check(m.started[5] == g_motionBefore.started[5] + 1 && m.frames > g_motionBefore.frames, id,
                  L"DirectWrite: %ls slides (started %d, frames +%d, refused +%d, skipped +%d, ended +%d, gap %.2f; slide stop reason %d)",
                  what, m.started[5] - g_motionBefore.started[5], m.frames - g_motionBefore.frames, m.refused - g_motionBefore.refused,
                  m.skipped - g_motionBefore.skipped, m.ended - g_motionBefore.ended, m.gap, si.stopReason);
            slideTestFreeze(-1);
            waitFor([s] { return !motionStats(s).active; }, 2000);
            return 100;
        });
    };
    moveLine(IDM_EDIT_LINE_DOWN, L"DW1", L"Ctrl+Shift+Down");
    moveLine(IDM_EDIT_LINE_UP, L"DW2", L"Ctrl+Shift+Up");
    add([] {
        HWND s = curSci();
        KexSlideInfo b{};
        sci(s, SCI_KEX_GETSLIDEINFO, 0, reinterpret_cast<LPARAM>(&b));
        slideTestFreeze(0.5);
        tokCommand(IDM_VIEW_TAB_PREV);
        pump(200);
        KexSlideInfo a{};
        sci(s, SCI_KEX_GETSLIDEINFO, 0, reinterpret_cast<LPARAM>(&a));
        check(a.slides == b.slides + 1 && a.frames > b.frames, L"DW4", L"DirectWrite: switching tabs slides (slides +%d, frames +%d, stop reason %d)",
              a.slides - b.slides, a.frames - b.frames, a.stopReason);
        slideTestFreeze(-1);
        pump(400);
        tokCommand(IDM_VIEW_TAB_NEXT);
        pump(400);
        return 100;
    });
}

// ---- GIF recording: KexSuite_demo ---------------------------------------------------------------
// -pluginMessage="KexSuite_selftest=1;KexSuite_demo=all;KexSuite_testdir=DIR" plays short scenes of the
// features at a person's pace and records each one from the screen into DIR\<scene>.kexrec, for the
// README's GIFs (suite/test/kexrec2gif.py makes the GIF). KexSuite_demo can also name scenes: "motion,tabs".
// The pointer is drawn into the frames where a scene puts it, so the real mouse never moves, and the edits
// are made with Notepad++'s own commands, so nothing depends on keyboard focus.

std::atomic<int> g_ptrX{ -100000 }, g_ptrY{ -100000 }, g_ptrShape{ 0 };   // the drawn pointer (screen px): 0 arrow, 1 I-beam

// The screen inside a rectangle, about 50 times a second. A frame is written only when something changed,
// as the rectangle that changed XORed with what was there before, so a zip of the file is small.
// File: "KEXREC1\n", int32 width, height; then per frame uint32 ms, int32 x, y, w, h and w*h uint32 pixels
// (0x00RRGGBB, XOR with the frame before); the last record has w = h = 0 and the time the recording ended.
class ScreenRecorder {
public:
    bool start(const std::wstring& file, const RECT& rc)
    {
        _rc = rc; _w = rc.right - rc.left; _h = rc.bottom - rc.top;
        if (_w <= 0 || _h <= 0 || _thread) return false;
        _f = _wfopen(file.c_str(), L"wb");
        if (!_f) return false;
        setvbuf(_f, nullptr, _IOFBF, 1 << 22);
        fwrite("KEXREC1\n", 1, 8, _f);
        const int32_t size[2] = { _w, _h };
        fwrite(size, sizeof(int32_t), 2, _f);
        _prev.assign(static_cast<size_t>(_w) * _h, 0xFF000000u);   // differs from every first-frame pixel
        _stop = false; _frames = 0; _grabMs = 0;
        _thread = ::CreateThread(nullptr, 0, run, this, 0, nullptr);
        if (!_thread) { fclose(_f); _f = nullptr; }
        return _thread != nullptr;
    }
    int stop()
    {
        if (!_thread) return 0;
        _stop = true;
        ::WaitForSingleObject(_thread, 10000);
        ::CloseHandle(_thread); _thread = nullptr;
        fclose(_f); _f = nullptr;
        return _frames;
    }
    double grabMs() const { return _grabMs; }

private:
    static DWORD WINAPI run(void* p) { static_cast<ScreenRecorder*>(p)->loop(); return 0; }

    void writeFrame(uint32_t ms, int x, int y, int w, int h, const uint32_t* px)
    {
        const int32_t head[4] = { x, y, w, h };
        fwrite(&ms, sizeof(ms), 1, _f);
        fwrite(head, sizeof(int32_t), 4, _f);
        _row.resize(static_cast<size_t>(w));
        for (int r = y; r < y + h; ++r)
        {
            const size_t at = static_cast<size_t>(r) * _w + x;
            for (int c = 0; c < w; ++c) { _row[c] = px[at + c] ^ _prev[at + c]; _prev[at + c] = px[at + c]; }
            fwrite(_row.data(), sizeof(uint32_t), _row.size(), _f);
        }
    }

    void loop()
    {
        using Period = UINT(WINAPI*)(UINT);
        HMODULE winmm = ::LoadLibraryW(L"winmm.dll");
        auto beginPeriod = winmm ? reinterpret_cast<Period>(reinterpret_cast<void*>(::GetProcAddress(winmm, "timeBeginPeriod"))) : nullptr;
        auto endPeriod = winmm ? reinterpret_cast<Period>(reinterpret_cast<void*>(::GetProcAddress(winmm, "timeEndPeriod"))) : nullptr;
        if (beginPeriod) beginPeriod(1);   // Sleep() to the millisecond
        HDC screen = ::GetDC(nullptr), mem = ::CreateCompatibleDC(screen);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = _w; bi.bmiHeader.biHeight = -_h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = ::CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = ::SelectObject(mem, dib);
        HCURSOR cursor[2] = { ::LoadCursorW(nullptr, IDC_ARROW), ::LoadCursorW(nullptr, IDC_IBEAM) };
        POINT hot[2] = {};
        for (int i = 0; i < 2; ++i)
        {
            ICONINFO ii{};
            if (!::GetIconInfo(cursor[i], &ii)) continue;
            hot[i] = POINT{ static_cast<LONG>(ii.xHotspot), static_cast<LONG>(ii.yHotspot) };
            if (ii.hbmMask) ::DeleteObject(ii.hbmMask);
            if (ii.hbmColor) ::DeleteObject(ii.hbmColor);
        }
        uint32_t* px = static_cast<uint32_t*>(bits);
        const double t0 = nowMs();
        double next = t0, grabTotal = 0;
        int grabs = 0;
        while (!_stop && px)
        {
            const double g0 = nowMs();
            ::BitBlt(mem, 0, 0, _w, _h, screen, _rc.left, _rc.top, SRCCOPY | CAPTUREBLT);
            const int k = g_ptrShape == 1 ? 1 : 0, x = g_ptrX, y = g_ptrY;
            if (x > -100000) ::DrawIconEx(mem, x - _rc.left - hot[k].x, y - _rc.top - hot[k].y, cursor[k], 0, 0, 0, nullptr, DI_NORMAL);
            ::GdiFlush();
            const size_t n = static_cast<size_t>(_w) * _h;
            for (size_t i = 0; i < n; ++i) px[i] &= 0x00FFFFFFu;
            grabTotal += nowMs() - g0; ++grabs;
            int top = -1, bottom = -1, left = _w, right = -1;
            for (int r = 0; r < _h; ++r)
            {
                const uint32_t* a = px + static_cast<size_t>(r) * _w;
                const uint32_t* b = _prev.data() + static_cast<size_t>(r) * _w;
                if (!memcmp(a, b, sizeof(uint32_t) * _w)) continue;
                if (top < 0) top = r;
                bottom = r;
                int c0 = 0, c1 = _w - 1;
                while (c0 < left && a[c0] == b[c0]) ++c0;
                while (c1 > right && a[c1] == b[c1]) --c1;
                left = std::min(left, c0); right = std::max(right, c1);
            }
            if (top >= 0)
            {
                writeFrame(static_cast<uint32_t>(g0 - t0), left, top, right - left + 1, bottom - top + 1, px);
                ++_frames;
            }
            next += 20;
            const double now = nowMs();
            if (next > now) ::Sleep(static_cast<DWORD>(next - now));
            else next = now;
        }
        const uint32_t end = static_cast<uint32_t>(nowMs() - t0);
        const int32_t none[4] = {};
        fwrite(&end, sizeof(end), 1, _f);
        fwrite(none, sizeof(int32_t), 4, _f);
        _grabMs = grabs ? grabTotal / grabs : 0;
        ::SelectObject(mem, old); ::DeleteObject(dib); ::DeleteDC(mem); ::ReleaseDC(nullptr, screen);
        if (endPeriod) endPeriod(1);
    }

    RECT _rc{};
    int _w = 0, _h = 0;
    FILE* _f = nullptr;
    HANDLE _thread = nullptr;
    std::atomic<bool> _stop{ false };
    std::vector<uint32_t> _prev, _row;
    int _frames = 0;
    double _grabMs = 0;
};
ScreenRecorder g_rec;
std::wstring g_demoScenes;   // KexSuite_demo's value
std::wstring g_demoFiles;    // where the scenes' documents are
double g_dpiScale = 1.0;

bool demoWanted(const wchar_t* scene)
{
    if (g_demoScenes == L"all") return true;
    const std::wstring list = L"," + g_demoScenes + L",";
    return list.find(std::wstring(L",") + scene + L",") != std::wstring::npos;
}
int px(int v) { return static_cast<int>(std::lround(v * g_dpiScale)); }

// a window's rectangle as it shows (Windows 10 adds invisible borders around it for resizing)
RECT shownRect(HWND w)
{
    RECT r{};
    ::GetWindowRect(w, &r);
    using GetAttr = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
    static GetAttr get = [] {
        HMODULE m = ::LoadLibraryW(L"dwmapi.dll");
        return m ? reinterpret_cast<GetAttr>(reinterpret_cast<void*>(::GetProcAddress(m, "DwmGetWindowAttribute"))) : nullptr;
    }();
    RECT f{};
    if (get && SUCCEEDED(get(w, 9 /* DWMWA_EXTENDED_FRAME_BOUNDS */, &f, sizeof(f))) && f.right > f.left) r = f;
    return r;
}
// in front and drawn as the active window (a window started from a script can't always take the foreground)
bool takeFront(HWND w)
{
    const DWORD fg = ::GetWindowThreadProcessId(::GetForegroundWindow(), nullptr), me = ::GetCurrentThreadId();
    if (fg && fg != me) ::AttachThreadInput(me, fg, TRUE);
    ::SetForegroundWindow(w);
    ::BringWindowToTop(w);
    if (fg && fg != me) ::AttachThreadInput(me, fg, FALSE);
    ::SendMessageW(w, WM_NCACTIVATE, TRUE, 0);   // a white title, also when Windows kept another window in front
    return ::GetForegroundWindow() == w;
}
void recordStart(const wchar_t* scene, HWND target)
{
    const bool front = takeFront(target);
    wchar_t other[64] = L"";
    if (!front) ::GetClassNameW(::GetForegroundWindow(), other, 64);
    for (int v = 0; v < views.count(); ++v) if (HWND s = views.sci(v)) ::UpdateWindow(s);
    pump(150);
    const RECT r = shownRect(target);
    const bool ok = g_rec.start(path((std::wstring(scene) + L".kexrec").c_str()), r);
    tlog(L"DEMO %ls: recording %ls, %ls%ls%ls", scene, rectStr(r).c_str(), front ? L"in front" : L"in front of it: ", other,
         ok ? L"" : L", FAILED to start");
}
void recordStop(const wchar_t* scene)
{
    const int frames = g_rec.stop();
    tlog(L"DEMO %ls: %d frames, %.1f ms a grab", scene, frames, g_rec.grabMs());
}

// the drawn pointer: an I-beam over a view's text, an arrow elsewhere
int shapeAt(POINT p)
{
    for (int v = 0; v < views.count(); ++v)
    {
        HWND s = views.sci(v);
        if (!s || !::IsWindowVisible(s)) continue;
        RECT r = clientOnScreen(s);
        int margins = 0;
        for (int m = 0; m < 5; ++m) margins += static_cast<int>(sci(s, SCI_GETMARGINWIDTHN, m));
        r.left += margins;
        r.right -= ::GetSystemMetrics(SM_CXVSCROLL);
        if (::PtInRect(&r, p)) return 1;
    }
    return 0;
}
void pointerAt(POINT p) { g_ptrShape = shapeAt(p); g_ptrX = p.x; g_ptrY = p.y; }
// glides there as a hand moves a mouse: slow, fast, slow
void pointerTo(POINT p, int ms = 450)
{
    const POINT a{ g_ptrX, g_ptrY };
    if (a.x <= -100000 || ms <= 0) { pointerAt(p); return; }
    const double t0 = nowMs();
    for (;;)
    {
        const double u = std::min(1.0, (nowMs() - t0) / ms);
        const double e = u < 0.5 ? 4 * u * u * u : 1 - std::pow(-2 * u + 2, 3) / 2;
        pointerAt(POINT{ static_cast<LONG>(std::lround(a.x + (p.x - a.x) * e)), static_cast<LONG>(std::lround(a.y + (p.y - a.y) * e)) });
        if (u >= 1) break;
        pump(8);
    }
}
// a point in a view's text: line, column (the middle of that character cell)
POINT textPoint(HWND s, int line, int col)
{
    const intptr_t pos = posOf(s, line, col);
    POINT p{ static_cast<LONG>(sci(s, SCI_POINTXFROMPOSITION, 0, pos)), static_cast<LONG>(sci(s, SCI_POINTYFROMPOSITION, 0, pos)) };
    p.y += static_cast<LONG>(sci(s, SCI_TEXTHEIGHT, line)) / 2;
    ::ClientToScreen(s, &p);
    return p;
}
RECT tabOnScreen(int v, int idx)
{
    HWND bar = views.tabBar(v);
    RECT r{};
    ::SendMessageW(bar, TCM_GETITEMRECT, static_cast<WPARAM>(idx), reinterpret_cast<LPARAM>(&r));
    ::MapWindowPoints(bar, nullptr, reinterpret_cast<POINT*>(&r), 2);
    return r;
}
int tabIndexOf(int v, const wchar_t* name)
{
    for (int i = 0; i < views.nbFiles(v); ++i)
        if (fileNameOf(bufferPath(views.bufferId(v, i))) == name) return i;
    return -1;
}
POINT tabCentre(const wchar_t* name)
{
    const RECT r = tabOnScreen(0, std::max(0, tabIndexOf(0, name)));
    return POINT{ (r.left + r.right) / 2 - px(8), (r.top + r.bottom) / 2 + px(2) };
}
POINT tabCloseButton(const wchar_t* name)
{
    const RECT r = tabOnScreen(0, std::max(0, tabIndexOf(0, name)));
    return POINT{ r.right - px(12), (r.top + r.bottom) / 2 + px(1) };
}
// typed as a person types: a little uneven
void typeText(HWND s, const char* text, int msPerChar = 85)
{
    static unsigned seed = 7;
    for (const char* c = text; *c; ++c)
    {
        if (*c == '\n') sci(s, SCI_NEWLINE);
        else ::SendMessageW(s, WM_CHAR, static_cast<WPARAM>(static_cast<unsigned char>(*c)), 1);
        seed = seed * 1103515245u + 12345u;
        pump(msPerChar / 2 + static_cast<int>((seed >> 16) % static_cast<unsigned>(msPerChar)));
    }
}
void selectLine(HWND s, int line)
{
    sci(s, SCI_SETSEL, sci(s, SCI_POSITIONFROMLINE, line), sci(s, SCI_POSITIONFROMLINE, line + 1));
}
int lineWith(HWND s, const char* text)
{
    const intptr_t lines = sci(s, SCI_GETLINECOUNT);
    for (intptr_t l = 0; l < lines; ++l)
        if (lineText(s, l).find(text) != std::string::npos) return static_cast<int>(l);
    return 0;
}
intptr_t posIn(HWND s, int line, const char* word)
{
    const size_t at = lineText(s, line).find(word);
    return sci(s, SCI_POSITIONFROMLINE, line) + static_cast<intptr_t>(at == std::string::npos ? 0 : at);
}
void cmd(UINT id) { nppMsg(NPPM_MENUCOMMAND, 0, id); }
void caretTo(HWND s, intptr_t pos) { sci(s, SCI_SETEMPTYSELECTION, pos); }
void demoSwitch(const wchar_t* name)
{
    nppMsg(NPPM_SWITCHTOFILE, 0, reinterpret_cast<LPARAM>((g_demoFiles + L"\\" + name).c_str()));
    sci(curSci(), SCI_SETFOCUS, 1);   // the caret shows as in a focused editor, whatever window has the focus
}
const char* demoText(const wchar_t* name);
// a scene's document as it starts: its first text, unchanged, at the top, nothing moving
void resetDoc(const wchar_t* name)
{
    demoSwitch(name);
    HWND s = curSci();
    const char* text = demoText(name);
    if (docText(s) != text)
    {
        sci(s, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>(text));
        sci(s, SCI_EMPTYUNDOBUFFER);
        sci(s, SCI_SETSAVEPOINT);
    }
    sci(s, SCI_SETFIRSTVISIBLELINE, 0);
    caretTo(s, 0);
    waitFor([s] { return !motionStats(s).active && lettersStats().live == 0 && flashStats().live == 0 && !slideStats(s).active; }, 3000);
}

const char* kDemoMain =
    "#include <stdint.h>\r\n"
    "#include <stdbool.h>\r\n"
    "#include \"gpio.h\"\r\n"
    "\r\n"
    "static uint32_t ticks;\r\n"
    "static bool led_on;\r\n"
    "\r\n"
    "void toggle_led(void);\r\n"
    "void read_button(void);\r\n"
    "void delay_ms(uint32_t ms);\r\n"
    "\r\n"
    "int main(void) {\r\n"
    "    gpio_init();\r\n"
    "\r\n"
    "    while (true) {\r\n"
    "        read_button();\r\n"
    "        delay_ms(250);\r\n"
    "        toggle_led();\r\n"
    "        ticks++;\r\n"
    "    }\r\n"
    "}\r\n"
    "\r\n"
    "void toggle_led(void) {\r\n"
    "    led_on = !led_on;\r\n"
    "    gpio_write(LED_PIN, led_on);\r\n"
    "}\r\n"
    "\r\n"
    "void read_button(void) {\r\n"
    "    if (gpio_read(BUTTON_PIN)) {\r\n"
    "        led_on = false;\r\n"
    "        ticks = 0;\r\n"
    "    }\r\n"
    "}\r\n";
const char* kDemoGpio =
    "#pragma once\r\n"
    "\r\n"
    "#define LED_PIN     5\r\n"
    "#define BUTTON_PIN  4\r\n"
    "\r\n"
    "void gpio_init(void);\r\n"
    "bool gpio_read(int pin);\r\n"
    "void gpio_write(int pin, bool on);\r\n";
const char* kDemoNotes =
    "Lab 6 notes\r\n"
    "\r\n"
    "- LED blinks every 250 ms\r\n"
    "- button resets the counter\r\n"
    "- ask about the timer interrupt\r\n";
const char* kDemoTodo =
    "# To do\r\n"
    "\r\n"
    "1. Debounce the button\r\n"
    "2. Measure the current draw\r\n"
    "3. Write the report\r\n";

const char* demoText(const wchar_t* name)
{
    const std::wstring n = name;
    return n == L"main.c" ? kDemoMain : n == L"gpio.h" ? kDemoGpio : n == L"notes.txt" ? kDemoNotes : kDemoTodo;
}

// ---- the same file in several windows (DocSync.cpp). Run alone with KexSuite_only=docsync. ----------------
// A second notepad++.exe on another (fake) desktop opens the same file; what one window does, the other must have.
const wchar_t kDeskC[] = L"00000000-0000-0000-0000-0000000000c3";
const UINT kCheckDocStatus = WM_USER + 106;   // NPPM_INTERNAL_CHECKDOCSTATUS: Notepad++ looks for files changed on disk
intptr_t g_syncBuf = 0;
DocSyncStats g_syncBefore;
std::string g_syncWant;

// the text of one of this window's buffers, shown or not
std::string bufferText(intptr_t buf)
{
    static HWND h = ::CreateWindowExW(0, L"Scintilla", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hInst, nullptr);
    const sptr_t doc = static_cast<sptr_t>(nppMsg(NPPM_KEX_GETBUFFERDOC, static_cast<WPARAM>(buf), 0));
    std::string t;
    if (!h || !doc) return t;
    ::SendMessageW(h, SCI_SETDOCPOINTER, 0, doc);
    const size_t n = static_cast<size_t>(::SendMessageW(h, SCI_GETLENGTH, 0, 0));
    const char* p = reinterpret_cast<const char*>(::SendMessageW(h, SCI_GETCHARACTERPOINTER, 0, 0));
    if (p) t.assign(p, n);
    ::SendMessageW(h, SCI_SETDOCPOINTER, 0, 0);
    return t;
}
// Notepad++'s own unsaved flag of a buffer (its tab, its backup), in this or another window
bool bufferDirty(HWND nppWnd, intptr_t buf) { return (::SendMessageW(nppWnd, NPPM_KEX_SYNCEDBUFFER, static_cast<WPARAM>(buf), 0) & 2) != 0; }

// the second window's view with `name` active in it (nullptr when it has no such tab)
HWND secondShow(const wchar_t* name)
{
    HWND w = g_secondWnd;
    for (int v = 0; w && v < 4; ++v)
        for (int i = 0, n = static_cast<int>(::SendMessageW(w, NPPM_KEX_GETNBVIEWFILES, v, 0)); i < n; ++i)
            if (::SendMessageW(w, NPPM_KEX_ACTIVATEDOC, v, i) && windowTitle(w).find(name) != std::wstring::npos)
                return reinterpret_cast<HWND>(::SendMessageW(w, NPPM_KEX_GETVIEWSCINTILLA, v, 0));
    return nullptr;
}
std::string secondText(HWND s)
{
    if (!s) return "<none>";
    const int n = static_cast<int>(::SendMessageW(s, WM_GETTEXTLENGTH, 0, 0));
    std::wstring w(static_cast<size_t>(n) + 1, L'\0');
    ::SendMessageW(s, WM_GETTEXT, static_cast<WPARAM>(n + 1), reinterpret_cast<LPARAM>(&w[0]));
    w.resize(wcslen(w.c_str()));
    std::string a;
    for (wchar_t c : w) a += static_cast<char>(c);
    return a;
}
void typeChars(HWND s, const char* text) { for (const char* c = text; *c; ++c) ::SendMessageW(s, WM_CHAR, static_cast<WPARAM>(*c), 1); }
// the first occurrence of `part` in `text` as a Scintilla position
intptr_t posIn(const std::string& text, const char* part) { const size_t p = text.find(part); return p == std::string::npos ? -1 : static_cast<intptr_t>(p); }
std::wstring wideOf(const std::string& a) { std::wstring w; for (char c : a) w += c == '\r' ? L'|' : c == '\n' ? L' ' : static_cast<wchar_t>(static_cast<unsigned char>(c)); return w; }
HWND mainSyncView() { switchTo(L"s1.txt"); return curSci(); }
// a dialog of this process showing (Notepad++'s "reload?" question); closed with No when there is one
bool closeStrayDialog()
{
    struct Ctx { HWND found = nullptr; } c;
    ::EnumThreadWindows(::GetCurrentThreadId(), [](HWND h, LPARAM l) -> BOOL {
        wchar_t cls[16] = {};
        if (::IsWindowVisible(h) && ::GetClassNameW(h, cls, 15) && !wcscmp(cls, L"#32770") && h != settingsDialog())
            reinterpret_cast<Ctx*>(l)->found = h;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&c));
    if (c.found) ::PostMessageW(c.found, WM_COMMAND, IDNO, 0);
    return c.found != nullptr;
}

void addDocSyncSteps(const StepAdder& add)
{
    add([] {
        writeFile(path(L"s1.txt"), "line one\r\nline two\r\nline three\r\nline four\r\n");
        open(L"s1.txt");
        g_syncBuf = static_cast<intptr_t>(nppMsg(NPPM_GETCURRENTBUFFERID));
        check(modules[M_DOCSYNC]->isEnabled() && docSyncStats().files >= 1, L"Y1",
              L"\"A file open in several windows is the same everywhere\" is on and keeps %d open file(s) in step", docSyncStats().files);
        removeDeskSession(kDeskC);
        launchSecond(L"1", path(L"s1.txt"), kDeskC);
        return until([] { return deskCopyReady(L"s1.txt", 1); }, 30000);
    });
    add([] {
        // typed in the other window: here at once, and unsaved here too
        HWND s = secondShow(L"s1.txt");
        if (s) { ::SendMessageW(s, SCI_GOTOPOS, static_cast<WPARAM>(posIn(secondText(s), "line four") + 9), 0); typeChars(s, " from B"); }
        g_syncWant = "line one\r\nline two\r\nline three\r\nline four from B\r\n";
        return until([] { return bufferText(g_syncBuf) == g_syncWant; }, 6000);
    });
    add([] {
        const bool got = g_untilOk;
        check(got && bufferDirty(npp._nppHandle, g_syncBuf), L"Y2",
              L"typed in the window on another desktop: the same file here has it within moments, and is unsaved here too (\"%ls\")",
              wideOf(bufferText(g_syncBuf)).c_str());
        // typed here: there at once
        HWND v = mainSyncView();
        sci(v, SCI_GOTOPOS, 0);
        typeChars(v, "A: ");
        g_syncWant = "A: line one\r\nline two\r\nline three\r\nline four from B\r\n";
        return until([] { return secondText(secondShow(L"s1.txt")) == g_syncWant; }, 6000);
    });
    add([] {
        check(g_untilOk, L"Y3", L"typed here: the other window has it too (\"%ls\")", wideOf(secondText(secondShow(L"s1.txt"))).c_str());
        // saved there: saved here, without a question, and the file has the text
        g_syncBefore = docSyncStats();
        ::SendMessageW(g_secondWnd, NPPM_SAVECURRENTFILE, 0, 0);
        return until([] { return !bufferDirty(npp._nppHandle, g_syncBuf) && !sci(mainSyncView(), SCI_GETMODIFY); }, 6000);
    });
    add([] {
        const bool clean = g_untilOk;
        ::PostMessageW(npp._nppHandle, kCheckDocStatus, 0, 0);   // as when the window is activated
        pump(800);
        const bool asked = closeStrayDialog();
        pump(200);
        check(clean && !asked && readAll(path(L"s1.txt")) == g_syncWant && bufferText(g_syncBuf) == g_syncWant, L"Y4",
              L"saved in the other window: saved here too (%d), no \"reload?\" question (%d), the file and both windows have the same text",
              clean ? 1 : 0, asked ? 1 : 0);
        // the same while this window was too busy to hear of it: Notepad++ finds the file changed, and the core asks first
        docSyncTestPause(true);
        HWND s = secondShow(L"s1.txt");
        ::SendMessageW(s, SCI_GOTOPOS, static_cast<WPARAM>(posIn(secondText(s), "line three") + 10), 0);
        typeChars(s, " again");
        ::SendMessageW(g_secondWnd, NPPM_SAVECURRENTFILE, 0, 0);
        g_syncWant = "A: line one\r\nline two\r\nline three again\r\nline four from B\r\n";
        return until([] { return readAll(path(L"s1.txt")) == g_syncWant; }, 6000);
    });
    add([] {
        const bool saved = g_untilOk;
        g_syncBefore = docSyncStats();
        docSyncTestPause(false);
        ::PostMessageW(npp._nppHandle, kCheckDocStatus, 0, 0);   // before the sync's timer: Notepad++ checks the file first
        pump(800);
        const bool asked = closeStrayDialog();
        pump(300);
        const DocSyncStats st = docSyncStats();
        check(saved && !asked && bufferText(g_syncBuf) == g_syncWant && !bufferDirty(npp._nppHandle, g_syncBuf), L"Y5",
              L"saved by the other window while this one wasn't syncing: no \"reload?\" question (%d), the new text is here and saved (core hook used %d time(s))",
              asked ? 1 : 0, st.reloadsSaved - g_syncBefore.reloadsSaved);
        // this window asleep (hung, or the PC slept) while both edit different lines: both edits stay
        docSyncTestPause(true);
        HWND v = mainSyncView();
        sci(v, SCI_GOTOPOS, static_cast<WPARAM>(posIn(bufferText(g_syncBuf), "line two")));
        typeChars(v, "M: ");
        HWND s = secondShow(L"s1.txt");
        ::SendMessageW(s, SCI_GOTOPOS, static_cast<WPARAM>(posIn(secondText(s), "line four from B") + 16), 0);
        typeChars(s, " and more");
        return 700;
    });
    add([] {
        docSyncTestPause(false);
        g_syncWant = "A: line one\r\nM: line two\r\nline three again\r\nline four from B and more\r\n";
        return until([] { return bufferText(g_syncBuf) == g_syncWant && secondText(secondShow(L"s1.txt")) == g_syncWant; }, 8000);
    });
    add([] {
        check(g_untilOk, L"Y6", L"edits made in both windows while one was asleep: merged, both kept, in both windows (\"%ls\" / \"%ls\")",
              wideOf(bufferText(g_syncBuf)).c_str(), wideOf(secondText(secondShow(L"s1.txt"))).c_str());
        // the same word changed differently in both: neither is lost
        g_syncBefore = docSyncStats();
        docSyncTestPause(true);
        HWND v = mainSyncView();
        const intptr_t a = posIn(bufferText(g_syncBuf), "one");
        sci(v, SCI_SETSEL, static_cast<WPARAM>(a), a + 3);
        typeChars(v, "MAIN");
        HWND s = secondShow(L"s1.txt");
        const intptr_t b = posIn(secondText(s), "one");
        ::SendMessageW(s, SCI_SETSEL, static_cast<WPARAM>(b), b + 3);
        typeChars(s, "SECOND");
        return 700;
    });
    add([] {
        docSyncTestPause(false);
        g_syncWant = "A: line SECOND\r\nA: line MAIN\r\nM: line two\r\nline three again\r\nline four from B and more\r\n";
        return until([] { return bufferText(g_syncBuf) == g_syncWant && secondText(secondShow(L"s1.txt")) == g_syncWant; }, 8000);
    });
    add([] {
        const DocSyncStats st = docSyncStats();
        check(g_untilOk && st.conflicts > g_syncBefore.conflicts, L"Y7",
              L"the same word changed in both windows at once: both lines kept (the other window's first), the same in both (\"%ls\"), told so (%d)",
              wideOf(bufferText(g_syncBuf)).c_str(), st.conflicts - g_syncBefore.conflicts);
        // token styles: coloured and bold here, there too
        HWND v = mainSyncView();
        const intptr_t a = posIn(bufferText(g_syncBuf), "three");
        sci(v, SCI_SETSEL, static_cast<WPARAM>(a), a + 5);
        tokCommand(IDM_SEARCH_MARKALLEXT1);
        tokCommand(static_cast<UINT>(tokenCommandId(0)));   // Bold
        sci(v, SCI_GOTOPOS, 0);
        return until([] {
            HWND s = secondShow(L"s1.txt");
            return s && ::SendMessageW(s, SCI_INDICATORVALUEAT, 25, posIn(secondText(s), "three")) == kTokValue;
        }, 6000);
    });
    add([] {
        HWND s = secondShow(L"s1.txt");
        const intptr_t a = posIn(secondText(s), "three");
        if (s) ::SendMessageW(s, SCI_COLOURISE, 0, -1);
        pump(300);
        const LRESULT weight = s ? ::SendMessageW(s, SCI_STYLEGETWEIGHT, ::SendMessageW(s, SCI_GETSTYLEAT, a + 1, 0) & 0xFF, 0) : 0;
        check(g_untilOk && weight >= SC_WEIGHT_BOLD, L"Y8", L"\"three\" coloured and bold here: coloured (%d) and bold (weight %d) in the other window too",
              g_untilOk ? 1 : 0, static_cast<int>(weight));
        // and the other way: italic and the 2nd colour there, here too
        const intptr_t b = posIn(secondText(s), "two");
        ::SendMessageW(s, SCI_SETSEL, static_cast<WPARAM>(b), b + 3);
        ::SendMessageW(g_secondWnd, WM_COMMAND, IDM_SEARCH_MARKALLEXT2, 0);
        ::SendMessageW(g_secondWnd, WM_COMMAND, static_cast<WPARAM>(tokenCommandId(1)), 0);   // Italic (the same command id there)
        return until([] { return sci(mainSyncView(), SCI_INDICATORVALUEAT, 24, posIn(bufferText(g_syncBuf), "two")) == kTokValue; }, 6000);
    });
    add([] {
        HWND v = mainSyncView();
        const intptr_t b = posIn(bufferText(g_syncBuf), "two");
        sci(v, SCI_COLOURISE, 0, -1);
        pump(300);
        const LRESULT italic = sci(v, SCI_STYLEGETITALIC, sci(v, SCI_GETSTYLEAT, b + 1) & 0xFF);
        check(g_untilOk && italic, L"Y9", L"\"two\" given the 2nd colour and italic there: here too (colour %d, italic %d)", g_untilOk ? 1 : 0, static_cast<int>(italic));
        // the other window ends (crashes); this one has unsaved edits; a new window with the file gets them, not the file's older text
        closeSecond(true);
        pump(200);
        const int writesBefore = docSyncStats().writes;
        sci(v, SCI_DOCUMENTEND);
        typeChars(v, "unsaved here");
        pump(400);
        typeChars(v, "!");
        pump(1300);   // past the next poll
        check(docSyncStats().writes == writesBefore, L"Y9b",
              L"the file open in this window only: typing writes nothing to share (%d write(s)); it goes out when another window opens the file",
              docSyncStats().writes - writesBefore);
        g_syncWant = bufferText(g_syncBuf);
        removeDeskSession(kDeskC);
        launchSecond(L"1", path(L"s1.txt"), kDeskC);
        return until([] { return deskCopyReady(L"s1.txt", 1) && secondText(secondShow(L"s1.txt")) == g_syncWant; }, 30000);
    });
    add([] {
        HWND s = secondShow(L"s1.txt");
        const intptr_t a = posIn(secondText(s), "three");
        const bool coloured = s && ::SendMessageW(s, SCI_INDICATORVALUEAT, 25, a) == kTokValue;
        check(g_untilOk && coloured, L"Y10", L"a window opened later takes this window's unsaved text (not the older file) and its token styles (\"%ls\")",
              wideOf(secondText(s)).c_str());
        // closed there without saving (its "Save?" answered No): the text stays here, still unsaved
        ::PostMessageW(g_secondWnd, NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        HWND ask = nullptr;
        waitFor([&ask] {
            ask = nullptr;
            HWND h = nullptr;
            while ((h = ::FindWindowExW(nullptr, h, L"#32770", nullptr)) != nullptr)
            {
                DWORD pid = 0;
                ::GetWindowThreadProcessId(h, &pid);
                if (pid == g_second.dwProcessId && ::IsWindowVisible(h)) ask = h;
            }
            return ask != nullptr;
        }, 5000);
        if (ask) ::PostMessageW(ask, WM_COMMAND, IDNO, 0);
        pump(800);
        check(ask && bufferText(g_syncBuf) == g_syncWant && bufferDirty(npp._nppHandle, g_syncBuf), L"Y11",
              L"the file closed unsaved in the other window (asked: %d): this window keeps its text, unsaved", ask ? 1 : 0);
        closeSecond(true);
        pump(300);
        removeDeskSession(kDeskC);
        ::DeleteFileW((settings.dir() + L"\\kex-desktop-" + kDeskC + L".log").c_str());
        // tidy up: the file goes without a question
        HWND v = mainSyncView();
        sci(v, SCI_SETSAVEPOINT);
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_CLOSE);
        pump(200);
        return 100;
    });
}

void addDemoSteps(const StepAdder& add)
{
    // ---- setup: a window the size of the old GIFs, the scenes' documents ---------------------------------
    add([] {
        g_demoFiles = g_dir + L"\\lab6";
        ::CreateDirectoryW(g_demoFiles.c_str(), nullptr);
        writeFile(g_demoFiles + L"\\main.c", kDemoMain);
        writeFile(g_demoFiles + L"\\gpio.h", kDemoGpio);
        writeFile(g_demoFiles + L"\\notes.txt", kDemoNotes);
        writeFile(g_demoFiles + L"\\todo.md", kDemoTodo);
        using GetDpi = UINT(WINAPI*)(HWND);
        auto getDpi = reinterpret_cast<GetDpi>(reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")));
        g_dpiScale = getDpi ? getDpi(npp._nppHandle) / 96.0 : 1.0;
        if (g_dpiScale < 1.0) g_dpiScale = 1.0;
        ::ShowWindow(npp._nppHandle, SW_RESTORE);
        RECT work{};
        ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        ::SetWindowPos(npp._nppHandle, HWND_TOPMOST, work.left + px(60), work.top + px(40), px(820), px(600), SWP_SHOWWINDOW);
        for (const wchar_t* f : { L"main.c", L"gpio.h", L"notes.txt", L"todo.md" })
            nppMsg(NPPM_DOOPEN, 0, reinterpret_cast<LPARAM>((g_demoFiles + L"\\" + f).c_str()));
        // the empty "new 1" Notepad++ starts with
        for (int i = views.nbFiles(0) - 1; i >= 0; --i)
            if (bufferPath(views.bufferId(0, i)).find(L'\\') == std::wstring::npos) { views.activate(0, i); cmd(IDM_FILE_CLOSE); }
        takeFront(npp._nppHandle);
        // as the user runs it: no falling letters, no flash on cut and delete (the motions show those)
        setModuleEnabled(M_LETTERS, false, false);
        settings.setInt(modules[M_FLASH]->key(), L"Cut", 0);
        settings.setInt(modules[M_FLASH]->key(), L"Delete", 0);
        settings.setInt(modules[M_FLASH]->key(), L"DeleteFade", 0);
        modules[M_FLASH]->loadOptions();
        focusEditor();
        demoSwitch(L"main.c");
        tlog(L"DEMO setup: dpi scale %.2f, foreground %ls, files in %ls", g_dpiScale,
             ::GetForegroundWindow() == npp._nppHandle ? L"yes" : L"NO", g_demoFiles.c_str());
        return 1500;
    });

    // ---- editing motion ---------------------------------------------------------------------------------
    if (demoWanted(L"motion")) add([] {
        resetDoc(L"main.c");
        HWND s = curSci();
        const int loopLine = lineWith(s, "read_button();");
        caretTo(s, posOf(s, loopLine, 8));
        pointerAt(textPoint(s, 6, 40));
        settle(300);
        recordStart(L"motion", npp._nppHandle);
        pump(400);
        // moved lines slide past each other
        cmd(IDM_EDIT_LINE_DOWN); pump(650);
        cmd(IDM_EDIT_LINE_UP); pump(800);
        // cut a line: it lifts and goes, the lines below close up
        const int delayLine = lineWith(s, "delay_ms(250);");
        pointerTo(textPoint(s, delayLine, 12), 350);
        selectLine(s, delayLine); pump(450);
        cmd(IDM_EDIT_CUT); pump(850);
        // paste it above: room is made and it lights up
        caretTo(s, sci(s, SCI_POSITIONFROMLINE, lineWith(s, "read_button();")));
        pump(300);
        cmd(IDM_EDIT_PASTE); pump(1000);
        // duplicate a line: the copy slides out; undo shows it going again
        caretTo(s, posOf(s, lineWith(s, "ticks++;"), 8));
        pump(300);
        cmd(IDM_EDIT_DUP_LINE); pump(800);
        cmd(IDM_EDIT_UNDO); pump(800);
        // delete within a line: wiped away
        const int ledLine = lineWith(s, "led_on = !led_on;");
        const intptr_t bang = posIn(s, ledLine, "!led_on");
        pointerTo(textPoint(s, ledLine, 16), 350);
        sci(s, SCI_SETSEL, bang, bang + 1); pump(450);
        cmd(IDM_EDIT_DELETE); pump(800);
        cmd(IDM_EDIT_UNDO); pump(600);
        // fold and unfold: the lines slide like a drawer
        caretTo(s, posOf(s, lineWith(s, "void toggle_led(void) {"), 5));
        pump(300);
        cmd(IDM_VIEW_FOLD_CURRENT); pump(900);
        cmd(IDM_VIEW_UNFOLD_CURRENT); pump(900);
        // sort lines: each glides to its place
        const int first = lineWith(s, "void toggle_led(void);");
        pointerTo(textPoint(s, first + 1, 22), 350);
        sci(s, SCI_SETSEL, sci(s, SCI_POSITIONFROMLINE, first), sci(s, SCI_GETLINEENDPOSITION, first + 2));
        pump(500);
        cmd(IDM_EDIT_SORTLINES_LEXICOGRAPHIC_ASCENDING); pump(1100);
        caretTo(s, sci(s, SCI_GETLINEENDPOSITION, first + 2));
        pump(500);
        recordStop(L"motion");
        return 300;
    });

    // ---- tabs: switching slides, a closed tab sinks, a new one rises -----------------------------------
    if (demoWanted(L"tabs")) add([] {
        resetDoc(L"main.c");
        HWND s = curSci();
        sci(s, SCI_SETFOCUS, 1);
        caretTo(s, posOf(s, 11, 16));
        pointerAt(textPoint(s, 13, 30));
        settle(300);
        recordStart(L"tabs", npp._nppHandle);
        pump(400);
        for (const wchar_t* name : { L"gpio.h", L"notes.txt" })
        {
            pointerTo(tabCentre(name), 500); pump(200);
            demoSwitch(name); pump(1000);
        }
        pointerTo(tabCloseButton(L"notes.txt"), 450); pump(300);
        cmd(IDM_FILE_CLOSE); pump(1200);
        pointerTo(textPoint(curSci(), 4, 34), 500); pump(200);
        cmd(IDM_FILE_NEW); sci(curSci(), SCI_SETFOCUS, 1); pump(900);
        typeText(curSci(), "scratch");
        pump(700);
        pointerTo(tabCentre(L"main.c"), 600); pump(200);
        demoSwitch(L"main.c"); pump(1100);
        recordStop(L"tabs");
        // back as the other scenes expect: notes.txt open again, the new document gone unsaved
        for (int i = views.nbFiles(0) - 1; i >= 0; --i)
            if (bufferPath(views.bufferId(0, i)).find(L'\\') == std::wstring::npos)
            {
                views.activate(0, i);
                sci(curSci(), SCI_SETSAVEPOINT);
                cmd(IDM_FILE_CLOSE);
            }
        nppMsg(NPPM_DOOPEN, 0, reinterpret_cast<LPARAM>((g_demoFiles + L"\\notes.txt").c_str()));
        demoSwitch(L"main.c");
        return 600;
    });

    // ---- copy flash and save glint -----------------------------------------------------------------------
    if (demoWanted(L"glint")) add([] {
        resetDoc(L"notes.txt");
        HWND s = curSci();
        sci(s, SCI_SETFOCUS, 1);
        caretTo(s, sci(s, SCI_GETLINEENDPOSITION, 4));
        pointerAt(textPoint(s, 8, 40));
        settle(300);
        recordStart(L"glint", npp._nppHandle);
        pump(400);
        typeText(s, "\n- order a second display");
        pump(500);
        const int line = 5;
        const intptr_t a = posIn(s, line, "second display");
        pointerTo(textPoint(s, line, 22), 400);
        sci(s, SCI_SETSEL, a, a + 14); pump(500);
        cmd(IDM_EDIT_COPY); pump(1000);
        caretTo(s, sci(s, SCI_GETLINEENDPOSITION, line)); pump(500);
        cmd(IDM_FILE_SAVE); pump(1500);
        recordStop(L"glint");
        return 300;
    });

    // ---- paint splash ----------------------------------------------------------------------------------
    if (demoWanted(L"splash")) add([] {
        resetDoc(L"main.c");
        HWND s = curSci();
        sci(s, SCI_SETFOCUS, 1);
        caretTo(s, posOf(s, 0, 0));
        pointerAt(textPoint(s, 3, 30));
        settle(300);
        recordStart(L"splash", npp._nppHandle);
        pump(400);
        const int l1 = lineWith(s, "static bool led_on;");
        const intptr_t a = posIn(s, l1, "led_on");
        pointerTo(textPoint(s, l1, 15), 450);
        sci(s, SCI_SETSEL, a, a + 6); pump(600);
        cmd(IDM_SEARCH_MARKALLEXT3); pump(1300);
        const int l2 = lineWith(s, "static uint32_t ticks;");
        const intptr_t b = posIn(s, l2, "ticks");
        pointerTo(textPoint(s, l2, 18), 450);
        sci(s, SCI_SETSEL, b, b + 5); pump(600);
        cmd(IDM_SEARCH_MARKALLEXT1); pump(1500);
        caretTo(s, b + 5); pump(500);
        recordStop(L"splash");
        cmd(IDM_SEARCH_UNMARKALLEXT1);
        cmd(IDM_SEARCH_UNMARKALLEXT3);
        return 300;
    });

    // ---- touchpad swipe: a short swipe switches, as Windows 10 switches desktops ------------------------
    if (demoWanted(L"swipe")) add([] {
        resetDoc(L"main.c");
        HWND s = curSci();
        sci(s, SCI_SETFOCUS, 1);
        pointerAt(textPoint(s, 13, 30));
        settle(300);
        recordStart(L"swipe", npp._nppHandle);
        pump(400);
        // a short swipe: the next tab slides all the way in, as Windows 10 switches desktops
        swipeBy(s, 60, 30, 0);
        pump(1000);
        // slowly, stopping half way: it switches all the same, it never slides back
        for (int i = 0; i < 9; ++i) { swipeBy(curSci(), 30, 30, 0); pump(30); }
        pump(1000);
        // quick flicks: on to the next one, and back twice
        swipeBy(curSci(), 560, 70, 10); pump(1000);
        swipeBy(curSci(), -560, 70, 10); pump(1000);
        swipeBy(curSci(), -560, 70, 10); pump(1100);
        recordStop(L"swipe");
        return 300;
    });

    // ---- the KEX Settings window -------------------------------------------------------------------------
    if (demoWanted(L"settings")) add([] {
        openSettings(PAGE_EDITING);
        pump(500);
        HWND d = settingsDialog();
        if (!d) { tlog(L"DEMO settings: the window didn't open"); return 100; }
        RECT nr{}; ::GetWindowRect(npp._nppHandle, &nr);
        ::SetWindowPos(d, HWND_TOPMOST, nr.left + px(30), nr.top + px(70), 0, 0, SWP_NOSIZE | SWP_SHOWWINDOW);
        HWND list = ::GetDlgItem(d, IDC_KEX_PAGELIST);
        auto itemPoint = [list](int i) {
            RECT r{};
            ::SendMessageW(list, LB_GETITEMRECT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&r));
            POINT p{ r.left + px(28), (r.top + r.bottom) / 2 };
            ::ClientToScreen(list, &p);
            return p;
        };
        pointerAt(itemPoint(PAGE_EDITING));
        pump(400);
        recordStart(L"settings", d);
        pump(600);
        for (int page : { PAGE_TABS, PAGE_EFFECTS, PAGE_MOTION, PAGE_NOTE })
        {
            pointerTo(itemPoint(page), 380); pump(150);
            showPrefPage(pageTitle(page)); pump(1300);
        }
        recordStop(L"settings");
        ::SendMessageW(d, WM_CLOSE, 0, 0);
        return 300;
    });

    add([] {
        tlog(L"DONE");
        g_done = true;
        // nothing to keep: no session, no settings written on the way out
        ::TerminateProcess(::GetCurrentProcess(), 0);
        return 0;
    });
}

void CALLBACK tick(HWND, UINT, UINT_PTR, DWORD)
{
    if (g_inStep || g_done) return;
    if (g_waitAck)
    {
        wchar_t ack[MAX_PATH]; swprintf(ack, MAX_PATH, L"%ls\\ack%d", g_dir.c_str(), g_waitAck);
        if (!fileExists(ack)) return;
        g_waitAck = 0;
    }
    if (g_until)
    {
        bool ok = false;
        try { ok = g_until(); } catch (...) {}
        if (!ok && nowMs() < g_untilDeadline) return;
        g_untilOk = ok;
        g_until = nullptr;
    }
    if (nowMs() < g_nextAt || g_idx >= g_steps.size()) return;
    g_inStep = true;
    int d = 0;
    size_t idx = g_idx++;
    try { d = g_steps[idx](); }
    catch (...) { tlog(L"FAIL X step %u threw an exception", static_cast<unsigned>(idx)); ++g_fail; }
    g_inStep = false;
    g_nextAt = nowMs() + d;
}

} // namespace

FILE* selfTestLogFile() { return g_tlog; }

void selfTestStart(const std::wstring& args)
{
    size_t p = args.find(L"KexSuite_testdir=");
    if (p != std::wstring::npos)
    {
        size_t e = args.find(L';', p);
        g_dir = args.substr(p + 17, e == std::wstring::npos ? std::wstring::npos : e - p - 17);
    }
    if (g_dir.empty()) g_dir = settings.dir() + L"\\KexSuite-selftest";
    ::CreateDirectoryW(g_dir.c_str(), nullptr);
    g_tlog = _wfopen((g_dir + L"\\selftest-log.txt").c_str(), L"w, ccs=UTF-8");
    tlog(L"KEX Suite self-test (plugin message: %ls)", args.c_str());
    WNDCLASSW wc{}; wc.lpfnWndProc = testWndProc; wc.hInstance = hInst; wc.lpszClassName = L"KexSuiteTestWnd";
    ::RegisterClassW(&wc);
    g_testWnd = ::CreateWindowExW(0, L"KexSuiteTestWnd", L"test", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
    const size_t demo = args.find(L"KexSuite_demo=");
    if (demo != std::wstring::npos)
    {
        // the README's GIFs, not a test
        const size_t e = args.find(L';', demo);
        g_demoScenes = args.substr(demo + 14, e == std::wstring::npos ? std::wstring::npos : e - demo - 14);
        addDemoSteps([](std::function<int()> f) { g_steps.push_back(std::move(f)); });
    }
    else if (args.find(L"KexSuite_only=swipe") != std::wstring::npos)
    {
        // just the touchpad swipe, in four files of its own
        auto add = [](std::function<int()> f) { g_steps.push_back(std::move(f)); };
        add([] {
            ::MoveWindow(npp._nppHandle, 20, 16, 960, 660, TRUE);
            writeFile(path(L"a.cpp"), kCpp);
            writeFile(path(L"b.py"), "# Python sample\r\nprint('KEX')\r\n");
            writeFile(path(L"c.txt"), "c.txt - plain text\r\nsecond line of c\r\n");
            writeFile(path(L"d.txt"), "d.txt - plain text\r\nanother file\r\n");
            for (const wchar_t* f : { L"a.cpp", L"b.py", L"c.txt", L"d.txt" }) open(f);
            return 500;
        });
        addSwipeSteps(add);
        add([] { swipeTestFingers(-1); tlog(L"RESULT %d passed, %d failed", g_pass, g_fail); tlog(L"DONE"); g_done = true; return 0; });
    }
    else if (args.find(L"KexSuite_only=docsync") != std::wstring::npos)
    {
        // just the same file in two windows
        auto add = [](std::function<int()> f) { g_steps.push_back(std::move(f)); };
        add([] { ::MoveWindow(npp._nppHandle, 20, 16, 960, 660, TRUE); return 300; });
        addDocSyncSteps(add);
        add([] { tlog(L"RESULT %d passed, %d failed", g_pass, g_fail); tlog(L"DONE"); g_done = true; return 0; });
    }
    else if (args.find(L"KexSuite_only=") != std::wstring::npos)
    {
        // just the DirectWrite steps (the editor as it draws on Windows) and the round's regression steps, then the result
        auto add = [](std::function<int()> f) { g_steps.push_back(std::move(f)); };
        add([] { ::MoveWindow(npp._nppHandle, 20, 16, 960, 660, TRUE); return 300; });
        addRegressionSteps(add);
        addDirectWriteSteps(add);
        add([] { tlog(L"RESULT %d passed, %d failed", g_pass, g_fail); tlog(L"DONE"); g_done = true; return 0; });
    }
    else buildSteps();
    g_nextAt = nowMs() + 800;
    ::SetTimer(nullptr, 0, 40, tick);
}

void selfTestOnNotify(SCNotification* n)
{
    if (n->nmhdr.code == NPPN_GLOBALMODIFIED) ++g_globalModified;
}

} // namespace kex
