#include "Esp.hpp"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "Log.hpp"

using Microsoft::WRL::ComPtr;

namespace vis {

namespace {

constexpr wchar_t kEspClass[] = L"NbotEsp2";
constexpr UINT WM_APP_ESP_SHOW = WM_APP + 41;

// ---- Palette -----------------------------------------------------------------------------------------------
struct Rgb {
    float r, g, b;
};
constexpr Rgb kMe{0.204f, 0.878f, 0.631f};     // #34E0A1 mint
constexpr Rgb kFoe{1.000f, 0.302f, 0.427f};    // #FF4D6D coral
constexpr Rgb kHot{1.000f, 0.180f, 0.302f};    // #FF2E4D will hit
constexpr Rgb kStun{1.000f, 0.761f, 0.239f};   // #FFC23D stun
constexpr Rgb kDodge{0.353f, 0.722f, 1.000f};  // #5AB8FF dodge / invulnerable
constexpr Rgb kRecov{0.725f, 0.549f, 1.000f};  // #B98CFF recovery
constexpr Rgb kWhite{0.949f, 0.961f, 0.980f};
constexpr Rgb kDim{0.780f, 0.800f, 0.840f};
constexpr Rgb kInk{0.039f, 0.047f, 0.071f};    // #0A0C12 panel
constexpr Rgb kGold{1.000f, 0.788f, 0.302f};   // crate
constexpr Rgb kLime{0.486f, 0.949f, 0.612f};   // weapon

D2D1_COLOR_F col(Rgb c, float a) { return D2D1::ColorF(c.r, c.g, c.b, a); }

Rgb mix(Rgb a, Rgb b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

// Damage color: white -> yellow (100) -> orange (160) -> red (230+), smooth transition.
Rgb dmgCol(double d) {
    if (d < 0.0) return kDim;
    constexpr Rgb y{1.0f, 0.878f, 0.400f}, o{1.0f, 0.624f, 0.263f}, r{1.0f, 0.302f, 0.302f};
    if (d < 100.0) return mix(kWhite, y, static_cast<float>(d / 100.0));
    if (d < 160.0) return mix(y, o, static_cast<float>((d - 100.0) / 60.0));
    return mix(o, r, static_cast<float>((d - 160.0) / 70.0));
}

std::wstring widen(const std::string& s) {
    std::wstring w;
    w.reserve(s.size());
    for (const unsigned char c : s) w.push_back(static_cast<wchar_t>(c));
    return w;
}

// ---- Fonts (scale-dependent) -------------------------------------------------------------------------------
struct Fonts {
    ComPtr<IDWriteFactory> dw;
    ComPtr<IDWriteTextFormat> num;    // damage number
    ComPtr<IDWriteTextFormat> label;  // weapon / item name
    ComPtr<IDWriteTextFormat> tiny;   // ms, small label
    ComPtr<IDWriteTextFormat> hud;    // bottom-left panel
    ComPtr<IDWriteTextFormat> hudB;
    float u = -1.0f;

    bool ensure(float scale) {
        if (dw == nullptr &&
            FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) {
            return false;
        }
        if (std::fabs(scale - u) < 0.01f && num != nullptr) return true;
        u = scale;
        auto mk = [&](const wchar_t* fam, DWRITE_FONT_WEIGHT wt, float px, ComPtr<IDWriteTextFormat>& out) {
            out.Reset();
            if (FAILED(dw->CreateTextFormat(fam, nullptr, wt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            px, L"tr-tr", out.GetAddressOf()))) {
                return false;
            }
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            return true;
        };
        // Bahnschrift (Windows 10+) is DIN-like, for numbers; if missing, DirectWrite falls back to the default.
        return mk(L"Bahnschrift", DWRITE_FONT_WEIGHT_SEMI_BOLD, 15.0f * u, num) &&
               mk(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f * u, label) &&
               mk(L"Bahnschrift", DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.0f * u, tiny) &&
               mk(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 13.0f * u, hud) &&
               mk(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD, 13.0f * u, hudB);
    }
};

// ---- Painter -----------------------------------------------------------------------------------------------
struct Painter {
    ID2D1Factory1* fac = nullptr;
    ID2D1RenderTarget* rt = nullptr;
    Fonts* fonts = nullptr;
    ComPtr<ID2D1SolidColorBrush> br;
    ComPtr<ID2D1StrokeStyle> round, dash;
    float u = 1.0f;

    bool init() {
        if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), br.GetAddressOf()))) return false;
        D2D1_STROKE_STYLE_PROPERTIES p = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        if (FAILED(fac->CreateStrokeStyle(p, nullptr, 0, round.GetAddressOf()))) return false;
        p.dashStyle = D2D1_DASH_STYLE_CUSTOM;
        const float d[] = {3.0f, 4.0f};
        return SUCCEEDED(fac->CreateStrokeStyle(p, d, 2, dash.GetAddressOf()));
    }

    ID2D1SolidColorBrush* c(Rgb k, float a) {
        br->SetColor(col(k, a));
        return br.Get();
    }

    void line(float x1, float y1, float x2, float y2, Rgb k, float a, float w, bool dashed = false) {
        rt->DrawLine({x1, y1}, {x2, y2}, c(k, a), w, dashed ? dash.Get() : round.Get());
    }

    void disc(float x, float y, float r, Rgb k, float a) { rt->FillEllipse(D2D1::Ellipse({x, y}, r, r), c(k, a)); }

    void ring(float x, float y, float r, Rgb k, float a, float w) {
        rt->DrawEllipse(D2D1::Ellipse({x, y}, r, r), c(k, a), w);
    }

    void pill(float l, float t, float r, float b, float a) {
        const float rad = (b - t) / 2.0f;
        const D2D1_ROUNDED_RECT rr{{l, t, r, b}, rad, rad};
        rt->FillRoundedRectangle(rr, c(kInk, 0.72f * a));
        rt->DrawRoundedRectangle(rr, c(kWhite, 0.10f * a), 1.0f);
    }

    ComPtr<IDWriteTextLayout> layout(IDWriteTextFormat* f, const std::wstring& s) {
        ComPtr<IDWriteTextLayout> l;
        fonts->dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), f, 4000.0f, 400.0f, l.GetAddressOf());
        return l;
    }

    static D2D1_SIZE_F size(IDWriteTextLayout* l) {
        DWRITE_TEXT_METRICS m{};
        if (l != nullptr) l->GetMetrics(&m);
        return {m.widthIncludingTrailingWhitespace, m.height};
    }

    // Text with a shadow (a single shadow offset downward): for free-standing labels.
    void text(IDWriteTextLayout* l, float x, float y, Rgb k, float a, bool shadow = true) {
        if (l == nullptr) return;
        if (shadow) rt->DrawTextLayout({x, y + 1.0f * u}, l, c(kInk, 0.75f * a));
        rt->DrawTextLayout({x, y}, l, c(k, a));
    }

    // Capsule: a rotated rounded rectangle.
    void capsule(float ax, float ay, float bx, float by, float r, Rgb k, float fillA, float lineA, float w) {
        const float dx = bx - ax, dy = by - ay, len = std::hypot(dx, dy);
        const float cx = (ax + bx) / 2.0f, cy = (ay + by) / 2.0f;
        const float ang = len > 0.5f ? std::atan2(dy, dx) * 57.29578f : 0.0f;
        D2D1_MATRIX_3X2_F old;
        rt->GetTransform(&old);
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(ang, {cx, cy}) * old);
        const D2D1_ROUNDED_RECT rr{{cx - len / 2.0f - r, cy - r, cx + len / 2.0f + r, cy + r}, r, r};
        if (fillA > 0.0f) rt->FillRoundedRectangle(rr, c(k, fillA));
        if (lineA > 0.0f) rt->DrawRoundedRectangle(rr, c(k, lineA), w);
        rt->SetTransform(old);
    }

    void paint(const Frame& f, const EspOptions& o, float W, float H, double age);
    void hud(const Frame& f, const EspOptions& o, float H, bool camOk);
    float fighter(const Fighter& g, bool mine, bool target, const EspOptions& o, float cx, float fy, float s);
};

void Painter::hud(const Frame& f, const EspOptions& o, float H, bool camOk) {
    if (!o.assist && camOk) return;
    std::wstring l1, l2;
    Rgb dot = kDim;
    if (!camOk) {
        l1 = L"ESP";
        l2 = widen(f.live && !f.gcamOk ? std::string("camera unreadable") : (f.idle.empty() ? "no data" : f.idle));
    } else {
        l1 = L"BOT";
        std::string st = f.botOn ? f.state : "off";
        if (f.botOn && !f.open.empty()) st += "  [" + f.open + "]";
        l2 = widen(st);
        dot = f.botOn ? kMe : kDim;
    }
    std::string why = f.botOn ? f.why : "";
    if (why.size() > 96) why = why.substr(0, 93) + "...";
    auto a = layout(fonts->hudB.Get(), l1);
    auto b = layout(fonts->hud.Get(), l2);
    auto w = why.empty() ? nullptr : layout(fonts->hud.Get(), widen(why));
    const D2D1_SIZE_F sa = size(a.Get()), sb = size(b.Get()), sw = size(w.Get());
    const float pad = 10.0f * u, gap = 8.0f * u, dotR = 3.5f * u;
    const float row1 = (std::max)(sa.height, sb.height);
    const float width = pad + dotR * 2 + gap + sa.width + gap + sb.width + pad;
    const float pw = (std::max)(width, sw.width + 2 * pad);
    const float ph = pad + row1 + (w ? sw.height + 2.0f * u : 0.0f) + pad;
    const float l = 16.0f * u, t = H - 16.0f * u - ph;
    const D2D1_ROUNDED_RECT rr{{l, t, l + pw, t + ph}, 8.0f * u, 8.0f * u};
    rt->FillRoundedRectangle(rr, c(kInk, 0.62f));
    rt->DrawRoundedRectangle(rr, c(kWhite, 0.08f), 1.0f);
    float x = l + pad;
    disc(x + dotR, t + pad + row1 / 2.0f, dotR, dot, 0.95f);
    x += dotR * 2 + gap;
    text(a.Get(), x, t + pad, kWhite, 0.95f, false);
    x += sa.width + gap;
    text(b.Get(), x, t + pad, f.botOn ? kDodge : kDim, 0.95f, false);
    if (w) text(w.Get(), l + pad, t + pad + row1 + 2.0f * u, kDim, 0.80f, false);
}

// One fighter: corner frame, top label (weapon / CPU), target arrow, resource pill under the feet. Returns the y below the pill.
float Painter::fighter(const Fighter& g, bool mine, bool target, const EspOptions& o, float cx, float fy, float s) {
    const bool spawn = g.state == 5 || g.state == 6;
    const float a = spawn ? 0.45f : 0.95f;
    const float hw = (std::max)(10.0f * u, static_cast<float>(o.boxHalfW) * s);
    const float bh = (std::max)(24.0f * u, static_cast<float>(o.boxH) * s);
    const float l = cx - hw, r = cx + hw, t = fy - bh, b = fy;
    const bool stun = g.hitstun || g.stunLeftMs > 0.0;
    const Rgb bc = g.dodging ? kDodge : (stun ? kStun : (mine ? kMe : kFoe));
    const float sw = (g.attack != 0 ? 2.6f : 1.8f) * u;
    const float cl = (std::min)(r - l, b - t) * 0.24f;
    auto corners = [&](Rgb k, float al, float w) {
        line(l, t, l + cl, t, k, al, w);
        line(l, t, l, t + cl, k, al, w);
        line(r, t, r - cl, t, k, al, w);
        line(r, t, r, t + cl, k, al, w);
        line(l, b, l + cl, b, k, al, w);
        line(l, b, l, b - cl, k, al, w);
        line(r, b, r - cl, b, k, al, w);
        line(r, b, r, b - cl, k, al, w);
    };
    corners(kInk, 0.35f * a, sw + 2.0f * u);
    corners(bc, a, sw);

    // Top label: weapon (+ CPU). On my own character the weapon is already known: opponent only.
    float top = t - 4.0f * u;
    if (!mine && (!g.weapon.empty() || g.cpu)) {
        std::string s1 = g.weapon.empty() ? "" : g.weapon;
        if (g.cpu) s1 += s1.empty() ? "CPU" : "  CPU";
        auto lt = layout(fonts->label.Get(), widen(s1));
        const D2D1_SIZE_F z = size(lt.Get());
        top -= z.height;
        text(lt.Get(), cx - z.width / 2.0f, top, kWhite, 0.80f * a);
    }
    if (o.target && target) {
        const float ty = top - 5.0f * u, tw = 6.5f * u, th = 6.0f * u;
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(fac->CreatePathGeometry(geo.GetAddressOf()))) {
            ComPtr<ID2D1GeometrySink> sk;
            if (SUCCEEDED(geo->Open(sk.GetAddressOf()))) {
                sk->BeginFigure({cx - tw, ty - th}, D2D1_FIGURE_BEGIN_FILLED);
                const D2D1_POINT_2F pts[2] = {{cx + tw, ty - th}, {cx, ty}};
                sk->AddLines(pts, 2);
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close();
                rt->DrawGeometry(geo.Get(), c(kInk, 0.55f), 2.0f * u, round.Get());
                rt->FillGeometry(geo.Get(), c(kWhite, 0.95f));
            }
        }
    }
    if (!o.resources) return b;

    // Resource pill: [damage] | (J)(J)  (R)  (D)
    wchar_t num[16];
    if (g.damage >= 0.0) {
        std::swprintf(num, 16, L"%.0f", g.damage);
    } else {
        std::swprintf(num, 16, L"-");
    }
    auto nl = layout(fonts->num.Get(), num);
    const D2D1_SIZE_F nz = size(nl.Get());
    const float ph = 22.0f * u, pad = 9.0f * u, dr = 4.4f * u, step = 13.0f * u, grp = 5.0f * u, div = 8.0f * u;
    const float dotsW = 3 * step + 2 * grp;
    const float pw = pad + nz.width + div + div + 2 * dr + dotsW + pad;
    const float pl = cx - pw / 2.0f, pt = b + 6.0f * u, pb = pt + ph;
    pill(pl, pt, pl + pw, pb, a);
    const float my = pt + ph / 2.0f;
    text(nl.Get(), pl + pad, my - nz.height / 2.0f, dmgCol(g.damage), a, false);
    const float dvx = pl + pad + nz.width + div;
    line(dvx, my - 5.0f * u, dvx, my + 5.0f * u, kWhite, 0.15f * a, 1.0f);
    float x = dvx + div + dr;
    // Air jumps (at most 2; _-43A #3086, same as jumpsLeft in Bot.cpp)
    for (int i = 0; i < 2; ++i) {
        if (g.airJumpsUsed < 0) {
            ring(x, my, dr - 0.5f, kWhite, 0.15f * a, 1.0f);
        } else if (i < 2 - g.airJumpsUsed) {
            disc(x, my, dr, kWhite, 0.95f * a);
        } else {
            ring(x, my, dr - 0.5f, kWhite, 0.28f * a, 1.2f);
        }
        x += step;
    }
    x += grp;
    if (g.recoveryUsed == 0) {
        disc(x, my, dr, kRecov, 0.95f * a);
    } else {
        ring(x, my, dr - 0.5f, g.recoveryUsed < 0 ? kWhite : kRecov, (g.recoveryUsed < 0 ? 0.15f : 0.40f) * a, 1.2f);
    }
    x += step + grp;
    if (g.dodging) {
        disc(x, my, dr, kDodge, a);
        ring(x, my, dr + 2.5f * u, kDodge, 0.55f * a, 1.2f);
    } else if (g.dodgeCd) {
        ring(x, my, dr - 0.5f, kDodge, 0.35f * a, 1.2f);
    } else {
        disc(x, my, dr, kDodge, 0.95f * a);
    }
    float bottom = pb;
    // Stun: a thin amber line under the pill (1 s = full) + remaining ms
    if (g.stunLeftMs > 0.0) {
        const float y = pb + 4.0f * u, frac = static_cast<float>(std::clamp(g.stunLeftMs / 1000.0, 0.04, 1.0));
        line(pl + ph / 2, y, pl + ph / 2 + (pw - ph) * frac, y, kStun, 0.95f * a, 2.5f * u);
        wchar_t ms[24];
        std::swprintf(ms, 24, L"%.0f", g.stunLeftMs);
        auto ml = layout(fonts->tiny.Get(), ms);
        const D2D1_SIZE_F mz = size(ml.Get());
        text(ml.Get(), pl + pw + 4.0f * u, y - mz.height / 2.0f, kStun, 0.95f * a);
        bottom = y + 2.0f * u;
    }
    return bottom;
}

void Painter::paint(const Frame& f, const EspOptions& o, float W, float H, double age) {
    u = (std::max)(0.6f, H / 1080.0f);
    if (!fonts->ensure(u)) return;
    const bool camOk = age <= 1000.0 && f.live && f.gcamOk && f.gcw > 0.0 && f.gch > 0.0;
    if (!camOk) {
        hud(f, o, H, false);
        return;
    }
    const float s = static_cast<float>((std::min)(W / f.gcw, H / f.gch));
    const float ox = static_cast<float>((W - f.gcw * s) / 2.0), oy = static_cast<float>((H - f.gch * s) / 2.0);
    auto X = [&](double x) { return ox + static_cast<float>(x - f.gcx) * s; };
    auto Y = [&](double y) { return oy + static_cast<float>(y - f.gcy) * s; };

    std::vector<const Fighter*> foes;
    if (!f.foes.empty()) {
        for (const Fighter& g : f.foes) foes.push_back(&g);
    } else if (f.opp.ok) {
        foes.push_back(&f.opp);
    }
    auto alive = [](const Fighter& g) { return g.ok && (g.state == 0 || g.state == 5 || g.state == 6); };

    // KO lines: almost invisible from afar, they become prominent when a fighter is within 600 units.
    if (o.blast && f.worldOk) {
        auto koAlpha = [&](bool vert, double v) {
            double d = 1.0e9;
            auto one = [&](const Fighter& g) {
                if (alive(g)) d = (std::min)(d, std::fabs((vert ? g.x : g.y) - v));
            };
            one(f.me);
            for (const Fighter* g : foes) one(*g);
            return static_cast<float>(0.07 + 0.55 * std::clamp(1.0 - (d - 150.0) / 450.0, 0.0, 1.0));
        };
        line(X(f.dL), 0, X(f.dL), H, kFoe, koAlpha(true, f.dL), 1.5f * u, true);
        line(X(f.dR), 0, X(f.dR), H, kFoe, koAlpha(true, f.dR), 1.5f * u, true);
        line(0, Y(f.dT), W, Y(f.dT), kFoe, koAlpha(false, f.dT), 1.5f * u, true);
        line(0, Y(f.dB), W, Y(f.dB), kFoe, koAlpha(false, f.dB), 1.5f * u, true);
    }
    if (o.segments && f.worldOk) {
        for (const Seg& g : f.segs) {
            line(X(g.x1), Y(g.y1), X(g.x2), Y(g.y2), g.soft ? kDodge : kWhite, 0.35f, 1.5f * u);
        }
    }
    // Predicted paths: from the middle of the body, a thin line that fades toward the end + an arrival ring.
    if (o.paths) {
        const double mid = o.boxH * 0.5;
        auto path = [&](const std::vector<Pt>& p, Rgb k, float a0) {
            const std::size_t n = p.size();
            for (std::size_t i = 1; i < n; ++i) {
                const float a = a0 * (1.0f - static_cast<float>(i) / static_cast<float>(n));
                line(X(p[i - 1].x), Y(p[i - 1].y - mid), X(p[i].x), Y(p[i].y - mid), p[i].stunned ? kStun : k, a,
                     2.0f * u);
            }
            if (n > 1) ring(X(p[n - 1].x), Y(p[n - 1].y - mid), 3.0f * u, k, a0 * 0.5f, 1.2f * u);
        };
        path(f.mePath, kMe, 0.40f);
        path(f.oppPath, kFoe, 0.55f);
    }
    // Hit capsules: the opponent's get a light fill while active, prominent if they will hit me; future frames are only a faint line.
    if (o.hitboxes || o.hurtboxes) {
        for (const Cap& cp : f.caps) {
            const float ax = X(cp.ax), ay = Y(cp.ay), bx = X(cp.bx), by = Y(cp.by);
            const float r = (std::max)(1.0f, static_cast<float>(cp.r) * s);
            switch (cp.kind) {
                case kMyHurt:
                case kOppHurt:
                    if (o.hurtboxes) capsule(ax, ay, bx, by, r, cp.kind == kMyHurt ? kMe : kFoe, 0.0f, 0.30f, 1.0f * u);
                    break;
                case kOppHit: {
                    if (!o.hitboxes || cp.tMs > 200.0) break;
                    if (cp.tMs <= 0.0) {
                        capsule(ax, ay, bx, by, r, cp.reach ? kHot : kFoe, cp.reach ? 0.30f : 0.16f,
                                cp.reach ? 0.95f : 0.65f, (cp.reach ? 2.0f : 1.5f) * u);
                    } else {
                        const float fade = 1.0f - static_cast<float>(cp.tMs / 200.0);
                        capsule(ax, ay, bx, by, r, cp.reach ? kHot : kFoe, 0.0f,
                                (cp.reach ? 0.25f : 0.10f) + 0.30f * fade, 1.0f * u);
                    }
                    break;
                }
                default:
                    if (!o.hitboxes || cp.tMs > 200.0) break;
                    capsule(ax, ay, bx, by, r, kMe, 0.0f, cp.tMs <= 0.0 ? 0.50f : 0.22f, 1.2f * u);
                    break;
            }
        }
    }
    // Weapons / crates on the ground: a small diamond + a name pill.
    if (o.items) {
        for (const ItemPt& it : f.items) {
            const float x = X(it.x), y = Y(it.y) - 30.0f * s;
            const Rgb k = it.crate ? kGold : kLime;
            const float d = 6.0f * u;
            D2D1_MATRIX_3X2_F old;
            rt->GetTransform(&old);
            rt->SetTransform(D2D1::Matrix3x2F::Rotation(45.0f, {x, y}) * old);
            const D2D1_RECT_F rc{x - d, y - d, x + d, y + d};
            rt->FillRectangle(rc, c(k, 0.90f));
            rt->DrawRectangle(rc, c(kInk, 0.60f), 1.2f * u);
            rt->SetTransform(old);
            auto lt = layout(fonts->tiny.Get(), widen(!it.name.empty() ? it.name : (it.crate ? "CRATE" : "WEAPON")));
            const D2D1_SIZE_F z = size(lt.Get());
            const float pt = y + d * 1.6f, ph = z.height + 4.0f * u;
            pill(x - z.width / 2 - 7.0f * u, pt, x + z.width / 2 + 7.0f * u, pt + ph, 0.85f);
            text(lt.Get(), x - z.width / 2, pt + 2.0f * u, k, 0.95f, false);
        }
    }
    // Fighters. An opponent outside the camera: an arrow at the screen edge showing its direction + damage.
    auto offscreen = [&](const Fighter& g) {
        const float cx = X(g.x), cy = Y(g.y - o.boxH * 0.5);
        const float m = 4.0f * u;
        if (cx >= -m && cx <= W + m && cy >= -m && cy <= H + m) return false;
        const float in = 30.0f * u;
        const float ex = std::clamp(cx, in, W - in), ey = std::clamp(cy, in, H - in);
        const float ang = std::atan2(cy - ey, cx - ex);
        const float ca = std::cos(ang), sa = std::sin(ang), k = 9.0f * u;
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(fac->CreatePathGeometry(geo.GetAddressOf()))) {
            ComPtr<ID2D1GeometrySink> sk;
            if (SUCCEEDED(geo->Open(sk.GetAddressOf()))) {
                const float tx = ex + ca * k * 1.6f, ty = ey + sa * k * 1.6f;
                sk->BeginFigure({tx, ty}, D2D1_FIGURE_BEGIN_FILLED);
                const D2D1_POINT_2F pts[2] = {{ex - sa * k * 0.8f, ey + ca * k * 0.8f},
                                              {ex + sa * k * 0.8f, ey - ca * k * 0.8f}};
                sk->AddLines(pts, 2);
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close();
                rt->DrawGeometry(geo.Get(), c(kInk, 0.55f), 2.0f * u, round.Get());
                rt->FillGeometry(geo.Get(), c(kFoe, 0.95f));
            }
        }
        wchar_t num[16];
        if (g.damage >= 0.0) {
            std::swprintf(num, 16, L"%.0f", g.damage);
        } else {
            std::swprintf(num, 16, L"-");
        }
        auto nl = layout(fonts->num.Get(), num);
        const D2D1_SIZE_F z = size(nl.Get());
        const float px = ex - ca * 24.0f * u, py = ey - sa * 20.0f * u, ph = z.height + 4.0f * u;
        pill(px - z.width / 2 - 8.0f * u, py - ph / 2, px + z.width / 2 + 8.0f * u, py + ph / 2, 0.95f);
        text(nl.Get(), px - z.width / 2, py - z.height / 2, dmgCol(g.damage), 0.95f, false);
        return true;
    };
    for (const Fighter* g : foes) {
        if (!alive(*g) || offscreen(*g)) continue;
        const bool tgt = f.botOn && f.opp.ok && std::fabs(g->x - f.opp.x) < 0.5 && std::fabs(g->y - f.opp.y) < 0.5;
        fighter(*g, false, tgt, o, X(g->x), Y(g->y), s);
    }
    float below = 0.0f;
    if (alive(f.me)) below = fighter(f.me, true, false, o, X(f.me.x), Y(f.me.y), s);

    // Threat timeline (under my own pill): hit window on a 600 ms scale, the dodge gate is red.
    if (alive(f.me) && f.thPending && f.simKnown && f.tFirst >= 0.0) {
        const float bw = 96.0f * u, x = X(f.me.x) - bw / 2.0f, y = below + 7.0f * u;
        constexpr double span = 600.0;
        line(x, y, x + bw, y, kWhite, 0.14f, 3.0f * u);
        const float a0 = x + bw * static_cast<float>(std::clamp(f.tFirst / span, 0.0, 1.0));
        const float e0 = x + bw * static_cast<float>(std::clamp((f.tLast >= 0.0 ? f.tLast : f.tFirst) / span, 0.0, 1.0));
        line(a0, y, (std::max)(a0 + 2.0f * u, e0), y, f.thGate ? kHot : kStun, 0.95f, 3.0f * u);
        wchar_t b[48];
        std::swprintf(b, 48, L"+%.0f ms", f.tFirst);
        auto lt = layout(fonts->tiny.Get(), b);
        const D2D1_SIZE_F z = size(lt.Get());
        text(lt.Get(), x + bw + 6.0f * u, y - z.height / 2.0f, f.thVeto ? kDim : (f.thGate ? kHot : kStun), 0.95f);
        if (f.thGate && !f.thVeto) {
            auto dl = layout(fonts->tiny.Get(), L"DODGE");
            const D2D1_SIZE_F dz = size(dl.Get());
            const float dx = x - dz.width - 18.0f * u, ph = dz.height + 4.0f * u;
            const D2D1_ROUNDED_RECT rr{{dx, y - ph / 2, dx + dz.width + 12.0f * u, y + ph / 2}, ph / 2, ph / 2};
            rt->FillRoundedRectangle(rr, c(kHot, 0.90f));
            text(dl.Get(), dx + 6.0f * u, y - dz.height / 2.0f, kWhite, 1.0f, false);
        }
    }
    hud(f, o, H, true);
}

bool drawFrame(ID2D1Factory1* fac, ID2D1RenderTarget* rt, Fonts& fonts, const Frame& f, const EspOptions& o, float W,
               float H, double age) {
    Painter p;
    p.fac = fac;
    p.rt = rt;
    p.fonts = &fonts;
    if (!p.init()) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    p.paint(f, o, W, H, age);
    return true;
}

}  // namespace

// ---- GPU resources: D3D11 -> DXGI swap chain (premultiplied alpha) -> D2D target; DirectComposition visual ----
struct Esp::Gfx {
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGISwapChain1> sc;
    ComPtr<ID2D1Factory1> fac;
    ComPtr<ID2D1Device> dev;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Bitmap1> target;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> dtarget;
    ComPtr<IDCompositionVisual> visual;
    Fonts fonts;
    UINT w = 0, h = 0;

    bool bindTarget() {
        ComPtr<IDXGISurface> surf;
        if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(surf.GetAddressOf())))) return false;
        const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (FAILED(dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, target.GetAddressOf()))) return false;
        dc->SetTarget(target.Get());
        return true;
    }

    bool init(HWND hw, UINT W, UINT H, std::string& err) {
        w = W;
        h = H;
        const D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
        HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                         fl, 4, D3D11_SDK_VERSION, d3d.GetAddressOf(), nullptr, nullptr);
        if (FAILED(hr)) {
            hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 4,
                                     D3D11_SDK_VERSION, d3d.GetAddressOf(), nullptr, nullptr);
        }
        char b[96];
        auto fail = [&](const char* what, HRESULT e) {
            std::snprintf(b, sizeof(b), "%s (hr 0x%08lX)", what, static_cast<unsigned long>(e));
            err = b;
            return false;
        };
        if (FAILED(hr)) return fail("D3D11CreateDevice", hr);
        if (FAILED(hr = d3d.As(&dxgi))) return fail("IDXGIDevice", hr);
        ComPtr<IDXGIAdapter> ad;
        ComPtr<IDXGIFactory2> xf;
        if (FAILED(hr = dxgi->GetAdapter(ad.GetAddressOf()))) return fail("GetAdapter", hr);
        if (FAILED(hr = ad->GetParent(IID_PPV_ARGS(xf.GetAddressOf())))) return fail("IDXGIFactory2", hr);
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = W;
        d.Height = H;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(hr = xf->CreateSwapChainForComposition(d3d.Get(), &d, nullptr, sc.GetAddressOf()))) {
            return fail("CreateSwapChainForComposition", hr);
        }
        const D2D1_FACTORY_OPTIONS fo{};
        if (FAILED(hr = ::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                                            reinterpret_cast<void**>(fac.GetAddressOf())))) {
            return fail("D2D1CreateFactory", hr);
        }
        if (FAILED(hr = fac->CreateDevice(dxgi.Get(), dev.GetAddressOf()))) return fail("D2D CreateDevice", hr);
        if (FAILED(hr = dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc.GetAddressOf()))) {
            return fail("CreateDeviceContext", hr);
        }
        dc->SetDpi(96.0f, 96.0f);
        if (!bindTarget()) return fail("target bitmap", E_FAIL);
        if (FAILED(hr = ::DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(dcomp.GetAddressOf())))) {
            return fail("DCompositionCreateDevice", hr);
        }
        if (FAILED(hr = dcomp->CreateTargetForHwnd(hw, TRUE, dtarget.GetAddressOf()))) return fail("DComp target", hr);
        if (FAILED(hr = dcomp->CreateVisual(visual.GetAddressOf()))) return fail("DComp visual", hr);
        visual->SetContent(sc.Get());
        dtarget->SetRoot(visual.Get());
        if (FAILED(hr = dcomp->Commit())) return fail("DComp Commit", hr);
        return true;
    }

    bool resize(UINT W, UINT H) {
        dc->SetTarget(nullptr);
        target.Reset();
        if (FAILED(sc->ResizeBuffers(2, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) return false;
        w = W;
        h = H;
        return bindTarget();
    }

    // false: device lost / drawing failed, must be recreated.
    bool render(const Frame& f, const EspOptions& o, double age) {
        dc->BeginDraw();
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        drawFrame(fac.Get(), dc.Get(), fonts, f, o, static_cast<float>(w), static_cast<float>(h), age);
        if (FAILED(dc->EndDraw())) return false;
        const HRESULT hr = sc->Present(1, 0);
        return !(hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET);
    }

    void clear() {
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        dc->EndDraw();
        sc->Present(0, 0);
    }
};

Esp::Esp() = default;
Esp::~Esp() { stop(); }

bool Esp::start(DWORD gamePid, const EspOptions& opt, bool visible) {
    pid_.store(gamePid);
    opt_ = opt;
    quit_.store(false);
    ready_.store(false);
    thread_ = std::thread(&Esp::threadMain, this, visible);
    while (!ready_.load()) ::Sleep(1);
    return hwnd_.load() != nullptr;
}

void Esp::stop() {
    quit_.store(true);
    if (HWND h = hwnd_.exchange(nullptr)) ::PostMessageW(h, WM_CLOSE, 0, 0);
    if (thread_.joinable()) thread_.join();
}

void Esp::toggle() { setVisible(!visible_.load()); }

void Esp::setVisible(bool show) {
    if (HWND h = hwnd_.load()) ::PostMessageW(h, WM_APP_ESP_SHOW, show ? 1 : 0, 0);
}

void Esp::setOptions(const EspOptions& o) {
    std::lock_guard<std::mutex> lk(mu_);
    opt_ = o;
}

EspOptions Esp::options() {
    std::lock_guard<std::mutex> lk(mu_);
    return opt_;
}

void Esp::publish(const Frame& f) {
    std::lock_guard<std::mutex> lk(mu_);
    frame_ = f;
    frameAtMs_ = static_cast<double>(::GetTickCount64());
    ++seq_;
}

void Esp::threadMain(bool visible) {
    using SetCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (auto fn = reinterpret_cast<SetCtxFn>(reinterpret_cast<void*>(
            ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")))) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &Esp::wndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kEspClass;
    ::RegisterClassExW(&wc);
    HWND hw = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED |
                                    WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP,
                                kEspClass, L"BH Auto Dodge ESP", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr,
                                wc.hInstance, this);
    if (hw == nullptr) {
        ready_.store(true);
        return;
    }
    ::SetLayeredWindowAttributes(hw, 0, 255, LWA_ALPHA);
    hwnd_.store(hw);
    visible_.store(visible);
    ready_.store(true);

    std::uint64_t drawn = ~std::uint64_t{0};
    ULONGLONG lastDraw = 0, failAt = 0;
    int topTick = 0;
    bool loggedFail = false;
    MSG msg;
    for (;;) {
        bool quit = false;
        int pumped = 0;
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                quit = true;
                break;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
            // A layered window without a redirection bitmap can produce WM_PAINT endlessly: so as not to
            // lock up drawing, at most 32 messages per round.
            if (++pumped >= 32) break;
        }
        if (quit || quit_.load()) break;
        const bool on = visible_.load() && placeOverGame(hw);
        {
            static int lastWhy = -1;
            const int why = !visible_.load() ? 0 : (on ? 1 : 2);
            if (why != lastWhy) {
                LOGI("ESP state: %s (pid %lu, game window %p)",
                     why == 0 ? "hidden (F3)" : (why == 1 ? "over the game" : "game not visible / not in front"),
                     static_cast<unsigned long>(pid_.load()), static_cast<void*>(game_));
                lastWhy = why;
            }
        }
        if (on != gameShown_) {
            if (!on && gfx_) gfx_->clear();
            ::ShowWindow(hw, on ? SW_SHOWNOACTIVATE : SW_HIDE);
            gameShown_ = on;
            drawn = ~std::uint64_t{0};
        }
        if (!on) {
            ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
            continue;
        }
        if (++topTick % 240 == 0) {
            ::SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        const UINT W = static_cast<UINT>(placed_.right - placed_.left), H = static_cast<UINT>(placed_.bottom - placed_.top);
        const ULONGLONG now = ::GetTickCount64();
        if (!gfx_) {
            if (now - failAt < 3000) {
                ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
                continue;
            }
            auto g = std::make_unique<Gfx>();
            std::string err;
            if (!g->init(hw, W, H, err)) {
                failAt = now;
                if (!loggedFail) LOGW("ESP: could not set up Direct2D: %s", err.c_str());
                loggedFail = true;
                continue;
            }
            gfx_ = std::move(g);
            drawn = ~std::uint64_t{0};
        } else if (gfx_->w != W || gfx_->h != H) {
            if (!gfx_->resize(W, H)) {
                gfx_.reset();
                continue;
            }
            drawn = ~std::uint64_t{0};
        }
        Frame f;
        double age = 0.0;
        std::uint64_t seq = 0;
        EspOptions opts;
        {
            std::lock_guard<std::mutex> lk(mu_);
            opts = opt_;
            seq = seq_;
            if (seq != drawn || now - lastDraw >= 250) {
                f = frame_;
                age = static_cast<double>(now) - frameAtMs_;
            }
        }
        if (seq == drawn && now - lastDraw < 250) {
            ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 3, QS_ALLINPUT);
            continue;
        }
        if (!gfx_->render(f, opts, age)) {
            gfx_.reset();
            continue;
        }
        drawn = seq;
        lastDraw = now;
    }
    gfx_.reset();
    if (::IsWindow(hw)) ::DestroyWindow(hw);
    ::UnregisterClassW(kEspClass, wc.hInstance);
}

LRESULT CALLBACK Esp::wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
        ::SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    auto* self = reinterpret_cast<Esp*>(::GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self != nullptr) return self->handle(h, m, w, l);
    return ::DefWindowProcW(h, m, w, l);
}

namespace {
struct FindCtx {
    DWORD pid;
    HWND best;
    LONG area;
};
BOOL CALLBACK findGame(HWND h, LPARAM p) {
    auto* c = reinterpret_cast<FindCtx*>(p);
    DWORD pid = 0;
    ::GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid || !::IsWindowVisible(h)) return TRUE;
    RECT rc;
    if (!::GetClientRect(h, &rc)) return TRUE;
    const LONG a = rc.right * rc.bottom;
    if (a > c->area) {
        c->area = a;
        c->best = h;
    }
    return TRUE;
}
}  // namespace

bool Esp::placeOverGame(HWND h) {
    const DWORD pid = pid_.load();
    if (pid == 0) return false;
    if (game_ == nullptr || !::IsWindow(game_) || gamePid_ != pid) {
        FindCtx c{pid, nullptr, 0};
        ::EnumWindows(&findGame, reinterpret_cast<LPARAM>(&c));
        game_ = c.best;
        gamePid_ = pid;
    }
    if (game_ == nullptr || ::IsIconic(game_) || !::IsWindowVisible(game_)) return false;
    // If the game is not in the foreground (alt-tab), the layer must not draw over other windows.
    HWND fg = ::GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg != nullptr) ::GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != pid && fgPid != ::GetCurrentProcessId()) return false;
    RECT rc;
    if (!::GetClientRect(game_, &rc) || rc.right <= 0 || rc.bottom <= 0) return false;
    POINT tl{0, 0};
    ::ClientToScreen(game_, &tl);
    const RECT want{tl.x, tl.y, tl.x + rc.right, tl.y + rc.bottom};
    if (!::EqualRect(&want, &placed_)) {
        ::SetWindowPos(h, HWND_TOPMOST, want.left, want.top, want.right - want.left, want.bottom - want.top,
                       SWP_NOACTIVATE);
        placed_ = want;
    }
    return true;
}

LRESULT Esp::handle(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_APP_ESP_SHOW:
            visible_.store(w != 0);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            ::BeginPaint(h, &ps);
            ::EndPaint(h, &ps);
            return 0;
        }
        case WM_CLOSE:
            ::DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            ::PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(h, m, w, l);
}

// ---- Self-test: draw to a WIC bitmap, write a PNG ------------------------------------------------------------
bool Esp::renderTest(const Frame& f, const EspOptions& opt, const std::wstring& bgPath, int W, int H,
                     const std::wstring& outPath, std::string& err) {
    const HRESULT ci = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<ID2D1Factory1> fac;
        ComPtr<IWICFormatConverter> bgConv;
        ComPtr<IWICBitmap> bmp;
        ComPtr<ID2D1RenderTarget> rt;
        Fonts fonts;
        auto fail = [&](const char* what, HRESULT hr) {
            char b[96];
            std::snprintf(b, sizeof(b), "%s (hr 0x%08lX)", what, static_cast<unsigned long>(hr));
            err = b;
        };
        HRESULT hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        if (FAILED(hr)) {
            fail("WIC", hr);
        } else {
            if (!bgPath.empty()) {
                ComPtr<IWICBitmapDecoder> dec;
                ComPtr<IWICBitmapFrameDecode> fr;
                if (SUCCEEDED(hr = wic->CreateDecoderFromFilename(bgPath.c_str(), nullptr, GENERIC_READ,
                                                                  WICDecodeMetadataCacheOnDemand, &dec)) &&
                    SUCCEEDED(hr = dec->GetFrame(0, &fr)) && SUCCEEDED(hr = wic->CreateFormatConverter(&bgConv)) &&
                    SUCCEEDED(hr = bgConv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                      WICBitmapDitherTypeNone, nullptr, 0.0,
                                                      WICBitmapPaletteTypeCustom))) {
                    UINT bw = 0, bh = 0;
                    bgConv->GetSize(&bw, &bh);
                    W = static_cast<int>(bw);
                    H = static_cast<int>(bh);
                } else {
                    fail("background could not be read", hr);
                    bgConv.Reset();
                }
            }
            const D2D1_FACTORY_OPTIONS fo{};
            if (err.empty() &&
                SUCCEEDED(hr = wic->CreateBitmap(static_cast<UINT>(W), static_cast<UINT>(H),
                                                 GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)) &&
                SUCCEEDED(hr = ::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                                                   reinterpret_cast<void**>(fac.GetAddressOf()))) &&
                SUCCEEDED(hr = fac->CreateWicBitmapRenderTarget(
                              bmp.Get(),
                              D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                           D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                                             D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                           96.0f, 96.0f),
                              &rt))) {
                rt->BeginDraw();
                rt->Clear(D2D1::ColorF(0.10f, 0.12f, 0.20f, 1.0f));
                if (bgConv) {
                    ComPtr<ID2D1Bitmap> bg;
                    if (SUCCEEDED(rt->CreateBitmapFromWicBitmap(bgConv.Get(), &bg))) {
                        rt->DrawBitmap(bg.Get());
                    }
                }
                drawFrame(fac.Get(), rt.Get(), fonts, f, opt, static_cast<float>(W), static_cast<float>(H), 0.0);
                hr = rt->EndDraw();
                ComPtr<IWICStream> st;
                ComPtr<IWICBitmapEncoder> enc;
                ComPtr<IWICBitmapFrameEncode> fe;
                if (SUCCEEDED(hr) && SUCCEEDED(hr = wic->CreateStream(&st)) &&
                    SUCCEEDED(hr = st->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)) &&
                    SUCCEEDED(hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                    SUCCEEDED(hr = enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
                    SUCCEEDED(hr = enc->CreateNewFrame(&fe, nullptr)) && SUCCEEDED(hr = fe->Initialize(nullptr)) &&
                    SUCCEEDED(hr = fe->SetSize(static_cast<UINT>(W), static_cast<UINT>(H)))) {
                    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppPBGRA;
                    if (SUCCEEDED(hr = fe->SetPixelFormat(&pf)) && SUCCEEDED(hr = fe->WriteSource(bmp.Get(), nullptr)) &&
                        SUCCEEDED(hr = fe->Commit()) && SUCCEEDED(hr = enc->Commit())) {
                        ok = true;
                    }
                }
                if (!ok) fail("PNG could not be written", hr);
            } else if (err.empty()) {
                fail("D2D / WIC target", hr);
            }
        }
    }
    if (SUCCEEDED(ci)) ::CoUninitialize();
    return ok;
}

}  // namespace vis
