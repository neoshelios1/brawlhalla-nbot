#include "Visual.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>

namespace vis {
namespace {

constexpr UINT WM_APP_TOGGLE = WM_APP + 1;
constexpr UINT WM_APP_SHOW = WM_APP + 2;  // wParam: 1 show, 0 hide
constexpr UINT_PTR kTimerId = 1;
constexpr wchar_t kClassName[] = L"NbotVisual";

constexpr COLORREF kBg = RGB(14, 16, 21);
constexpr COLORREF kPanel = RGB(22, 25, 32);
constexpr COLORREF kBorder = RGB(62, 68, 84);
constexpr COLORREF kText = RGB(226, 229, 236);
constexpr COLORREF kDim = RGB(132, 139, 154);
constexpr COLORREF kMe = RGB(64, 196, 255);
constexpr COLORREF kOpp = RGB(255, 150, 60);
constexpr COLORREF kHit = RGB(240, 70, 70);
constexpr COLORREF kHitFill = RGB(120, 30, 34);
constexpr COLORREF kReach = RGB(255, 228, 80);
constexpr COLORREF kMyHit = RGB(80, 220, 120);
constexpr COLORREF kMyHitFill = RGB(26, 96, 52);
constexpr COLORREF kStage = RGB(176, 182, 196);
constexpr COLORREF kSoft = RGB(112, 118, 134);
constexpr COLORREF kKill = RGB(170, 54, 64);
constexpr COLORREF kGreen = RGB(60, 190, 104);
constexpr COLORREF kBlue = RGB(70, 130, 240);
constexpr COLORREF kStun = RGB(255, 228, 80);

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

COLORREF mix(COLORREF a, COLORREF b, double k) {
    k = std::clamp(k, 0.0, 1.0);
    auto ch = [&](int x, int y) { return static_cast<int>(std::lround(x + (y - x) * k)); };
    return RGB(ch(GetRValue(a), GetRValue(b)), ch(GetGValue(a), GetGValue(b)), ch(GetBValue(a), GetBValue(b)));
}

// Small wrapper that selects GDI objects and releases them again.
struct Pen {
    HDC dc;
    HPEN p;
    HGDIOBJ old;
    Pen(HDC d, COLORREF c, int w = 1, int style = PS_SOLID) : dc(d), p(::CreatePen(style, w, c)), old(::SelectObject(d, p)) {}
    ~Pen() {
        ::SelectObject(dc, old);
        ::DeleteObject(p);
    }
};
struct Brush {
    HDC dc;
    HBRUSH b;
    HGDIOBJ old;
    bool own;
    Brush(HDC d, COLORREF c) : dc(d), b(::CreateSolidBrush(c)), old(::SelectObject(d, b)), own(true) {}
    explicit Brush(HDC d) : dc(d), b(static_cast<HBRUSH>(::GetStockObject(NULL_BRUSH))), old(::SelectObject(d, b)), own(false) {}
    ~Brush() {
        ::SelectObject(dc, old);
        if (own) ::DeleteObject(b);
    }
};

void fill(HDC dc, const RECT& r, COLORREF c) {
    HBRUSH b = ::CreateSolidBrush(c);
    ::FillRect(dc, &r, b);
    ::DeleteObject(b);
}

void text(HDC dc, const std::wstring& s, RECT r, COLORREF c, UINT fmt) {
    ::SetTextColor(dc, c);
    ::DrawTextW(dc, s.c_str(), static_cast<int>(s.size()), &r, fmt | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

// World -> window transform (main view).
struct Xf {
    double cx = 0, cy = 0, s = 1;  // world center, pixels / unit
    double px = 0, py = 0;         // the center's window equivalent
    int X(double wx) const { return static_cast<int>(std::lround(px + (wx - cx) * s)); }
    int Y(double wy) const { return static_cast<int>(std::lround(py + (wy - cy) * s)); }
};

void capsule(HDC dc, const Xf& xf, const Cap& c) {
    const int l = xf.X(std::min(c.ax, c.bx) - c.r), r = xf.X(std::max(c.ax, c.bx) + c.r);
    const int t = xf.Y(std::min(c.ay, c.by) - c.r), b = xf.Y(std::max(c.ay, c.by) + c.r);
    const int d = std::max(2, static_cast<int>(std::lround(2.0 * c.r * xf.s)));
    ::RoundRect(dc, l, t, r + 1, b + 1, d, d);
}

void line(HDC dc, int x1, int y1, int x2, int y2) {
    ::MoveToEx(dc, x1, y1, nullptr);
    ::LineTo(dc, x2, y2);
}

struct Cam {
    double x = 0, y = 0, span = 0;
};

Cam targetCam(const Frame& f, double aspect) {
    Cam c;
    c.span = 1100.0;
    if (f.me.ok && f.opp.ok) {
        c.x = (f.me.x + f.opp.x) / 2.0;
        c.y = (f.me.y + f.opp.y) / 2.0;
        const double dx = std::fabs(f.me.x - f.opp.x), dy = std::fabs(f.me.y - f.opp.y);
        c.span = std::max({1100.0, dx + 760.0, (dy + 560.0) * aspect});
    } else if (f.me.ok) {
        c.x = f.me.x;
        c.y = f.me.y;
    } else if (f.worldOk) {
        c.x = (f.camL + f.camR) / 2.0;
        c.y = (f.camT + f.camB) / 2.0;
        c.span = std::max(1100.0, f.camR - f.camL);
    }
    c.span = std::min(c.span, 5200.0);
    return c;
}

void drawFighter(HDC dc, const Xf& xf, const Fighter& p, const Cap& hurt, COLORREF col, const wchar_t* tag, HFONT small) {
    {
        const COLORREF c = p.hitstun ? kStun : col;
        Pen pen(dc, c, p.hitstun || p.dodging ? 3 : 2, p.dodging ? PS_DOT : PS_SOLID);
        Brush br(dc);
        // PS_DOT only works with a 1 px pen: thin dotted + inner line while dodging.
        if (p.dodging) {
            Pen thin(dc, RGB(255, 255, 255), 1, PS_DOT);
            capsule(dc, xf, hurt);
        } else {
            capsule(dc, xf, hurt);
        }
    }
    // Facing direction: a short arrow from the body center.
    const double hx = p.x, hy = p.y - 80.0;
    {
        Pen pen(dc, col, 2);
        const int x0 = xf.X(hx), y0 = xf.Y(hy), x1 = xf.X(hx + p.facing * 58.0);
        line(dc, x0, y0, x1, y0);
        line(dc, x1, y0, x1 - p.facing * 5, y0 - 4);
        line(dc, x1, y0, x1 - p.facing * 5, y0 + 4);
    }
    // Velocity vector (a 0.12 s path).
    if (std::fabs(p.vx) + std::fabs(p.vy) > 40.0) {
        Pen pen(dc, mix(col, kBg, 0.45), 1);
        line(dc, xf.X(p.x), xf.Y(p.y), xf.X(p.x + p.vx * 0.12), xf.Y(p.y + p.vy * 0.12));
    }
    ::SelectObject(dc, small);
    wchar_t buf[96];
    if (p.damage >= 0.0) {
        std::swprintf(buf, 96, L"%ls %.0f", tag, p.damage);
    } else {
        std::swprintf(buf, 96, L"%ls", tag);
    }
    const int tx = xf.X(p.x), ty = xf.Y(p.y - 172.0);
    text(dc, buf, {tx - 80, ty - 16, tx + 80, ty}, col, DT_CENTER | DT_BOTTOM);
    std::wstring st;
    if (p.hitstun) st += L"STUN ";
    if (p.dodging) st += L"DODGE ";
    if (!p.dodging && p.dodgeCd) st += L"dodge-cd ";
    if (!p.grounded) st += L"air";
    if (!st.empty()) {
        const int by = xf.Y(p.y) + 3;
        text(dc, st, {tx - 90, by, tx + 90, by + 15}, p.hitstun ? kStun : kDim, DT_CENTER | DT_TOP);
    }
}

// Draws the whole frame. cam: tracking camera (the caller smooths it).
void paintFrame(HDC dc, int W, int H, const Frame& f, double ageMs, const Cam& cam) {
    ::SetBkMode(dc, TRANSPARENT);
    HFONT fNormal = ::CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT fBold = ::CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT fSmall = ::CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldFont = ::SelectObject(dc, fNormal);

    const int headH = 44, sideW = 204, timeH = 58;
    const RECT all{0, 0, W, H};
    fill(dc, all, kBg);
    const RECT head{0, 0, W, headH};
    const RECT side{W - sideW, headH, W, H};
    const RECT tl{0, H - timeH, W - sideW, H};
    const RECT view{0, headH, W - sideW, H - timeH};
    fill(dc, head, kPanel);
    fill(dc, side, kPanel);
    fill(dc, tl, kPanel);
    wchar_t buf[256];

    // --- header: state + reason ---
    {
        ::SelectObject(dc, fBold);
        const bool stale = ageMs > 600.0;
        std::wstring st = !f.live ? L"NO DATA" : (f.botOn ? widen(f.state) : std::wstring(L"tracking"));
        for (auto& ch : st) ch = static_cast<wchar_t>(::towupper(ch));
        const COLORREF sc = !f.live || stale ? kDim : (f.state == "attack" || f.state == "punish" ? kMyHit : (f.state == "escape" || f.state == "guard" ? kHit : kMe));
        text(dc, st, {10, 3, 150, 23}, sc, DT_LEFT | DT_VCENTER);
        ::SelectObject(dc, fNormal);
        text(dc, !f.live ? widen(f.idle) : widen(f.why), {154, 3, W - 10, 23}, kText, DT_LEFT | DT_VCENTER);
        ::SelectObject(dc, fSmall);
        std::wstring l2;
        if (f.live && f.botOn) {
            l2 = L"opening: " + widen(f.open);
            if (!f.own.empty()) l2 += L"   ·   last attack: " + widen(f.own);
        } else if (f.live) {
            l2 = L"bot off (F6): only position, hitbox and path are drawn";
        }
        if (stale && f.live) l2 = L"data stale (" + std::to_wstring(static_cast<int>(ageMs)) + L" ms)";
        text(dc, l2, {10, 24, W - 10, 42}, kDim, DT_LEFT | DT_VCENTER);
    }

    // --- main view ---
    const int vw = view.right - view.left, vh = view.bottom - view.top;
    Xf xf;
    xf.cx = cam.x;
    xf.cy = cam.y;
    xf.s = cam.span > 1.0 ? vw / cam.span : 0.5;
    xf.px = view.left + vw / 2.0;
    xf.py = view.top + vh * 0.62;
    const int saved = ::SaveDC(dc);
    ::IntersectClipRect(dc, view.left, view.top, view.right, view.bottom);
    if (f.worldOk) {
        {
            Pen pen(dc, kKill, 1, PS_DASH);
            Brush br(dc);
            ::Rectangle(dc, xf.X(f.dL), xf.Y(f.dT), xf.X(f.dR), xf.Y(f.dB));
        }
        for (const Seg& s : f.segs) {
            Pen pen(dc, s.soft ? kSoft : kStage, s.soft ? 2 : 3);
            line(dc, xf.X(s.x1), xf.Y(s.y1), xf.X(s.x2), xf.Y(s.y2));
        }
    }
    if (f.live) {
        // Predicted paths: one point every 48 ms, 640 ms.
        auto path = [&](const std::vector<Pt>& p, COLORREF c) {
            for (std::size_t i = 2; i < p.size() && i < 40; i += 3) {
                const COLORREF cc = mix(p[i].stunned ? kStun : c, kBg, 0.25 + 0.5 * (static_cast<double>(i) / 40.0));
                Pen pen(dc, cc, 1);
                Brush br(dc, cc);
                const int x = xf.X(p[i].x), y = xf.Y(p[i].y);
                ::Ellipse(dc, x - 2, y - 2, x + 3, y + 3);
            }
        };
        path(f.oppPath, kOpp);
        path(f.mePath, kMe);

        // Hitbox frames: far future first (faded), then near; the one active now is filled.
        std::vector<const Cap*> hits;
        for (const Cap& c : f.caps) {
            if (c.kind == kOppHit || c.kind == kMyHit) hits.push_back(&c);
        }
        std::stable_sort(hits.begin(), hits.end(), [](const Cap* a, const Cap* b) { return a->tMs > b->tMs; });
        const Cap* firstReach = nullptr;
        for (const Cap* c : hits) {
            const bool mine = c->kind == kMyHit;
            const bool active = c->tMs <= 16.0;
            const COLORREF base = mine ? kMyHit : kHit;
            if (active) {
                Pen pen(dc, c->reach ? kReach : base, 2);
                Brush br(dc, mine ? kMyHitFill : kHitFill);
                capsule(dc, xf, *c);
            } else {
                const double k = std::clamp(c->tMs / 480.0, 0.0, 1.0);
                Pen pen(dc, mix(c->reach ? kReach : base, kBg, 0.15 + 0.6 * k), c->reach ? 2 : 1);
                Brush br(dc);
                capsule(dc, xf, *c);
            }
            if (!mine && c->reach && (firstReach == nullptr || c->tMs < firstReach->tMs)) firstReach = c;
        }
        Cap myHurt, oppHurt;
        bool hasMy = false, hasOpp = false;
        for (const Cap& c : f.caps) {
            if (c.kind == kMyHurt) {
                myHurt = c;
                hasMy = true;
            } else if (c.kind == kOppHurt) {
                oppHurt = c;
                hasOpp = true;
            }
        }
        if (f.opp.ok && hasOpp) drawFighter(dc, xf, f.opp, oppHurt, kOpp, L"OPP", fSmall);
        if (f.me.ok && hasMy) drawFighter(dc, xf, f.me, myHurt, kMe, L"ME", fSmall);
        if (firstReach != nullptr) {
            ::SelectObject(dc, fBold);
            std::swprintf(buf, 256, L"+%.0f ms", std::max(0.0, firstReach->tMs));
            const int x = xf.X((firstReach->ax + firstReach->bx) / 2.0), y = xf.Y(std::min(firstReach->ay, firstReach->by) - firstReach->r);
            text(dc, buf, {x - 70, y - 20, x + 70, y - 2}, kReach, DT_CENTER | DT_BOTTOM);
        }
    } else {
        ::SelectObject(dc, fBold);
        text(dc, L"waiting for match", view, kDim, DT_CENTER | DT_VCENTER);
    }
    ::RestoreDC(dc, saved);

    // --- timeline (640 ms from now) ---
    {
        const int x0 = tl.left + 70, x1 = tl.right - 14;
        const double span = 640.0;
        auto X = [&](double ms) { return x0 + static_cast<int>(std::lround(std::clamp(ms, 0.0, span) / span * (x1 - x0))); };
        const int r1 = tl.top + 8, r2 = tl.top + 26, rh = 12;
        ::SelectObject(dc, fSmall);
        text(dc, L"threat", {tl.left + 8, r1 - 2, x0 - 6, r1 + rh + 2}, kDim, DT_LEFT | DT_VCENTER);
        text(dc, L"dodge", {tl.left + 8, r2 - 2, x0 - 6, r2 + rh + 2}, kDim, DT_LEFT | DT_VCENTER);
        fill(dc, {x0, r1, x1, r1 + rh}, kBg);
        fill(dc, {x0, r2, x1, r2 + rh}, kBg);
        if (f.live && f.simKnown) {
            if (f.tEnd >= 0.0) fill(dc, {x0, r1 + 4, X(f.tEnd) + 1, r1 + rh - 4}, mix(kHit, kBg, 0.6));
            if (f.tFirst >= 0.0) fill(dc, {X(f.tFirst), r1, std::max(X(f.tFirst) + 3, X(f.tLast + 16.0)), r1 + rh}, kHit);
        }
        if (f.live && f.sdOk) {
            if (f.sdActive) {
                fill(dc, {x0, r2, std::max(x0 + 2, X(f.dodgeLeftMs)), r2 + rh}, kBlue);
            } else if (!f.sdCd && !f.sdOwnAtk) {
                // If pressed now: startup delay ~13 ms (measured p50), effective invulnerability duration - 32 ms.
                const double len = f.me.grounded ? f.dodgeLenGround : f.dodgeLenAir;
                if (len > 40.0) {
                    Pen pen(dc, kBlue, 1);
                    Brush br(dc);
                    ::Rectangle(dc, X(13.0), r2, X(13.0 + len - 32.0), r2 + rh);
                }
            }
        }
        for (int ms = 0; ms <= 600; ms += 100) {
            const int x = X(ms);
            Pen pen(dc, kBorder, 1);
            line(dc, x, r1 - 2, x, r2 + rh + 2);
            std::swprintf(buf, 256, L"%d", ms);
            text(dc, buf, {x - 20, r2 + rh + 2, x + 20, tl.bottom}, kDim, DT_CENTER | DT_TOP);
        }
    }

    // --- side panel ---
    {
        const int x = side.left + 10, xr = side.right - 8;
        int y = side.top + 8;
        auto row = [&](const std::wstring& a, const std::wstring& b, COLORREF cb) {
            ::SelectObject(dc, fSmall);
            text(dc, a, {x, y, x + 74, y + 17}, kDim, DT_LEFT | DT_VCENTER);
            ::SelectObject(dc, fNormal);
            text(dc, b, {x + 76, y, xr, y + 17}, cb, DT_LEFT | DT_VCENTER);
            y += 19;
        };
        row(L"bot", f.botOn ? L"PLAYING" : L"off", f.botOn ? kGreen : kDim);
        if (f.live) {
            std::swprintf(buf, 256, L"%.0f", f.me.damage);
            row(L"me", f.me.damage >= 0.0 ? std::wstring(buf) + L"  " + widen(f.me.weapon) : widen(f.me.weapon), kMe);
            std::swprintf(buf, 256, L"%.0f", f.opp.damage);
            row(L"opp", f.opp.damage >= 0.0 ? std::wstring(buf) + L"  " + widen(f.opp.weapon) : widen(f.opp.weapon), kOpp);
            if (!f.sdOk) {
                row(L"dodge", L"?", kDim);
            } else if (f.sdActive) {
                std::swprintf(buf, 256, L"ACTIVE %.0f ms", f.dodgeLeftMs);
                row(L"dodge", buf, kBlue);
            } else if (f.sdCd) {
                row(L"dodge", L"cooldown", kHit);
            } else if (f.sdOwnAtk) {
                row(L"dodge", L"attacking", kOpp);
            } else {
                row(L"dodge", L"READY", kGreen);
            }
            row(L"opp dodge", f.opp.dodging ? L"DODGE" : (f.opp.dodgeCd ? L"cooldown" : L"ready"),
                f.opp.dodging ? kBlue : (f.opp.dodgeCd ? kGreen : kDim));
            if (f.thPending || f.simKnown) {
                std::wstring t;
                if (f.simKnown && f.tFirst >= 0.0) {
                    std::swprintf(buf, 256, L"hits at +%.0f ms", f.tFirst);
                    t = buf;
                } else if (f.simKnown) {
                    std::swprintf(buf, 256, L"no hit (gap %.0f)", f.gap);
                    t = buf;
                } else {
                    t = L"no table";
                }
                row(L"threat", t, f.simKnown && f.tFirst >= 0.0 ? kHit : kDim);
                std::wstring g;
                if (f.thAwait) g = L"dodge pressed";
                else if (f.thVeto) g = L"dodge held back";
                else if (f.thHeld) g = L"holding";
                else if (f.thPending && f.thGate) g = L"dodge at gate";
                else if (f.thPending) g = L"tracking";
                if (!g.empty()) {
                    std::swprintf(buf, 256, L"power %u", f.thPower);
                    row(buf, g, kText);
                }
            } else {
                row(L"threat", L"none", kDim);
            }
            if (f.botOn) {
                std::swprintf(buf, 256, L"%d / %d hits", f.attacks, f.hits);
                row(L"attacks", buf, kText);
            }
            if (!f.kills.empty()) {
                y += 4;
                ::SelectObject(dc, fSmall);
                text(dc, L"KO threshold (model, by position)", {x, y, xr, y + 16}, kDim, DT_LEFT | DT_VCENTER);
                y += 17;
                for (const KillRow& k : f.kills) {
                    const bool ok = f.opp.damage >= 0.0 && f.opp.damage >= k.need;
                    std::swprintf(buf, 256, L"%.0f%ls", k.need, ok ? L"  ✓" : L"");
                    ::SelectObject(dc, fSmall);
                    text(dc, widen(k.name), {x, y, x + 110, y + 16}, ok ? kGreen : kText, DT_LEFT | DT_VCENTER);
                    text(dc, buf, {x + 112, y, xr, y + 16}, ok ? kGreen : kDim, DT_LEFT | DT_VCENTER);
                    y += 16;
                }
            }
        }
        // Minimap: the whole stage + KO lines.
        if (f.worldOk && f.dR > f.dL && f.dB > f.dT) {
            const int mw = sideW - 20, mh = 84;
            const RECT mr{side.left + 10, side.bottom - mh - 10, side.left + 10 + mw, side.bottom - 10};
            if (mr.top > y + 4) {
                fill(dc, mr, kBg);
                const double sx = (mw - 8) / (f.dR - f.dL), sy = (mh - 8) / (f.dB - f.dT);
                const double s = std::min(sx, sy);
                const double ox = mr.left + (mw - (f.dR - f.dL) * s) / 2.0, oy = mr.top + (mh - (f.dB - f.dT) * s) / 2.0;
                auto MX = [&](double wx) { return static_cast<int>(std::lround(ox + (wx - f.dL) * s)); };
                auto MY = [&](double wy) { return static_cast<int>(std::lround(oy + (wy - f.dT) * s)); };
                {
                    Pen pen(dc, kKill, 1);
                    Brush br(dc);
                    ::Rectangle(dc, MX(f.dL), MY(f.dT), MX(f.dR) + 1, MY(f.dB) + 1);
                }
                for (const Seg& sg : f.segs) {
                    Pen pen(dc, sg.soft ? kSoft : kStage, 1);
                    line(dc, MX(sg.x1), MY(sg.y1), MX(sg.x2), MY(sg.y2));
                }
                auto dot = [&](const Fighter& p, COLORREF c) {
                    if (!p.ok) return;
                    Pen pen(dc, c, 1);
                    Brush br(dc, c);
                    const int px = MX(p.x), py = MY(p.y - 40.0);
                    ::Ellipse(dc, px - 3, py - 3, px + 4, py + 4);
                };
                dot(f.opp, kOpp);
                dot(f.me, kMe);
            }
        }
    }
    {
        Pen pen(dc, kBorder, 1);
        Brush br(dc);
        ::Rectangle(dc, 0, 0, W, H);
        line(dc, 0, headH, W, headH);
        line(dc, W - sideW, headH, W - sideW, H);
        line(dc, 0, H - timeH, W - sideW, H - timeH);
    }
    ::SelectObject(dc, oldFont);
    ::DeleteObject(fNormal);
    ::DeleteObject(fBold);
    ::DeleteObject(fSmall);
}

double viewAspect(int W, int H) {
    const double vw = std::max(1, W - 204), vh = std::max(1, H - 44 - 58);
    return vw / vh;
}

}  // namespace

View::~View() { stop(); }

bool View::start(int x, int y, int w, int h, int alpha, bool visible) {
    if (thread_.joinable()) return true;
    thread_ = std::thread(&View::threadMain, this, x, y, w, h, alpha, visible);
    for (int i = 0; i < 200 && !ready_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return hwnd_.load() != nullptr;
}

void View::stop() {
    if (!thread_.joinable()) return;
    if (HWND h = hwnd_.load()) ::PostMessageW(h, WM_CLOSE, 0, 0);
    thread_.join();
    hwnd_.store(nullptr);
}

void View::toggle() {
    if (HWND h = hwnd_.load()) ::PostMessageW(h, WM_APP_TOGGLE, 0, 0);
}

void View::setVisible(bool show) {
    if (HWND h = hwnd_.load()) ::PostMessageW(h, WM_APP_SHOW, show ? 1 : 0, 0);
}

void View::publish(Frame&& f) {
    std::lock_guard<std::mutex> lk(mu_);
    frame_ = std::move(f);
    frameAtMs_ = static_cast<double>(::GetTickCount64());
}

void View::threadMain(int x, int y, int w, int h, int alpha, bool visible) {
    using SetCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (auto fn = reinterpret_cast<SetCtxFn>(reinterpret_cast<void*>(
            ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")))) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &View::wndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    ::RegisterClassExW(&wc);
    // WS_EX_TRANSPARENT: mouse clicks pass through to the window underneath (the game); WS_EX_NOACTIVATE: does not steal focus.
    HWND hw = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                kClassName, L"BH Auto Dodge Visual", WS_POPUP, x, y, w, h, nullptr, nullptr, wc.hInstance,
                                this);
    if (hw == nullptr) {
        ready_.store(true);
        return;
    }
    ::SetLayeredWindowAttributes(hw, 0, static_cast<BYTE>(std::clamp(alpha, 40, 255)), LWA_ALPHA);
    hwnd_.store(hw);
    visible_.store(visible);
    if (visible) ::ShowWindow(hw, SW_SHOWNOACTIVATE);
    ::SetTimer(hw, kTimerId, 16, nullptr);
    ready_.store(true);
    MSG msg;
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    ::UnregisterClassW(kClassName, wc.hInstance);
}

LRESULT CALLBACK View::wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
        ::SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    auto* self = reinterpret_cast<View*>(::GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self != nullptr) return self->handle(h, m, w, l);
    return ::DefWindowProcW(h, m, w, l);
}

LRESULT View::handle(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_APP_TOGGLE:
        case WM_APP_SHOW: {
            const bool show = m == WM_APP_SHOW ? w != 0 : !visible_.load();
            visible_.store(show);
            if (show) {
                ::ShowWindow(h, SW_SHOWNOACTIVATE);
                ::SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            } else {
                ::ShowWindow(h, SW_HIDE);
            }
            return 0;
        }
        case WM_TIMER:
            if (visible_.load()) {
                static int n = 0;
                if (++n % 60 == 0) ::SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                ::InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC wdc = ::BeginPaint(h, &ps);
            RECT rc;
            ::GetClientRect(h, &rc);
            const int W = rc.right, H = rc.bottom;
            Frame f;
            double age = 0.0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                f = frame_;
                age = static_cast<double>(::GetTickCount64()) - frameAtMs_;
            }
            if (age > 2000.0) {
                f.live = false;
                if (f.idle.empty()) f.idle = "no data coming in";
            }
            const Cam t = targetCam(f, viewAspect(W, H));
            if (camSpan_ <= 0.0) {
                camX_ = t.x;
                camY_ = t.y;
                camSpan_ = t.span;
            } else {
                camX_ += (t.x - camX_) * 0.18;
                camY_ += (t.y - camY_) * 0.18;
                camSpan_ += (t.span - camSpan_) * 0.10;
            }
            HDC dc = ::CreateCompatibleDC(wdc);
            HBITMAP bmp = ::CreateCompatibleBitmap(wdc, W, H);
            HGDIOBJ old = ::SelectObject(dc, bmp);
            paintFrame(dc, W, H, f, age, Cam{camX_, camY_, camSpan_});
            ::BitBlt(wdc, 0, 0, W, H, dc, 0, 0, SRCCOPY);
            ::SelectObject(dc, old);
            ::DeleteObject(bmp);
            ::DeleteDC(dc);
            ::EndPaint(h, &ps);
            return 0;
        }
        case WM_CLOSE:
            ::DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            ::KillTimer(h, kTimerId);
            ::PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(h, m, w, l);
}

bool View::renderToBmp(const Frame& f, int w, int h, const std::wstring& path) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = h;  // bottom-up (BMP file layout)
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = ::GetDC(nullptr);
    HDC dc = ::CreateCompatibleDC(screen);
    HBITMAP bmp = ::CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ::ReleaseDC(nullptr, screen);
    if (bmp == nullptr || bits == nullptr) {
        ::DeleteDC(dc);
        return false;
    }
    HGDIOBJ old = ::SelectObject(dc, bmp);
    paintFrame(dc, w, h, f, 0.0, targetCam(f, viewAspect(w, h)));
    ::GdiFlush();
    const DWORD stride = static_cast<DWORD>((w * 3 + 3) & ~3);
    const DWORD size = stride * static_cast<DWORD>(h);
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + size;
    bool ok = false;
    FILE* fp = nullptr;
    if (::_wfopen_s(&fp, path.c_str(), L"wb") == 0 && fp != nullptr) {
        ok = std::fwrite(&fh, sizeof(fh), 1, fp) == 1 && std::fwrite(&bi.bmiHeader, sizeof(BITMAPINFOHEADER), 1, fp) == 1 &&
             std::fwrite(bits, 1, size, fp) == size;
        std::fclose(fp);
    }
    ::SelectObject(dc, old);
    ::DeleteObject(bmp);
    ::DeleteDC(dc);
    return ok;
}

}  // namespace vis
