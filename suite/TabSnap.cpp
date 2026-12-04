// TabSnap.cpp - "Tab snapping": while a tab is dragged, a translucent rounded rectangle shows where
// it will land: the part of a view a new view would open in, or the whole view it would move to.
// The core works out the target (KexViews.cpp, kexSnapTargetAt) and calls kexsuite::tabSnapPreview;
// this draws the preview and glides it from one target to the next. Esc cancels the drag.
// The moment a drag starts, the tab itself lifts off the bar (a picture of it, slightly larger, with a
// shadow) and follows the mouse until it is dropped (kexsuite::tabDragged); then it flies to where the tab
// landed (its new place in the bar, the view it went to, or back home when the drop did nothing) and settles
// into the real tab there. Nothing fades: things appear, move and land, on a spring (as macOS and iOS move things),
// so the eye can follow each piece from where it was to where it went.
//
// A press on a tab that isn't the active one only picks it up: the view switches to it when the click ends
// without a drag (kexsuite::tabClickOnRelease, read by the core's tab bar), so a tab can be dragged to another
// view without its own view showing it first.
//
// When a drop changes the layout (a view opens beside another, or the last tab leaves a view and it closes) the
// views glide to their new places instead of jumping (kexsuite::viewsMorph): the core has them pictured before
// and after, and a layered window over the editing area plays the change, each view's picture anchored at its
// moving top-left corner as a window being resized shows, a new view coming in from the side it opens on. A view
// shows its new content from the start: cut to its moving frame where the picture is big enough, scaled into it
// where the view showed another document and gets smaller.
#include "Effects.h"
#include <cmath>

namespace kex {

namespace {

const UINT_PTR TIMER_FRAME = 1;
const double GLIDE_MS = 120;
const BYTE PREVIEW_ALPHA = 110;
const UINT_PTR TIMER_LIFT = 2;
const double LIFT_MS = 130, FLY_MS = 230, MORPH_MS = 300;
const UINT WM_LIFT_RELEASED = WM_APP + 71;   // the drag ended and no drop target claimed the tab: it flies home
const double LIFT_SCALE = 1.06;
SnapStats s_stats;
double s_stretch = 1.0;   // what the designed times are multiplied by: the snapping's own speed and the speed for all

RECT lerpRect(const RECT& a, const RECT& b, double t)
{
    auto l = [t](LONG x, LONG y) { return static_cast<LONG>(x + (y - x) * t + (y >= x ? 0.5 : -0.5)); };
    return RECT{ l(a.left, b.left), l(a.top, b.top), l(a.right, b.right), l(a.bottom, b.bottom) };
}

// The dragged tab, lifted off the bar: a picture of it in a click-through window that follows the mouse.
class TabLift {
public:
    void create()
    {
        static bool registered = false;
        if (!registered)
        {
            WNDCLASSW wc{};
            wc.lpfnWndProc = proc; wc.hInstance = hInst; wc.lpszClassName = L"KexSuiteTabLift";
            wc.style = CS_DROPSHADOW;   // Windows' own shadow, as under a menu
            wc.hCursor = ::LoadCursor(nullptr, IDC_ARROW);
            registered = ::RegisterClassW(&wc) != 0 || ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }
        _wnd = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"KexSuiteTabLift", L"KEX dragged tab", WS_POPUP, 0, 0, 1, 1, npp._nppHandle, nullptr, hInst, nullptr);
        if (_wnd) { ::SetWindowLongPtrW(_wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this)); ::SetLayeredWindowAttributes(_wnd, 0, 255, LWA_ALPHA); }
    }

    void destroy()
    {
        drop();
        if (_wnd) { ::DestroyWindow(_wnd); _wnd = nullptr; }
        freeImage();
    }

    void start(HWND tabBar, bool animate, int index)
    {
        if (!_wnd || !tabBar) return;
        // the tab pressed (which may not be the active one: a press only picks it up)
        const int idx = index >= 0 ? index : static_cast<int>(::SendMessageW(tabBar, TCM_GETCURSEL, 0, 0));
        TCITEMW item{};
        item.mask = TCIF_PARAM;
        _buffer = ::SendMessageW(tabBar, TCM_GETITEMW, idx, reinterpret_cast<LPARAM>(&item)) ? item.lParam : 0;
        stopFlying();
        RECT r{};
        if (idx < 0 || !::SendMessageW(tabBar, TCM_GETITEMRECT, idx, reinterpret_cast<LPARAM>(&r))) return;
        ::MapWindowPoints(tabBar, nullptr, reinterpret_cast<POINT*>(&r), 2);
        RECT bar; ::GetWindowRect(tabBar, &bar);
        ::IntersectRect(&r, &r, &bar);
        if (r.right - r.left < 4 || r.bottom - r.top < 4) return;
        // what the tab looks like on screen right now (CAPTUREBLT: the window may be layered, as with the glass)
        freeImage();
        _w = r.right - r.left; _h = r.bottom - r.top;
        HDC screen = ::GetDC(nullptr);
        _dc = ::CreateCompatibleDC(screen);
        _bmp = ::CreateCompatibleBitmap(screen, _w, _h);
        _old = ::SelectObject(_dc, _bmp);
        ::BitBlt(_dc, 0, 0, _w, _h, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
        ::ReleaseDC(nullptr, screen);
        // the point grabbed: under the cursor, on the tab (a quick pull may only start the drag once the cursor is well
        // out of the tab bar, and the tab still comes to the cursor)
        POINT c; ::GetCursorPos(&c);
        _grab = POINT{ std::clamp<LONG>(c.x - r.left, 0, _w - 1), std::clamp<LONG>(c.y - r.top, 0, _h - 1) };
        _home = r;
        _bar = tabBar;
        _animate = animate;
        _start = nowMs();
        _overTabs = true;
        _shown = true;
        ++s_stats.lifts;
        ::InvalidateRect(_wnd, nullptr, FALSE);
        frame();
        ::ShowWindow(_wnd, SW_SHOWNOACTIVATE);
        ::SetTimer(_wnd, TIMER_LIFT, 15, nullptr);
    }

    void follow(bool overTabs)
    {
        if (!_shown) return;
        _overTabs = overTabs;
        frame();
    }

    // The drag is over: the tab flies to where it landed, unless a drop target says where first (flyTo).
    void released(HWND tabBar, int index)
    {
        if (!_shown || _flying) return;
        _releasedBar = tabBar;
        _releasedIndex = index;
        _awaitingTarget = true;
        ::PostMessageW(_wnd, WM_LIFT_RELEASED, 0, 0);
    }

    // where the tab went: it flies there, settling into the real tab
    void flyTo(const RECT& target)
    {
        if (!_shown) return;
        _awaitingTarget = false;
        if (!_animate || target.right - target.left < 4 || target.bottom - target.top < 4) { drop(); return; }
        RECT now{}; ::GetWindowRect(_wnd, &now);
        _flyFrom = now;
        _flyTo = target;
        _flyStart = nowMs();
        _flying = true;
        ++s_stats.flights;
        ::SetTimer(_wnd, TIMER_LIFT, 10, nullptr);
        frame();
    }

    // nothing claimed it: back to its place in the bar it was dragged from (the drop did nothing, or it moved in the
    // bar); gone where it is when its tab is gone (a window of its own, another Notepad++, which opens right there)
    void settleHome()
    {
        if (!_awaitingTarget) return;
        _awaitingTarget = false;
        RECT r{};
        if (_releasedBar && ::IsWindow(_releasedBar) && tabRectOf(_releasedBar, _releasedIndex, _buffer, r)) flyTo(r);
        else drop();
    }

    void drop()
    {
        if (!_shown) return;
        stopFlying();
        ::KillTimer(_wnd, TIMER_LIFT);
        ::ShowWindow(_wnd, SW_HIDE);
        _shown = false;
        s_stats.lifted = false;
    }

    void frame()
    {
        if (!_shown) return;
        if (_flying) { flyFrame(); return; }
        // Esc while the tab is lifted (also before any snap preview shows): let go of the tab, as the preview does
        if (!_awaitingTarget && (::GetAsyncKeyState(VK_ESCAPE) & 0x8000) && _bar && ::GetCapture() == _bar)
        {
            ::ReleaseCapture();   // the tab bar sees its capture end and drops nothing: the tab flies home
            ++s_stats.cancels;
            log(L"tab lift: drag cancelled with Esc");
            return;
        }
        const double t = _animate ? std::min(1.0, (nowMs() - _start) / (LIFT_MS * s_stretch)) : 1.0;
        const double e = springOut(t);   // picked up at once, rising off the bar
        const double scale = 1 + (LIFT_SCALE - 1) * e;
        const int lift = static_cast<int>(::MulDiv(3, dpiOf(_wnd), 96) * e + 0.5);
        const int w = static_cast<int>(_w * scale + 0.5), h = static_cast<int>(_h * scale + 0.5);
        POINT c; ::GetCursorPos(&c);
        // the point that was grabbed stays under the mouse; along the tab bar the tab slides in its row
        int x = c.x - static_cast<int>(_grab.x * scale + 0.5);
        int y = c.y - static_cast<int>(_grab.y * scale + 0.5) - lift;
        if (_overTabs) y = _home.top - (h - _h) / 2 - lift;
        ::SetWindowPos(_wnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
        if (w != _cw || h != _ch) { _cw = w; _ch = h; ::InvalidateRect(_wnd, nullptr, FALSE); }
        s_stats.lifted = true;
        s_stats.lift = RECT{ x, y, x + w, y + h };
        if (t >= 1) ::SetTimer(_wnd, TIMER_LIFT, 50, nullptr);   // settled: the drag moves it
    }

    HWND wnd() const { return _wnd; }

    // where tab `index` of a bar shows on screen, if it is still the tab of `buffer` (it may have moved: look for it)
    static bool tabRectOf(HWND bar, int index, LPARAM buffer, RECT& out)
    {
        const int n = static_cast<int>(::SendMessageW(bar, TCM_GETITEMCOUNT, 0, 0));
        int found = -1;
        for (int i = 0; i < n && found < 0; ++i)
        {
            const int k = (index >= 0 && index < n) ? (index + i) % n : i;   // the likely place first
            TCITEMW item{};
            item.mask = TCIF_PARAM;
            if (::SendMessageW(bar, TCM_GETITEMW, k, reinterpret_cast<LPARAM>(&item)) && (!buffer || item.lParam == buffer)) found = k;
        }
        if (found < 0 || !::SendMessageW(bar, TCM_GETITEMRECT, found, reinterpret_cast<LPARAM>(&out))) return false;
        ::MapWindowPoints(bar, nullptr, reinterpret_cast<POINT*>(&out), 2);
        RECT vis; ::GetWindowRect(bar, &vis);
        return ::IntersectRect(&out, &out, &vis) && ::IsWindowVisible(bar);
    }

    LPARAM buffer() const { return _buffer; }
    RECT rect() const { RECT r{}; if (_shown && !_flying) ::GetWindowRect(_wnd, &r); return r; }

private:
    void stopFlying() { _flying = false; _awaitingTarget = false; }

    // the flight to where the tab landed: a critically damped spring for the place and size, down to the real tab's
    // own size on top of it, where the picture goes and the tab itself is left
    void flyFrame()
    {
        const double t = std::min(1.0, (nowMs() - _flyStart) / (FLY_MS * s_stretch));
        const RECT r = lerpRect(_flyFrom, _flyTo, springOut(t));
        const int w = std::max(1L, r.right - r.left), h = std::max(1L, r.bottom - r.top);
        ::SetWindowPos(_wnd, HWND_TOPMOST, r.left, r.top, w, h, SWP_NOACTIVATE);
        if (w != _cw || h != _ch) { _cw = w; _ch = h; ::InvalidateRect(_wnd, nullptr, FALSE); }
        s_stats.lift = r;
        if (t >= 1) drop();
    }

    void freeImage()
    {
        if (_dc) { ::SelectObject(_dc, _old); ::DeleteDC(_dc); _dc = nullptr; }
        if (_bmp) { ::DeleteObject(_bmp); _bmp = nullptr; }
    }

    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        TabLift* self = reinterpret_cast<TabLift*>(::GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (m)
        {
        case WM_TIMER:
            if (w == TIMER_LIFT && self) { try { self->frame(); } catch (...) {} }
            return 0;
        case WM_LIFT_RELEASED:
            if (self) { try { self->settleHome(); } catch (...) {} }
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps; HDC dc = ::BeginPaint(h, &ps);
            RECT rc; ::GetClientRect(h, &rc);
            if (self && self->_dc)
            {
                ::SetStretchBltMode(dc, HALFTONE);
                ::SetBrushOrgEx(dc, 0, 0, nullptr);
                ::StretchBlt(dc, 0, 0, rc.right, rc.bottom, self->_dc, 0, 0, self->_w, self->_h, SRCCOPY);
            }
            HBRUSH edge = ::CreateSolidBrush(::GetSysColor(COLOR_HIGHLIGHT));   // picked up: an accent outline
            ::FrameRect(dc, &rc, edge);
            ::DeleteObject(edge);
            ::EndPaint(h, &ps);
            return 0;
        }
        }
        return ::DefWindowProcW(h, m, w, l);
    }

    HWND _wnd = nullptr, _bar = nullptr;
    HDC _dc = nullptr;
    HBITMAP _bmp = nullptr;
    HGDIOBJ _old = nullptr;
    int _w = 0, _h = 0, _cw = 0, _ch = 0;
    POINT _grab{};
    RECT _home{};
    bool _shown = false, _animate = true, _overTabs = true;
    double _start = 0;
    // after the drag: the flight to where the tab landed
    LPARAM _buffer = 0;              // the dragged tab's document (its tab item's data)
    bool _flying = false, _awaitingTarget = false;
    HWND _releasedBar = nullptr;
    int _releasedIndex = -1;
    RECT _flyFrom{}, _flyTo{};
    double _flyStart = 0;
};

// The views gliding from one layout to the next after a drop (see the top of the file).
class ViewMorph {
public:
    ~ViewMorph() { stop(); if (_wnd) ::DestroyWindow(_wnd); }

    // before the core changes anything: picture every view where it is, and cover the editing area with that picture
    void before()
    {
        stop();
        _ok = false;
        if (!fx::animationsOn()) { ++s_stats.morphSkipped; return; }
        _area = RECT{};
        for (int v = 0; v < views.count(); ++v)
        {
            _old[v] = paneRect(v);
            _oldDoc[v] = views.visible(v) ? views.bufferId(v, views.currentIndex(v)) : 0;
            if (!::IsRectEmpty(&_old[v])) ::UnionRect(&_area, &_area, &_old[v]);
        }
        if (::IsRectEmpty(&_area) || !picture(_before)) { ++s_stats.morphSkipped; return; }
        if (!_wnd) _wnd = createOverlayWindow(npp._nppHandle, false, L"KEX views gliding");
        if (!_wnd) return;
        // the editing area as it is, at once, so the change underneath can't be seen
        if (!_frame.ensure(_area.right - _area.left, _area.bottom - _area.top)) return;
        copyRect(_frame, _before, RECT{ 0, 0, _frame.w, _frame.h }, RECT{ 0, 0, _frame.w, _frame.h });
        present();
        ::SetWindowPos(_wnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
        _ok = true;
    }

    // the core has made the change: picture the views again and play the glide (nothing to play: the cover goes)
    void after()
    {
        if (!_ok) return;
        _ok = false;
        ::RedrawWindow(npp._nppHandle, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        RECT area{};
        bool changed = false;
        for (int v = 0; v < views.count(); ++v)
        {
            _new[v] = paneRect(v);
            if (!::IsRectEmpty(&_new[v])) ::UnionRect(&area, &area, &_new[v]);
            changed = changed || !::EqualRect(&_old[v], &_new[v]);
        }
        if (!changed || !::EqualRect(&area, &_area) || !picture(_after)) { hide(); ++s_stats.morphSkipped; return; }
        for (int v = 0; v < views.count(); ++v)
        {
            // a view that opens comes in from the side of the editing area it opens on; one that closes goes out that way
            // how it shows while it moves: growing (or opening), its new self cut to its frame; getting smaller, as it
            // showed the same document, or its new document scaled into the frame
            const bool grows = _new[v].right - _new[v].left >= _old[v].right - _old[v].left && _new[v].bottom - _new[v].top >= _old[v].bottom - _old[v].top;
            const bool sameDoc = !::IsRectEmpty(&_old[v]) && views.bufferId(v, views.currentIndex(v)) == _oldDoc[v];
            _fill[v] = grows || ::IsRectEmpty(&_old[v]) ? Fill::cutNew : sameDoc ? Fill::cutOld : Fill::scaleNew;
            if (::IsRectEmpty(&_old[v]) && !::IsRectEmpty(&_new[v])) _old[v] = collapsed(_new[v]);
            else if (!::IsRectEmpty(&_old[v]) && ::IsRectEmpty(&_new[v])) _gone[v] = collapsed(_old[v]);
            else _gone[v] = RECT{};
        }
        _start = nowMs();
        _ms = MORPH_MS * s_stretch;
        _running = true;
        ++s_stats.morphs;
        s_stats.morphing = true;
        s_morph = this;
        ::SetTimer(_wnd, 1, 10, tick);
        frame();
    }

    void frame()
    {
        if (!_running) return;
        const double t = std::min(1.0, (nowMs() - _start) / _ms);
        const double p = springOut(t);
        // the new layout underneath (the splitters, anything the views don't cover), then each view where it is now
        copyRect(_frame, _after, RECT{ 0, 0, _frame.w, _frame.h }, RECT{ 0, 0, _frame.w, _frame.h });
        for (int v = 0; v < views.count(); ++v)
        {
            if (::IsRectEmpty(&_new[v]))
            {
                // closing: its old picture, pushed out towards its side as its neighbour takes the room
                if (!::IsRectEmpty(&_old[v])) copyRect(_frame, _before, local(lerpRect(_old[v], _gone[v], p)), local(_old[v]));
                continue;
            }
            const RECT r = local(lerpRect(_old[v], _new[v], p));
            switch (_fill[v])
            {
            case Fill::cutNew: copyRect(_frame, _after, r, local(_new[v])); break;
            case Fill::cutOld: copyRect(_frame, _before, r, local(_old[v])); break;
            case Fill::scaleNew: stretchRect(_frame, _after, r, local(_new[v])); break;
            }
        }
        present();
        ++s_stats.morphFrames;
        if (t >= 1) hide();
    }

    static ViewMorph* s_morph;

private:
    static void CALLBACK tick(HWND, UINT, UINT_PTR, DWORD)
    {
        try { if (s_morph) s_morph->frame(); }
        catch (...) { log(L"tab snapping: exception while the views glide"); }
    }

    // a view's whole pane (its tab control spans it) on screen, empty when it isn't docked in the main window
    static RECT paneRect(int v)
    {
        RECT r{};
        HWND bar = views.tabBar(v);
        if (!views.visible(v) || !bar || !::IsWindowVisible(bar) || views.host(v) != npp._nppHandle) return r;
        ::GetWindowRect(bar, &r);
        return r;
    }

    // a rectangle squeezed to nothing against the edge of the editing area it touches (the far one: the side a view
    // opens on)
    RECT collapsed(const RECT& r) const
    {
        RECT c = r;
        if (r.right >= _area.right && r.left > _area.left) c.left = c.right;
        else if (r.left <= _area.left && r.right < _area.right) c.right = c.left;
        else if (r.bottom >= _area.bottom && r.top > _area.top) c.top = c.bottom;
        else c.bottom = c.top;
        return c;
    }

    RECT local(const RECT& r) const { return RECT{ r.left - _area.left, r.top - _area.top, r.right - _area.left, r.bottom - _area.top }; }

    // the editing area as Notepad++ draws it (PrintWindow: the window's own pixels, whatever covers it on screen)
    bool picture(Surface& s)
    {
        RECT win{}; ::GetWindowRect(npp._nppHandle, &win);
        const int w = win.right - win.left, h = win.bottom - win.top;
        if (w <= 0 || h <= 0 || !_whole.ensure(w, h)) return false;
        if (!::PrintWindow(npp._nppHandle, _whole.dc, 2 /* PW_RENDERFULLCONTENT */)) return false;
        const int aw = _area.right - _area.left, ah = _area.bottom - _area.top;
        if (!s.ensure(aw, ah)) return false;
        ::BitBlt(s.dc, 0, 0, aw, ah, _whole.dc, _area.left - win.left, _area.top - win.top, SRCCOPY);
        makeOpaque(s, RECT{ 0, 0, aw, ah });
        return true;
    }

    // part of a picture into the frame: the picture's rectangle `from` with its top-left at r's top-left, cut to r
    static void copyRect(Surface& dst, const Surface& src, RECT r, const RECT& from)
    {
        const RECT clip{ 0, 0, dst.w, dst.h };
        RECT in{};
        if (!::IntersectRect(&in, &r, &clip)) return;
        const int fx = from.left + in.left - r.left, fy = from.top + in.top - r.top;
        if (fx < 0 || fy < 0) return;
        const int w = std::min({ static_cast<int>(in.right - in.left), static_cast<int>(from.right) - fx, src.w - fx });
        const int h = std::min({ static_cast<int>(in.bottom - in.top), static_cast<int>(from.bottom) - fy, src.h - fy });
        for (int y = 0; y < h; ++y)
            memcpy(dst.px + static_cast<size_t>(in.top + y) * dst.stride + in.left,
                   src.px + static_cast<size_t>(fy + y) * src.stride + fx, static_cast<size_t>(std::max(0, w)) * 4);
    }

    // the picture's rectangle `from` scaled into r (plain pixel picking: it only shows while it moves)
    static void stretchRect(Surface& dst, const Surface& src, const RECT& r, const RECT& from)
    {
        if (r.right <= r.left || r.bottom <= r.top) return;
        ::SetStretchBltMode(dst.dc, COLORONCOLOR);
        ::StretchBlt(dst.dc, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     src.dc, from.left, from.top, from.right - from.left, from.bottom - from.top, SRCCOPY);
        makeOpaque(dst, r);
    }

    void present()
    {
        pushLayered(_wnd, _frame, POINT{ _area.left, _area.top }, SIZE{ _frame.w, _frame.h });
    }

    void hide()
    {
        stop();
        if (_wnd) ::ShowWindow(_wnd, SW_HIDE);
        // the pictures are as big as the editing area: let them go until the next drop
        _whole.release(); _before.release(); _after.release(); _frame.release();
    }

    void stop()
    {
        if (_wnd) ::KillTimer(_wnd, 1);
        _running = false;
        s_stats.morphing = false;
        if (s_morph == this) s_morph = nullptr;
    }

    HWND _wnd = nullptr;
    Surface _whole, _before, _after, _frame;
    RECT _area{}, _old[4]{}, _new[4]{}, _gone[4]{};
    intptr_t _oldDoc[4]{};          // the document each view showed before
    enum class Fill { cutNew, cutOld, scaleNew };
    Fill _fill[4]{};
    bool _ok = false, _running = false;
    double _start = 0, _ms = MORPH_MS;
};
ViewMorph* ViewMorph::s_morph = nullptr;

class TabSnap;
TabSnap* s_snap = nullptr;

class TabSnap : public Module {
public:
    const wchar_t* key() const override { return L"TabSnap"; }
    const wchar_t* title() const override { return L"Tab snapping"; }

    void loadOptions() override
    {
        _animate = settings.getInt(key(), L"Animate", 1) != 0;
        _liftOn = settings.getInt(key(), L"LiftTab", 1) != 0;
        _clickOnRelease = settings.getInt(key(), L"SwitchOnRelease", 1) != 0;
        _glideViews = settings.getInt(key(), L"GlideViews", 1) != 0;
        s_stretch = animStretch(animSpeed(key(), kSpeedSnap));
    }

    bool selfCheck(std::wstring& why) override
    {
        // the targets come from the KEX core (NPPM_INTERNAL_KEX_TABDRAG from the tab bars)
        if (!views.patched()) { why = L"needs the KEX four-view Notepad++"; return false; }
        return true;
    }

    bool enable() override
    {
        loadOptions();
        static bool registered = false;
        if (!registered)
        {
            WNDCLASSW wc{};
            wc.lpfnWndProc = proc; wc.hInstance = hInst; wc.lpszClassName = L"KexSuiteSnapPreview";
            wc.hCursor = ::LoadCursor(nullptr, IDC_ARROW);
            registered = ::RegisterClassW(&wc) != 0 || ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }
        // click-through (WindowFromPoint looks past it), never activated, above the views it covers
        _wnd = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"KexSuiteSnapPreview", L"KEX tab snapping", WS_POPUP, 0, 0, 1, 1, npp._nppHandle, nullptr, hInst, nullptr);
        if (!_wnd) return false;
        ::SetLayeredWindowAttributes(_wnd, 0, PREVIEW_ALPHA, LWA_ALPHA);
        _lift.create();
        s_snap = this;
        return true;
    }

    void disable() override
    {
        hide();
        _lift.destroy();
        if (_wnd) { ::DestroyWindow(_wnd); _wnd = nullptr; }
        if (s_snap == this) s_snap = nullptr;
        s_stats = SnapStats();
    }

    void preview(const RECT* rc)
    {
        if (!_wnd) return;
        if (!rc) { hide(); return; }
        const int inset = ::MulDiv(5, dpiOf(npp._nppHandle), 96);   // a little margin, like Windows' snap zones
        RECT to = *rc;
        if (to.right - to.left > 4 * inset && to.bottom - to.top > 4 * inset) ::InflateRect(&to, -inset, -inset);
        s_stats.target = *rc;
        if (!_shown)
        {
            _to = to;
            _start = nowMs();
            // it grows out of the tab being dragged (or, without the lifted tab, out of the middle of the target)
            const RECT tab = _lift.rect();
            if (!_animate) _from = to;
            else if (!::IsRectEmpty(&tab)) _from = tab;
            else
            {
                const LONG dx = (to.right - to.left) / 12, dy = (to.bottom - to.top) / 12;
                _from = RECT{ to.left + dx, to.top + dy, to.right - dx, to.bottom - dy };
            }
            _cur = RECT{};
            _shown = true;
            ++s_stats.shows;
            place(_from);
            ::ShowWindow(_wnd, SW_SHOWNOACTIVATE);
            ::SetTimer(_wnd, TIMER_FRAME, 15, nullptr);
            frame();
        }
        else if (!::EqualRect(&to, &_to))
        {
            _from = _cur;
            _to = to;
            _start = nowMs();
            ++s_stats.moves;
            frame();
        }
    }

    void dragged(HWND tabBar, int state, int index)
    {
        switch (state)
        {
        case 3: if (_liftOn) _lift.start(tabBar, _animate, index); break;   // KEX_TABDRAG_STARTED
        case 1: _lift.follow(false); break;                                 // KEX_TABDRAG_MOVED
        case 2: _lift.follow(true); break;                                  // KEX_TABDRAG_OVERTABS
        default: _lift.released(tabBar, index); break;                      // KEX_TABDRAG_ENDED
        }
    }

    // a drop is changing the views: the glide, and the lifted tab flies to its place in the view it went to
    void morph(int phase, int target)
    {
        if (phase == KEX_MORPH_BEFORE) { if (_glideViews) _views.before(); return; }
        if (_glideViews) _views.after();
        RECT r{};
        HWND bar = views.tabBar(target);
        if (bar && TabLift::tabRectOf(bar, views.currentIndex(target), _lift.buffer(), r)) _lift.flyTo(r);
    }

    bool clickOnRelease() const { return _clickOnRelease; }

    void frame()
    {
        if (!_shown) return;
        // Esc while dragging: let go of the tab (the tab bar sees its capture end and drops nothing)
        if (::GetAsyncKeyState(VK_ESCAPE) & 0x8000)
        {
            HWND cap = ::GetCapture();
            wchar_t cls[64] = {};
            if (cap) ::GetClassNameW(cap, cls, 63);
            hide();
            if (cap && ::lstrcmpiW(cls, WC_TABCONTROLW) == 0) ::ReleaseCapture();
            ++s_stats.cancels;
            log(L"tab snapping: drag cancelled with Esc");
            return;
        }
        const double t = _animate ? std::min(1.0, (nowMs() - _start) / (GLIDE_MS * s_stretch)) : 1.0;
        place(lerpRect(_from, _to, springOut(t)));
    }

    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        switch (m)
        {
        case WM_TIMER:
            if (w == TIMER_FRAME && s_snap) { try { s_snap->frame(); } catch (...) {} }
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps; HDC dc = ::BeginPaint(h, &ps);
            RECT rc; ::GetClientRect(h, &rc);
            const int dpi = dpiOf(h);
            const COLORREF accent = ::GetSysColor(COLOR_HIGHLIGHT);
            HBRUSH fill = ::CreateSolidBrush(mixColour(accent, RGB(255, 255, 255), 0.45));
            HPEN pen = ::CreatePen(PS_INSIDEFRAME, std::max(2, ::MulDiv(3, dpi, 96)), accent);
            HGDIOBJ ob = ::SelectObject(dc, fill), op = ::SelectObject(dc, pen);
            const int r = ::MulDiv(12, dpi, 96);
            ::RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, r, r);
            ::SelectObject(dc, ob); ::SelectObject(dc, op);
            ::DeleteObject(fill); ::DeleteObject(pen);
            ::EndPaint(h, &ps);
            return 0;
        }
        }
        return ::DefWindowProcW(h, m, w, l);
    }

private:
    void place(const RECT& rc)
    {
        const int w = std::max(1L, rc.right - rc.left), h = std::max(1L, rc.bottom - rc.top);
        const bool resized = (w != _cur.right - _cur.left) || (h != _cur.bottom - _cur.top);
        const bool moved = resized || rc.left != _cur.left || rc.top != _cur.top;
        if (moved)
        {
            ::SetWindowPos(_wnd, HWND_TOPMOST, rc.left, rc.top, w, h, SWP_NOACTIVATE | (resized ? 0 : SWP_NOSIZE));
            if (resized)
            {
                const int r = ::MulDiv(12, dpiOf(_wnd), 96);
                ::SetWindowRgn(_wnd, ::CreateRoundRectRgn(0, 0, w + 1, h + 1, r, r), TRUE);
                ::InvalidateRect(_wnd, nullptr, FALSE);
            }
            _cur = rc;
        }
        if (!_animate || ::EqualRect(&_cur, &_to))
            ::SetTimer(_wnd, TIMER_FRAME, 50, nullptr);   // settled: only watch for Esc
        else
            ::SetTimer(_wnd, TIMER_FRAME, 15, nullptr);
        s_stats.visible = true;
        s_stats.window = _cur;
    }

    void hide()
    {
        if (!_wnd || !_shown) return;
        ::KillTimer(_wnd, TIMER_FRAME);
        ::ShowWindow(_wnd, SW_HIDE);
        _shown = false;
        s_stats.visible = false;
    }

    HWND _wnd = nullptr;
    TabLift _lift;
    ViewMorph _views;
    bool _animate = true, _shown = false, _liftOn = true, _clickOnRelease = true, _glideViews = true;
    RECT _from{}, _to{}, _cur{};
    double _start = 0;
};

} // namespace

Module* createTabSnap() { return new TabSnap(); }
SnapStats snapStats()
{
    SnapStats st = s_stats;
    st.glideMs = static_cast<int>(std::lround(GLIDE_MS * s_stretch));
    return st;
}

} // namespace kex

namespace kexsuite {

bool tabSnapOn()
{
    kex::Module* m = kex::modules[kex::M_SNAP];
    return m && m->isEnabled();
}

void tabDragged(HWND tabBar, int state, int tabIndex)
{
    try { if (kex::s_snap) kex::s_snap->dragged(tabBar, state, tabIndex); }
    catch (...) { kex::log(L"tab snapping: exception while lifting the tab"); }
}

bool tabClickOnRelease()
{
    return tabSnapOn() && kex::s_snap && kex::s_snap->clickOnRelease();
}

void viewsMorph(int phase, int targetView)
{
    try { if (kex::s_snap) kex::s_snap->morph(phase, targetView); }
    catch (...) { kex::log(L"tab snapping: exception while the views change"); }
}

void tabSnapPreview(const RECT* screenRect)
{
    try { if (kex::s_snap) kex::s_snap->preview(screenRect); }
    catch (...) { kex::log(L"tab snapping: exception while drawing the preview"); }
}

} // namespace kexsuite
