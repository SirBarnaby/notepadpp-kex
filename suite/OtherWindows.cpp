// OtherWindows.cpp - KEX > Tabs in Other Windows: the unsaved tabs of every other Notepad++ window, open or
// closed, by the virtual desktop that window was last on (DesktopSync.cpp notes it), so that tabs left in a
// window on another desktop can be found and brought here.
//
// Each desktop is a submenu. In it, every window with unsaved tabs (untitled tabs with text, files with
// changes not saved) shows when it was last used, then its tabs: an untitled tab with its first words. Picking a
// tab, or "Bring All Here", opens it here as an unsaved tab of this window, backed up in this window's backups at
// once. From a closed window the tabs move: they leave that window's session (and its backups), so they don't
// come back twice. From a window that is open the tabs are copied, and that window keeps its own.
#include "KexSuite.h"
#include <algorithm>
#include <cwchar>

namespace kex {

namespace {

const int kMaxItems = 200;      // command ids
const size_t kMenuText = 48;    // characters of a tab's first words
UINT g_first = 0;
HMENU g_menu = nullptr;
OtherWindowsStats s_stats;

// one unsaved tab of a saved session
struct SavedTab {
    size_t begin = 0, end = 0;  // its <File> element in the session file
    std::wstring name;          // a path, or an untitled tab's name
    std::wstring backup;        // the backup file holding its text
    bool untitled = false;
    bool openHere = false;      // a file this window has open: its changes can't come in over it
    std::wstring words;         // an untitled tab's first words
};
struct SavedWindow {
    SessionPlace place;
    std::string xml;            // its session file
    std::vector<SavedTab> tabs; // the unsaved ones
    int total = 0;              // all its tabs
};
std::vector<SavedWindow> g_windows;            // as the menu last showed them
struct Item { size_t window; int tab; };       // tab -1: all of the window's unsaved tabs
std::vector<Item> g_items;

std::wstring fromUtf8(const char* p, size_t n, UINT cp = CP_UTF8)
{
    if (!n) return std::wstring();
    int len = ::MultiByteToWideChar(cp, cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, p, static_cast<int>(n), nullptr, 0);
    if (len <= 0 && cp == CP_UTF8) return fromUtf8(p, n, CP_ACP);
    std::wstring w(static_cast<size_t>(std::max(len, 0)), L'\0');
    if (len > 0) ::MultiByteToWideChar(cp, 0, p, static_cast<int>(n), w.data(), len);
    return w;
}

std::string toUtf8(const std::wstring& w)
{
    if (w.empty()) return std::string();
    int len = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(len, 0)), '\0');
    if (len > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
    return s;
}

bool readAll(const std::wstring& path, std::string& out, size_t limit = 16u << 20)
{
    out.clear();
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char chunk[8192];
    for (size_t n; out.size() < limit && (n = fread(chunk, 1, sizeof(chunk), f)) > 0; ) out.append(chunk, n);
    fclose(f);
    return true;
}

bool writeAll(const std::wstring& path, const std::string& data)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    return (fclose(f) == 0) && ok;
}

bool fileExists(const std::wstring& path)
{
    const DWORD a = ::GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// ---- the session file's XML, as Notepad++ writes it ----

std::wstring unescapeXml(const std::string& v)
{
    std::string out;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (v[i] != '&') { out += v[i]; continue; }
        const size_t semi = v.find(';', i);
        if (semi == std::string::npos) { out += v[i]; continue; }
        const std::string e = v.substr(i + 1, semi - i - 1);
        if (e == "amp") out += '&';
        else if (e == "lt") out += '<';
        else if (e == "gt") out += '>';
        else if (e == "quot") out += '"';
        else if (e == "apos") out += '\'';
        else if (!e.empty() && e[0] == '#')
        {
            const unsigned long c = e.size() > 1 && (e[1] == 'x' || e[1] == 'X') ? strtoul(e.c_str() + 2, nullptr, 16) : strtoul(e.c_str() + 1, nullptr, 10);
            out += toUtf8(c > 0xFFFF ? std::wstring{ static_cast<wchar_t>(0xD800 + ((c - 0x10000) >> 10)), static_cast<wchar_t>(0xDC00 + ((c - 0x10000) & 0x3FF)) }
                                     : std::wstring(1, static_cast<wchar_t>(c)));
        }
        else { out += v.substr(i, semi - i + 1); }
        i = semi;
    }
    return fromUtf8(out.data(), out.size());
}

std::string escapeXml(const std::wstring& w)
{
    std::string out;
    for (char c : toUtf8(w))
    {
        switch (c)
        {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

// where an attribute's value is in an element's start tag (npos: not there)
size_t attrValue(const std::string& tag, const char* name, size_t* len)
{
    const std::string key = std::string(name) + "=\"";
    for (size_t at = tag.find(key); at != std::string::npos; at = tag.find(key, at + 1))
    {
        if (at == 0 || !isspace(static_cast<unsigned char>(tag[at - 1]))) continue;
        const size_t v = at + key.size(), e = tag.find('"', v);
        if (e == std::string::npos) return std::string::npos;
        *len = e - v;
        return v;
    }
    return std::string::npos;
}

std::wstring attr(const std::string& tag, const char* name)
{
    size_t len = 0;
    const size_t v = attrValue(tag, name, &len);
    return v == std::string::npos ? std::wstring() : unescapeXml(tag.substr(v, len));
}

// the first words of an unsaved text, on one line
std::wstring firstWords(const std::wstring& backup)
{
    std::string raw;
    readAll(backup, raw, 4096);
    std::wstring text;
    if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFF && static_cast<unsigned char>(raw[1]) == 0xFE)
        text.assign(reinterpret_cast<const wchar_t*>(raw.data() + 2), (raw.size() - 2) / 2);
    else if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFE && static_cast<unsigned char>(raw[1]) == 0xFF)
    {
        for (size_t i = 2; i + 1 < raw.size(); i += 2)
            text += static_cast<wchar_t>((static_cast<unsigned char>(raw[i]) << 8) | static_cast<unsigned char>(raw[i + 1]));
    }
    else
    {
        std::string body = raw.substr(raw.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0);
        if (raw.size() >= 4096)   // cut at 4 KB: no half character at the end
        {
            while (!body.empty() && (static_cast<unsigned char>(body.back()) & 0xC0) == 0x80) body.pop_back();
            if (!body.empty() && static_cast<unsigned char>(body.back()) >= 0xC0) body.pop_back();
        }
        text = fromUtf8(body.data(), body.size());
    }
    std::wstring out;
    for (wchar_t c : text)
    {
        if (out.size() >= kMenuText) { out += L"\x2026"; break; }
        if (iswspace(c) || c < 32) { if (!out.empty() && out.back() != L' ') out += L' '; continue; }
        out += c;
    }
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

std::wstring lower(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(), towlower);
    return s;
}

// the names (paths, untitled names) of the tabs open in this window, lower case
std::vector<std::wstring> namesHere()
{
    std::vector<std::wstring> out;
    for (int v = 0; v < views.count(); ++v)
        for (int i = 0, n = views.nbFiles(v); i < n; ++i)
            if (std::wstring p = bufferPath(views.bufferId(v, i)); !p.empty()) out.push_back(lower(std::move(p)));
    return out;
}

bool contains(const std::vector<std::wstring>& names, const std::wstring& n)
{
    return std::find(names.begin(), names.end(), lower(n)) != names.end();
}

SavedWindow loadWindow(const SessionPlace& place, const std::vector<std::wstring>& here)
{
    SavedWindow w;
    w.place = place;
    if (!readAll(sessionFileOf(place.key), w.xml)) return w;
    for (size_t pos = w.xml.find("<File "); pos != std::string::npos; pos = w.xml.find("<File ", pos + 1))
    {
        const size_t gt = w.xml.find('>', pos);
        if (gt == std::string::npos) break;
        size_t end = gt + 1;
        if (w.xml[gt - 1] != '/')
        {
            const size_t close = w.xml.find("</File>", gt);
            if (close == std::string::npos) break;
            end = close + 7;
        }
        ++w.total;
        const std::string tag = w.xml.substr(pos, gt + 1 - pos);
        SavedTab t;
        t.begin = pos;
        t.end = end;
        t.name = attr(tag, "filename");
        t.backup = attr(tag, "backupFilePath");
        if (t.name.empty() || t.backup.empty() || !fileExists(t.backup)) continue;
        t.untitled = t.name.find_first_of(L"\\/:") == std::wstring::npos;
        t.openHere = !t.untitled && contains(here, t.name);
        if (t.untitled) t.words = firstWords(t.backup);
        w.tabs.push_back(t);
    }
    return w;
}

// ---- desktops ----

// "Desktop 2", the name the user gave it, or "A closed desktop" (order: the desktops in Task View's order)
std::wstring desktopName(const std::wstring& key, const std::vector<GUID>& order)
{
    GUID g{};
    if (key.size() < 44 || key.compare(0, 8, L"desktop-") != 0 || !guidFromStr(L"{" + key.substr(8, 36) + L"}", &g)) return L"Desktop not known";
    const auto it = std::find(order.begin(), order.end(), g);
    if (it == order.end()) return order.empty() ? L"Another desktop" : L"A closed desktop";
    wchar_t name[256] = {};
    DWORD nameSize = sizeof(name);
    const std::wstring sub = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VirtualDesktops\\Desktops\\" + guidStr(g);
    if (::RegGetValueW(HKEY_CURRENT_USER, sub.c_str(), L"Name", RRF_RT_REG_SZ, nullptr, name, &nameSize) == ERROR_SUCCESS && name[0]) return name;
    return L"Desktop " + std::to_wstring(it - order.begin() + 1);
}

std::wstring ago(ULONGLONG time)
{
    if (!time) return L"";
    const ULONGLONG now = nowTime();
    const ULONGLONG min = now > time ? (now - time) / 600000000ull : 0;
    if (min < 2) return L"just now";
    if (min < 60) return std::to_wstring(min) + L" minutes ago";
    if (min < 120) return L"an hour ago";
    if (min < 48 * 60) return std::to_wstring(min / 60) + L" hours ago";
    return std::to_wstring(min / (24 * 60)) + L" days ago";
}

std::wstring menuSafe(std::wstring s)
{
    for (size_t i = 0; (i = s.find(L'&', i)) != std::wstring::npos; i += 2) s.insert(i, 1, L'&');
    return s;
}

std::wstring tabLabel(const SavedTab& t)
{
    if (t.untitled) return menuSafe(t.name + (t.words.empty() ? std::wstring() : L":  " + t.words));
    std::wstring label = menuSafe(fileNameOf(t.name)) + L"  (unsaved changes";
    return label + (t.openHere ? L"; open here already)" : L")");
}

UINT addItem(size_t window, int tab)
{
    if (!g_first || g_items.size() >= static_cast<size_t>(kMaxItems)) return 0;
    g_items.push_back({ window, tab });
    return g_first + static_cast<UINT>(g_items.size() - 1);
}

void clearMenu(HMENU m)
{
    while (::GetMenuItemCount(m) > 0) ::DeleteMenu(m, 0, MF_BYPOSITION);   // submenus go with their items
}

void fillMenu()
{
    clearMenu(g_menu);
    g_items.clear();
    g_windows.clear();
    const std::vector<std::wstring> here = namesHere();
    for (const SessionPlace& p : otherSessions())
    {
        SavedWindow w = loadWindow(p, here);
        if (!w.tabs.empty()) g_windows.push_back(std::move(w));
    }
    // this desktop first, then the others; on each, the window used last first
    const std::wstring now = desktopNow();
    const std::vector<GUID> order = desktopOrder();
    std::stable_sort(g_windows.begin(), g_windows.end(), [&now](const SavedWindow& a, const SavedWindow& b) {
        const bool ah = a.place.desktop == now, bh = b.place.desktop == now;
        if (ah != bh) return ah;
        if (a.place.desktop != b.place.desktop) return a.place.desktop < b.place.desktop;
        if (a.place.open != b.place.open) return a.place.open;
        return a.place.time > b.place.time;
    });
    ++s_stats.built;
    s_stats.sessions = static_cast<int>(g_windows.size());
    s_stats.unsaved = 0;
    if (g_windows.empty())
    {
        ::AppendMenuW(g_menu, MF_STRING | MF_GRAYED, 0, L"No unsaved tabs in other windows");
        return;
    }
    HMENU desk = nullptr;
    std::wstring deskKey;
    for (size_t wi = 0; wi < g_windows.size(); ++wi)
    {
        const SavedWindow& w = g_windows[wi];
        if (!desk || w.place.desktop != deskKey)
        {
            desk = ::CreatePopupMenu();
            deskKey = w.place.desktop;
            std::wstring title = menuSafe(desktopName(deskKey, order));
            if (!now.empty() && deskKey == now) title += L" (this desktop)";
            ::AppendMenuW(g_menu, MF_POPUP, reinterpret_cast<UINT_PTR>(desk), title.c_str());
        }
        else ::AppendMenuW(desk, MF_SEPARATOR, 0, nullptr);
        s_stats.unsaved += static_cast<int>(w.tabs.size());
        std::wstring head = w.place.open ? L"Window open now" : L"Window closed";
        const std::wstring when = ago(w.place.time);
        if (!w.place.open && !when.empty()) head += L" " + when;
        head += L", " + std::to_wstring(w.total) + (w.total == 1 ? L" tab" : L" tabs");
        ::AppendMenuW(desk, MF_STRING | MF_GRAYED, 0, head.c_str());
        int usable = 0;
        for (size_t ti = 0; ti < w.tabs.size(); ++ti)
        {
            const UINT id = addItem(wi, static_cast<int>(ti));
            if (!id) break;
            ::AppendMenuW(desk, MF_STRING | (w.tabs[ti].openHere ? MF_GRAYED : 0), id, tabLabel(w.tabs[ti]).c_str());
            if (!w.tabs[ti].openHere) ++usable;
        }
        if (usable > 1)
            if (const UINT id = addItem(wi, -1))
            {
                const std::wstring all = (w.place.open ? L"Copy All " : L"Bring All ") + std::to_wstring(usable) + L" Here";
                ::AppendMenuW(desk, MF_STRING, id, all.c_str());
            }
    }
}

// an untitled name nothing here uses: "new 3" becomes the first free "new N", any other name gets " (2)"...
std::wstring freeName(const std::wstring& name, std::vector<std::wstring>& taken)
{
    if (!contains(taken, name)) return name;
    const size_t sp = name.find_last_of(L' ');
    const bool numbered = sp != std::wstring::npos && sp + 1 < name.size() && name.find_first_not_of(L"0123456789", sp + 1) == std::wstring::npos;
    for (int n = 2; n < 10000; ++n)
    {
        const std::wstring cand = numbered ? name.substr(0, sp + 1) + std::to_wstring(n - 1) : name + L" (" + std::to_wstring(n) + L")";
        if (!contains(taken, cand)) return cand;
    }
    return name;
}

// Opens these tabs of a window here as unsaved tabs; from a closed window they leave its session.
int bringHere(const SavedWindow& w, const std::vector<int>& which)
{
    const std::wstring dir = kexTempFolder() + L"\\other-window-" + std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(::GetTickCount());
    if (!::CreateDirectoryW(dir.c_str(), nullptr)) return -1;

    std::vector<std::wstring> taken = namesHere();
    std::string files, index;
    std::vector<int> brought;
    for (int ti : which)
    {
        const SavedTab& t = w.tabs[static_cast<size_t>(ti)];
        if (t.openHere) continue;
        const std::wstring copy = L"tab-" + std::to_wstring(brought.size() + 1);
        if (!::CopyFileW(t.backup.c_str(), (dir + L"\\" + copy).c_str(), FALSE)) continue;
        std::string element = w.xml.substr(t.begin, t.end - t.begin);
        std::wstring name = t.name;
        if (t.untitled)
        {
            name = freeName(t.name, taken);
            size_t len = 0;
            const size_t v = attrValue(element, "filename", &len);
            if (v != std::string::npos) element.replace(v, len, escapeXml(name));
        }
        taken.push_back(lower(name));
        files += "            " + element + "\r\n";
        index += toUtf8(copy) + "\t" + toUtf8(name) + "\n";
        brought.push_back(ti);
    }
    int opened = -1;
    if (!brought.empty())
    {
        const std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\r\n<NotepadPlus>\r\n    <Session activeView=\"0\">\r\n"
                                "        <mainView activeIndex=\"0\">\r\n" + files + "        </mainView>\r\n        <subView activeIndex=\"0\" />\r\n"
                                "    </Session>\r\n</NotepadPlus>\r\n";
        if (writeAll(dir + L"\\session.xml", xml) && writeAll(dir + L"\\untitled.txt", index))
            opened = static_cast<int>(nppMsg(NPPM_KEX_LOADDESKTOPCOPY, 1, reinterpret_cast<LPARAM>(dir.c_str())));
    }
    removeFolder(dir);
    if (opened <= 0) return opened;

    // a closed window lets the tabs go, so its session won't bring them back
    if (!w.place.open && !sessionIsOpen(w.place.key))
    {
        std::string xml = w.xml;
        std::vector<int> order = brought;
        std::sort(order.begin(), order.end(), [&w](int a, int b) { return w.tabs[static_cast<size_t>(a)].begin > w.tabs[static_cast<size_t>(b)].begin; });
        for (int ti : order)
        {
            const SavedTab& t = w.tabs[static_cast<size_t>(ti)];
            size_t b = t.begin, e = t.end;
            while (b > 0 && (xml[b - 1] == ' ' || xml[b - 1] == '\t')) --b;   // and its line
            if (e < xml.size() && xml[e] == '\r') ++e;
            if (e < xml.size() && xml[e] == '\n') ++e;
            xml.erase(b, e - b);
        }
        // the view's active tab may have been one of them
        for (size_t at = xml.find("activeIndex=\""); at != std::string::npos; at = xml.find("activeIndex=\"", at + 1))
        {
            const size_t v = at + 13, q = xml.find('"', v);
            if (q != std::string::npos) xml.replace(v, q - v, "0");
        }
        const std::wstring path = sessionFileOf(w.place.key), fresh = path + L".kex-new";
        if (writeAll(fresh, xml) && ::MoveFileExW(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            for (int ti : brought) ::DeleteFileW(w.tabs[static_cast<size_t>(ti)].backup.c_str());
            s_stats.moved += static_cast<int>(brought.size());
        }
        else
        {
            ::DeleteFileW(fresh.c_str());
            log(L"other windows: could not update %ls; its tabs stay there too", path.c_str());
        }
    }
    s_stats.opened += opened;
    return opened;
}

} // namespace

bool buildOtherWindowsMenu(HMENU kexMenu, int position)
{
    if (g_menu || !kexMenu) return g_menu != nullptr;
    int first = 0;
    if (!nppMsg(NPPM_ALLOCATECMDID, kMaxItems, reinterpret_cast<LPARAM>(&first)) || first <= 0) { log(L"other windows: no command ids"); return false; }
    g_first = static_cast<UINT>(first);
    g_menu = ::CreatePopupMenu();
    ::AppendMenuW(g_menu, MF_STRING | MF_GRAYED, 0, L"No unsaved tabs in other windows");
    ::InsertMenuW(kexMenu, static_cast<UINT>(position), MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
    ::InsertMenuW(kexMenu, static_cast<UINT>(position + 1), MF_BYPOSITION | MF_POPUP, reinterpret_cast<UINT_PTR>(g_menu), L"Tabs in Other &Windows");
    return true;
}

// WM_INITMENUPOPUP: read the other sessions as they are now
void otherWindowsPopup(HMENU m)
{
    if (!g_menu || m != g_menu) return;
    try { fillMenu(); }
    catch (...) { clearMenu(g_menu); ::AppendMenuW(g_menu, MF_STRING | MF_GRAYED, 0, L"The other windows' tabs could not be read"); }
}

bool otherWindowsCommand(UINT id)
{
    if (!g_first || id < g_first || id >= g_first + static_cast<UINT>(kMaxItems)) return false;
    const size_t i = id - g_first;
    if (i >= g_items.size() || g_items[i].window >= g_windows.size()) return true;
    const Item item = g_items[i];
    const SavedWindow& w = g_windows[item.window];
    std::vector<int> which;
    if (item.tab >= 0) which.push_back(item.tab);
    else for (size_t t = 0; t < w.tabs.size(); ++t) which.push_back(static_cast<int>(t));
    const int n = bringHere(w, which);
    s_stats.last = (n > 0 ? std::to_wstring(n) + L" tab(s) from " : std::wstring(L"nothing from ")) + w.place.key + (w.place.open ? L" (copied)" : L" (moved)");
    log(L"other windows: %ls", s_stats.last.c_str());
    g_items.clear();   // the menu is read again when it opens
    return true;
}

OtherWindowsStats otherWindowsStats() { return s_stats; }

} // namespace kex
