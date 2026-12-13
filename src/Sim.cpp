#include "Sim.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

namespace bot {
namespace {

double cross(double ax, double ay, double bx, double by, double cx, double cy) {
    return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
}

bool segCross(const Capsule& a, const Capsule& b) {
    const double d1 = cross(b.ax, b.ay, b.bx, b.by, a.ax, a.ay);
    const double d2 = cross(b.ax, b.ay, b.bx, b.by, a.bx, a.by);
    const double d3 = cross(a.ax, a.ay, a.bx, a.by, b.ax, b.ay);
    const double d4 = cross(a.ax, a.ay, a.bx, a.by, b.bx, b.by);
    return ((d1 > 0.0 && d2 < 0.0) || (d1 < 0.0 && d2 > 0.0)) && ((d3 > 0.0 && d4 < 0.0) || (d3 < 0.0 && d4 > 0.0));
}

double ptSeg2(double px, double py, double ax, double ay, double bx, double by) {
    const double dx = bx - ax, dy = by - ay;
    const double len2 = dx * dx + dy * dy;
    double t = len2 > 0.0 ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    const double qx = ax + t * dx - px, qy = ay + t * dy - py;
    return qx * qx + qy * qy;
}

}  // namespace

Capsule capsuleOf(double cx, double cy, double rx, double ry) {
    Capsule c;
    if (rx >= ry) {
        c.r = ry;
        c.ax = cx - (rx - ry);
        c.bx = cx + (rx - ry);
        c.ay = c.by = cy;
    } else {
        c.r = rx;
        c.ax = c.bx = cx;
        c.ay = cy - (ry - rx);
        c.by = cy + (ry - rx);
    }
    return c;
}

bool capsuleHit(const Capsule& a, const Capsule& b, double shrink) {
    const double rr = a.r + b.r - shrink;
    if (rr <= 0.0) return false;
    if (segCross(a, b)) return true;
    const double d = std::min({ptSeg2(a.ax, a.ay, b.ax, b.ay, b.bx, b.by), ptSeg2(a.bx, a.by, b.ax, b.ay, b.bx, b.by),
                               ptSeg2(b.ax, b.ay, a.ax, a.ay, a.bx, a.by), ptSeg2(b.bx, b.by, a.ax, a.ay, a.bx, a.by)});
    return d <= rr * rr;
}

double capsuleGap(const Capsule& a, const Capsule& b) {
    if (segCross(a, b)) return -(a.r + b.r);
    const double d = std::min({ptSeg2(a.ax, a.ay, b.ax, b.ay, b.bx, b.by), ptSeg2(a.bx, a.by, b.ax, b.ay, b.bx, b.by),
                               ptSeg2(b.ax, b.ay, a.ax, a.ay, a.bx, a.by), ptSeg2(b.bx, b.by, a.ax, a.ay, a.bx, a.by)});
    return std::sqrt(d) - a.r - b.r;
}

Capsule hurtCapsule(double footX, double footY) { return capsuleOf(footX, footY - 80.0, 72.5, 80.0); }

Capsule hitCapsule(const HitFrame& f, double footX, double footY, int face) {
    return capsuleOf(footX + (face < 0 ? -f.cx : f.cx), footY + f.cy, f.rx, f.ry);
}

bool HitboxTable::load(const std::string& csv, std::string& why) {
    std::ifstream in(csv);
    if (!in) {
        why = "could not open: " + csv;
        return false;
    }
    m_.clear();
    std::string line;
    int rows = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("root;", 0) == 0) continue;
        std::vector<std::string> c;
        std::stringstream ss(line);
        std::string cell;
        while (std::getline(ss, cell, ';')) c.push_back(cell);
        if (c.size() < 11 || c[3] != "K") continue;
        try {
            HitFrame f;
            const auto root = static_cast<std::uint32_t>(std::stoul(c[0]));
            f.tMs = std::stoi(c[1]);
            f.phase = static_cast<std::uint32_t>(std::stoul(c[2]));
            f.cx = std::stod(c[4]);
            f.cy = std::stod(c[5]);
            f.rx = std::stod(c[6]);
            f.ry = std::stod(c[7]);
            f.ox = std::stod(c[8]);
            f.oy = std::stod(c[9]);
            f.oxRun = std::stod(c[10]);
            // Columns 12-15 (projectile model, research/hitbox.md 9): t_cap_ms; h_min; h_max; z. If absent / empty, a body row.
            f.tCapMs = (c.size() > 11 && !c[11].empty()) ? std::stoi(c[11]) : f.tMs;
            if (c.size() > 13 && !c[12].empty() && !c[13].empty()) {
                f.band = true;
                f.hMin = std::stod(c[12]);
                f.hMax = std::stod(c[13]);
                f.floorRef = c.size() > 14 && c[14] == "1" && f.hMax < 90000.0;
            }
            m_[root].push_back(f);
            ++rows;
        } catch (...) {
            continue;
        }
    }
    projRoots_ = bandRoots_ = 0;
    for (auto& [k, v] : m_) {
        std::stable_sort(v.begin(), v.end(), [](const HitFrame& a, const HitFrame& b) { return a.tMs < b.tMs; });
        projRoots_ += std::any_of(v.begin(), v.end(), [](const HitFrame& f) { return f.proj(); }) ? 1 : 0;
        bandRoots_ += std::any_of(v.begin(), v.end(), [](const HitFrame& f) { return f.band; }) ? 1 : 0;
    }
    if (rows == 0) {
        why = "no rows: " + csv;
        return false;
    }
    return true;
}

const std::vector<HitFrame>* HitboxTable::frames(std::uint32_t root) const {
    const auto it = m_.find(root);
    return it == m_.end() ? nullptr : &it->second;
}

bool EntryTable::load(const std::string& csv, std::string& why) {
    std::ifstream in(csv);
    if (!in) {
        why = "could not open: " + csv;
        return false;
    }
    m_.clear();
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> c;
        std::stringstream ss(line);
        std::string cell;
        while (std::getline(ss, cell, ';')) c.push_back(cell);
        if (c.size() != 4 || c[0] == "path") continue;  // SECTION A rows have 8 columns
        try {
            m_[c[0]].push_back({std::stod(c[1]), std::stod(c[2]), std::stod(c[3])});
        } catch (...) {
            continue;
        }
    }
    if (m_.empty()) {
        why = "no body table: " + csv;
        return false;
    }
    return true;
}

const std::vector<BodyPt>* EntryTable::get(const std::string& name) const {
    const auto it = m_.find(name);
    return it == m_.end() || it->second.empty() ? nullptr : &it->second;
}

void jumpPath(PState s, const World& w, int ticks, std::vector<PathPt>& out) {
    out.clear();
    if (ticks <= 1) return;
    s.impVx = s.impVy = 0.0;
    s.hitstun = false;
    s.stunLeftMs = 0.0;
    s.dodgeLeftMs = 0.0;
    s.fastFall = false;
    std::vector<PathPt> tmp;
    predictPath(s, w, 1, tmp);
    out = tmp;
    s.x = tmp.back().x;
    s.y = tmp.back().y;
    s.vx = tmp.back().vx;
    s.vy = 0.0;
    s.grounded = false;
    s.impVy = -57.0 * 24.0;
    predictPath(s, w, ticks - 1, tmp);
    for (PathPt p : tmp) {
        p.tMs += 16.0;
        out.push_back(p);
    }
}

}  // namespace bot
