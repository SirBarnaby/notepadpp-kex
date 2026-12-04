// StatusFolder.cpp - "Folder button in the status bar": a small folder at the right end of Notepad++'s status
// bar opens the folder the document is in, in File Explorer, with the document selected (the same as File >
// Open Containing Folder > Explorer). A document that is not saved anywhere yet has nowhere to open: the folder
// is greyed and does nothing.
//
// The core gives the status bar a seventh part for it (STATUSBAR_KEX_FOLDER, after Notepad++'s six, so plugins
// that write to those keep their places), as wide as kexsuite::statusFolderWidth says, and has it drawn by
// kexsuite::statusFolderDraw in the light and the dark theme alike. Here: the glyph (Windows' own folder from its
// icon font, as Explorer shows it), a soft plate under the pointer, the hand cursor, the tooltip with the folder,
// and the click.
#include "KexSuite.h"
#include <commctrl.h>

namespace kex {

namespace {

const int kWidth = 28;                          // the part, at 96 dpi
const UINT_PTR kSubclassId = 0x4B455346;        // 'KESF'

class StatusFolder;
StatusFolder* s_self = nullptr;
FolderStats s_stats;

class StatusFolder : public Module {
public:
    const wchar_t* key() const override { return L"StatusFolder"; }
    const wchar_t* title() const override { return L"Folder button in the status bar"; }

    bool selfCheck(std::wstring& why) override
    {
        if (!views.patched()) { why = L"needs the KEX Notepad++ (its status bar has the part for it)"; return false; }
        return true;
    }

    bool enable() override
    {
        _bar = ::FindWindowExW(npp._nppHandle, nullptr, STATUSCLASSNAMEW, nullptr);
        if (!_bar || !::SetWindowSubclass(_bar, barProc, kSubclassId, 0)) { _bar = nullptr; return false; }
        _tip = ::CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                                 CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, _bar, nullptr, hInst, nullptr);
        if (_tip)
        {
            TTTOOLINFOW ti{}; ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_SUBCLASS;
            ti.hwnd = _bar;
            ti.uId = 1;
            ti.lpszText = LPSTR_TEXTCALLBACKW;
            ::SendMessageW(_tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
            ::SendMessageW(_tip, TTM_SETMAXTIPWIDTH, 0, 600);
        }
        s_self = this;
        findFolder();
        nppMsg(NPPM_KEX_REFRESHSTATUS, 0, 0);   // the part gets its width
        placeTip();
        return true;
    }

    void disable() override
    {
        s_self = nullptr;
        if (_tip) { ::DestroyWindow(_tip); _tip = nullptr; }
        if (_bar && ::IsWindow(_bar)) ::RemoveWindowSubclass(_bar, barProc, kSubclassId);
        _bar = nullptr;
        _hot = _pressed = false;
        nppMsg(NPPM_KEX_REFRESHSTATUS, 0, 0);   // the part goes back to nothing
    }

    void onNotify(SCNotification* n) override
    {
        // another document, or this one saved somewhere: the button may change between greyed and not
        if (n->nmhdr.code == NPPN_BUFFERACTIVATED || n->nmhdr.code == NPPN_FILESAVED || n->nmhdr.code == NPPN_FILERENAMED)
        {
            findFolder();
            invalidate();
        }
    }

    void draw(const DRAWITEMSTRUCT* dis)
    {
        HDC dc = dis->hDC;
        const RECT& r = dis->rcItem;
        if (::IsRectEmpty(&r)) return;
        const int dpi = dpiOf(_bar);
        // the bar's own colours where we draw: its background and its text
        const COLORREF under = ::GetPixel(dc, r.left + 2, r.top + 2);
        const COLORREF back = under == CLR_INVALID ? ::GetSysColor(COLOR_BTNFACE) : under;
        const COLORREF fore = ::GetTextColor(dc);
        const bool can = !_folder.empty();
        const int pad = ::MulDiv(2, dpi, 96);
        RECT plate{ r.left + pad, r.top, r.right - pad, r.bottom };
        if (can && (_hot || _pressed)) paintPlate(dc, plate, back, fore, _pressed, dpi);
        const COLORREF ink = can ? mixColour(back, fore, _hot ? 1.0 : 0.82) : mixColour(back, fore, 0.38);
        ::SetBkMode(dc, TRANSPARENT);
        if (HFONT f = iconFont(::MulDiv(12, dpi, 96)))
        {
            const wchar_t glyph = (_hot && can) ? 0xE838 : 0xE8B7;   // FolderOpen under the pointer, Folder otherwise
            HGDIOBJ of = ::SelectObject(dc, f);
            const COLORREF oc = ::SetTextColor(dc, ink);
            ::DrawTextW(dc, &glyph, 1, &plate, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            ::SetTextColor(dc, oc);
            ::SelectObject(dc, of);
        }
        else paintFolder(dc, plate, ink, dpi);   // no icon font (Wine): a folder drawn by hand
        ++s_stats.paints;
    }

    HWND _bar = nullptr, _tip = nullptr;
    bool _hot = false, _pressed = false;

    RECT partRect() const
    {
        RECT r{};
        if (_bar) ::SendMessageW(_bar, SB_GETRECT, STATUSBAR_KEX_FOLDER, reinterpret_cast<LPARAM>(&r));
        return r;
    }

    // the active document's folder, if it is saved somewhere that is there; looked up when the document changes
private:
    void findFolder()
    {
        _folder = folderOf(bufferPath(static_cast<intptr_t>(nppMsg(NPPM_GETCURRENTBUFFERID))));
        const DWORD a = _folder.empty() ? INVALID_FILE_ATTRIBUTES : ::GetFileAttributesW(_folder.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) _folder.clear();
    }

    void invalidate() const
    {
        if (!_bar) return;
        RECT r = partRect();
        ::InvalidateRect(_bar, &r, TRUE);   // erased too: the dark theme paints the background only then
    }

    void placeTip() const
    {
        if (!_tip) return;
        TTTOOLINFOW ti{}; ti.cbSize = sizeof(ti);
        ti.hwnd = _bar;
        ti.uId = 1;
        ti.rect = partRect();
        ::SendMessageW(_tip, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
    }

    void open()
    {
        if (_folder.empty()) return;
        ++s_stats.opens;
        nppMsg(NPPM_MENUCOMMAND, 0, IDM_FILE_OPEN_FOLDER);   // Explorer, the document selected (as File > Open Containing Folder)
    }

    void setHot(bool hot, bool pressed)
    {
        if (hot == _hot && pressed == _pressed) return;
        _hot = hot;
        _pressed = pressed;
        invalidate();
    }

    bool over(POINT pt) const
    {
        const RECT r = partRect();
        return !::IsRectEmpty(&r) && ::PtInRect(&r, pt);
    }
    bool over(LPARAM l) const { return over(POINT{ static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)) }); }

    // an outlined folder: the tab on the back, the body in front
    static void paintFolder(HDC dc, const RECT& box, COLORREF ink, int dpi)
    {
        const int w = ::MulDiv(13, dpi, 96), h = ::MulDiv(10, dpi, 96);
        const int x = (box.left + box.right - w) / 2, y = (box.top + box.bottom - h) / 2;
        const int tab = w * 2 / 5, lip = std::max(1, h / 5);
        const POINT pts[] = { { x, y + h }, { x, y }, { x + tab - lip, y }, { x + tab, y + lip }, { x + w, y + lip }, { x + w, y + h }, { x, y + h } };
        HPEN pen = ::CreatePen(PS_SOLID, std::max(1, ::MulDiv(1, dpi, 96)), ink);
        HGDIOBJ op = ::SelectObject(dc, pen);
        ::Polyline(dc, pts, static_cast<int>(std::size(pts)));
        ::MoveToEx(dc, x, y + lip * 2, nullptr);
        ::LineTo(dc, x + w, y + lip * 2);
        ::SelectObject(dc, op);
        ::DeleteObject(pen);
    }

    static LRESULT CALLBACK barProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR)
    {
        StatusFolder* self = s_self;
        if (self && h == self->_bar)
        {
            try
            {
                switch (m)
                {
                case WM_MOUSEMOVE:
                {
                    const bool on = self->over(l);
                    if (on && !self->_hot)
                    {
                        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
                        ::TrackMouseEvent(&tme);
                    }
                    self->setHot(on, on && self->_pressed);
                    break;
                }
                case WM_MOUSELEAVE:
                    self->setHot(false, false);
                    break;
                case WM_SETCURSOR:
                {
                    POINT pt; ::GetCursorPos(&pt); ::ScreenToClient(h, &pt);
                    if (LOWORD(l) == HTCLIENT && !self->_folder.empty() && self->over(pt)) { ::SetCursor(::LoadCursor(nullptr, IDC_HAND)); return TRUE; }
                    break;
                }
                case WM_LBUTTONDOWN:
                case WM_LBUTTONDBLCLK:
                    if (self->over(l))
                    {
                        ::SetCapture(h);
                        self->setHot(true, true);
                        return 0;
                    }
                    break;
                case WM_LBUTTONUP:
                    if (self->_pressed)
                    {
                        ::ReleaseCapture();
                        const bool on = self->over(l);
                        self->setHot(on, false);
                        if (on) self->open();
                        return 0;
                    }
                    break;
                case WM_CAPTURECHANGED:
                    if (self->_pressed) self->setHot(self->_hot, false);
                    break;
                case WM_SIZE:
                case SB_SETPARTS:
                {
                    const LRESULT r = ::DefSubclassProc(h, m, w, l);
                    self->placeTip();
                    return r;
                }
                case WM_NOTIFY:
                {
                    auto* di = reinterpret_cast<NMTTDISPINFOW*>(l);
                    if (di->hdr.hwndFrom == self->_tip && di->hdr.code == TTN_GETDISPINFOW)
                    {
                        static std::wstring text;
                        text = self->_folder.empty() ? L"This document isn't saved in a folder yet"
                                                     : L"Open the folder of this document\n" + self->_folder;
                        di->lpszText = const_cast<wchar_t*>(text.c_str());
                        return 0;
                    }
                    break;
                }
                }
            }
            catch (...) { log(L"status bar folder: exception in message %u", m); }
        }
        if (m == WM_NCDESTROY) ::RemoveWindowSubclass(h, barProc, kSubclassId);
        return ::DefSubclassProc(h, m, w, l);
    }

    std::wstring _folder;   // "" = none: the button is greyed
};

} // namespace

Module* createStatusFolder() { return new StatusFolder(); }

FolderStats folderStats()
{
    FolderStats st = s_stats;
    st.on = s_self != nullptr;
    if (s_self && s_self->_bar)
    {
        st.part = s_self->partRect();
        ::MapWindowPoints(s_self->_bar, nullptr, reinterpret_cast<POINT*>(&st.part), 2);
    }
    return st;
}

} // namespace kex

namespace kexsuite {

int statusFolderWidth()
{
    return kex::s_self ? kex::kWidth : 0;   // set before enable() and cleared before disable() ask for the widths
}

void statusFolderDraw(const DRAWITEMSTRUCT* dis)
{
    try { if (kex::s_self && dis) kex::s_self->draw(dis); }
    catch (...) { kex::log(L"status bar folder: exception while drawing"); }
}

} // namespace kexsuite
