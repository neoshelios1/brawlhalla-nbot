#include "Predict.hpp"

#include <algorithm>
#include <cmath>

// Source abbreviations: [S] static (DoABC #11 bytecode / swz data), [C] verified live (live_pass.csv,
// research/predict_test), [INFERRED] inferred from data, code location not found. Method numbers are in the bot_re/ dumps (not included).
namespace bot {
namespace {

// Position per tick = reg velocity * Y1H. _-P6l._-Y1H = 0.384 [S consts.txt]; [C] hareket.md: in the air, in 975/992 samples
// X - prevX = vx * 0.384. Tick 16 ms -> units/s = reg * 24 (Bot.cpp bot.vel_scale = 24).
constexpr double kY1H = 0.384;
constexpr double kTickMs = 16.0;
constexpr double kVelScale = 24.0;

// Gravity Entity._-V5r = qK = 3.75 [S]; F32 @5356-5413: while K6e < cap, K6e += qK * Y1H.
// [C] on the jump tick vy = -57 + 1.44 = -55.56.
constexpr double kGravity = 3.75;
// Fall cap F32 @5190/@5196: 70 (_-Z6x), 85 (_-h37) if fast-fall or down is held and movement is free [S].
// [C] live_pass: max vy 85.0 in free air. Q5g is the same (L19 = Z1h ? 85 : 70).
constexpr double kFallCap = 70.0;
constexpr double kFastFallCap = 85.0;
// Fast-fall (Z1h) F32 @5530-5660: if vy < 0 it is pulled to 0, otherwise += 12 * Y1H (_-93r) [S].
constexpr double kFastFallAcc = 12.0;
// Apex gravity Entity._-Az #3162: if |vy| <= 48, 3.25 - 0.0677083 * |vy| (_-d6j, _-A5F = 3.25/48, _-26f) [S].
// Added when not stunned (F32 @5426-5516; Q5g @1167-1243).
constexpr double kApexAdd = 3.25;
constexpr double kApexSlope = 0.06770833333333333;
constexpr double kApexRange = 48.0;
// Stun: while speed^2 >= 2500 (Entity._-g4s), _-95 #2992: the length of the (TV,K6e) vector or the extra (Sp,Q1L) vector
// decreases by Recovery * Y1H [S]; [C] user: 8.4 (Weight5 8.4353), bot: 8.2 (Weight4 8.1667) / tick (174 + 15 samples).
// In slower stun, horizontal friction is 4.0 (_-R1W; F32 @1061; Q5g _-46Q @39) [S]. Stun end _-e6X #2972:
// timer expired and speed^2 <= 2500.
constexpr double kStunFriction = 4.0;
constexpr double kStunSpeed2 = 2500.0;
// After an impulse, if |TV|, |K6e| > 250 they are clipped to 250 and the excess goes to Sp/Q1L (F32 @2912-2981, @4370-4433; _-F14 = 250^2) [S].
constexpr double kCap2 = 62500.0;
// F32 @2784: |TV|, |K6e| <= 1000 [S].
constexpr double kVelMax = 1000.0;
// The foot rests 1.01 above the floor (Entity._-L22; F32 @3601 normalize(1.01); Q5g L14 = ZH - 1.01) [S];
// [C] Small Brawlhaven foot 1848.99, floor 1850.
constexpr double kFootGap = 1.01;
// Stunned ground impact: vy -> -0.8 vy (after friction + gravity) [C] live_pass 4 events (this harness;
// imza.py BOUNCE). Entity._-p1R = 0.8 [S] but its usage site was not found. After the bounce, if |vy| >= 5 it lifts off,
// if smaller it stays on the ground [INFERRED]: 6.24 / 10.0 / 23.0 lifted off, 4.47 did not.
constexpr double kBounce = 0.8;
constexpr double kBounceLift = 5.0;

// StatTypes.xml Speed0..11 [S]: RunSpeed (t2C), Acceleration (A2h), Friction (C1a), AirRunSpeed (n3u),
// AirAcceleration (DF), AirFriction (I6A). F32 @561-2686: first |TV| -= friction * Y1H (stops at 0), then acceleration in the held
// direction, clipping at the cap. [C] live_pass: user Speed7 (ground max 48.85, net acceleration 11.932-5.966, air 9.176-3.728),
// bot Speed5 (45.94, 10.675-5.276, 8.228-3.298); when pressing the opposite direction, friction + acceleration (17.9 / 16.0).
struct SpeedRow {
    double run, acc, fr, airRun, airAcc, airFr;
};
constexpr SpeedRow kSpeed[12] = {
    {36.54, 7.023, 3.338, 31.77, 5.45, 2.085},   {37.83, 7.477, 3.578, 32.9, 5.797, 2.236},
    {39.52, 8.095, 3.905, 34.36, 6.265, 2.439},  {41.69, 8.934, 4.345, 36.25, 6.905, 2.715},
    {43.98, 9.86, 4.836, 38.24, 7.609, 3.021},   {45.94, 10.675, 5.276, 39.95, 8.228, 3.298},
    {47.56, 11.368, 5.655, 41.36, 8.751, 3.534}, {48.85, 11.932, 5.966, 42.48, 9.176, 3.728},
    {49.81, 12.361, 6.203, 43.31, 9.499, 3.876}, {50.43, 12.647, 6.358, 43.85, 9.715, 3.973},
    {50.71, 12.787, 6.429, 44.09, 9.822, 4.016}, {50.85, 12.831, 6.464, 44.21, 9.852, 4.038},
};
// StatTypes.xml Weight0..11 Recovery [S] (= Entity._-g5k; Q5g L15).
constexpr double kRecovery[12] = {7.2106, 7.3845, 7.6034, 7.875,  8.1667, 8.4353,
                                  8.6743, 8.8768, 9.0369, 9.1494, 9.2105, 9.2569};
constexpr int kDefaultStat = 5;

// HeroTypes.xml {HeroID, Speed, Weight} [S] (71 legends; excluding Template). Stance stat changes are not covered.
struct HeroStat {
    std::uint32_t id;
    int speed, weight;
};
constexpr HeroStat kHeroes[] = {
    {3, 5, 5},  {4, 4, 4},  {5, 6, 6},  {6, 6, 4},  {7, 7, 5},  {8, 3, 8},  {9, 8, 6},  {10, 8, 4}, {11, 4, 8},
    {12, 4, 5}, {13, 7, 3}, {14, 6, 3}, {15, 6, 7}, {16, 5, 6}, {17, 6, 4}, {18, 7, 3}, {19, 7, 5}, {20, 6, 5},
    {21, 4, 8}, {22, 6, 7}, {23, 4, 6}, {24, 5, 4}, {25, 6, 5}, {26, 5, 3}, {27, 5, 5}, {28, 4, 7}, {29, 5, 5},
    {30, 7, 6}, {31, 5, 6}, {32, 5, 6}, {33, 5, 4}, {34, 6, 7}, {35, 7, 5}, {36, 7, 4}, {37, 8, 4}, {38, 6, 4},
    {39, 6, 6}, {40, 4, 5}, {41, 4, 7}, {42, 7, 7}, {43, 7, 3}, {44, 7, 4}, {45, 4, 7}, {46, 6, 6}, {47, 5, 4},
    {48, 7, 4}, {49, 5, 7}, {50, 6, 4}, {51, 7, 6}, {52, 4, 6}, {53, 5, 8}, {54, 6, 5}, {55, 8, 4}, {56, 4, 9},
    {57, 5, 6}, {58, 7, 4}, {59, 4, 4}, {60, 6, 4}, {61, 4, 8}, {62, 9, 3}, {63, 5, 5}, {64, 7, 4}, {65, 3, 8},
    {66, 4, 6}, {67, 7, 5}, {68, 8, 3}, {69, 4, 8}, {70, 5, 5}, {71, 4, 6}, {72, 8, 5}, {73, 6, 3},
};

int statIdx(int v) { return (v < 0 || v > 11) ? kDefaultStat : v; }

double apex(double vy) {
    if (vy > kApexRange || vy < -kApexRange) return 0.0;
    return kApexAdd - kApexSlope * std::fabs(vy);
}

struct Seg {
    double ax, ay, bx, by;  // endpoints
    double ux, uy, len;     // unit tangent, length
    double nx, ny;          // unit normal (tangent rotated -90 degrees; the sign does not matter, the side is chosen from the body)
    bool hard, soft, walkable;
};

struct Geo {
    std::vector<Seg> segs;
    bool flat = false;  // no segments: a single flat floor
    double flatY = 0, flatL = -1.0e18, flatR = 1.0e18;
};

Seg makeSeg(double x1, double y1, double x2, double y2, std::uint32_t type, double ny) {
    Seg s{};
    s.ax = x1, s.ay = y1, s.bx = x2, s.by = y2;
    const double dx = x2 - x1, dy = y2 - y1;
    s.len = std::hypot(dx, dy);
    s.ux = s.len > 0 ? dx / s.len : 1.0;
    s.uy = s.len > 0 ? dy / s.len : 0.0;
    s.nx = s.uy;
    s.ny = -s.ux;
    s.hard = (type & 1u) != 0;
    s.soft = (type & 2u) != 0;
    s.walkable = (s.hard || s.soft) && ny < 0.0;
    return s;
}

// The y of a walkable surface at x (if it is not vertical).
bool surfY(const Seg& s, double x, double& y) {
    const double x0 = std::min(s.ax, s.bx), x1 = std::max(s.ax, s.bx);
    if (x < x0 - 0.5 || x > x1 + 0.5 || std::fabs(s.bx - s.ax) < 1e-9) return false;
    y = s.ay + (s.by - s.ay) * (std::clamp(x, x0, x1) - s.ax) / (s.bx - s.ax);
    return true;
}

Geo buildGeo(const PState& s, const World& w) {
    Geo g;
    if (w.ok) {
        for (const Segment& sg : w.segs) {
            if ((sg.type & 3u) == 0) continue;  // TRIGGER etc.
            g.segs.push_back(makeSeg(sg.x1, sg.y1, sg.x2, sg.y2, sg.type, sg.ny));
        }
    }
    if (!g.segs.empty()) return g;
    g.flat = true;
    if (w.stageR > w.stageL && w.mainY != 0.0) {
        g.flatY = w.mainY;
        g.flatL = w.stageL;
        g.flatR = w.stageR;
    } else if (s.grounded) {
        g.flatY = s.y + kFootGap;
    } else {
        g.flat = false;  // no floor info at all: no collision
    }
    return g;
}

struct SimBody {
    double x, y, vx, vy;  // reg units
    double ex, ey;
    bool grounded;
    int seg;  // segment being stood on (-1: flat floor or none)
    bool stunned;
    double stunLeft, dodgeLeft;
};

// If grounded at the start, find the walkable segment it is standing on.
int findGround(const Geo& g, double x, double y) {
    int best = -1;
    double bd = 8.0;
    for (int i = 0; i < static_cast<int>(g.segs.size()); ++i) {
        const Seg& s = g.segs[i];
        double sy;
        if (!s.walkable || !surfY(s, x, sy)) continue;
        const double d = std::fabs(sy - kFootGap - y);
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

// Stunned ground impact / normal landing. vy: vertical speed at the moment of impact (down +).
void land(SimBody& b, int seg, double footY) {
    b.y = footY;
    if (b.stunned && b.vy > 0.0) {
        const double nv = -kBounce * b.vy;
        if (-nv >= kBounceLift) {
            b.vy = nv;
            b.grounded = false;
            b.seg = -1;
            return;
        }
    }
    b.vy = 0.0;
    b.grounded = true;
    b.seg = seg;
}

// Air sweep: (x,y) -> (x+dx, y+dy). At most 4 collisions are resolved per tick: a wall cuts the horizontal movement
// and the sweep continues with the remaining vertical movement (a body leaning against a wall still lands on the floor); a ceiling cuts the vertical,
// the remaining horizontal continues; landing on the floor ends the sweep.
bool sweepOnce(SimBody& b, const Geo& g, double& dx, double& dy);
void sweepAir(SimBody& b, const Geo& g, double dx, double dy) {
    for (int iter = 0; iter < 4; ++iter) {
        if (!sweepOnce(b, g, dx, dy)) return;
    }
}

// A single sweep step. true = a wall/ceiling collision happened, the remaining movement was written to dx/dy (sweep again).
bool sweepOnce(SimBody& b, const Geo& g, double& dx, double& dy) {
    const double x0 = b.x, y0 = b.y;
    double bestT = 2.0;
    int bestI = -1;
    int bestKind = 0;  // 1 floor, 2 ceiling, 3 wall
    for (int i = 0; i < static_cast<int>(g.segs.size()); ++i) {
        const Seg& s = g.segs[i];
        const double d0 = (x0 - s.ax) * s.nx + (y0 - s.ay) * s.ny;
        const double d1 = (x0 + dx - s.ax) * s.nx + (y0 + dy - s.ay) * s.ny;
        if (std::fabs(d0) < 1e-9) continue;
        const double sg = d0 > 0 ? 1.0 : -1.0;
        const double a0 = sg * d0, a1 = sg * d1;  // distance on the body's side (+)
        if (a1 >= a0 || a1 >= kFootGap) continue;  // not approaching or not crossing
        double t = a0 <= kFootGap ? 0.0 : (a0 - kFootGap) / (a0 - a1);
        t = std::clamp(t, 0.0, 1.0);
        const double cx = x0 + dx * t, cy = y0 + dy * t;
        const double proj = (cx - s.ax) * s.ux + (cy - s.ay) * s.uy;
        if (proj < -0.5 || proj > s.len + 0.5) continue;
        const double ony = sg * s.ny;  // y of the normal facing the body
        int kind;
        if (ony < -0.5) {
            if (!s.walkable && !s.hard) continue;
            if (s.soft && !s.hard && dy <= 0.0) continue;  // SOFT: only when descending from above
            kind = 1;
        } else if (ony > 0.5) {
            if (!s.hard) continue;
            kind = 2;
        } else {
            if (!s.hard) continue;
            kind = 3;
        }
        if (t < bestT) {
            bestT = t;
            bestI = i;
            bestKind = kind;
        }
    }
    if (bestI < 0) {
        if (g.flat && dy > 0.0 && y0 <= g.flatY - kFootGap && y0 + dy >= g.flatY - kFootGap) {
            const double t = (g.flatY - kFootGap - y0) / dy;
            const double cx = x0 + dx * t;
            if (cx >= g.flatL && cx <= g.flatR) {
                b.x = x0 + dx;
                land(b, -1, g.flatY - kFootGap);
                if (b.grounded) b.x = std::clamp(b.x, g.flatL, g.flatR);
                return false;
            }
        }
        b.x = x0 + dx;
        b.y = y0 + dy;
        return false;
    }
    const Seg& s = g.segs[bestI];
    const double cx = x0 + dx * bestT, cy = y0 + dy * bestT;
    const double sg = ((x0 - s.ax) * s.nx + (y0 - s.ay) * s.ny) > 0 ? 1.0 : -1.0;
    if (bestKind == 1) {
        // Landing: horizontal movement continues along the surface (the engine continues the sweep), foot 1.01 above the surface.
        double nx = x0 + dx, fy;
        const double xl = std::min(s.ax, s.bx), xr = std::max(s.ax, s.bx);
        nx = std::clamp(nx, xl, xr);
        if (!surfY(s, nx, fy)) fy = cy + sg * s.ny * kFootGap;
        b.x = nx;
        land(b, bestI, fy - kFootGap);
        if (!b.grounded) {
            b.x = cx;
            b.y = cy;
        }
        return false;
    }
    b.x = cx;
    b.y = cy;
    if (bestKind == 2) {
        b.vy = 0.0;
        dx *= 1.0 - bestT;
        dy = 0.0;
    } else {
        b.vx = 0.0;
        dx = 0.0;
        dy *= 1.0 - bestT;
    }
    return dx != 0.0 || dy != 0.0;
}

// On the ground: movement along the segment; when running off the end, a connected walkable segment or a fall.
void moveGround(SimBody& b, const Geo& g, double dx) {
    if (b.seg < 0) {
        b.x += dx;
        if (g.flat && (b.x < g.flatL || b.x > g.flatR)) {
            b.grounded = false;
        }
        return;
    }
    const Seg& s = g.segs[b.seg];
    // Walking into a wall: stop if a HARD vertical segment is crossed.
    for (int i = 0; i < static_cast<int>(g.segs.size()); ++i) {
        if (i == b.seg) continue;
        const Seg& w = g.segs[i];
        if (!w.hard || std::fabs(w.ny) > 0.5) continue;
        const double cyy = b.y - 1.0;  // just above the foot
        const double d0 = (b.x - w.ax) * w.nx + (cyy - w.ay) * w.ny;
        const double d1 = (b.x + dx - w.ax) * w.nx + (cyy - w.ay) * w.ny;
        if (std::fabs(d0) < 1e-9 || (d0 > 0) == (d1 > 0)) continue;
        const double t = d0 / (d0 - d1);
        const double cx = b.x + dx * t;
        const double proj = (cx - w.ax) * w.ux + (cyy - w.ay) * w.uy;
        if (proj < 0.0 || proj > w.len) continue;
        dx *= std::max(0.0, t - 0.01);
        b.vx = 0.0;
        break;
    }
    // Engine: the movement vector is along the segment with length |TV * Y1H| (F32 @3183-3253); on a slope the horizontal progress is scaled by |ux|.
    const double nx = b.x + std::fabs(s.ux) * dx;
    const double xl = std::min(s.ax, s.bx), xr = std::max(s.ax, s.bx);
    if (nx >= xl && nx <= xr) {
        double fy;
        if (surfY(s, nx, fy)) b.y = fy - kFootGap;
        b.x = nx;
        return;
    }
    // Running off the end: is there another walkable segment connected at the same point?
    const double ex = nx < xl ? xl : xr;
    for (int i = 0; i < static_cast<int>(g.segs.size()); ++i) {
        if (i == b.seg || !g.segs[i].walkable) continue;
        double fy;
        if (surfY(g.segs[i], ex, fy) && std::fabs(fy - kFootGap - b.y) < 3.0 && surfY(g.segs[i], nx, fy)) {
            b.seg = i;
            b.x = nx;
            b.y = fy - kFootGap;
            return;
        }
    }
    b.x = nx;
    b.grounded = false;
    b.seg = -1;
}

// Impulse (F32 @2839-3105 x, @4303-4547 y): v + impulse; if |.|^2 > 250^2 the excess goes to Sp/Q1L, velocity +-250.
void applyImpulse(double& v, double& ex, double imp) {
    if (imp == 0.0) return;
    const double a = v + imp;
    if (a * a > kCap2) {
        ex = a;
        v = a > 0 ? 250.0 : -250.0;
    } else {
        v = a;
    }
}

void tick(SimBody& b, const Geo& g, const PState& in, const SpeedRow& sp, double rec, bool first) {
    const bool dodging = b.dodgeLeft > 0.0;
    const bool wasGrounded = b.grounded;
    // 1. Horizontal (or stun vector) friction + acceleration.
    const double v2 = b.vx * b.vx + b.vy * b.vy;
    if (b.stunned && v2 >= kStunSpeed2 && !dodging) {
        const bool exc = b.ex * b.ex > kCap2 || b.ey * b.ey > kCap2;
        double ax = exc ? b.ex : b.vx, ay = exc ? b.ey : b.vy;
        const double L = std::hypot(ax, ay);
        if (L > 0.0) {
            const double L2 = std::max(0.0, L - rec * kY1H);
            ax *= L2 / L;
            ay *= L2 / L;
        }
        if (exc) {
            b.ex = ax;
            b.ey = ay;
        } else {
            b.vx = ax;
            b.vy = ay;
            b.ex = b.ey = 0.0;
        }
    } else {
        const double fr = dodging ? 0.0 : b.stunned ? kStunFriction : b.grounded ? sp.fr : sp.airFr;
        const double m = std::max(0.0, std::fabs(b.vx) - fr * kY1H);
        b.vx = b.vx >= 0 ? m : -m;
        if (in.holdX != 0 && !b.stunned && !dodging) {
            const double a = (b.grounded ? sp.acc : sp.airAcc) * kY1H;
            const double cap = b.grounded ? sp.run : sp.airRun;
            if (in.holdX > 0) {
                if (b.vx < cap) b.vx = std::min(cap, b.vx + a);
            } else {
                if (b.vx > -cap) b.vx = std::max(-cap, b.vx - a);
            }
        }
    }
    if (first) {
        applyImpulse(b.vx, b.ex, in.impVx / kVelScale);
        applyImpulse(b.vy, b.ey, in.impVy / kVelScale);
    }
    b.vx = std::clamp(b.vx, -kVelMax, kVelMax);
    b.vy = std::clamp(b.vy, -kVelMax, kVelMax);

    // 2. On the ground: upward speed is takeoff, downward speed while stunned is a bounce.
    if (b.grounded) {
        if (b.vy < -0.5) {
            b.grounded = false;
            b.seg = -1;
        } else if (b.vy > 0.5 && b.stunned) {
            land(b, b.seg, b.y);
        } else {
            b.vy = 0.0;
        }
    }

    // 3. Gravity (in the air, except during dodge). Not added on the tick of lifting off the ground by impulse [C] live_pass gt 2421568:
    // impY -60.357 on a grounded bot, vy -60.357 on the next tick. (For a jump, -57 + 1.44 is added: that path clears G4o first;
    // the caller of the jump must start with grounded=false.)
    if (!b.grounded && !wasGrounded && !dodging) {
        const bool ff = in.fastFall && !b.stunned;
        const double cap = ff ? kFastFallCap : kFallCap;
        if (b.vy < cap) {
            b.vy += kGravity * kY1H;
            if (!b.stunned) b.vy += apex(b.vy) * kY1H;
        }
        if (ff) b.vy = b.vy < 0.0 ? 0.0 : b.vy + kFastFallAcc * kY1H;
        if (!b.stunned && b.vy > cap) b.vy = cap;
    }

    // 4. Movement.
    const double dx = b.vx * kY1H, dy = b.vy * kY1H;
    if (b.grounded) {
        moveGround(b, g, dx);
    } else {
        sweepAir(b, g, dx, dy);
    }

    // 5. Timers; stun end _-e6X: timer expired and speed^2 <= 2500.
    b.stunLeft -= kTickMs;
    b.dodgeLeft -= kTickMs;
    if (b.stunned && b.stunLeft <= 0.0 && b.vx * b.vx + b.vy * b.vy <= kStunSpeed2 &&
        b.ex * b.ex + b.ey * b.ey <= kCap2) {
        b.stunned = false;
    }
}

}  // namespace

void predictPath(const PState& s, const World& w, int ticks, std::vector<PathPt>& out) {
    out.clear();
    if (ticks <= 0) return;
    out.reserve(static_cast<std::size_t>(ticks));
    const Geo g = buildGeo(s, w);
    const SpeedRow& sp = kSpeed[statIdx(s.speedStat)];
    const double rec = kRecovery[statIdx(s.weightStat)];

    SimBody b{};
    b.x = s.x;
    b.y = s.y;
    b.vx = s.vx / kVelScale;
    b.vy = s.vy / kVelScale;
    b.ex = s.exVx / kVelScale;
    b.ey = s.exVy / kVelScale;
    b.grounded = s.grounded;
    b.seg = -1;
    if (b.grounded && !g.segs.empty()) {
        b.seg = findGround(g, s.x, s.y);
        if (b.seg < 0) b.grounded = false;  // no segment under the foot: count it as airborne
    }
    b.stunned = s.hitstun || s.stunLeftMs > 0.0;
    b.stunLeft = s.stunLeftMs;
    b.dodgeLeft = s.dodgeLeftMs;

    for (int i = 0; i < ticks; ++i) {
        tick(b, g, s, sp, rec, i == 0);
        PathPt p;
        p.tMs = kTickMs * (i + 1);
        p.x = b.x;
        p.y = b.y;
        p.vx = b.vx * kVelScale;
        p.vy = b.vy * kVelScale;
        p.grounded = b.grounded;
        p.stunned = b.stunned;
        out.push_back(p);
    }
}

void inferHeldInput(PState& s) {
    if (s.hitstun || s.stunLeftMs > 0.0 || s.dodgeLeftMs > 0.0) return;
    const SpeedRow& sp = kSpeed[statIdx(s.speedStat)];
    const double vx = s.vx / kVelScale, vy = s.vy / kVelScale;
    const double cap = s.grounded ? sp.run : sp.airRun;
    if (std::fabs(vx) >= 0.9 * cap) s.holdX = vx > 0 ? 1 : -1;
    if (!s.grounded && vy > kFallCap + 0.5) s.fastFall = true;
}

bool legendStats(std::uint32_t heroId, int& speed, int& weight) {
    for (const HeroStat& h : kHeroes) {
        if (h.id == heroId) {
            speed = h.speed;
            weight = h.weight;
            return true;
        }
    }
    return false;
}

}  // namespace bot
