// Overlay.h - per-pixel-alpha layered windows and a tiny software sprite renderer.
#pragma once
#include "KexSuite.h"
#include <cmath>

namespace kex {

// A 32-bit premultiplied BGRA DIB section that grows on demand.
struct Surface {
    int w = 0, h = 0, stride = 0, capH = 0;
    uint32_t* px = nullptr;
    HBITMAP bmp = nullptr;
    HDC dc = nullptr;
    HGDIOBJ old = nullptr;
    bool ensure(int width, int height);
    void clear();
    void release();
    ~Surface() { release(); }
};

struct Sprite {
    int w = 0, h = 0;
    std::vector<uint32_t> px;   // premultiplied BGRA
};

struct TextRun {
    std::wstring text;
    int dx = 0;                 // x offset inside the sprite (before padding)
    COLORREF color = 0;
    HFONT font = nullptr;
};

// Click-through, non-activating layered popup. owner may be null (then it is topmost).
HWND createOverlayWindow(HWND owner, bool topmost, const wchar_t* title);
// Push the top-left (size.cx x size.cy) part of the surface to the layered window at screen pos.
bool pushLayered(HWND wnd, Surface& s, POINT pos, SIZE size);

// Render text runs into a premultiplied sprite of the given size, baseline at y = baseline.
bool renderRuns(Sprite& out, const std::vector<TextRun>& runs, int w, int h, int baseline, int pad);

// Composite a sprite rotated by angle (radians) and scaled by sx, sy with its centre at (cx, cy) in surface coords.
void drawSprite(Surface& s, const Sprite& sp, float cx, float cy, float angle, float alpha, float sx = 1, float sy = 1);

// Anti-aliased (fractional-edge) rectangle fill, premultiplied "over".
void fillRectF(Surface& s, float l, float t, float r, float b, COLORREF c, float alpha);

// After GDI drew into part of a surface (it leaves the alpha byte alone): that part opaque again. Flushes GDI first.
inline void makeOpaque(Surface& s, RECT r)
{
    const RECT all{ 0, 0, s.w, s.h };
    if (!::IntersectRect(&r, &r, &all)) return;
    ::GdiFlush();
    for (LONG y = r.top; y < r.bottom; ++y)
    {
        uint32_t* row = s.px + static_cast<size_t>(y) * s.stride;
        for (LONG x = r.left; x < r.right; ++x) row[x] |= 0xFF000000u;
    }
}

// A critically damped spring from rest, settled (to 0.5 %) at u = 1: the glide of KEX's tab and view motions.
inline double springOut(double u)
{
    if (u <= 0) return 0;
    if (u >= 1) return 1;
    const double k = 7.43;
    return 1.0 - (1.0 + k * u) * std::exp(-k * u);
}

} // namespace kex
