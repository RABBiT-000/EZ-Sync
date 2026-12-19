// ui_core.h - shared, performance-oriented UI core for the widgets.
//  * One persistent 32-bit back buffer + one persistent GDI+ context per window (no per-frame allocations)
//  * Dirty-rectangle repainting: only the invalidated area is redrawn, premultiplied and pushed to the screen
//  * Per-pixel-alpha rounded window corners from a tiny cached corner tile (no full-window mask)
//  * Window opacity handled by the compositor (UpdateLayeredWindowIndirect constant alpha): changing it never repaints
#pragma once
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shlobj.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cwchar>
using std::min;
using std::max;
#include <gdiplus.h>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "gdiplus.lib")
#endif

// ------------------------------------------------------------------ appearance settings shared by all widgets
struct UiCfg {
    int opacity = 94;                                   // percent 20..100
    bool dark = true;
    COLORREF bgD = RGB(30, 32, 40), fgD = RGB(236, 238, 244), bgL = RGB(246, 247, 251), fgL = RGB(28, 30, 38);
    COLORREF accent = RGB(0, 132, 255);
    wchar_t font[LF_FACESIZE] = L"Segoe UI";
    int fontPt = 10; bool bold = false, italic = false;
    bool topmost = true;
};
static UiCfg g_ui;

static int g_dpi = 96;
static inline int S(int v) { return MulDiv(v, g_dpi, 96); }
static inline COLORREF Mix(COLORREF a, COLORREF b, int pct) {
    return RGB((GetRValue(a) * (100 - pct) + GetRValue(b) * pct) / 100,
               (GetGValue(a) * (100 - pct) + GetGValue(b) * pct) / 100,
               (GetBValue(a) * (100 - pct) + GetBValue(b) * pct) / 100);
}

// ------------------------------------------------------------------ fonts / metrics
static HFONT g_fMain, g_fSmall, g_fTitle, g_fSym;
static int g_lineH = 16, g_smallH = 12;

static HFONT MkFont(const wchar_t* face, int pt, bool bold, bool italic) {
    return CreateFontW(-MulDiv(pt, g_dpi, 72), 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, italic, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}
static void RebuildFonts() {
    for (HFONT* f : { &g_fMain, &g_fSmall, &g_fTitle, &g_fSym }) if (*f) { DeleteObject(*f); *f = NULL; }
    g_fMain = MkFont(g_ui.font, g_ui.fontPt, g_ui.bold, g_ui.italic);
    g_fSmall = MkFont(g_ui.font, std::max(6, g_ui.fontPt * 4 / 5), false, g_ui.italic);
    g_fTitle = MkFont(g_ui.font, g_ui.fontPt, true, false);
    g_fSym = MkFont(L"Segoe UI Symbol", g_ui.fontPt, false, false);
    HDC dc = CreateCompatibleDC(NULL); TEXTMETRICW tm;
    SelectObject(dc, g_fMain); GetTextMetricsW(dc, &tm); g_lineH = tm.tmHeight;
    SelectObject(dc, g_fSmall); GetTextMetricsW(dc, &tm); g_smallH = tm.tmHeight;
    DeleteDC(dc);
}
static inline int HeaderH() { return g_lineH + g_smallH + S(18); }
static inline int RowH() { return g_lineH + g_smallH + S(16); }
static inline RECT BtnRectAt(int W, int hh, int i) {   // 0 = gear, 1 = close
    int sz = S(26), top = (hh - sz) / 2, right = W - S(8);
    int left = i == 1 ? right - sz : right - 2 * sz - S(2);
    return { left, top, left + sz, top + sz };
}
static void InvHeader(HWND h) { RECT c; GetClientRect(h, &c); c.bottom = HeaderH(); InvalidateRect(h, &c, FALSE); }

// ------------------------------------------------------------------ theme
struct Theme { COLORREF bg, fg, ac, dim, hdr, line, border; };
static Theme TH() {
    Theme t;
    t.bg = g_ui.dark ? g_ui.bgD : g_ui.bgL;
    t.fg = g_ui.dark ? g_ui.fgD : g_ui.fgL;
    t.ac = g_ui.accent;
    t.dim = Mix(t.fg, t.bg, 42);
    t.hdr = Mix(t.bg, t.fg, 6);
    t.line = Mix(t.bg, t.fg, 14);
    t.border = Mix(t.bg, t.fg, 22);
    return t;
}

// ------------------------------------------------------------------ layered window surface
static ULONG_PTR g_gdipToken = 0;

struct Layer {
    HDC dc = NULL; HBITMAP bm = NULL; HGDIOBJ old = NULL; DWORD* bits = NULL; int W = 0, H = 0;
    Gdiplus::Graphics* g = NULL; bool full = true;
    void Free() {
        delete g; g = NULL;
        if (dc) { SelectObject(dc, old); DeleteDC(dc); dc = NULL; }
        if (bm) { DeleteObject(bm); bm = NULL; }
        bits = NULL; W = H = 0;
    }
    bool Ensure(int w, int h) {                          // returns true when the surface was (re)created
        if (dc && w == W && h == H) return false;
        Free();
        dc = CreateCompatibleDC(NULL);
        BITMAPINFO bi = {}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, NULL, 0);
        old = SelectObject(dc, bm); W = w; H = h;
        SetBkMode(dc, TRANSPARENT);
        g = new Gdiplus::Graphics(dc); g->SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        full = true; return true;
    }
};

// corner alpha tile (top-left quadrant of the rounded window shape), computed once per radius
static std::vector<BYTE> g_tile; static int g_tileD = 0;
static void EnsureTile(int D) {
    if (D == g_tileD) return; g_tileD = D;
    int R = (D + 1) / 2; g_tile.assign((size_t)R * R, 255);
    Gdiplus::Bitmap bmp(D, D, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&bmp); g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias); g.Clear(Gdiplus::Color(0, 0, 0, 0));
        Gdiplus::SolidBrush b(Gdiplus::Color(255, 255, 255, 255)); g.FillEllipse(&b, 0.0f, 0.0f, (float)D, (float)D);
    }
    Gdiplus::BitmapData bd; Gdiplus::Rect rc(0, 0, D, D);
    if (bmp.LockBits(&rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &bd) == Gdiplus::Ok) {
        for (int y = 0; y < R; y++) { const BYTE* row = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride; for (int x = 0; x < R; x++) g_tile[(size_t)y * R + x] = row[x * 4 + 3]; }
        bmp.UnlockBits(&bd);
    }
}

static inline unsigned D255(unsigned v) { v += 128; return (v + (v >> 8)) >> 8; }

// sets alpha for the dirty rectangle: opaque everywhere, anti-aliased (premultiplied) in the four rounded corners
static void FinalizeAlpha(Layer& L, const RECT& d) {
    int W = L.W, H = L.H;
    for (int y = d.top; y < d.bottom; y++) { DWORD* row = L.bits + (size_t)y * W; for (int x = d.left; x < d.right; x++) row[x] |= 0xFF000000u; }
    int D = S(14), R = (D + 1) / 2; if (W < 2 * R || H < 2 * R) return;
    EnsureTile(D);
    const RECT corners[4] = { { 0, 0, R, R }, { W - R, 0, W, R }, { 0, H - R, R, H }, { W - R, H - R, W, H } };
    for (int k = 0; k < 4; k++) {
        RECT c; if (!IntersectRect(&c, &corners[k], &d)) continue;
        for (int y = c.top; y < c.bottom; y++) {
            int ty = (k >= 2) ? H - 1 - y : y; DWORD* row = L.bits + (size_t)y * W;
            for (int x = c.left; x < c.right; x++) {
                int tx = (k & 1) ? W - 1 - x : x; unsigned a = g_tile[(size_t)ty * R + tx];
                if (a == 255) continue;
                DWORD p = row[x];
                row[x] = a == 0 ? 0 : ((a << 24) | (D255(((p >> 16) & 255) * a) << 16) | (D255(((p >> 8) & 255) * a) << 8) | D255((p & 255) * a));
            }
        }
    }
}

static void LayerPresent(Layer& L, HWND h, int opa255, const RECT* dirty) {
    POINT src = { 0, 0 }; SIZE sz = { L.W, L.H }; BLENDFUNCTION bf = { AC_SRC_OVER, 0, (BYTE)opa255, AC_SRC_ALPHA };
    UPDATELAYEREDWINDOWINFO u = {}; u.cbSize = sizeof u; u.hdcSrc = L.dc; u.pptSrc = &src; u.psize = &sz; u.pblend = &bf;
    u.dwFlags = ULW_ALPHA; u.prcDirty = dirty;
    UpdateLayeredWindowIndirect(h, &u);
}
// change window opacity without repainting anything
static void LayerSetOpacity(Layer& L, HWND h, int opa255) { if (L.dc) LayerPresent(L, h, opa255, NULL); }

struct LayerPaint {
    Layer& L; HWND h; PAINTSTRUCT ps; bool ok = false, full = false; HDC dc = NULL; int W = 0, H = 0, opa; RECT dirty = {};
    LayerPaint(Layer& l, HWND hw, int opacity255) : L(l), h(hw), opa(opacity255) {
        BeginPaint(h, &ps); RECT rc; GetClientRect(h, &rc); W = rc.right; H = rc.bottom;
        if (W <= 0 || H <= 0) return;
        bool re = L.Ensure(W, H);
        full = re || L.full || IsRectEmpty(&ps.rcPaint);
        RECT cl = { 0, 0, W, H };
        if (full) dirty = cl; else if (!IntersectRect(&dirty, &ps.rcPaint, &cl)) return;
        L.full = false; dc = L.dc; ok = true; g_lpSet(this); Unclip();
    }
    ~LayerPaint() {
        if (ok) { GdiFlush(); FinalizeAlpha(L, dirty); LayerPresent(L, h, opa, full ? NULL : &dirty); }
        g_lpSet(NULL); EndPaint(h, &ps);
    }
    void Clip(const RECT& r) {
        RECT c; if (!IntersectRect(&c, &r, &dirty)) c = { 0, 0, 0, 0 };
        SelectClipRgn(dc, NULL); IntersectClipRect(dc, c.left, c.top, c.right, c.bottom);
        L.g->SetClip(Gdiplus::Rect(c.left, c.top, c.right - c.left, c.bottom - c.top));
    }
    void Unclip() { Clip(dirty); }
    static LayerPaint*& cur() { static LayerPaint* p = NULL; return p; }
    static void g_lpSet(LayerPaint* p) { cur() = p; }
};
#define G_LP (LayerPaint::cur())

// ------------------------------------------------------------------ drawing primitives
static inline Gdiplus::Color GC(COLORREF c, BYTE a = 255) { return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c)); }

static Gdiplus::GraphicsPath* GPath() { static Gdiplus::GraphicsPath* p = new Gdiplus::GraphicsPath(); p->Reset(); return p; }
static Gdiplus::SolidBrush* GBrush(COLORREF c) { static Gdiplus::SolidBrush* b = new Gdiplus::SolidBrush(Gdiplus::Color()); b->SetColor(GC(c)); return b; }
static Gdiplus::Pen* GPen(COLORREF c, float w) { static Gdiplus::Pen* p = new Gdiplus::Pen(Gdiplus::Color(), 1.0f); p->SetColor(GC(c)); p->SetWidth(w); return p; }

static void RRPath(Gdiplus::GraphicsPath& p, float x, float y, float w, float h, float d) {
    d = std::min(d, std::min(w, h));
    if (d < 1.0f) { p.AddRectangle(Gdiplus::RectF(x, y, w, h)); return; }
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}

static void DrawTxt(HDC dc, HFONT f, COLORREF c, const std::wstring& s, RECT r, UINT fl) {
    SelectObject(dc, f); SetTextColor(dc, c);
    DrawTextW(dc, s.c_str(), (int)s.size(), &r, fl | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}
static void FillRc(HDC dc, const RECT& r, COLORREF c) {
    static HBRUSH db = (HBRUSH)GetStockObject(DC_BRUSH);
    SetDCBrushColor(dc, c); FillRect(dc, &r, db);
}

static void RoundBox(HDC, RECT r, COLORREF fill, int rad, bool border = false, COLORREF bc = 0) {
    Gdiplus::Graphics* g = G_LP->L.g;
    float x = (float)r.left, y = (float)r.top, w = (float)(r.right - r.left), h = (float)(r.bottom - r.top);
    Gdiplus::GraphicsPath* p = GPath(); RRPath(*p, x, y, w, h, (float)rad); g->FillPath(GBrush(fill), p);
    if (border) { p = GPath(); RRPath(*p, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, (float)rad - 1.0f); g->DrawPath(GPen(bc, 1.0f), p); }
}

static void Dot(HDC, float cx, float cy, float rad, COLORREF fill, bool border = false, COLORREF bc = 0, float bw = 1.0f) {
    Gdiplus::Graphics* g = G_LP->L.g;
    g->FillEllipse(GBrush(fill), cx - rad, cy - rad, rad * 2, rad * 2);
    if (border) g->DrawEllipse(GPen(bc, bw), cx - rad, cy - rad, rad * 2, rad * 2);
}

static void DrawPill(HDC dc, RECT r, const std::wstring& text, HFONT f, bool hover, bool primary, bool enabled, const Theme& t) {
    COLORREF fill = primary ? (hover && enabled ? Mix(t.ac, RGB(255, 255, 255), 12) : t.ac) : Mix(t.bg, t.fg, enabled && hover ? 20 : 11);
    RoundBox(dc, r, fill, S(10));
    COLORREF tc = !enabled ? Mix(t.fg, t.bg, 70) : primary ? RGB(255, 255, 255) : t.fg;
    DrawTxt(dc, f, tc, text, r, DT_CENTER | DT_VCENTER);
}

static void DrawSwitch(HDC dc, RECT r, bool on, bool enabled, const Theme& t) {
    COLORREF tr = on ? t.ac : Mix(t.bg, t.fg, 24);
    if (!enabled) tr = Mix(tr, t.bg, 55);
    RoundBox(dc, r, tr, r.bottom - r.top);
    float d = (float)(r.bottom - r.top - S(6));
    float cx = on ? r.right - S(3) - d / 2 : r.left + S(3) + d / 2;
    Dot(dc, cx, (r.top + r.bottom) / 2.0f, d / 2, enabled ? RGB(255, 255, 255) : Mix(RGB(255, 255, 255), t.bg, 50));
}

static void DrawIconBtn(HDC dc, RECT b, const wchar_t* glyph, bool hover, bool close, const Theme& t) {
    if (hover) RoundBox(dc, b, close ? RGB(200, 50, 50) : Mix(t.bg, t.fg, 20), S(8));
    DrawTxt(dc, g_fSym, (close && hover) ? RGB(255, 255, 255) : t.fg, glyph, b, DT_CENTER | DT_VCENTER);
}

static void DrawHeaderBar(HDC dc, int W, int hh, const Theme& t, const std::wstring& title, const std::wstring& sub, COLORREF subCol, int limit) {
    RECT hr = { 0, 0, W, hh }; FillRc(dc, hr, t.hdr);
    RECT ln = { 0, hh - 1, W, hh }; FillRc(dc, ln, t.line);
    RECT tr = { S(14), S(8), limit - S(4), S(8) + g_lineH };
    DrawTxt(dc, g_fTitle, t.fg, title, tr, DT_LEFT | DT_TOP);
    RECT sr = { S(14), tr.bottom, limit - S(4), tr.bottom + g_smallH };
    DrawTxt(dc, g_fSmall, subCol, sub, sr, DT_LEFT | DT_TOP);
}

static void DrawBorder(HDC, int W, int H, const Theme& t) {
    Gdiplus::GraphicsPath* p = GPath(); RRPath(*p, 0.5f, 0.5f, (float)W - 1.0f, (float)H - 1.0f, (float)S(14));
    G_LP->L.g->DrawPath(GPen(t.border, 1.0f), p);
}

static bool PickColor(HWND o, COLORREF& c) {
    static COLORREF cust[16];
    CHOOSECOLORW cc = { sizeof cc }; cc.hwndOwner = o; cc.rgbResult = c; cc.lpCustColors = cust; cc.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&cc)) { c = cc.rgbResult; return true; }
    return false;
}
static bool PickFont(HWND o) {
    LOGFONTW lf = {}; wcsncpy(lf.lfFaceName, g_ui.font, LF_FACESIZE - 1);
    lf.lfHeight = -MulDiv(g_ui.fontPt, 96, 72); lf.lfWeight = g_ui.bold ? FW_BOLD : FW_NORMAL; lf.lfItalic = g_ui.italic; lf.lfCharSet = DEFAULT_CHARSET;
    CHOOSEFONTW cf = { sizeof cf }; cf.hwndOwner = o; cf.lpLogFont = &lf; cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_NOSCRIPTSEL | CF_LIMITSIZE;
    cf.nSizeMin = 6; cf.nSizeMax = 40;
    if (!ChooseFontW(&cf)) return false;
    wcsncpy(g_ui.font, lf.lfFaceName, LF_FACESIZE - 1); g_ui.fontPt = std::max(6, std::min(cf.iPointSize / 10, 40));
    g_ui.bold = lf.lfWeight >= 600; g_ui.italic = lf.lfItalic != 0; return true;
}
static std::wstring FontLabel() {
    wchar_t b[160]; swprintf(b, 160, L"%ls, %dpt%ls%ls", g_ui.font, g_ui.fontPt, g_ui.bold ? L", Bold" : L"", g_ui.italic ? L", Italic" : L"");
    return b;
}

// ------------------------------------------------------------------ small helpers shared by the apps
static std::wstring g_ini;
static HINSTANCE g_hInst;
static HWND g_hMain = NULL, g_hSettings = NULL;
static const UINT_PTR TMR_SAVE = 9;
static void ScheduleSave() { if (g_hMain) SetTimer(g_hMain, TMR_SAVE, 600, NULL); }   // coalesce config writes

static void InitIni(const wchar_t* dirName) {
    wchar_t p[MAX_PATH]; SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, p);
    std::wstring d = std::wstring(p) + L"\\" + dirName; CreateDirectoryW(d.c_str(), NULL);
    g_ini = d + L"\\config.ini";
}
static int RI(const wchar_t* k, int d) { return (int)GetPrivateProfileIntW(L"Widget", k, d, g_ini.c_str()); }

// one pass over the file for reading is handled by Windows' INI cache; writes are batched through ScheduleSave()
static void WIv(const wchar_t* k, int v) { wchar_t b[32]; swprintf(b, 32, L"%d", v); WritePrivateProfileStringW(L"Widget", k, b, g_ini.c_str()); }

static void LoadUiCfg() {
    g_ui.opacity = std::max(20, std::min(RI(L"Opacity", g_ui.opacity), 100));
    g_ui.dark = RI(L"Dark", 1) != 0;
    g_ui.bgD = (COLORREF)RI(L"BgDark", RI(L"Bg", (int)g_ui.bgD));
    g_ui.fgD = (COLORREF)RI(L"FgDark", RI(L"Fg", (int)g_ui.fgD));
    g_ui.bgL = (COLORREF)RI(L"BgLight", (int)g_ui.bgL);
    g_ui.fgL = (COLORREF)RI(L"FgLight", (int)g_ui.fgL);
    g_ui.accent = (COLORREF)RI(L"Accent", (int)g_ui.accent);
    GetPrivateProfileStringW(L"Widget", L"Font", L"Segoe UI", g_ui.font, LF_FACESIZE, g_ini.c_str());
    g_ui.fontPt = std::max(6, std::min(RI(L"FontPt", 10), 40));
    g_ui.bold = RI(L"Bold", 0) != 0; g_ui.italic = RI(L"Italic", 0) != 0;
    g_ui.topmost = RI(L"Topmost", 1) != 0;
}
static void SaveUiCfg() {
    WIv(L"Opacity", g_ui.opacity); WIv(L"Dark", g_ui.dark);
    WIv(L"BgDark", (int)g_ui.bgD); WIv(L"FgDark", (int)g_ui.fgD); WIv(L"BgLight", (int)g_ui.bgL); WIv(L"FgLight", (int)g_ui.fgL);
    WIv(L"Accent", (int)g_ui.accent);
    WritePrivateProfileStringW(L"Widget", L"Font", g_ui.font, g_ini.c_str());
    WIv(L"FontPt", g_ui.fontPt); WIv(L"Bold", g_ui.bold); WIv(L"Italic", g_ui.italic); WIv(L"Topmost", g_ui.topmost);
}
