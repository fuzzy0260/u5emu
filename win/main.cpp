/* u5emu for Windows: only the player itself on the desktop, without a frame. The pictures are design/assets (linked in).
 *
 * Everything lives next to the program: firmware\ (the files of u5firmware.zip), u5emu.ini, u5emu.state.
 * u5emu.exe --log writes the emulator's messages to u5emu.log. */
#define NOMINMAX
#include "player.h"
#include <windowsx.h>
#include <shobjidl.h>
#include <algorithm>
using std::min; using std::max;
#include <gdiplus.h>
#include <map>
#include <math.h>
#include <memory>
#include <vector>
#include "layout.h"                                     /* made from design/assets/layout.json by build.py */
#include "resource.h"

using namespace Gdiplus;
typedef std::wstring wstr;
static const wchar_t *CLASS = L"u5emu", *NAME = L"u5emu";
enum { M_TOP = 100, M_FULL, M_MUSIC, M_CYCLE, M_KEYS, M_MIN, M_QUIT, M_MINI, M_RESUME, M_SIZE = 200 };
static const struct { int percent; const wchar_t *name; } SIZES[] = { { 100, L"아주 작게" }, { 125, L"작게" }, { 150, L"보통" }, { 200, L"크게" }, { 300, L"아주 크게" } };
/* 100 = one pixel for each dot of the display at 96 dpi; the gaps between the dots show from 150 */

static HWND wnd; static wstr dir, ini, music; static bool top, fullvol, resume, logging, closing, mini, hover, playing, off; static int size_ = 150, dpi = 96;
static uint8_t pix[128 * 64]; static uint32_t serial; static bool dirty;
static wstr title;

static wstr wide(const char *s, UINT cp = CP_UTF8) { int n = MultiByteToWideChar(cp, 0, s, -1, 0, 0); wstr w(n > 0 ? n : 1, 0); MultiByteToWideChar(cp, 0, s, -1, &w[0], n); w.resize(wcslen(w.c_str())); return w; }
static std::string utf8(const wstr &w) { int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, 0, 0, 0, 0); std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, 0, 0); s.resize(strlen(s.c_str())); return s; }
static bool is_dir(const wstr &p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static bool is_file(const wstr &p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static void put(const wchar_t *k, const wstr &v) { WritePrivateProfileStringW(L"player", k, v.c_str(), ini.c_str()); }
static int get(const wchar_t *k, int d) { return GetPrivateProfileIntW(L"player", k, d, ini.c_str()); }

/* ------------------------------------------------------------------ picture */
struct Pics { std::map<int, std::unique_ptr<Bitmap>> p; const Scale *s = 0; } static pics;
static double zoom;                                     /* window pixels per asset pixel */
static double dot;                                      /* window pixels per dot of the display */
static SIZE win; static RECT body;                      /* the window; the player's outline in it */
static HDC memdc; static HBITMAP dib; static uint32_t *bits;
static std::vector<uint32_t> base, glare; static std::vector<uint8_t> btn; static int btnw, btnh;
static unsigned held, drawn = ~0u;                      /* buttons, one bit each */
static unsigned bymouse, bykey;

static Bitmap *picture(int res)
{
    auto &b = pics.p[res]; if (b) return b.get();
    HRSRC r = FindResourceW(0, MAKEINTRESOURCEW(res), RT_RCDATA); if (!r) return 0;
    DWORD n = SizeofResource(0, r); HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n); IStream *st = 0;
    memcpy(GlobalLock(g), LockResource(LoadResource(0, r)), n); GlobalUnlock(g); CreateStreamOnHGlobal(g, TRUE, &st);
    { Bitmap raw(st); b.reset(new Bitmap(raw.GetWidth(), raw.GetHeight(), PixelFormat32bppPARGB)); Graphics q(b.get()); q.DrawImage(&raw, 0, 0, raw.GetWidth(), raw.GetHeight()); }
    st->Release(); return b.get();
}
static void layer(Graphics &g, int i) { const Layer &l = pics.s->layer[i]; g.DrawImage(picture(pics.s->res + i), l.x, l.y, l.w, l.h); }
/* a full-size asset canvas shrunk to the window */
static std::vector<uint32_t> shrink(Bitmap &c)
{
    Bitmap o(win.cx, win.cy, PixelFormat32bppPARGB);
    { Graphics g(&o); ImageAttributes a; a.SetWrapMode(WrapModeTileFlipXY); g.SetInterpolationMode(InterpolationModeHighQualityBicubic); g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
      g.SetCompositingMode(CompositingModeSourceCopy); g.DrawImage(&c, Rect(0, 0, win.cx, win.cy), 0, 0, c.GetWidth(), c.GetHeight(), UnitPixel, &a); }
    std::vector<uint32_t> v((size_t)win.cx * win.cy); BitmapData d; d.Width = win.cx; d.Height = win.cy; d.Stride = win.cx * 4; d.PixelFormat = PixelFormat32bppPARGB; d.Scan0 = v.data(); d.Reserved = 0;
    Rect r(0, 0, win.cx, win.cy); o.LockBits(&r, ImageLockModeRead | ImageLockModeUserInputBuf, PixelFormat32bppPARGB, &d); o.UnlockBits(&d); return v;
}
static void compose()
{
    Bitmap c(pics.s->w, pics.s->h, PixelFormat32bppPARGB);
    { Graphics g(&c); for (int i = L_SHADOW; i <= L_RING; i++) layer(g, i); for (const Button &b : BUTTONS) if (held >> b.code & 1) layer(g, b.layer); }
    base = shrink(c); drawn = held;
}
static bool canvas()                                    /* a picture of the window's size to draw in */
{
    if (dib) DeleteObject(dib);
    BITMAPINFO bi = {}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = win.cx; bi.bmiHeader.biHeight = -win.cy; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    dib = CreateDIBSection(memdc, &bi, DIB_RGB_COLORS, (void **)&bits, 0, 0); SelectObject(memdc, dib); return dib != 0;
}
enum { EDGE = 4 };                                      /* mini mode: the display alone, one pixel for each dot whatever the dpi */
static void set_size()
{
    if (mini) { win = { 128 + 2 * EDGE, 64 + 2 * EDGE }; body = { 0, 0, win.cx, win.cy }; canvas(); return; }
    dot = size_ / 100.0 * dpi / 96; const Scale *s = SCALES; while (s->dot < dot && s + 1 < SCALES + NSCALES) s++;
    if (pics.s != s) { pics.p.clear(); pics.s = s; }
    zoom = dot / s->dot; win.cx = (int)ceil(s->w * zoom); win.cy = (int)ceil(s->h * zoom);
    body = { lround(s->body.x * zoom), lround(s->body.y * zoom), lround((s->body.x + s->body.w) * zoom), lround((s->body.y + s->body.h) * zoom) };
    canvas();
    { Bitmap c(s->w, s->h, PixelFormat32bppPARGB); { Graphics g(&c); layer(g, L_GLARE); } glare = shrink(c); }
    Bitmap *m = picture(s->res + L_MAP); btnw = m->GetWidth(); btnh = m->GetHeight(); btn.resize((size_t)btnw * btnh);
    BitmapData d; Rect r(0, 0, btnw, btnh); m->LockBits(&r, ImageLockModeRead, PixelFormat32bppPARGB, &d);
    for (int y = 0; y < btnh; y++) for (int x = 0; x < btnw; x++) btn[(size_t)y * btnw + x] = ((uint8_t *)d.Scan0)[y * d.Stride + x * 4];
    m->UnlockBits(&d); compose();
}
static uint32_t over(uint32_t under, uint32_t p)        /* premultiplied */
{
    uint32_t k = 255 - (p >> 24), o = 0; for (int i = 0; i < 32; i += 8) o |= min(255u, (p >> i & 255) + ((under >> i & 255) * k + 127) / 255) << i; return o;
}
/* how much of each window pixel every dot covers, along one axis */
struct Cover { int dot; float part; };
static std::vector<std::vector<Cover>> covers(double at, int n, int from, int len)
{
    std::vector<std::vector<Cover>> v(len); 
    /* a dot and the gap after it. A gap narrower than a pixel cannot be black, or the picture gets too dark. */
    double gap = dot < 1.45 ? 0 : dot < 2.5 ? dot / 2 : dot < 3.9 ? dot / 3 : max(1.0, floor(dot / 5 + 0.5)), level = dot < 2.5 ? 0.45 : dot < 3.9 ? 0.3 : 0;
    for (int i = 0; i < n; i++) for (int k = 0; k < 2; k++) {
        double a = at + i * dot - from + (k ? dot - gap : 0), b = a + (k ? gap : dot - gap), l = k ? level : 1; if (b <= a || l == 0) continue;
        for (int p = max(0, (int)floor(a)); p < len && p < b; p++) { double q = min(b, p + 1.0) - max(a, (double)p); if (q > 0.001) v[p].push_back({ i, (float)(q * l) }); }
    }
    return v;
}
static void show()
{
    SIZE s = win; POINT z = { 0, 0 }; BLENDFUNCTION f = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA }; GdiFlush();
    UpdateLayeredWindow(wnd, 0, 0, &s, memdc, &z, 0, &f, ULW_ALPHA); dirty = false;
}
static void render_mini()
{
    for (int y = 0; y < win.cy; y++) for (int x = 0; x < win.cx; x++) {
        int u = x - EDGE, v = y - EDGE; bool rim = !x || !y || x == win.cx - 1 || y == win.cy - 1;
        uint32_t k = (unsigned)u < 128 && (unsigned)v < 64 ? pix[v * 128 + u] * 17u : 0; if (hover) k = k * 3 / 10;
        bits[y * win.cx + x] = rim ? 0xFF4A4E55 : over(0xFF05060A, k << 24 | ((LIT >> 16 & 255) * k / 255) << 16 | ((LIT >> 8 & 255) * k / 255) << 8 | (LIT & 255) * k / 255);
    }
    if (hover) {                                        /* the keys: previous, play, next; back to the whole player */
        auto dot1 = [](int x, int y) { bits[(y + EDGE) * win.cx + x + EDGE] = 0xFFFFFFFF; };
        auto arrow = [&](int x, int d) { for (int i = 0; i < 8; i++) for (int j = -(7 - i); j <= 7 - i; j++) dot1(x + d * i, 34 + j); };
        auto bar = [&](int x, int w) { for (int i = 0; i < w; i++) for (int j = -7; j <= 7; j++) dot1(x + i, 34 + j); };
        bar(16, 2); arrow(26, -1); arrow(101, 1); bar(110, 2);
        if (off) { for (int y = -8; y <= 8; y++) for (int x = -8; x <= 8; x++) { int r = x * x + y * y; if ((r >= 40 && r <= 68 && (y > 0 || abs(x) > 3)) || (abs(x) < 1 && y < 1)) dot1(64 + x, 34 + y); } }
        else if (playing) { bar(59, 4); bar(66, 4); } else arrow(61, 1);
        for (int i = 0; i < 10; i++) for (int j = 0; j < 8; j++) if (!i || i == 9 || j < 2 || j == 7) dot1(114 + i, 4 + j);
    }
    show();
}
static void render()
{
    if (mini) { render_mini(); return; }
    if (drawn != held) compose();
    memcpy(bits, base.data(), base.size() * 4);
    double sx = pics.s->screen.x * zoom, sy = pics.s->screen.y * zoom; if (dot == floor(dot)) { sx = floor(sx + 0.5); sy = floor(sy + 0.5); }
    int x0 = (int)floor(sx), y0 = (int)floor(sy), w = min((int)win.cx - x0, (int)ceil(128 * dot) + 1), h = min((int)win.cy - y0, (int)ceil(64 * dot) + 1);
    auto cx = covers(sx, 128, x0, w), cy = covers(sy, 64, y0, h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        float v = 0; for (auto &b : cy[y]) for (auto &a : cx[x]) v += pix[b.dot * 128 + a.dot] * a.part * b.part;
        uint32_t k = min(255u, (uint32_t)(v * 17 + 0.5f)); if (!k) continue;
        uint32_t p = k << 24 | ((LIT >> 16 & 255) * k / 255) << 16 | ((LIT >> 8 & 255) * k / 255) << 8 | (LIT & 255) * k / 255, &o = bits[(size_t)(y0 + y) * win.cx + x0 + x]; o = over(o, p);
    }
    for (size_t i = 0; i < glare.size(); i++) if (glare[i]) bits[i] = over(bits[i], glare[i]);
    show();
}

/* ------------------------------------------------------------------ position */
static void monitor(POINT p, RECT *work, RECT *all) { MONITORINFO i = { sizeof i }; GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &i); *work = i.rcWork; *all = i.rcMonitor; }
static int stick(int lo, int len, int a, int b, int c, int d, int near_)       /* lo..lo+len against the edges a|b (work area) and c|d (screen) */
{
    int best = near_ + 1, to = lo; for (int e : { a, b - len, c, d - len }) if (abs(e - lo) < best) { best = abs(e - lo); to = e; } return to;
}
static POINT snapped(int x, int y, POINT at)            /* window position; it is the player's outline that sticks, not the shadow */
{
    RECT w, a; monitor(at, &w, &a); int n = MulDiv(16, dpi, 96);
    POINT p = { stick(x + body.left, body.right - body.left, w.left, w.right, a.left, a.right, n) - body.left, stick(y + body.top, body.bottom - body.top, w.top, w.bottom, a.top, a.bottom, n) - body.top }; return p;
}
static void move(int x, int y) { SetWindowPos(wnd, 0, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); }
static POINT outline() { RECT r; GetWindowRect(wnd, &r); POINT p = { r.left + body.left, r.top + body.top }; return p; }
static void keep_visible()                              /* e.g. after a screen was taken away */
{
    POINT o = outline(); int bw = body.right - body.left, bh = body.bottom - body.top; POINT c = { o.x + bw / 2, o.y + bh / 2 }; RECT w, a; monitor(c, &w, &a);
    int x = max<int>(a.left - bw / 2, min<int>(o.x, a.right - bw / 2)), y = max<int>(a.top, min<int>(o.y, a.bottom - bh / 2)); if (x != o.x || y != o.y) move(x - body.left, y - body.top);
}
static void resize(int pct, int d)                      /* an edge that touches the border of the screen stays there */
{
    POINT o = outline(); int bw = body.right - body.left, bh = body.bottom - body.top; POINT c = { o.x + bw / 2, o.y + bh / 2 }; RECT w, a; monitor(c, &w, &a);
    bool r = o.x + bw == w.right || o.x + bw == a.right, b = o.y + bh == w.bottom || o.y + bh == a.bottom;
    size_ = pct; dpi = d; set_size(); int nw = body.right - body.left, nh = body.bottom - body.top;
    move((r ? o.x + bw - nw : o.x) - body.left, (b ? o.y + bh - nh : o.y) - body.top); render(); keep_visible();
}
static void remember()                                  /* each mode has its own place */
{
    if (IsIconic(wnd)) return;
    POINT o = outline(); put(mini ? L"mini_x" : L"x", std::to_wstring(o.x)); put(mini ? L"mini_y" : L"y", std::to_wstring(o.y));
}
static bool place()                                     /* false: this mode has not been anywhere yet */
{
    int x = get(mini ? L"mini_x" : L"x", 0x7FFFFFFF), y = get(mini ? L"mini_y" : L"y", 0x7FFFFFFF); if (x == 0x7FFFFFFF || y == 0x7FFFFFFF) return false;
    move(x - body.left, y - body.top); return true;
}
static void corner(POINT at) { RECT w, a; monitor(at, &w, &a); int n = MulDiv(16, dpi, 96); move(w.right - win.cx - n, w.bottom - win.cy - n); }
static void on_top() { SetWindowPos(wnd, top || mini ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); }
static void set_mini(bool v)
{
    if (v == mini) return;
    POINT o = outline(); o.x += (body.right - body.left) / 2; o.y += (body.bottom - body.top) / 2;
    remember(); mini = v; hover = false; put(L"mini", v ? L"1" : L"0"); set_size(); if (!place() && mini) corner(o);
    render(); int d = GetDpiForWindow(wnd); if (!mini && d != dpi) resize(size_, d); keep_visible(); on_top();
}

/* ------------------------------------------------------------------ player */
static void press(unsigned &who, int b, bool down)
{
    unsigned before = bymouse | bykey; if (down) who |= 1u << b; else who &= ~(1u << b);
    held = bymouse | bykey; if ((before ^ held) >> b & 1) { player_button(b, down); dirty = true; }
}
static void release(unsigned &who) { for (int b = 1; b < 16; b++) if (who >> b & 1) press(who, b, false); }
static int button_mini(int x, int y)                    /* -1: back to the whole player */
{
    x -= EDGE; y -= EDGE; if (x >= 108 && y < 18) return -1;
    if (y < 20 || y > 50 || x < 4 || x >= 124) return 0;
    return x < 44 ? U5S_LEFT : x >= 84 ? U5S_RIGHT : off ? U5S_POWER : U5S_OK;
}
static int button_at(int x, int y) { int u = (int)((x + 0.5) / zoom), v = (int)((y + 0.5) / zoom), b = u < 0 || v < 0 || u >= btnw || v >= btnh ? 0 : btn[(size_t)v * btnw + u]; for (const Button &k : BUTTONS) if (k.code == b) return b; return 0; }
static int key(WPARAM k)
{
    switch (k) {
    case VK_UP: return U5S_UP; case VK_DOWN: return U5S_DOWN; case VK_LEFT: return U5S_LEFT; case VK_RIGHT: return U5S_RIGHT; case VK_RETURN: case VK_SPACE: return U5S_OK;
    case VK_ESCAPE: case VK_BACK: return U5S_BACK; case 'M': case VK_TAB: return U5S_MORE; case 'P': return U5S_POWER; } return 0;
}
static bool start() { return player_start(utf8(dir + L"firmware"), utf8(dir + L"u5emu.state"), utf8(music), fullvol ? 30 : 0, resume, logging); }
static wstr song(const Info &s)
{
    if (!s.loaded || s.state != U5S_ON) return L"";
    auto t = [&](const char *p, int bit) { return wide(p, s.track.local_text & bit ? 949 : CP_UTF8); };
    wstr n = t(s.track.title, U5_TEXT_TITLE), a = t(s.track.artist, U5_TEXT_ARTIST);
    if (n.empty()) { n = wide(s.track.file); size_t d = n.rfind(L'.'); if (d != wstr::npos && d > 0) n.resize(d); return n; }
    return a.empty() ? n : a + L" - " + n;
}
static bool pick_music()
{
    IFileOpenDialog *d = 0; IShellItem *i = 0; PWSTR p = 0; bool ok = false; DWORD o;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, 0, CLSCTX_ALL, IID_PPV_ARGS(&d)))) return false;
    d->GetOptions(&o); d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST); d->SetTitle(L"플레이어의 드라이브로 쓸 폴더 (안에 Music 폴더가 있는 곳)");
    if (!music.empty() && SUCCEEDED(SHCreateItemFromParsingName(music.c_str(), 0, IID_PPV_ARGS(&i)))) { d->SetFolder(i); i->Release(); i = 0; }
    if (SUCCEEDED(d->Show(wnd)) && SUCCEEDED(d->GetResult(&i))) { if (SUCCEEDED(i->GetDisplayName(SIGDN_FILESYSPATH, &p))) { music = p; CoTaskMemFree(p); ok = true; } i->Release(); }
    d->Release(); return ok;
}
static void change_music()
{
    wstr old = music; if (!pick_music() || music == old) return;
    wstr q = music + L"\n\n이 폴더를 플레이어의 드라이브로 씁니다. 플레이어가 System, Playlists, Recorded Files 폴더를 만들고, 기기에서 지운 파일은 .u5trash 폴더로 옮깁니다.";
    if (MessageBoxW(wnd, q.c_str(), NAME, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK) { music = old; return; }
    player_stop(); put(L"music", music); start();
}
static void menu(int x, int y)
{
    Info s; player_status(&s); wstr n = song(s); wchar_t b[200]; HMENU m = CreatePopupMenu(), z = CreatePopupMenu();
    if (s.state == U5S_OFF) n = L"꺼짐: 전원 버튼을 1.5초 누르면 켜집니다"; else if (s.state == U5S_BOOTING) n = L"켜는 중…"; else if (s.state == U5S_FAILED) n = L"멈췄습니다: " + wide(s.note); else if (n.empty()) n = NAME;
    if (n.size() > 48) n = n.substr(0, 47) + L"…";
    for (size_t i = 0; (i = n.find(L'&', i)) != wstr::npos; i += 2) n.insert(i, 1, L'&');
    AppendMenuW(m, MF_GRAYED, 0, n.c_str());
    if (s.state == U5S_ON) {
        if (s.loaded && s.track.rate) swprintf(b, 200, L"%g kHz   %u kbps   속도 %d%%", s.track.rate / 1000.0, s.track.kbps, s.speed); else swprintf(b, 200, L"속도 %d%%", s.speed);
        AppendMenuW(m, MF_GRAYED, 0, b); if (s.note[0]) AppendMenuW(m, MF_GRAYED, 0, wide(s.note).c_str());
    }
    AppendMenuW(m, MF_SEPARATOR, 0, 0);
    AppendMenuW(m, mini ? MF_CHECKED : 0, M_MINI, L"미니 모드(&I)");
    AppendMenuW(m, mini ? MF_CHECKED | MF_GRAYED : top ? MF_CHECKED : 0, M_TOP, L"항상 위에 표시(&T)");
    for (int i = 0; i < (int)(sizeof SIZES / sizeof *SIZES); i++) AppendMenuW(z, !mini && size_ == SIZES[i].percent ? MF_CHECKED : 0, M_SIZE + i, SIZES[i].name);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)z, L"크기(&S)");
    AppendMenuW(m, fullvol ? MF_CHECKED : 0, M_FULL, L"켤 때 볼륨 30으로 시작(&V)");
    AppendMenuW(m, resume ? MF_CHECKED : 0, M_RESUME, L"상태 저장: 다음에 이어서 시작(&E)");
    AppendMenuW(m, MF_SEPARATOR, 0, 0);
    AppendMenuW(m, 0, M_MUSIC, L"음악 폴더 바꾸기(&F)…"); AppendMenuW(m, 0, M_CYCLE, L"껐다 켜기 (새 음악 찾기)(&R)"); AppendMenuW(m, 0, M_KEYS, L"키보드 안내(&K)");
    AppendMenuW(m, MF_SEPARATOR, 0, 0);
    AppendMenuW(m, 0, M_MIN, L"최소화(&N)"); AppendMenuW(m, 0, M_QUIT, L"종료(&X)");
    SetForegroundWindow(wnd); TrackPopupMenu(m, TPM_RIGHTBUTTON, x, y, 0, wnd, 0); DestroyMenu(m);
}
static void quit()
{
    if (closing) return;
    closing = true; KillTimer(wnd, 1); remember();
    ShowWindow(wnd, SW_HIDE); player_stop();
}
static void command(int id)
{
    if (id >= M_SIZE && id < M_SIZE + (int)(sizeof SIZES / sizeof *SIZES)) { set_mini(false); resize(SIZES[id - M_SIZE].percent, dpi); put(L"size", std::to_wstring(size_)); return; }
    switch (id) {
    case M_MINI: set_mini(!mini); break;
    case M_TOP: top = !top; on_top(); put(L"top", top ? L"1" : L"0"); break;
    case M_FULL: fullvol = !fullvol; put(L"full_volume", fullvol ? L"1" : L"0"); player_start_volume(fullvol ? 30 : 0); break;
    case M_RESUME: resume = !resume; put(L"resume", resume ? L"1" : L"0"); break;
    case M_MUSIC: change_music(); break;
    case M_CYCLE: player_cycle(); break;
    case M_KEYS: MessageBoxW(wnd, L"방향키: 위 / 아래 / 왼쪽 / 오른쪽\nEnter, Space: OK\nEsc, Backspace: 뒤로\nM, Tab: … (길게: 녹음)\nP: 전원 (짧게: 잠금, 3초: 끄기, 꺼졌을 때 1.5초: 켜기)\n\n버튼이 아닌 곳을 끌면 창이 움직이고, 두 번 누르면 미니 모드로 바뀝니다.", L"u5emu " VERSION, MB_OK); break;
    case M_MIN: ShowWindow(wnd, SW_MINIMIZE); break;
    case M_QUIT: DestroyWindow(wnd); break;
    }
}
static void tick()
{
    static int k; if (player_screen(pix, &serial)) dirty = true;
    if (dirty && !IsIconic(wnd)) render();
    if (k++ % 15) return;
    Info s; player_status(&s); bool p = s.loaded && s.state == U5S_ON && s.track.state == U5_PLAY_PLAYING, o = s.state == U5S_OFF; if (p != playing || o != off) { playing = p; off = o; dirty = dirty || hover; }
    wstr n = song(s); n = n.empty() ? NAME : (s.track.state == U5_PLAY_PLAYING ? L"▶ " : L"Ⅱ ") + n + L" - u5emu"; if (n != title) { title = n; SetWindowTextW(wnd, n.c_str()); }
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    static bool drag; static POINT grab;
    switch (m) {
    case WM_TIMER: tick(); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        int b = mini ? button_mini(GET_X_LPARAM(l), GET_Y_LPARAM(l)) : button_at(GET_X_LPARAM(l), GET_Y_LPARAM(l));
        if (b < 0 || (!b && m == WM_LBUTTONDBLCLK)) { set_mini(!mini); return 0; }
        SetCapture(h);
        if (b) press(bymouse, b, true); else { drag = true; grab = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; } return 0; }
    case WM_MOUSELEAVE: if (hover) { hover = false; dirty = true; } return 0;
    case WM_MOUSEMOVE:
        if (mini && hover == drag) { hover = !drag; dirty = true; TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 }; TrackMouseEvent(&t); }
        if (drag) { POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; ClientToScreen(h, &p); POINT q = snapped(p.x - grab.x, p.y - grab.y, p); move(q.x, q.y); } return 0;
    case WM_LBUTTONUP: ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: drag = false; release(bymouse); return 0;
    case WM_KEYDOWN: { int b = key(w); if (b && !(l >> 30 & 1)) press(bykey, b, true); return 0; }
    case WM_KEYUP: { int b = key(w); if (b) press(bykey, b, false); return 0; }
    case WM_KILLFOCUS: release(bykey); return 0;
    case WM_CONTEXTMENU: {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l); if (l == -1) { POINT o = outline(); x = o.x + 20; y = o.y + 20; } menu(x, y); return 0; }
    case WM_COMMAND: command(LOWORD(w)); return 0;
    case WM_DPICHANGED: if (mini) dpi = HIWORD(w); else if (HIWORD(w) != dpi) resize(size_, HIWORD(w)); return 0;
    case WM_DISPLAYCHANGE: if (!IsIconic(h)) keep_visible(); return 0;
    case WM_SIZE: if (w != SIZE_MINIMIZED) dirty = true; return 0;
    case WM_ENDSESSION: if (w) quit(); return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: quit(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR args, int)
{
    wchar_t p[2048]; DWORD n = GetModuleFileNameW(0, p, 2048); dir.assign(p, n); dir.resize(dir.rfind(L'\\') + 1); ini = dir + L"u5emu.ini"; SetCurrentDirectoryW(dir.c_str());
    wstr id = L"u5emu " + dir; for (wchar_t &c : id) if (c == L'\\') c = L'/';
    CharLowerW(&id[0]); HANDLE only = CreateMutexW(0, FALSE, id.c_str());          /* two of them would overwrite each other's state */
    if (GetLastError() == ERROR_ALREADY_EXISTS) { HWND o = FindWindowW(CLASS, 0); if (o) { if (IsIconic(o)) ShowWindow(o, SW_RESTORE); SetForegroundWindow(o); } return 0; }
    CoInitializeEx(0, COINIT_APARTMENTTHREADED); GdiplusStartupInput gi; ULONG_PTR gt; GdiplusStartup(&gt, &gi, 0); logging = wcsstr(args, L"--log") != 0;
    for (const wchar_t *f : { L"sec2_play.bin", L"sys_50.bin", L"sys_60.bin", L"sys_70.bin", L"hidden_0B.bin", L"hidden_0C.bin" })
        if (!is_file(dir + L"firmware\\" + f)) { MessageBoxW(0, (L"펌웨어 파일이 없습니다: firmware\\" + wstr(f) + L"\n\ntools\\make_firmware.py로 만든 u5firmware.zip을 아래 폴더에 풀어 주세요.\n" + dir + L"firmware").c_str(), NAME, MB_ICONERROR); return 1; }
    GetPrivateProfileStringW(L"player", L"music", L"", p, 2048, ini.c_str()); music = p; size_ = get(L"size", 150); if (size_ < 100 || size_ > 400) size_ = 150;
    top = get(L"top", 0) != 0; mini = get(L"mini", 0) != 0; fullvol = get(L"full_volume", 1) != 0; resume = get(L"resume", 0) != 0;
    if (!is_file(ini)) { FILE *f = _wfopen(ini.c_str(), L"wb"); if (f) { fwrite("\xFF\xFE", 1, 2, f); fclose(f); } }    /* UTF-16, for Korean folder names */

    WNDCLASSEXW c = { sizeof c }; c.style = CS_DBLCLKS; c.lpfnWndProc = proc; c.hInstance = inst; c.lpszClassName = CLASS; c.hCursor = LoadCursorW(0, (LPCWSTR)IDC_ARROW);
    c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP)); c.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0); RegisterClassExW(&c);
    int x = get(mini ? L"mini_x" : L"x", 0), y = get(mini ? L"mini_y" : L"y", 0);      /* so that the window begins on the right screen */
    wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_APPWINDOW, CLASS, NAME, WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX, x, y, 10, 10, 0, 0, inst, 0); if (!wnd) return 1;
    if (music.empty() || !is_dir(music)) {
        wstr old = music;
        if (MessageBoxW(0, old.empty() ? L"음악이 들어 있는 폴더를 골라 주세요. 플레이어를 USB로 연결했을 때 보이는 드라이브처럼 안에 Music 폴더가 있는 곳입니다.\n\n플레이어가 이 폴더에 System, Playlists, Recorded Files 폴더를 만들고, 기기에서 지운 파일은 .u5trash 폴더로 옮깁니다."
                : (L"음악 폴더를 찾을 수 없습니다. 다시 골라 주세요.\n" + old).c_str(), NAME, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK || !pick_music()) return 0;
        put(L"music", music);
    }
    memdc = CreateCompatibleDC(0); dpi = GetDpiForWindow(wnd); set_size(); RECT wa, sc; POINT at = { 0, 0 };
    if (place()) ; else if (mini) corner(at); else { monitor(at, &wa, &sc); move((wa.left + wa.right - win.cx) / 2, (wa.top + wa.bottom - win.cy) / 2); }
    render(); keep_visible(); on_top(); ShowWindow(wnd, SW_SHOW); SetForegroundWindow(wnd);
    start(); SetTimer(wnd, 1, 30, 0); MSG msg; while (GetMessageW(&msg, 0, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    pics.p.clear(); GdiplusShutdown(gt); CoUninitialize(); CloseHandle(only); return 0;
}
