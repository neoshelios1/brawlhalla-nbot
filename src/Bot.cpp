#include "Bot.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "DirectionGuard.hpp"
#include "Input.hpp"
#include "EntityAttackDetector.hpp"
#include "Log.hpp"
#include "MatchTracker.hpp"
#include "Esp.hpp"
#include "Strings.hpp"

namespace bot {

namespace {

int sgn(double v) { return v > 0.0 ? 1 : (v < 0.0 ? -1 : 0); }

// Hidden bool (hareket.md): i = (x >>> 24) & 31, value = (x >> i) & 1. The raw value changes on every write.
bool hiddenBool(std::uint32_t x) {
    const unsigned i = (x >> 24) & 31u;
    return ((x >> i) & 1u) != 0;
}

bool canonical(std::uint64_t p) { return p >= 0x10000 && p <= 0x00007FFFFFFFFFFFull; }

// Game clock difference (ms): a - b, robust to u32 wraparound.
double clockDiff(std::uint32_t a, std::uint32_t b) { return static_cast<double>(static_cast<std::int32_t>(a - b)); }

// AIR runtime object layout (this AIR version, bot_re/harita.md + silah.md live):
//   String: +0x10 buffer (if dependent, offset inside master), +0x18 master, +0x20 length i32,
//           +0x24 flags (bit0 = 16-bit chars, (flags>>1)&3 == 2 dependent)
//   Vector.<Object>: buffer +0x38, length u32 +0x40, atoms at buffer+0x10 (tag 1 = object)
constexpr std::uint64_t kStrBuf = 0x10, kStrMaster = 0x18, kStrLen = 0x20, kStrFlags = 0x24;
constexpr std::uint64_t kVecBacking = 0x38, kVecLength = 0x40, kVecAtoms = 0x10;

std::vector<std::string> splitSemi(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : line) {
        if (c == ';') {
            out.push_back(cur);
            cur.clear();
        } else if (c != '\r' && c != '\n') {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

// v8.29: ground outside the camera (live on the moving zeppelin map: (-2017..-347, y 4587) lower death line below 3939,
// x 8000+ off screen) does not count as safe; otherwise the bot does not switch to recovery and kept falling.
bool safeFloor(const World& w, double x, double sy) {
    return sy <= w.camB && x >= w.camL && x <= w.camR;
}

// Is there walkable ground below x (below y or within 5 units above it)?
bool groundBelow(const World& w, double x, double y) {
    for (const auto& s : w.segs) {
        if (!s.walkable() || x < s.x1 || x > s.x2) continue;
        const double sy = (s.x2 > s.x1) ? s.y1 + (s.y2 - s.y1) * (x - s.x1) / (s.x2 - s.x1) : std::min(s.y1, s.y2);
        if (sy >= y - 5.0 && safeFloor(w, x, sy)) return true;
    }
    // If no segments could be read, fall back to the derived main floor.
    if (w.segs.empty()) return x >= w.stageL && x <= w.stageR && y <= w.mainY + 5.0;
    return false;
}

// Foot (x, y), direction dir: at body height (20 / 80 / 150 units above the foot), does any horizontal ray hit a HARD segment
// within look units? (wall / step face). Horizontal ground we stand on does not intersect the rays.
bool wallAhead(const World& w, double x, double y, int dir, double look) {
    if (dir == 0) return false;
    const double xa = std::min(x, x + dir * look), xb = std::max(x, x + dir * look);
    for (const auto& s : w.segs) {
        if ((s.type & 1u) == 0) continue;
        const double ylo = std::min(s.y1, s.y2), yhi = std::max(s.y1, s.y2);
        if (yhi - ylo < 1.0) continue;
        for (const double h : {20.0, 80.0, 150.0}) {
            const double ry = y - h;
            if (ry < ylo || ry > yhi) continue;
            const double sx = s.x1 + (s.x2 - s.x1) * (ry - s.y1) / (s.y2 - s.y1);
            if (sx >= xa && sx <= xb) return true;
        }
    }
    return false;
}

// Walkable segment under the foot (x, y) (+-12 units vertically); nullptr if none.
const Segment* standingSeg(const World& w, double x, double y) {
    const Segment* best = nullptr;
    double bd = 12.0;
    for (const auto& s : w.segs) {
        if (!s.walkable() || x < s.x1 || x > s.x2) continue;
        const double sy = (s.x2 > s.x1) ? s.y1 + (s.y2 - s.y1) * (x - s.x1) / (s.x2 - s.x1) : std::min(s.y1, s.y2);
        const double d = std::fabs(sy - y);
        if (d <= bd) {
            bd = d;
            best = &s;
        }
    }
    return best;
}

// Depth of the nearest walkable ground below the foot (x, y) (y down +); 1e5 if none. For the hitbox table's floor-
// variant air projectile bands (h_min, h_max).
double floorDepth(const World* w, double x, double y) {
    if (w == nullptr) return 1.0e5;
    double best = 1.0e5;
    for (const auto& s : w->segs) {
        if (!s.walkable() || x < s.x1 || x > s.x2) continue;
        const double sy = (s.x2 > s.x1) ? s.y1 + (s.y2 - s.y1) * (x - s.x1) / (s.x2 - s.x1) : std::min(s.y1, s.y2);
        if (sy >= y - 5.0 && safeFloor(*w, x, sy)) best = std::min(best, std::max(0.0, sy - y));
    }
    if (w->segs.empty() && x >= w->stageL && x <= w->stageR && y <= w->mainY + 5.0) best = std::max(0.0, w->mainY - y);
    return best;
}

}  // namespace

// ---------------------------------------------------------------- MoveTable

bool MoveTable::load(const std::string& movesCsv, const std::string& heroesCsv, std::string& why) {
    moves_.clear();
    byWeapon_.clear();
    byPower_.clear();
    heroes_.clear();
    std::ifstream f(movesCsv);
    if (!f) {
        why = "could not open move table: " + movesCsv;
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#' || line.rfind("weapon;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 9) continue;
        Move m;
        m.kind = c[1];
        m.sig = c[2];
        m.power = static_cast<std::uint32_t>(std::strtoul(c[3].c_str(), nullptr, 10));
        m.frame = std::atoi(c[4].c_str());
        m.reach = std::atof(c[5].c_str());
        m.ymin = std::atof(c[6].c_str());
        m.ymax = std::atof(c[7].c_str());
        m.total = std::atoi(c[8].c_str());
        if (c.size() >= 12) {
            if (!c[9].empty()) {
                m.xmin = std::atof(c[9].c_str());
                m.hasXmin = true;
            }
            m.activeEnd = std::atoi(c[10].c_str());
            m.antiair = c[11] == "1";
        }
        // Moves with no reach (no hitbox / throws) cannot pass the hit test.
        if (m.frame <= 0 || m.reach <= 0.0) continue;
        byWeapon_.emplace(c[0], moves_.size());
        byPower_[m.power] = moves_.size();
        moves_.push_back(m);
    }
    std::ifstream h(heroesCsv);
    while (h && std::getline(h, line)) {
        if (line.empty() || line[0] == '#' || line.rfind("id;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 2) continue;
        heroes_[static_cast<std::uint32_t>(std::strtoul(c[0].c_str(), nullptr, 10))] = c[1];
    }
    if (moves_.empty()) {
        why = "move table is empty";
        return false;
    }
    return true;
}

std::vector<const Move*> MoveTable::movesFor(const std::string& weapon, const std::string& hero) const {
    std::vector<const Move*> out;
    const auto r = byWeapon_.equal_range(weapon);
    for (auto it = r.first; it != r.second; ++it) {
        const Move& m = moves_[it->second];
        if (!m.sig.empty() && m.sig != hero) continue;
        out.push_back(&m);
    }
    return out;
}

const Move* MoveTable::byPower(std::uint32_t power) const {
    auto it = byPower_.find(power);
    if (it == byPower_.end()) {
        const auto a = alias_.find(power);
        if (a != alias_.end()) it = byPower_.find(a->second);
    }
    return it == byPower_.end() ? nullptr : &moves_[it->second];
}

bool MoveTable::loadVariants(const std::string& csv, std::string& why) {
    alias_.clear();
    std::ifstream f(csv);
    if (!f) {
        why = "could not open variant table: " + csv;
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#' || line.rfind("root;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 3) continue;
        const unsigned long r = std::strtoul(c[0].c_str(), nullptr, 10);
        const unsigned long v = std::strtoul(c[2].c_str(), nullptr, 10);
        if (r == 0 || v == 0 || r == v) continue;
        alias_[static_cast<std::uint32_t>(v)] = static_cast<std::uint32_t>(r);
    }
    if (alias_.empty()) {
        why = "variant table is empty: " + csv;
        return false;
    }
    return true;
}

std::string MoveTable::heroName(std::uint32_t id) const {
    const auto it = heroes_.find(id);
    return it == heroes_.end() ? std::string() : it->second;
}

bool MoveTable::loadPowers(const std::string& csv, std::string& why) {
    powers_.clear();
    std::ifstream f(csv);
    if (!f) {
        why = "could not open power phase table: " + csv;
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#' || line.rfind("power;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 9) continue;
        PowerInfo p;
        p.total = std::atoi(c[2].c_str());
        p.first = std::atoi(c[3].c_str());
        p.last = std::atoi(c[4].c_str());
        p.rest = std::atoi(c[6].c_str());
        p.chainFirst = std::atoi(c[7].c_str());
        p.charge = c[8] == "1";
        powers_[static_cast<std::uint32_t>(std::strtoul(c[0].c_str(), nullptr, 10))] = p;
    }
    if (powers_.empty()) {
        why = "power phase table is empty";
        return false;
    }
    return true;
}

const PowerInfo* MoveTable::power(std::uint32_t id) const {
    const auto it = powers_.find(id);
    return it == powers_.end() ? nullptr : &it->second;
}

// power;name;x_first_hit_standing;x_first_hit_running;x_last_active_running;y_min;y_max;note
// note: "first_hit=176ms(..)", "last_hit=448ms", "dash(vx=75.8...): x_first=575@176ms x_max=845"
bool MoveTable::loadReach(const std::string& csv, std::string& why) {
    reach_.clear();
    std::ifstream f(csv);
    if (!f) {
        why = "could not open effective reach table: " + csv;
        return false;
    }
    auto num = [](const std::string& s) { return s.empty() ? -1.0 : std::atof(s.c_str()); };
    auto after = [](const std::string& s, const char* key, double& v) {
        const auto p = s.find(key);
        if (p == std::string::npos) return false;
        v = std::atof(s.c_str() + p + std::strlen(key));
        return true;
    };
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("power;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 8) continue;
        EffReach r;
        r.xStill = num(c[2]);
        r.xRun = num(c[3]);
        r.xEndRun = num(c[4]);
        r.ymin = std::atof(c[5].c_str());
        r.ymax = std::atof(c[6].c_str());
        const std::string& n = c[7];
        after(n, "first_hit=", r.firstMs);
        after(n, "last_hit=", r.lastMs);
        if (const auto d = n.find("dash("); d != std::string::npos) {
            const std::string ds = n.substr(d);
            if (after(ds, "x_first=", r.dashFirst)) {
                if (const auto at = ds.find('@'); at != std::string::npos) r.dashFirstMs = std::atof(ds.c_str() + at + 1);
            }
            after(ds, "x_max=", r.dashMax);
        }
        r.downToGround = n.find("down to ground") != std::string::npos;
        if (r.xStill < 0.0 && r.xRun < 0.0) continue;
        if (r.xStill < 0.0) r.xStill = r.xRun;
        if (r.xRun < 0.0) r.xRun = r.xStill;
        if (r.xEndRun < 0.0) r.xEndRun = std::max(r.xStill, r.xRun);
        reach_[static_cast<std::uint32_t>(std::strtoul(c[0].c_str(), nullptr, 10))] = r;
    }
    if (reach_.empty()) {
        why = "effective reach table is empty";
        return false;
    }
    return true;
}

bool MoveTable::loadKill(const std::string& csv, std::string& why) {
    kill_.clear();
    std::ifstream f(csv);
    if (!f) {
        why = "could not open KO threshold table: " + csv;
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("power;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 3 || c[1].empty() || c[2].empty()) continue;
        KillTh k;
        k.mid = std::atof(c[1].c_str());
        k.edge = std::atof(c[2].c_str());
        if (k.mid <= 0.0 || k.edge <= 0.0) continue;
        kill_[static_cast<std::uint32_t>(std::strtoul(c[0].c_str(), nullptr, 10))] = k;
    }
    if (kill_.empty()) {
        why = "KO threshold table is empty";
        return false;
    }
    return true;
}

const KillTh* MoveTable::kill(std::uint32_t id) const {
    const auto it = kill_.find(id);
    return it == kill_.end() ? nullptr : &it->second;
}

bool ComboBook::load(const std::string& path, std::string& why) {
    path_ = path;
    m_.clear();
    dirty_ = false;
    std::ifstream f(path);
    if (!f) {
        why = "missing (created in the first match)";
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("weapon;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 14) continue;
        ComboStat st;
        st.prevKind = c[2];
        st.nextKind = c[4];
        st.tries = std::atoi(c[5].c_str());
        st.hits = std::atoi(c[6].c_str());
        st.gapSum = std::atof(c[7].c_str()) * st.hits;
        st.fxSum = std::atof(c[8].c_str()) * st.hits;
        st.rySum = std::atof(c[9].c_str()) * st.hits;
        st.cpuSeen = std::atoi(c[10].c_str());
        st.cpuGapSum = std::atof(c[11].c_str()) * st.cpuSeen;
        st.cpuFxSum = std::atof(c[12].c_str()) * st.cpuSeen;
        st.cpuRySum = std::atof(c[13].c_str()) * st.cpuSeen;
        if (st.tries < 0 || st.hits < 0 || st.hits > st.tries || st.cpuSeen < 0) continue;
        const auto prev = static_cast<std::uint32_t>(std::strtoul(c[1].c_str(), nullptr, 10));
        const auto next = static_cast<std::uint32_t>(std::strtoul(c[3].c_str(), nullptr, 10));
        if (prev == 0 || next == 0) continue;
        m_[Key{c[0], prev, next}] = st;
    }
    return true;
}

bool ComboBook::save(std::string& why) {
    if (path_.empty()) {
        why = "no file path";
        return false;
    }
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
            why = "could not write: " + tmp;
            return false;
        }
        f << "# Learned combos: written by the Nbot bot itself (Bot.cpp ComboBook). Deleting it resets learning.\n"
             "# tries / hits: follow-up pressed while the opponent is stunned by our hit. cpu_seen: follow-up the CPU opponent\n"
             "# did to us with the same weapon (second hit while stunned). avg_*: mean over hits / over seen; delay = ms from the previous\n"
             "# hit to the press; fx/ry = target position relative to the attacker at press time (fx forward along facing, ry down +).\n"
             "weapon;prev_power;prev_kind;power;power_kind;tries;hits;avg_delay_ms;avg_fx;avg_ry;cpu_seen;"
             "cpu_avg_delay_ms;cpu_avg_fx;cpu_avg_ry\n";
        char b[256];
        for (const auto& [k, st] : m_) {
            const double hN = st.hits > 0 ? st.hits : 1.0;
            const double cN = st.cpuSeen > 0 ? st.cpuSeen : 1.0;
            std::snprintf(b, sizeof(b), "%u;%s;%u;%s;%d;%d;%.0f;%.0f;%.0f;%d;%.0f;%.0f;%.0f\n", std::get<1>(k),
                          st.prevKind.c_str(), std::get<2>(k), st.nextKind.c_str(), st.tries, st.hits, st.gapSum / hN,
                          st.fxSum / hN, st.rySum / hN, st.cpuSeen, st.cpuGapSum / cN, st.cpuFxSum / cN,
                          st.cpuRySum / cN);
            f << std::get<0>(k) << ';' << b;
        }
        if (!f) {
            why = "write error: " + tmp;
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path_, ec);
    if (ec) {
        why = "could not rename: " + ec.message();
        return false;
    }
    dirty_ = false;
    return true;
}

// v8.48 move book (Bot.hpp MoveBook).
bool MoveBook::load(const std::string& path, std::string& why) {
    path_ = path;
    m_.clear();
    dirty_ = false;
    std::ifstream f(path);
    if (!f) {
        why = "missing (created in the first match against a human opponent)";
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("weapon;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 8) continue;
        if (c[2] != "free" && c[2] != "locked") continue;
        MoveStat st;
        st.n = std::atoi(c[4].c_str());
        st.hit = std::atoi(c[5].c_str());
        st.wpun = std::atoi(c[6].c_str());
        st.pun = std::atoi(c[7].c_str());
        if (st.n <= 0 || st.hit < 0 || st.hit > st.n || st.wpun < 0 || st.wpun > st.n - st.hit || st.pun < st.wpun ||
            st.pun > st.n) {
            continue;
        }
        m_[Key{c[0], c[1], c[2], c[3]}] = st;
    }
    return true;
}

bool MoveBook::save(std::string& why) {
    if (path_.empty()) {
        why = "no file path";
        return false;
    }
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
            why = "could not write: " + tmp;
            return false;
        }
        f << "# Move book (v8.48): outcomes of our own attacks against a human (non-CPU) opponent. The bot adds entries live\n"
             "# (Bot.cpp MoveBook); deleting it resets learning. Seed: built from earlier logged matches.\n"
             "# whiff_punished: the attack whiffed and we were hit within max(end, +700 ms) of the decision; punished: hit in the same window\n"
             "# regardless of outcome. distance: |opponent dx| at decision time (near <200, mid <300, far).\n"
             "weapon;move;class;distance;tries;hits;whiff_punished;punished\n";
        for (const auto& [k, st] : m_) {
            f << std::get<0>(k) << ';' << std::get<1>(k) << ';' << std::get<2>(k) << ';' << std::get<3>(k) << ';'
              << st.n << ';' << st.hit << ';' << st.wpun << ';' << st.pun << '\n';
        }
        if (!f) {
            why = "write error: " + tmp;
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path_, ec);
    if (ec) {
        why = "could not rename: " + ec.message();
        return false;
    }
    dirty_ = false;
    return true;
}

MoveStat MoveBook::get(const std::string& weapon, const std::string& kind, const std::string& cls,
                       const std::string& dist) const {
    MoveStat s;
    for (const char* d : {"near", "mid", "far"}) {
        if (dist != "*" && dist != d) continue;
        const auto it = m_.find(Key{weapon, kind, cls, d});
        if (it == m_.end()) continue;
        s.n += it->second.n;
        s.hit += it->second.hit;
        s.wpun += it->second.wpun;
        s.pun += it->second.pun;
    }
    return s;
}

MoveStat MoveBook::total(const std::string& cls) const {
    MoveStat s;
    for (const auto& [k, st] : m_) {
        if (std::get<2>(k) != cls) continue;
        s.n += st.n;
        s.hit += st.hit;
        s.wpun += st.wpun;
        s.pun += st.pun;
    }
    return s;
}

bool AdvBook::load(const std::string& path, std::string& why) {
    path_ = path;
    m_.clear();
    dirty_ = false;
    std::ifstream f(path);
    if (!f) {
        why = "missing (created on the first hit)";
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("weapon;", 0) == 0) continue;
        const auto c = splitSemi(line);
        if (c.size() < 7) continue;
        AdvStat st;
        st.kind = c[2];
        st.n = std::atoi(c[3].c_str());
        st.sum = std::atof(c[4].c_str()) * st.n;
        st.mn = std::atof(c[5].c_str());
        st.mx = std::atof(c[6].c_str());
        const auto power = static_cast<std::uint32_t>(std::strtoul(c[1].c_str(), nullptr, 10));
        if (st.n <= 0 || power == 0) continue;
        m_[Key{c[0], power}] = st;
    }
    return true;
}

bool AdvBook::save(std::string& why) {
    if (path_.empty()) {
        why = "no file path";
        return false;
    }
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
            why = "could not write: " + tmp;
            return false;
        }
        f << "# Hit advantage: measured by the Nbot bot itself (Bot.cpp AdvBook). Deleting it resets learning.\n"
             "# Opponent's remaining stun (ms, game clock; 0 if over) on the tick our hitting attack ended.\n"
             "weapon;power;kind;n;avg_ms;min_ms;max_ms\n";
        char b[160];
        for (const auto& [k, st] : m_) {
            std::snprintf(b, sizeof(b), "%u;%s;%d;%.0f;%.0f;%.0f\n", k.second, st.kind.c_str(), st.n, st.mean(), st.mn,
                          st.mx);
            f << k.first << ';' << b;
        }
        if (!f) {
            why = "write error: " + tmp;
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path_, ec);
    if (ec) {
        why = "could not rename: " + ec.message();
        return false;
    }
    dirty_ = false;
    return true;
}

void AdvBook::add(const std::string& weapon, std::uint32_t power, const std::string& kind, double advMs) {
    AdvStat& st = m_[Key{weapon, power}];
    if (st.kind.empty()) st.kind = kind;
    ++st.n;
    st.sum += advMs;
    st.mn = std::min(st.mn, advMs);
    st.mx = std::max(st.mx, advMs);
    dirty_ = true;
}

const AdvStat* AdvBook::find(const std::string& weapon, std::uint32_t power) const {
    const auto it = m_.find(Key{weapon, power});
    return it == m_.end() ? nullptr : &it->second;
}

const ComboStat* ComboBook::find(const std::string& weapon, std::uint32_t prev, std::uint32_t next) const {
    const auto it = m_.find(Key{weapon, prev, next});
    return it == m_.end() ? nullptr : &it->second;
}

const EffReach* MoveTable::reach(std::uint32_t id) const {
    auto it = reach_.find(id);
    if (it == reach_.end()) {
        const auto a = alias_.find(id);
        if (a != alias_.end()) it = reach_.find(a->second);
    }
    return it == reach_.end() ? nullptr : &it->second;
}

// ---------------------------------------------------------------- Brain

Brain::Brain(const Config& cfg)
    : tapMs_(cfg.f64Or("bot.tap_ms", 35.0)),
      dirLeadMs_(cfg.f64Or("bot.dir_lead_ms", 20.0)),
      attackGapMs_(cfg.f64Or("bot.attack_gap_ms", 150.0)),
      whiffGapMs_(cfg.f64Or("bot.whiff_gap_ms", 450.0)),
      baitGapMs_(cfg.f64Or("bot.bait_gap_ms", 1400.0)),
      baitMaxMs_(cfg.f64Or("bot.bait_max_ms", 150.0)),
      edgeMargin_(cfg.f64Or("bot.edge_margin", 80.0)),
      hurtHalfW_(cfg.f64Or("bot.hurt_half_width", 35.0)),
      hurtH_(cfg.f64Or("bot.hurt_height", 150.0)),
      hitboxDy_(cfg.f64Or("bot.hitbox_dy", -80.0)),
      marginX_(cfg.f64Or("bot.hit_margin_x", 15.0)),
      marginY_(cfg.f64Or("bot.hit_margin_y", 15.0)),
      maxPredictMs_(cfg.f64Or("bot.max_predict_ms", 300.0)),
      punishLeadMs_(cfg.f64Or("bot.punish_lead_ms", 30.0)),
      spacing_(cfg.f64Or("bot.spacing", 230.0)),
      jumpGapMs_(cfg.f64Or("bot.jump_gap_ms", 250.0)),
      counterMarginMs_(cfg.f64Or("bot.counter_margin_ms", 32.0)),
      counterWhenReady_(cfg.boolOr("bot.counter_when_dodge_ready", false)),
      noDodgeNeedsOwn_(cfg.boolOr("bot.nododge_open_needs_own_dodge", true)),
      noDodgeChaseCheck_(cfg.boolOr("bot.nododge_chase_check", true)),
      chaseSpeed_(cfg.f64Or("bot.nododge_chase_speed", 700.0)),
      chaseReach_(cfg.f64Or("bot.nododge_chase_reach", 150.0)),
      chaseHitMs_(cfg.f64Or("bot.nododge_chase_hit_ms", 150.0)),
      dodgeBaitOn_(cfg.boolOr("bot.dodge_bait", true)),
      dodgeBaitRange_(cfg.f64Or("bot.dodge_bait_range", 230.0)),
      dodgeBaitGapMs_(cfg.f64Or("bot.dodge_bait_gap_ms", 900.0)),
      dodgeBaitMaxTotalMs_(cfg.f64Or("bot.dodge_bait_max_total_ms", 300.0)),
      dashOn_(cfg.boolOr("bot.dash", true)),
      dashGapMs_(cfg.f64Or("bot.dash_gap_ms", 400.0)),
      dashApproachMin_(cfg.f64Or("bot.dash_approach_min", 380.0)),
      dashSafeGap_(cfg.f64Or("bot.dash_safe_gap", 600.0)),
      chaseOn_(cfg.boolOr("bot.chase_dodge", true)),
      chaseMinStunMs_(cfg.f64Or("bot.chase_min_stun_ms", 380.0)),
      chaseLenMs_(cfg.f64Or("bot.dodge_ms_directional", 224.0)),
      moveOn_(cfg.boolOr("bot.move_engine", true)),
      movePad_(cfg.f64Or("bot.move_threat_pad", 40.0)),
      moveBodyHalf_(cfg.f64Or("bot.move_body_half_width", 72.5)),
      moveBaitInMs_(cfg.f64Or("bot.move_bait_in_ms", 200.0)),
      moveBaitGapMin_(static_cast<int>(cfg.f64Or("bot.move_bait_gap_min_ms", 700.0))),
      moveBaitGapMax_(static_cast<int>(cfg.f64Or("bot.move_bait_gap_max_ms", 1500.0))),
      killOn_(cfg.boolOr("bot.kill_confirm", true)),
      killMargin_(cfg.f64Or("bot.kill_margin", 10.0)),
      comboOn_(cfg.boolOr("bot.combo_learn", true)),
      comboExplore_(cfg.f64Or("bot.combo_explore", 0.3)),
      comboCpuWeight_(cfg.f64Or("bot.combo_cpu_weight", 0.5)),
      comboPosTol_(cfg.f64Or("bot.combo_pos_tol", 90.0)) {
    {
        const std::string cf = cfg.str("bot.combo_file").value_or("combo_learned.csv");
        std::string cwhy;
        if (book_.load(cf, cwhy)) {
            LOGI("  [bot] combo book: %zu entries (%s)%s", book_.size(), cf.c_str(), comboOn_ ? "" : " | learning OFF");
        } else {
            LOGI("  [bot] combo book %s: %s", cf.c_str(), cwhy.c_str());
        }
    }
    {
        guideOn_ = cfg.boolOr("bot.combo_guide", true);
        guidePrior_ = cfg.f64Or("bot.combo_guide_prior", 4.0);
        guideTrueRate_ = cfg.f64Or("bot.combo_guide_true_rate", 0.85);
        guideStringRate_ = cfg.f64Or("bot.combo_guide_string_rate", 0.35);
        const std::string gf = cfg.str("bot.combo_guide_file").value_or("bot_guide_combos.csv");
        std::ifstream in(gf);
        std::string line;
        int nt = 0;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '') line.pop_back();
            if (line.empty() || line[0] == '#' || line.rfind("weapon;", 0) == 0) continue;
            std::vector<std::string> c;
            std::stringstream ss(line);
            std::string f;
            while (std::getline(ss, f, ';')) c.push_back(f);
            if (c.size() < 6) continue;
            GuideCombo g;
            g.isTrue = c[3] == "true";
            g.src = std::atoi(c[4].c_str());
            g.maxDmg = std::atof(c[5].c_str());
            guide_[std::make_tuple(c[0], c[1], c[2])] = g;
            if (g.isTrue) ++nt;
        }
        LOGI("  [bot] v8.41 guide combo prior %s: %zu pairs (%d true) %s | pseudo-tries %.1f, rate true %.2f / "
             "string %.2f",
             guideOn_ ? "ON" : "off", guide_.size(), nt, gf.c_str(), guidePrior_, guideTrueRate_, guideStringRate_);
    }
    LOGI("  [bot] opponent dodge cooldown opening: %s",
         noDodgeNeedsOwn_ ? "only while our own dodge is ready (bot.nododge_open_needs_own_dodge = true)"
                          : "always (bot.nododge_open_needs_own_dodge = false, v8.1 behavior)");
    gadgetOn_ = cfg.boolOr("bot.gadget_throw", true);
    gadgetAnyZero_ = cfg.boolOr("bot.gadget_any_zero_move", true);
    gadgetMaxDx_ = cfg.f64Or("bot.gadget_max_dx", 900.0);
    gadgetMaxDy_ = cfg.f64Or("bot.gadget_max_dy", 140.0);
    gadgetForceMs_ = cfg.f64Or("bot.gadget_force_ms", 1500.0);
    {
        const std::string gl = cfg.str("bot.gadget_names").value_or("HomingBoomerang,StickyBomb,SpikeBall,Snowball,WaterballonSnowball");
        std::stringstream gs(gl);
        std::string g;
        while (std::getline(gs, g, ',')) {
            while (!g.empty() && (g.front() == ' ' || g.front() == '	')) g.erase(g.begin());
            while (!g.empty() && (g.back() == ' ' || g.back() == '	')) g.pop_back();
            if (!g.empty()) gadgetNames_.push_back(g);
        }
    }
    hornOn_ = cfg.boolOr("bot.horn_use", true);
    hornName_ = cfg.str("bot.horn_name").value_or("SpawnBotFlyby");
    hornCheckMs_ = cfg.f64Or("bot.horn_check_ms", 600.0);
    // v8.44: first key to try. 2026-12-07 offline Chosen match: the light key did not start a power within 600 ms (1/1 tries).
    {
        const std::string fk = cfg.str("bot.horn_first_key").value_or("light");
        hornKey_ = (fk == "heavy" || fk == "agir") ? 1 : 0;
        LOGI("  [bot] v8.44 horn first key: %s (bot.horn_first_key = %s)", hornKey_ == 0 ? "light" : "heavy", fk.c_str());
    }
    LOGI("  [bot] v8.42 horn (%s): %s | key attempt light -> heavy, if our own power is not read within %.0f ms, next key,"
         " if neither works, throw", hornName_.c_str(), hornOn_ ? "ON" : "off", hornCheckMs_);
    LOGI("  [bot] gadget throw: %s (%zu names, other zero-velocity items %s; aligned |dx|<=%.0f |dy|<=%.0f, forced %.0f ms)",
         gadgetOn_ ? "ON" : "off", gadgetNames_.size(), gadgetAnyZero_ ? "included (except CTFFlag)" : "excluded",
         gadgetMaxDx_, gadgetMaxDy_, gadgetForceMs_);
    escSimOn_ = cfg.boolOr("bot.escape_sim", true);
    escDriftRate_ = cfg.f64Or("bot.escape_drift_rate", 0.35);
    escDriftCap_ = cfg.f64Or("bot.escape_drift_cap", 150.0);
    escJumpCost_ = cfg.f64Or("bot.escape_jump_cost", 40.0);
    escTowardCost_ = cfg.f64Or("bot.escape_toward_cost", 25.0);
    escHorizonMs_ = cfg.f64Or("bot.escape_horizon_ms", 700.0);
    maxHitStunMs_ = cfg.f64Or("bot.max_hit_ms_stun", 0.0);
    maxHitFreeMs_ = cfg.f64Or("bot.max_hit_ms_free", 200.0);
    LOGI("  [bot] escape simulation: %s (drift allowance %.2f units/ms, cap %.0f; jump cost %.0f, toward opponent %.0f)",
         escSimOn_ ? "ON" : "off", escDriftRate_, escDriftCap_, escJumpCost_, escTowardCost_);
    LOGI("  [bot] hit cap: stunned %s, free opponent (dodge cooldown / dodge end / bait / offstage) %s",
         maxHitStunMs_ > 0.0 ? (std::to_string(static_cast<int>(maxHitStunMs_)) + " ms").c_str() : "off",
         maxHitFreeMs_ > 0.0 ? (std::to_string(static_cast<int>(maxHitFreeMs_)) + " ms").c_str() : "off");
    pickupPriority_ = cfg.boolOr("bot.pickup_priority", true);
    pickupFreeDx_ = cfg.f64Or("bot.pickup_free_dx", 350.0);
    pickupPassDx_ = cfg.f64Or("bot.pickup_pass_dx", 80.0);
    pickupNonCrateCost_ = cfg.f64Or("bot.pickup_noncrate_cost", 600.0);
    pickupInEscape_ = cfg.boolOr("bot.pickup_in_escape", true);
    escPickBonus_ = cfg.f64Or("bot.escape_pickup_bonus", 20.0);
    unarmedStrict_ = cfg.boolOr("bot.unarmed_strict_attack", true);
    endEscOn_ = cfg.boolOr("bot.dodge_end_escape_hold", true);
    LOGI("  [bot] weapon pickup: always if opponent |dx| > %.0f; if close %s | non-crate item +%.0f cost | while escaping "
         "+%.0f gap toward a weapon, grab it if we are on top of it %s | unarmed weak opening (opponent dodge cooldown / offstage / "
         "CPU dodge bait) %s",
         pickupFreeDx_, pickupPriority_ ? "if the opponent is not attacking and not in the way (strong opening first)" : "do not go (v8.5)",
         pickupNonCrateCost_, escPickBonus_, pickupInEscape_ ? "ON" : "off",
         unarmedStrict_ ? "skipped" : "attacked");
    LOGI("  [bot] dodge-end escape: %s", endEscOn_ ? "path from dodge end, direction held until dodge end"
                                                    : "off (v8.6: at decision time, direction zero for the dodge duration)");
    killMaxHitMs_ = cfg.f64Or("bot.kill_max_hit_ms", 250.0);
    pickDropOn_ = cfg.boolOr("bot.pickup_drop_through", true);
    dodgeDirOn_ = cfg.boolOr("bot.dodge_dir", true);
    dodgeDirPrefer_ = cfg.boolOr("bot.dodge_dir_prefer", true);
    dodgeDirSpeed_ = cfg.f64Or("bot.dodge_dir_speed", 66.0);
    dodgeDirMultLo_ = cfg.f64Or("bot.dodge_dir_mult_lo", 0.56);
    dodgeDirMultHi_ = cfg.f64Or("bot.dodge_dir_mult_hi", 0.74);
    dodgeDirLenMs_ = cfg.f64Or("bot.dodge_dir_ms", 224.0);
    dodgeDirSafe_ = cfg.f64Or("bot.dodge_dir_safe_gap", 100.0);
    dodgeDirInSafe_ = cfg.f64Or("bot.dodge_dir_in_safe_gap", 160.0);
    dodgeDirLookMs_ = cfg.f64Or("bot.dodge_dir_look_ms", 300.0);
    dodgeDirEdgePad_ = cfg.f64Or("bot.dodge_dir_edge_pad", 120.0);
    baitAttackOn_ = cfg.boolOr("bot.bait_attack", false);
    evadeOn_ = cfg.boolOr("bot.evade_first", true);
    evadeAir_ = cfg.boolOr("bot.evade_air", false);
    evadeMinGap_ = cfg.f64Or("bot.evade_min_gap", 70.0);
    escDashAny_ = cfg.boolOr("bot.escape_dash_any", true);
    noDodgeSpacing_ = cfg.f64Or("bot.no_dodge_spacing_extra", 160.0);
    dodgeDirLandMs_ = cfg.f64Or("bot.dodge_dir_land_ms", 140.0);
    dodgeDownOn_ = cfg.boolOr("bot.dodge_down", true);
    dodgeDownY_ = cfg.f64Or("bot.dodge_down_y", 0.9);
    killBaitOn_ = cfg.boolOr("bot.kill_in_bait", true);
    comboLocalOn_ = cfg.boolOr("bot.combo_local", true);
    comboLocalMin_ = static_cast<int>(cfg.f64Or("bot.combo_local_min", 2.0));
    comboLocalWeight_ = cfg.f64Or("bot.combo_local_weight", 10.0);
    readOn_ = cfg.boolOr("bot.read_opponent", true);
    readExitMs_ = cfg.f64Or("bot.read_exit_ms", 350.0);
    readMinN_ = static_cast<int>(cfg.f64Or("bot.read_min_n", 5.0));
    readDodgeRate_ = cfg.f64Or("bot.read_dodge_rate", 0.4);
    readTailMs_ = cfg.f64Or("bot.read_follow_tail_ms", 0.0);
    LOGI("  [bot] v8.39 KO on bait %s | local combo book %s (>= %d tries, weight x%.0f) | opponent read %s (exit from stun "
         "%.0f ms, >= %d samples, if dodge rate >= %.2f then follow-up tail %.0f ms against a ready dodge)",
         killBaitOn_ ? "ON" : "off", comboLocalOn_ ? "on" : "off", comboLocalMin_, comboLocalWeight_,
         readOn_ ? "ON" : "off", readExitMs_, readMinN_, readDodgeRate_, readTailMs_);
    climbOn_ = cfg.boolOr("bot.platform_climb", true);
    climbMinDy_ = cfg.f64Or("bot.platform_climb_min_dy", 300.0);
    climbMaxDx_ = cfg.f64Or("bot.platform_climb_max_dx", 900.0);
    climbStartDx_ = cfg.f64Or("bot.platform_climb_start_dx", 300.0);
    climbApexVy_ = cfg.f64Or("bot.platform_climb_apex_vy", 150.0);
    climbClear_ = cfg.f64Or("bot.platform_climb_clear", 10.0);
    climbMaxMs_ = cfg.f64Or("bot.platform_climb_max_ms", 2500.0);
    dropOn_ = cfg.boolOr("bot.platform_drop", true);
    dropMinDy_ = cfg.f64Or("bot.platform_drop_min_dy", 100.0);
    dropHotDx_ = cfg.f64Or("bot.platform_drop_hot_dx", 400.0);
    denyOn_ = cfg.boolOr("bot.weapon_deny", true);
    denyDeadMs_ = cfg.f64Or("bot.weapon_deny_dead_ms", 4700.0);
    denyRunSpeed_ = cfg.f64Or("bot.weapon_deny_run_speed", 1100.0);
    denyEdgeIn_ = cfg.f64Or("bot.weapon_deny_edge_in", 60.0);
    denyThrowMs_ = cfg.f64Or("bot.weapon_deny_throw_ms", 400.0);
    LOGI("  [bot] v8.38 drop from platform %s (opponent >= %.0f below, close attack %.0f) | weapon denial %s (KO -> spawn %.0f "
         "ms, run %.0f, throw %.0f inside the edge)",
         dropOn_ ? "ON" : "off", dropMinDy_, dropHotDx_, denyOn_ ? "ON" : "off", denyDeadMs_, denyRunSpeed_,
         denyEdgeIn_);
    dfolOn_ = cfg.boolOr("bot.dodge_follow", true);
    dfolMinGain_ = cfg.f64Or("bot.dodge_follow_min_gain", 20.0);
    dfolLeadMs_ = cfg.f64Or("bot.dodge_follow_lead_ms", 32.0);
    spamOn_ = cfg.boolOr("bot.spam_read", true);
    spamApproachOn_ = cfg.boolOr("bot.spam_approach", true);
    spamSpaceOn_ = cfg.boolOr("bot.spam_spacing", true);
    spamMinPrior_ = static_cast<int>(cfg.f64Or("bot.spam_min_prior", 2.0));
    spamWindowMs_ = cfg.f64Or("bot.spam_window_ms", 15000.0);
    spamApproachGap_ = cfg.f64Or("bot.spam_approach_gap", 70.0);
    spamApproachStop_ = cfg.f64Or("bot.spam_approach_stop", 140.0);
    spamSpacePad_ = cfg.f64Or("bot.spam_spacing_pad", 30.0);
    LOGI("  [bot] v8.37 spam read: %s (same root power within the last %.0f ms, >= %d prior samples) | approach to whiff phase %s "
         "(path gap >= %.0f, stop at %.0f units) | wait outside the effective reach of the most frequent move %s (+%.0f) | post-dodge "
         "follow-up %s (>= %.0f better than neutral)",
         spamOn_ ? "ON" : "off", spamWindowMs_, spamMinPrior_, spamApproachOn_ ? "on" : "off",
         spamApproachGap_, spamApproachStop_, spamSpaceOn_ ? "on" : "off", spamSpacePad_,
         dfolOn_ ? "on" : "off", dfolMinGain_);
    chainJumpOn_ = cfg.boolOr("bot.chain_jump", true);
    chainTailMs_ = cfg.f64Or("bot.chain_tail_ms", 24.0);
    chainJumpMinMs_ = cfg.f64Or("bot.chain_jump_min_ms", 90.0);
    chainLeadMs_ = cfg.f64Or("bot.dodge_press_lead_min_ms", 56.0);
    evadeDashOn_ = cfg.boolOr("bot.evade_dash", true);
    offEntryOn_ = cfg.boolOr("bot.offstage_entry_attacks", false);
    offDLightOn_ = cfg.boolOr("bot.offstage_dlight", false);
    LOGI("  [bot] v8.24: jump + air dodge during chain attack %s (tail %.0f ms, at least %.0f ms before) | evade-first dash "
         "%s | offstage jump / fast-fall entry attack %s, DLight %s",
         chainJumpOn_ ? "on" : "off", chainTailMs_, chainJumpMinMs_, evadeDashOn_ ? "on" : "off",
         offEntryOn_ ? "on" : "off", offDLightOn_ ? "on" : "off");
    LOGI("  [bot] v8.23: evade first %s (in air %s, clear gap >= %.0f) | escape dash also against an airborne attacker %s | extra distance "
         "without dodge %.0f | directional dodge landing guard %.0f ms",
         evadeOn_ ? "on" : "off", evadeAir_ ? "on" : "off", evadeMinGap_, escDashAny_ ? "on" : "off",
         noDodgeSpacing_, dodgeDirLandMs_);
    LOGI("  [bot] v8.22: directional air dodge %s (preference %s, %.0f ms, speed %.0f x %.2f..%.2f, safe gap outward %.0f / "
         "inward %.0f) | bait strike %s",
         dodgeDirOn_ ? "on" : "off", dodgeDirPrefer_ ? "directional" : "in place", dodgeDirLenMs_, dodgeDirSpeed_,
         dodgeDirMultLo_, dodgeDirMultHi_, dodgeDirSafe_, dodgeDirInSafe_, baitAttackOn_ ? "on" : "off");
    travelOn_ = cfg.boolOr("bot.travel_dash", true);
    travelGapMs_ = cfg.f64Or("bot.travel_dash_gap_ms", 176.0);
    travelMin_ = cfg.f64Or("bot.travel_dash_min", 320.0);
    travelLen_ = cfg.f64Or("bot.travel_dash_len", 300.0);
    travelSafeGap_ = cfg.f64Or("bot.travel_dash_safe_gap", 600.0);
    travelHoldMs_ = cfg.f64Or("bot.travel_dash_hold_ms", 48.0);
    // v8.50 travel dash jump
    travelJumpOn_ = cfg.boolOr("bot.travel_dash_jump", true);
    travelJumpDelayMs_ = cfg.f64Or("bot.travel_dash_jump_delay_ms", 96.0);
    travelJumpMinRem_ = cfg.f64Or("bot.travel_dash_jump_min_rem", 700.0);
    travelJumpLen_ = cfg.f64Or("bot.travel_dash_jump_len", 700.0);
    travelJumpGapMs_ = cfg.f64Or("bot.travel_dash_jump_gap_ms", 120.0);
    // v8.51
    landAnyState_ = cfg.boolOr("bot.land_fast_any_state", true);
    djffOn_ = cfg.boolOr("bot.dash_jump_fast_fall", true);
    djffDelayMs_ = cfg.f64Or("bot.dash_jump_fast_fall_delay_ms", 0.0);
    djffMaxMs_ = cfg.f64Or("bot.dash_jump_fast_fall_max_ms", 1500.0);
    djLogOn_ = cfg.boolOr("bot.dash_jump_measure", true);
    stallFixOn_ = cfg.boolOr("bot.stall_fix", true);
    stallMinDx_ = cfg.f64Or("bot.stall_fix_min_dx", 150.0);
    stallMs_ = cfg.f64Or("bot.stall_fix_ms", 600.0);
    stallGapMs_ = cfg.f64Or("bot.stall_fix_gap_ms", 700.0);
    LOGI("  [bot] v8.53 overlap fix: %s (dx < %.0f and no attack for %.0f ms -> back dash / jump)"
         " | dash jump measurement: %s",
         stallFixOn_ ? "on" : "off", stallMinDx_, stallMs_, djLogOn_ ? "on" : "off");
    LOGI("  [bot] v8.52 DJFF (dash jump -> immediate down): %s (+%.0f ms after jump end, cap %.0f ms)"
         " | source: wiki Movement, dash jump is outside the normal fast fall restriction [NOT VERIFIED IN-GAME]",
         djffOn_ ? "on" : "off", djffDelayMs_, djffMaxMs_);
    idleMoveOn_ = cfg.boolOr("bot.idle_move", true);
    idleMoveRange_ = cfg.f64Or("bot.idle_move_range", 420.0);
    idleMoveFlipMs_ = cfg.f64Or("bot.idle_move_flip_ms", 850.0);
    LOGI("  [bot] v8.51 fast fall in every state: %s (except Recover / Escape) | dash dance while waiting: %s"
         " (radius %.0f, direction change %.0f ms)",
         landAnyState_ ? "on" : "off", idleMoveOn_ ? "on" : "off", idleMoveRange_, idleMoveFlipMs_);
    LOGI("  [bot] v8.50 travel dash jump: %s (jump +%.0f ms, remaining path >= %.0f, range %.0f, gap between loops %.0f ms)"
         " | fast fall at the apex (land_fast)",
         travelJumpOn_ ? "on" : "off", travelJumpDelayMs_, travelJumpMinRem_, travelJumpLen_, travelJumpGapMs_);
    simRobustOn_ = cfg.boolOr("bot.sim_robust", true);
    baitAirOn_ = cfg.boolOr("bot.bait_air", false);
    sigKillOnly_ = cfg.boolOr("bot.sig_kill_only", true);
    sigPunishOn_ = cfg.boolOr("bot.sig_punish", true);
    endLagSlackMs_ = cfg.f64Or("bot.endlag_slack_ms", 0.0);
    landGuardVy_ = cfg.f64Or("bot.attack_land_guard_vy", 500.0);
    advPreferOn_ = cfg.boolOr("bot.combo_adv_prefer", true);
    advPreferMaxMs_ = cfg.f64Or("bot.combo_adv_prefer_max_ms", 250.0);
    LOGI("  [bot] v8.21: fast movement (chain dash) %s (interval %.0f ms, path >= %.0f, dash length %.0f, at least %.0f from opponent) | "
         "robust sim %s, bait vs airborne opponent %s, signature KO only %s, end lag allowance %+.0f ms, landing guard vy > %.0f | "
         "advantage priority %s (<= %.0f ms)",
         travelOn_ ? "on" : "off", travelGapMs_, travelMin_, travelLen_, travelSafeGap_,
         simRobustOn_ ? "on" : "off", baitAirOn_ ? "on" : "off", sigKillOnly_ ? "on" : "off",
         endLagSlackMs_, landGuardVy_, advPreferOn_ ? "on" : "off", advPreferMaxMs_);
    finisherOn_ = cfg.boolOr("bot.finisher_moves", true);
    killPunishMaxMs_ = cfg.f64Or("bot.kill_max_hit_ms_punish", 380.0);
    finisherEdgePad_ = cfg.f64Or("bot.finisher_edge_pad", 60.0);
    gpPunishOn_ = cfg.boolOr("bot.groundpound_punish", true);
    noDodgeAttackOn_ = cfg.boolOr("bot.nododge_attack", false);
    noDodgeAirOn_ = cfg.boolOr("bot.nododge_attack_air", false);
    edgeOn_ = cfg.boolOr("bot.edge_guard", true);
    edgeUnarmed_ = cfg.boolOr("bot.edge_guard_unarmed", false);
    edgeOutMax_ = cfg.f64Or("bot.edge_guard_out_max", 400.0);
    edgeAboveMax_ = cfg.f64Or("bot.edge_guard_above_max", 600.0);
    edgeBelowMax_ = cfg.f64Or("bot.edge_guard_below_max", 350.0);
    edgeDepthMax_ = cfg.f64Or("bot.edge_guard_depth_max", 300.0);
    edgeMaxHitMs_ = cfg.f64Or("bot.edge_guard_max_hit_ms", 380.0);
    edgeBudgetMs_ = cfg.f64Or("bot.edge_guard_budget_ms", 450.0);
    edgeMaxOwnDamage_ = cfg.f64Or("bot.edge_guard_max_own_damage", 150.0);
    edgeStandMargin_ = cfg.f64Or("bot.edge_guard_stand_margin", 30.0);
    edgeAirLeaveOn_ = cfg.boolOr("bot.edge_guard_air_leave", true);
    edgeDriftMs_ = cfg.f64Or("bot.edge_guard_drift_ms", 150.0);
    edgeMoveBudgetOn_ = cfg.boolOr("bot.edge_guard_move_budget", true);
    spawnNoEndLag_ = cfg.boolOr("bot.endlag_skip_spawner", true);
    recOutsideOn_ = cfg.boolOr("bot.recover_outside_first", true);
    recDriftOn_ = cfg.boolOr("bot.recover_drift_first", true);
    recDriftAbove_ = cfg.f64Or("bot.recover_drift_above", 60.0);
    recDriftMaxMs_ = cfg.f64Or("bot.recover_drift_max_ms", 900.0);
    travelEdgeClear_ = cfg.f64Or("bot.travel_dash_edge_clear", 300.0);
    edgeAirStandMargin_ = cfg.f64Or("bot.edge_guard_air_stand_margin", 200.0);
    edgeSpentScale_ = cfg.f64Or("bot.edge_guard_spent_scale", 1.3);
    comboOffGuardOn_ = cfg.boolOr("bot.combo_offstage_guard", true);
    killOpenOn_ = cfg.boolOr("bot.kill_open", true);
    killOpenMaxMs_ = cfg.f64Or("bot.kill_open_max_hit_ms", 250.0);
    LOGI("  [bot] v8.42 KO on weak opening: %s (bait / dodge cooldown / dodge end; offstage stays in edge guard, hit <= %.0f ms,"
         " only moves that exceed the KO threshold)", killOpenOn_ ? "ON" : "off", killOpenMaxMs_);
    koDiagOn_ = cfg.boolOr("bot.kill_diag", true);
    transitOn_ = cfg.boolOr("bot.transit", true);
    transitLevel_ = cfg.f64Or("bot.transit_level_margin", 30.0);
    pickStuckMs_ = cfg.f64Or("bot.pickup_stuck_ms", 3500.0);
    pickBanMs_ = cfg.f64Or("bot.pickup_ban_ms", 9000.0);
    LOGI("  [bot] v8.46 transit to target (item on a separate floor): %s | item with no progress is banned for %.0f ms after %.0f ms",
         transitOn_ ? "ON" : "off", pickStuckMs_, pickBanMs_);
    killJumpBaitOn_ = cfg.boolOr("bot.kill_open_jump_in_bait", true);
    LOGI("  [bot] v8.45 KO priority hit cap: free %.0f ms, post-dodge punish %.0f ms, weak opening %.0f ms"
         " | KO with jump on bait %s | KO diagnostics %s",
         killMaxHitMs_, killPunishMaxMs_, killOpenMaxMs_, killJumpBaitOn_ ? "ON" : "off",
         koDiagOn_ ? "ON" : "off");
    LOGI("  [bot] v8.41 recovery: drift return %s (>= %.0f above the floor, landing <= %.0f ms means no jump/recovery)"
         " | dash edge margin %.0f",
         recDriftOn_ ? "ON" : "off", recDriftAbove_, recDriftMaxMs_, travelEdgeClear_);
    recOutsideClear_ = cfg.f64Or("bot.recover_outside_clear", 60.0);
    recWallOn_ = cfg.boolOr("bot.recover_wall_hold", true);
    recWallMaxGap_ = cfg.f64Or("bot.recover_wall_max_gap", 450.0);
    recWallBelow_ = cfg.f64Or("bot.recover_wall_below", 100.0);
    airEndGuardOn_ = cfg.boolOr("bot.air_attack_end_guard", true);
    LOGI("  [bot] v8.43 recovery: grab main floor wall %s (<= %.0f from the edge, <= %.0f below the wall) | air "
         "attack end position return check %s",
         recWallOn_ ? "ON" : "off", recWallMaxGap_, recWallBelow_, airEndGuardOn_ ? "ON" : "off");
    edgeMoveBudgetPadMs_ = cfg.f64Or("bot.edge_guard_move_budget_pad_ms", 50.0);
    recSimOn_ = cfg.boolOr("bot.recover_sim_dir", true);
    ledgeGuardOn_ = cfg.boolOr("bot.attack_ledge_guard", true);
    ledgePad_ = cfg.f64Or("bot.attack_ledge_pad", 40.0);
    edgeChaseJumpOn_ = cfg.boolOr("bot.edge_guard_chase_jump", true);
    LOGI("  [bot] edge guard v8.34: drift check +%.0f ms, attack check +%.0f ms, jump while chasing %s",
         edgeDriftMs_, edgeBudgetMs_, edgeChaseJumpOn_ ? "on" : "off");
    LOGI("  [bot] edge guard v8.33: leaving the edge while airborne (over the stage, with a jump left) %s",
         edgeAirLeaveOn_ ? "on" : "off");
    LOGI("  [bot] edge guard: %s (opponent at most %.0f outside the edge, %.0f above / %.0f below; own depth "
         "%.0f, return budget +%.0f ms, hit cap %.0f ms, own damage <= %.0f, unarmed %s)",
         edgeOn_ ? "on" : "off", edgeOutMax_, edgeAboveMax_, edgeBelowMax_, edgeDepthMax_, edgeBudgetMs_,
         edgeMaxHitMs_, edgeMaxOwnDamage_, edgeUnarmed_ ? "included" : "excluded");
    emptyOn_ = cfg.boolOr("bot.dodge_empty_measure", true);
    emptyMargin_ = cfg.f64Or("bot.dodge_empty_margin", 40.0);
    landOn_ = cfg.boolOr("bot.land_fast", true);
    landMinHeight_ = cfg.f64Or("bot.land_fast_min_height", 60.0);
    landOppAbove_ = cfg.f64Or("bot.land_fast_opp_above", 80.0);
    landClearDx_ = cfg.f64Or("bot.land_fast_clear_dx", 220.0);
    killFishOn_ = cfg.boolOr("bot.kill_fish", true);
    killFishNeedsDodge_ = cfg.boolOr("bot.kill_fish_needs_own_dodge", false);
    killFishMaxMs_ = cfg.f64Or("bot.kill_fish_max_hit_ms", 420.0);
    oppCdMinMs_ = cfg.f64Or("bot.opp_dodge_cd_min_ms", 1200.0);
    advOn_ = cfg.boolOr("bot.adv_learn", true);
    starterOn_ = cfg.boolOr("bot.combo_starter", true);
    starterSlackMs_ = cfg.f64Or("bot.combo_starter_slack_ms", 48.0);
    starterMinN_ = static_cast<int>(cfg.f64Or("bot.combo_starter_min_n", 2.0));
    quickOn_ = cfg.boolOr("bot.quick_repeat_lock", true);
    quickWinMs_ = cfg.f64Or("bot.quick_window_ms", 80.0);
    quickLockMs_ = cfg.f64Or("bot.quick_lock_ms", 250.0);
    quickMinFail_ = static_cast<int>(cfg.f64Or("bot.quick_lock_min_fail", 2.0));
    {
        const std::string af = cfg.str("bot.adv_file").value_or("advantage_learned.csv");
        std::string awhy;
        if (adv_.load(af, awhy)) {
            LOGI("  [bot] advantage book: %zu moves (%s)%s | combo starter priority %s (margin %.0f ms, at least %d samples)",
                 adv_.size(), af.c_str(), advOn_ ? "" : " | learning OFF", starterOn_ ? "on" : "OFF",
                 starterSlackMs_, starterMinN_);
        } else {
            LOGI("  [bot] advantage book %s: %s", af.c_str(), awhy.c_str());
        }
    }
    {
        // v8.48 move book. Thresholds are ASSUMPTION; selection source: separate match test over all online logs (sim848b).
        moveBookOn_ = cfg.boolOr("bot.move_book", true);
        moveBookLearn_ = cfg.boolOr("bot.move_book_learn", true);
        moveBookMinN_ = static_cast<int>(cfg.f64Or("bot.move_book_min_n", 3.0));
        moveBookPunW_ = cfg.f64Or("bot.move_book_pun_weight", 2.0);
        moveBookMinNet_ = cfg.f64Or("bot.move_book_min_net", 0.05);
        moveBookPriorK_ = cfg.f64Or("bot.move_book_prior_k", 2.0);
        moveBookPunMs_ = cfg.f64Or("bot.move_book_pun_ms", 700.0);
        moveBookPopHit_ = cfg.f64Or("bot.move_book_prior_hit", 0.47);
        moveBookPopWpun_ = cfg.f64Or("bot.move_book_prior_whiff_pun", 0.13);
        const std::string mf = cfg.str("bot.move_book_file").value_or("bot_move_book.csv");
        std::string mwhy;
        const bool ok = moveBook_.load(mf, mwhy);
        // Prior: share of all free tries in the book (if at least 200 tries), otherwise config.
        const MoveStat pop = moveBook_.total("free");
        const bool popOk = pop.n >= 200;
        if (popOk) {
            moveBookPopHit_ = static_cast<double>(pop.hit) / pop.n;
            moveBookPopWpun_ = static_cast<double>(pop.wpun) / pop.n;
        }
        LOGI("  [bot] v8.48 move book %s: %s | while a human opponent is free, filter by results against this opponent %s (same "
             "move + distance at least %d tries, dropped if hit - %.1f x whiff+punish < %.2f; prior K=%.0f: hit %%%.0f, "
             "whiff+punish %%%.0f %s), punish window %.0f ms, recording %s",
             mf.c_str(), ok ? (std::to_string(moveBook_.size()) + " rows").c_str() : mwhy.c_str(),
             moveBookOn_ ? "on" : "OFF", moveBookMinN_, moveBookPunW_, moveBookMinNet_, moveBookPriorK_,
             100.0 * moveBookPopHit_, 100.0 * moveBookPopWpun_,
             popOk ? ("from book, " + std::to_string(pop.n) + " tries").c_str() : "config", moveBookPunMs_,
             moveBookLearn_ ? "on" : "OFF");
    }
    // v8.49 legit humanization
    legitReactMaxMs_    = cfg.f64Or("bot.legit_react_max_ms", 0.0);
    legitDodgeMissRate_ = cfg.f64Or("bot.legit_dodge_miss_rate", 0.0);
    legitTapVaryMs_     = cfg.f64Or("bot.legit_tap_vary_ms", 0.0);
    // v8.55 auto attack (assist) settings. Thresholds are ASSUMPTION (not measured).
    assistFree_ = cfg.boolOr("bot.assist_free", true);
    assistMaxHitMs_ = cfg.f64Or("bot.assist_max_hit_ms", 0.0);
    assistGapMs_ = cfg.f64Or("bot.assist_gap_ms", 0.0);
    assistSigs_ = cfg.boolOr("bot.assist_sigs", true);
    assistSpecials_ = cfg.boolOr("bot.assist_specials", true);
    assistHeavyKoOnly_ = cfg.boolOr("bot.assist_heavy_ko_only", true);
    assistAirDown_ = cfg.boolOr("bot.assist_air_down", true);
    assistModelOn_ = cfg.boolOr("bot.assist_model", true);
    assistMinP_ = cfg.f64Or("bot.assist_min_p", 0.55);
    assistTurn_ = cfg.boolOr("bot.assist_turn", true);
    assistTurnHoldMs_ = cfg.f64Or("bot.assist_turn_hold_ms", 60.0);
    assistTurnCapMs_ = cfg.f64Or("bot.assist_turn_cap_ms", 350.0);
    {
        const std::string mp = cfg.str("bot.assist_model_file").value_or("bot_assist_model.csv");
        std::ifstream mf(mp);
        std::string ml;
        while (mf && std::getline(mf, ml)) {
            if (!ml.empty() && ml.back() == '\r') ml.pop_back();
            if (ml.empty() || ml[0] == '#') continue;
            const auto sc = ml.find(';');
            if (sc == std::string::npos) continue;
            assistW_[ml.substr(0, sc)] = std::atof(ml.c_str() + sc + 1);
        }
        LOGI("  [assist] v8.60 hit probability model: %s (%zu weights, %s), threshold %.2f", mp.c_str(), assistW_.size(),
             assistModelOn_ ? "ON" : "off", assistMinP_);
    }
    assistLiveOn_ = cfg.boolOr("bot.assist_live_model", true);
    assistLiveMinP_ = cfg.f64Or("bot.assist_live_min_p", 0.45);
    assistDodgeGate_ = cfg.boolOr("bot.assist_dodge_gate", true);
    assistDodgePrior_ = cfg.f64Or("bot.assist_dodge_prior", 0.55);
    assistDodgePriorN_ = std::max(0.5, cfg.f64Or("bot.assist_dodge_prior_n", 6.0));
    assistProbeMs_ = cfg.f64Or("bot.assist_dodge_probe_ms", 300.0);
    assistLiveFile_ = cfg.str("bot.assist_live_log_file").value_or("assist_live.csv");
    assistSession_ = static_cast<long long>(std::time(nullptr));
    {
        const std::string mp = cfg.str("bot.assist_live_model_file").value_or("bot_assist_live.csv");
        std::ifstream mf(mp);
        std::string ml;
        while (mf && std::getline(mf, ml)) {
            if (!ml.empty() && ml.back() == '\r') ml.pop_back();
            if (ml.empty() || ml[0] == '#') continue;
            const auto sc = ml.find(';');
            if (sc == std::string::npos) continue;
            assistLiveW_[ml.substr(0, sc)] = std::atof(ml.c_str() + sc + 1);
        }
        LOGI("  [assist] v8.63 live model: %s (%zu weights, %s), threshold %.2f | ready-dodge gate %s (prior %.2f x %.0f) "
             "| recording %s",
             mp.c_str(), assistLiveW_.size(), assistLiveReady() ? "ON" : "off", assistLiveMinP_,
             assistDodgeGate_ ? "ON" : "off", assistDodgePrior_, assistDodgePriorN_,
             assistLiveFile_.empty() ? "none" : assistLiveFile_.c_str());
    }
    // v8.59 cross prior: 2026-12-07 v8.58 match (Scythe), light + side + down held in the air: DAir 7, SAir 1.
    assistDiagN_[1][0][0] = 7;
    assistDiagN_[1][0][1] = 1;
    if (legitReactMaxMs_ > 0.0 || legitDodgeMissRate_ > 0.0 || legitTapVaryMs_ > 0.0) {
        LOGI("  [bot] v8.49 legit: reaction jitter max %.0f ms | dodge miss %%%.0f | key vary +/-%.0f ms",
             legitReactMaxMs_, legitDodgeMissRate_ * 100.0, legitTapVaryMs_);
    }
    wallOn_ = cfg.boolOr("bot.wall_jump", true);
    wallLook_ = cfg.f64Or("bot.wall_look", 90.0);
    wallQuickMs_ = cfg.f64Or("bot.wall_quick_ms", 120.0);
    wallBlindMs_ = cfg.f64Or("bot.wall_blind_ms", 450.0);
    wallJumpGapMs_ = cfg.f64Or("bot.wall_jump_gap_ms", 260.0);
    chaseGuardMs_ = cfg.f64Or("bot.chase_guard_ms", 230.0);
    LOGI("  [bot] chase window guard: no dash for %.0f ms after damaging the opponent (game window 192 ms)",
         chaseGuardMs_);
    dodgeLenMs_[0] = cfg.f64Or("bot.dodge_ms_ground", 288.0);
    dodgeLenMs_[1] = cfg.f64Or("bot.dodge_ms_air", 352.0);
    simShrink_ = cfg.f64Or("bot.sim_shrink", 10.0);
    simFreeAirMs_ = cfg.f64Or("bot.sim_free_air_ms", 300.0);
    if (cfg.boolOr("bot.sim", true)) {
        const std::string hf = cfg.str("bot.hitbox_file").value_or("bot_hitbox_frames.csv");
        std::string hwhy;
        if (hit_.load(hf, hwhy)) {
            simOn_ = true;
            LOGI("  [bot] frame-by-frame hitbox: %zu powers (%s; fixed-point projectile %zu, floor-banded %zu), simulation on "
                 "(margin %.0f, free air horizon %.0f ms)",
                 hit_.size(), hf.c_str(), hit_.projRoots(), hit_.bandRoots(), simShrink_, simFreeAirMs_);
        } else {
            LOGW("  [bot] %s: frame-by-frame simulation off, old single-box test", hwhy.c_str());
        }
    }
    if (simOn_ && cfg.boolOr("bot.entry_paths", true)) {
        jumpOn_ = true;
        const std::string ef = cfg.str("bot.entry_file").value_or("bot_entry_paths.csv");
        std::string ewhy;
        if (entries_.load(ef, ewhy) && entries_.get("dash_ground") != nullptr &&
            entries_.get("dash_jump_air") != nullptr) {
            entryOn_ = true;
        } else {
            LOGW("  [bot] %s: entry paths (dash table) missing, jump paths are still on", ewhy.c_str());
        }
        std::stringstream ss(cfg.str("bot.jump_late_ms").value_or("80,128,176,240,320"));
        std::string tok;
        while (std::getline(ss, tok, ',')) {
            try {
                const double v = std::stod(tok);
                if (v >= 48.0 && v <= 600.0) jumpLateMs_.push_back(v);
            } catch (...) {
            }
        }
        LOGI("  [bot] entry paths: dash/dash-jump table %s (%s), late jump options %zu",
             entryOn_ ? "loaded" : "MISSING", ef.c_str(), jumpLateMs_.size());
    }
    // v8.25 "rage" profile (user request: the bot is too passive, it should keep up the pressure). Source: v8.24 match, in 196 s
    // 31 attacks (9.5 / min); "no-dodge unreachable opening was not chased" 88, "no-dodge opponent dodge cooldown opening
    // blocked" 42, strike on a free opponent (bait) off, movement layer waits at the edge of the threat range.
    // This profile opens those gates; the cost is the measured low hit rates (bait 9/18; opponent on ground 7/11, in air 1/4).
    rageOn_ = cfg.boolOr("bot.rage", false);
    rageAir_ = cfg.boolOr("bot.rage_air", true);
    rageRange_ = cfg.f64Or("bot.rage_range", 90.0);
    rageGapMs_ = cfg.f64Or("bot.rage_attack_gap_ms", 350.0);
    rageWhiffGapMs_ = cfg.f64Or("bot.rage_whiff_gap_ms", 250.0);
    rageHitMaxMs_ = cfg.f64Or("bot.rage_hit_max_ms", 200.0);
    rageDashMin_ = cfg.f64Or("bot.rage_dash_min", 380.0);
    rageJumpGapMs_ = cfg.f64Or("bot.rage_jump_gap_ms", 600.0);
    if (rageOn_) {
        baitAttackOn_ = true;
        baitAirOn_ = rageAir_;
        baitGapMs_ = std::min(baitGapMs_, rageGapMs_);
        whiffGapMs_ = std::min(whiffGapMs_, rageWhiffGapMs_);
        baitMaxMs_ = std::max(baitMaxMs_, rageHitMaxMs_);
        noDodgeChaseCheck_ = false;
        noDodgeNeedsOwn_ = false;
        travelSafeGap_ = std::min(travelSafeGap_, 300.0);
        travelMin_ = std::min(travelMin_, 220.0);
    }
    LOGI("  [bot] v8.25: RAGE %s | target distance %.0f, gap between strikes on a free opponent %.0f ms (after whiff %.0f ms), hit "
         "cap %.0f ms, vs airborne opponent %s, dash approach > %.0f, no-dodge chase %s",
         rageOn_ ? "ON" : "off", rageRange_, baitGapMs_, whiffGapMs_, baitMaxMs_, baitAirOn_ ? "on" : "off",
         rageDashMin_, noDodgeChaseCheck_ ? "restricted" : "free");
    // v8.26 combo buffer.
    comboBufOn_ = cfg.boolOr("bot.combo_buffer", true);
    followOn_ = cfg.boolOr("bot.follow", true);
    followTailReadyMs_ = cfg.f64Or("bot.follow_tail_ready_ms", 220.0);
    followTailCdMs_ = cfg.f64Or("bot.follow_tail_cd_ms", 300.0);
    LOGI("  [bot] v8.28 follow-up window: %s (after stun end: +%.0f ms if the opponent's dodge is ready, "
         "+%.0f ms if it is on cooldown; old: -8 / +40)",
         followOn_ ? "on" : "OFF", followTailReadyMs_, followTailCdMs_);
    comboBufLeadMs_ = cfg.f64Or("bot.combo_buffer_lead_ms", 48.0);
    comboBufTailMs_ = cfg.f64Or("bot.combo_buffer_tail_ms", 0.0);
    scytheNeutralOn_ = cfg.boolOr("bot.scythe_neutral_input", true);
    ownPhaseLog_ = cfg.boolOr("bot.own_phase_log", true);
    if (const auto ps = cfg.str("bot.adv_prior")) {
        // "Weapon:power:ms,Weapon:power:ms"
        std::size_t i = 0;
        const std::string& s = *ps;
        while (i < s.size()) {
            std::size_t j = s.find(',', i);
            if (j == std::string::npos) j = s.size();
            const std::string item = s.substr(i, j - i);
            const std::size_t a = item.find(':'), b2 = item.rfind(':');
            if (a != std::string::npos && b2 != a) {
                std::string wn = item.substr(0, a);
                while (!wn.empty() && wn.front() == ' ') wn.erase(wn.begin());
                try {
                    const auto pw = static_cast<std::uint32_t>(std::stoul(item.substr(a + 1, b2 - a - 1)));
                    advPrior_[{wn, pw}] = std::stod(item.substr(b2 + 1));
                } catch (const std::exception&) {
                    LOGW("  [bot] could not parse bot.adv_prior item: '%s'", item.c_str());
                }
            }
            i = j + 1;
        }
    }
    LOGI("  [bot] v8.26: combo buffer %s (follow-up <= %.0f ms before our attack ends, stun allowance %+.0f ms) | Scythe neutral-direction "
         "input %s | advantage prior %zu moves",
         comboBufOn_ ? "on" : "OFF", comboBufLeadMs_, comboBufTailMs_, scytheNeutralOn_ ? "on" : "off",
         advPrior_.size());
}

bool Brain::isGadget(const std::string& weapon, const MoveTable& mt, std::uint32_t hero) const {
    if (weapon.empty() || weapon == "Unarmed") return false;
    for (const auto& g : gadgetNames_) {
        if (g == weapon) return true;
    }
    if (!gadgetAnyZero_ || weapon.rfind("CTFFlag", 0) == 0) return false;
    return mt.movesFor(weapon, mt.heroName(hero)).empty();
}

void Brain::reset() {
    state_ = State::Wait;
    commitUntil_ = -1.0e9;
    jumpsSinceGround_ = 0;
    own_ = OwnAtk{};
    oppInst_ = 0;
    oppPower_ = 0;
    oppPhasePower_ = 0;
    oppPhaseInst_ = 0;
    lastSdActive_ = false;
    punishTried_ = true;
    obsInst_ = 0;
    obsDodged_ = false;
    obsSdPrev_ = false;
}

const char* Brain::stateName() const {
    switch (state_) {
        case State::Wait: return "wait";
        case State::Recover: return "recover";
        case State::Stun: return "stunned";
        case State::Pickup: return "pickup";
        case State::Approach: return "approach";
        case State::Attack: return "attack";
        case State::EdgeGuard: return "edge guard";
        case State::Hold: return "hold";
        case State::Guard: return "guard";
        case State::Retreat: return "retreat";
        case State::Punish: return "punish";
        case State::Escape: return "escape";
    }
    return "?";
}

const char* Brain::openName(Open o) {
    switch (o) {
        case Open::None: return "none";
        case Open::Stun: return "stunned";
        case Open::EndLag: return "end lag";
        case Open::OppDodgeEnd: return "opp dodge end";
        case Open::NoDodge: return "opp dodge cooldown";
        case Open::OffStage: return "offstage";
        case Open::OwnDodge: return "own dodge punish";
        case Open::Bait: return "bait";
        case Open::Counter: return "counter";
        case Open::DodgeBait: return "CPU dodge bait";
        case Open::Chase: return "chase dodge follow";
        case Open::Follow: return "follow";
    }
    return "?";
}

void Brain::logKarne(const char* why) const {
    std::string j = "{\"reason\":\"";
    j += why;
    j += "\"";
    char b[160];
    auto kv = [&](const char* k, double v) {
        std::snprintf(b, sizeof(b), ",\"%s\":%.0f", k, v);
        j += b;
    };
    kv("attacks", attacks_);
    kv("hits", hits_);
    kv("not_accepted", unprocessed_);
    kv("combo_tries", comboTries_);
    kv("combo_hits", comboHits_);
    kv("ko_tries", killTries_);
    kv("ko_hits", killHits_);
    kv("sim_attack", simAttacks_);
    kv("sim_hit", simHits_);
    kv("follow_window", followWindows_);
    kv("edge_exit", edgeLeaves_);
    kv("edge_air_exit", edgeAirLeaves_);
    kv("edge_follow_jump", edgeChaseJumps_);
    kv("edge_attack_budget_block", edgeAtkBlocked_);
    kv("edge_falloff_attack_skipped", ledgeSkips_);
    kv("edge_move_budget_skipped", edgeMoveBudgetSkips_);
    kv("nesne_imzasi_bitis_gecikmesi_sayilmadi", spawnEndLagSkips_);
    kv("punish_sig_candidate", sigPunishPicks_);
    kv("toparlanma_disarida_yuksel", recOutsideHolds_);
    kv("yemde_ko", killBaitPicks_);
    kv("okuma_cikis_dodge", readExit_[0]);
    kv("read_exit_jump", readExit_[1]);
    kv("read_exit_attack", readExit_[2]);
    kv("read_exit_none", readExit_[3]);
    kv("read_short_follow", readTailUses_);
    kv("platformdan_in", drops_);
    kv("platforma_tirman", climbs_);
    kv("platforma_tirman_ustune_cikti", climbReached_);
    kv("platform_climb_air_jump", climbAirTotal_);
    kv("weapon_deny", denyRuns_);
    kv("weapon_deny_throw", denyThrows_);
    kv("weapon_deny_stayed", denyStayed_);
    kv("weapon_deny_no_time", denyNoTime_);
    kv("spam_attack", spamSeen_);
    kv("spam_yaklasma", spamApproaches_);
    kv("spam_yaklasma_guvensiz", spamApproachUnsafe_);
    kv("spam_range_edge", spamSpacings_);
    kv("dodge_follow_picked", dfolPicks_);
    kv("dodge_follow_applied", dfolUsed_);
    kv("recover_sim_dir_diff", recSimFlips_);
    kv("recover_sim_no_landing", recSimNone_);
    kv("edge_offstage", edgeChases_);
    kv("edge_offstage_ms", edgeOffMs_);
    kv("edge_attack", edgeAttacks_);
    kv("edge_budget_return", edgeAborts_);
    kv("air_ms", airMs_);
    kv("yer_ms", groundMs_);
    j += ",\"opening\":{";
    bool first = true;
    for (const auto& [o, c] : byOpen_) {
        std::snprintf(b, sizeof(b), "%s\"%s\":[%d,%d]", first ? "" : ",", openName(o), c.first, c.second);
        j += b;
        first = false;
    }
    j += "},\"edge_wait_ms\":{";
    first = true;
    for (const auto& [k, v] : edgeWaitMs_) {
        std::snprintf(b, sizeof(b), "%s\"%s\":%.0f", first ? "" : ",", k.c_str(), v);
        j += b;
        first = false;
    }
    j += "}}";
    LOGI("[report] %s", j.c_str());
}

void Brain::logSummary(const char* why) const {
    if (attacks_ == 0) return;
    std::string per;
    for (const auto& [o, c] : byOpen_) {
        char b[80];
        std::snprintf(b, sizeof(b), "%s%s %d/%d", per.empty() ? "" : ", ", openName(o), c.second, c.first);
        per += b;
    }
    LOGI("[bot] summary (%s): %d attacks, %d hits (%%%d), %d unprocessed | %s | no-dodge opponent dodge cooldown "
         "opening blocked %d, no-dodge unreachable opening not chased %d | CPU dodge bait %d, drew dodge %d | "
         "gadget %d grabs, %d throws (%d forced) | openings without attack at the hit cap %d | "
         "escape sim %d (direction %d, fast fall %d, jump %d, dash %d) | "
         "unarmed %.1f s (%d times, longest %.1f s), weapon pickup %d presses / %d got, opponent in the way %d, unarmed weak "
         "opening skipped %d | dodge-end escape %d | "
         "dash attack %d/%d hits, dash move %d, chase dodge %d (guard window %d, dash turned into dodge "
         "%d), KO strike %d/%d hits (slow KO without priority %d) | "
         "combo follow-up %d/%d hits (learned position %d), opponent combo seen %d, book %zu entries | "
         "movement: entered range %d, back dash %d, dash-jump %d | "
         "simulation %d/%d hits (next active frame %d/%d)",
         why, attacks_, hits_, attacks_ > 0 ? (100 * hits_) / attacks_ : 0, unprocessed_, per.c_str(), noDodgeVetoes_,
         chaseSkips_, baitTries_,
         baitCaught_, gadgetSeen_, gadgetThrows_, gadgetForced_, capSkips_, escSims_, escPicks_[0], escPicks_[1],
         escPicks_[2], escPicks_[3], unarmedTotalMs_ / 1000.0, unarmedStints_, unarmedLongestMs_ / 1000.0,
         pickPresses_, pickGot_, pickBlocked_, unarmedWeakSkips_, endEscHolds_,
         dashHits_, dashAttacks_, dashMoves_, chaseTries_, chaseGuardWindows_, strayChase_, killHits_, killTries_,
         killSlow_,
         comboHits_,
         comboTries_, comboLearned_, cpuCombos_, book_.size(), baitIns_, backDashes_, dashJumps_, simHits_,
         simAttacks_, simLateHits_, simLateAttacks_);
    {
        std::string ew;
        for (const auto& [k, v] : edgeWaitMs_) {
            char b[96];
            std::snprintf(b, sizeof(b), "%s%s %.1f s", ew.empty() ? "" : ", ", k.c_str(), v / 1000.0);
            ew += b;
        }
        LOGI("[bot] summary v8.33 (%s): reasons for waiting at the edge: %s | edge exit from the air %d | v8.34 jump while chasing "
             "%d, attack budget block %d, ground attack that would knock us off the edge skipped %d",
             why, ew.empty() ? "none" : ew.c_str(), edgeAirLeaves_, edgeChaseJumps_, edgeAtkBlocked_, ledgeSkips_);
    }
    LOGI("[bot] summary v8.28 (%s): follow-up window %d (after a hit), follow-up attack %d/%d hits", why,
         followWindows_, byOpen_.count(Open::Follow) ? byOpen_.at(Open::Follow).second : 0,
         byOpen_.count(Open::Follow) ? byOpen_.at(Open::Follow).first : 0);
    LOGI("[bot] summary v8.26 (%s): combo buffer %d follow-ups pressed (repeat press %d, no suitable follow-up %d) | Scythe neutral-direction "
         "input %d attacks | combo chain %d (longest x%d)",
         why, comboBufs_, comboBufRetaps_, comboBufNoMove_, scytheNeutral_, chains_, chainMax_);
    LOGI("[bot] summary v8.25 (%s): rage %s | pressure approach %d times, jump over opponent %d", why,
         rageOn_ ? "ON" : "off", ragePushes_, rageJumps_);
    LOGI("[bot] summary v8.24 (%s): chain jump %d (in-place air dodge %d) | evade-first dash %d", why, chainJumps_,
         chainSpots_, evadeDashes_);
    LOGI("[bot] summary v8.23 (%s): evade first (dodge held back) %d attacks | directional dodge landing guard %d", why, evades_,
         dirLandGuards_);
    LOGI("[bot] summary v8.39 (%s): KO on bait %d | opponent exit from stun: dodge %d, jump %d, attack %d, nothing %d -> "
         "short follow-up window %d times",
         why, killBaitPicks_, readExit_[0], readExit_[1], readExit_[2], readExit_[3], readTailUses_);
    LOGI("[bot] summary v8.38 (%s): platform climb %d (reached top %d, air jumps %d)", why, climbs_, climbReached_,
         climbAirTotal_);
    LOGI("[bot] summary v8.38 (%s): platform drop %d | weapon denial %d times, %d throws (stayed on stage %d), not enough time %d",
         why, drops_, denyRuns_, denyThrows_, denyStayed_, denyNoTime_);
    LOGI("[bot] summary v8.37 (%s): spam read %d attacks (most frequent %u x%d) | approach to whiff phase %d (path unsafe %d) | "
         "most frequent move range edge %d",
         why, spamSeen_, spamRoot_, spamRootN_, spamApproaches_, spamApproachUnsafe_, spamSpacings_);
    LOGI("[bot] summary v8.37 (%s): post-dodge follow-up %d chosen / %d applied (turned into punish %d) | direction sim %d times, "
         "avg %.0f us, max %.0f us",
         why, dfolPicks_, dfolUsed_, dfolPunished_, dirEvalN_, dirEvalN_ > 0 ? dirEvalUsSum_ / dirEvalN_ : 0.0,
         dirEvalUsMax_);
    LOGI("[bot] summary v8.22 (%s): directional air dodge %d presses / %d seen (v8.36 down / diagonal down %d) | bait strike %s",
         why, dirDodges_, dirDodgeSeen_, dirDownDodges_, baitAttackOn_ ? "on" : "off");
    LOGI("[bot] summary v8.21 (%s): fast movement dash %d | hold (instead of dodge) %d times / %d ticks | robust sim rejection %d, "
         "bait vs airborne opponent skipped %d, landing guard %d | combo chain %d (longest x%d)",
         why, travelDashes_, brakes_, brakeTicks_, robustRejAll_, baitAirSkips_, landGuards_, chains_, chainMax_);
    LOGI("[bot] summary v8.20 (%s): finishing: Recovery / GroundPound KO attempt %d, slow KO priority in post-dodge punish "
         "%d | KO strikes total %d/%d hits",
         why, finisherTries_, killPunishSlow_, killHits_, killTries_);
    LOGI("[bot] summary v8.30 (%s): GroundPound punish without KO %d picks (%s)", why, gpPunishPicks_,
         gpPunishOn_ ? "on" : "off");
    LOGI("[bot] summary v8.19 (%s): opponent dodge cooldown opening: normal attack %s, skipped %d times, turned into bait %d times",
         why, noDodgeAttackOn_ ? (noDodgeAirOn_ ? "on (in air too)" : "on (while opponent is on the ground)") : "off", noDodgeOff_, noDodgeToBait_);
    LOGI("[bot] summary v8.40 (%s): normal attack window against an opponent whose dodge is on cooldown %d times", why, noDodgeAtk_);
    LOGI("[bot] summary v8.41 (%s): drift return %d times (jump/recovery saved) | dash near edge skipped %d", why,
         recDriftHolds_, travelEdgeSkips_);
    {
        std::vector<std::pair<int, std::string>> top;
        for (const auto& [k, v] : moveBookBlockBy_) top.emplace_back(v.first, k);
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string ts;
        for (std::size_t i = 0; i < top.size() && i < 5; ++i) {
            ts += (i ? ", " : "") + top[i].second + " x" + std::to_string(top[i].first);
        }
        if (legitReactMaxMs_ > 0.0 || legitDodgeMissRate_ > 0.0 || legitTapVaryMs_ > 0.0) {
            LOGI("[bot] summary v8.49 legit: %d dodges skipped", legitDodgeMiss_);
        }
        if (travelJumpOn_) {
            LOGI("[bot] summary v8.50 (%s): travel dash %d, dash jump %d (no landing floor: %d skipped) | fast fall %d times",
                 why, travelDashes_, travelDashJumps_, travelJumpSkips_, landFasts_);
        }
        if (idleMoveOn_) LOGI("[bot] summary v8.51 (%s): dash dance while waiting %d direction changes", why, idleMoves_);
        if (djffOn_) LOGI("[bot] summary v8.52 (%s): DJFF (dash jump -> immediate down) %d times", why, djffs_);
        if (stallFixOn_) LOGI("[bot] summary v8.53 (%s): overlap intervention %d times", why, stallFixes_);
        LOGI("[bot] summary v8.48 (%s): move book %s | %d entries (%d whiff+punish) | attacks with a filtered move present %d, "
             "no attack because of filtering %d | most filtered: %s",
             why, moveBookOn_ ? "on" : "OFF", moveBookAdds_, moveBookWpun_, moveBookBlockAtk_, moveBookBlockNoAtk_,
             ts.empty() ? "-" : ts.c_str());
    }
    LOGI("[bot] summary v8.41 (%s): follow-ups in the guide %d/%d hits (guide 'true' ones %d/%d)", why, guideHits_,
         guideTries_, guideTrueHits_, guideTrueTries_);
    LOGI("[bot] summary v8.42 (%s): offstage combo follow-up blocked %d (no return) | recovery wait for dodge end %d"
         " | KO on weak opening %d picks | horn light %d/%d, heavy %d/%d",
         why, comboOffBlocked_, recDodgeWaits_, killOpen_, hornOk_[0], hornTries_[0], hornOk_[1], hornTries_[1]);
    LOGI("[bot] summary v8.43 (%s): wall grab %d | air attack without a return filtered %d", why, recWallHolds_,
         airEndSkips_);
    LOGI("[bot] summary v8.45 (%s): %d picks while the opponent was in KO range, %d of them without KO (reason in the pick line: 'KO rejected')",
         why, koPicksInRange_, koMissPicks_);
    LOGI("[bot] summary v8.46 (%s): transit to target %d times (jump from ground %d, jump in air %d, unreachable %d) | item with no progress "
         "ban %d",
         why, transits_, transitGround_, transitJumps_, transitNoReach_, pickBans_);
    LOGI("[bot] summary v8.18 (%s): edge guard: edge exit %d (by jumping %d), offstage %d times / %.1f s, attack "
         "offstage %d, return after budget ran out %d",
         why, edgeLeaves_, edgeJumpOffs_, edgeChases_, edgeOffMs_ / 1000.0, edgeAttacks_, edgeAborts_);
    LOGI("[bot] summary v8.17 (%s): dodge measurement (pressed during an opponent attack): needed %d, EMPTY %d (avg. closest "
         "hitbox %.0f units), could not measure %d | empty = hitbox never got closer to the body than %.0f units",
         why, dodgeNeeded_, dodgeEmpty_, dodgeEmpty_ > 0 ? emptyGapSum_ / dodgeEmpty_ : 0.0, dodgeUnmeasured_,
         emptyMargin_);
    {
        const double tot = airMs_ + groundMs_;
        LOGI("[bot] summary v8.16 (%s): in air %.1f s / on ground %.1f s (%%%.0f in air) | fast landing %d times (%.1f s) | KO hunt "
             "%d tries | position stale %d",
             why, airMs_ / 1000.0, groundMs_ / 1000.0, tot > 0.0 ? 100.0 * airMs_ / tot : 0.0, landFasts_,
             landFastMs_ / 1000.0, killFish_, wallStale_);
    }
    LOGI("[bot] summary v8.15 (%s): wall %d stuck / %d jumps | combo starter %d picks / %d hits, advantage samples "
         "%d (book %zu moves), fast repeat lock %d | opponent dodge %d seen, cooldown %d measurements (%.0f..%.0f ms)",
         why, wallEpisodes_, wallJumps_, starterPicks_, starterHits_, advSamples_, adv_.size(), quickLockSkips_,
         oppDodges_, oppCdN_, oppCdN_ > 0 ? oppCdMin_ : 0.0, oppCdMax_);
    std::string ent;
    for (int i = 0; i < static_cast<int>(Entry::Count); ++i) {
        if (entryTries_[i] == 0) continue;
        char e[64];
        std::snprintf(e, sizeof(e), "%s%s %d/%d", ent.empty() ? "" : ", ", entryName(static_cast<Entry>(i)),
                      entryHits_[i], entryTries_[i]);
        ent += e;
    }
    if (!ent.empty()) LOGI("[bot] entry paths (hits/tries): %s", ent.c_str());
}

void Brain::say(double now, const std::string& why, const Body& me, const Body& opp) {
    visWhy_ = why;
    const bool always = state_ == State::Attack || state_ == State::Punish;
    if (state_ == loggedState_ && now - lastLogMs_ < 1000.0 && !always) return;
    loggedState_ = state_;
    lastLogMs_ = now;
    LOGI("  [bot] %-11s %s | me (%.0f,%.0f) v(%.0f,%.0f) %s jump=%d rec=%d weapon=%s | opp dx=%.0f dy=%.0f "
         "%s%s%s%s attack=%u damage=%.0f",
         stateName(), why.c_str(), me.x, me.y, me.vx, me.vy, me.grounded ? "ground" : "air", me.airJumpsUsed,
         me.recoveryUsed, me.weapon.c_str(), opp.x - me.x, opp.y - me.y, opp.grounded ? "ground" : "air",
         opp.hitstun ? " STUNNED" : "", opp.dodging ? " DODGE" : "", opp.dodgeCd ? " dodge-cd" : "", opp.attack,
         opp.damage);
}

double Brain::killNeed(const Move& m, const Body& opp, const MoveTable& mt, int face) const {
    // Knockback along the facing direction: linear between the mid / edge thresholds by distance to the stage edge on that side.
    const KillTh* k = mt.kill(m.power);
    if (k == nullptr || !killOn_) return -1.0;
    const double half = (stageR_ - stageL_) / 2.0;
    if (!(half > 50.0 && half < 1.0e6)) return k->mid;
    const double edgeDist = face > 0 ? stageR_ - opp.x : opp.x - stageL_;
    const double f = std::clamp(edgeDist / half, 0.0, 1.0);
    return k->edge + (k->mid - k->edge) * f;
}

void Brain::saveCombos(double now, bool force) {
    if (force) moveBookResolve(now, true);  // v8.48: move records pending at exit
    if (!book_.dirty() && !adv_.dirty() && !moveBook_.dirty()) return;
    if (!force && now - lastComboSaveMs_ < 5000.0) return;
    lastComboSaveMs_ = now;
    std::string why;
    if (book_.dirty() && !book_.save(why)) LOGW("  [bot] could not save combo book: %s", why.c_str());
    if (adv_.dirty() && !adv_.save(why)) LOGW("  [bot] could not save advantage book: %s", why.c_str());
    if (moveBook_.dirty() && !moveBook_.save(why)) LOGW("  [bot] could not save move book: %s", why.c_str());
}

bool Brain::learnedFits(const Move& m, const Body& me, const Body& opp, int face) const {
    // The geometry model did not hold but this follow-up has hit at this position many times (or the CPU did it to us): try it.
    const ComboStat* st = book_.find(me.weapon, lastOwnHitPower_, m.power);
    if (st == nullptr) return false;
    const double fx0 = (opp.x - me.x) * face, ry0 = opp.y - me.y;
    auto nearPos = [&](double fx, double ry) {
        return std::fabs(fx0 - fx) <= comboPosTol_ && std::fabs(ry0 - ry) <= comboPosTol_;
    };
    if (st->hits >= 3 && st->hits >= 0.6 * st->tries && nearPos(st->fxSum / st->hits, st->rySum / st->hits)) return true;
    if (st->cpuSeen >= 3 && (st->tries < 3 || st->hits >= 0.5 * st->tries) &&
        nearPos(st->cpuFxSum / st->cpuSeen, st->cpuRySum / st->cpuSeen)) {
        return true;
    }
    return false;
}

double Brain::stunLeftMs(const Body& o) {
    if (o.gameNow == 0 || o.stunEnd == 0) return (o.hitstun || o.state == 6) ? 300.0 : 0.0;
    const double r = clockDiff(o.stunEnd, o.gameNow);
    return (r > -60.0 && r < 3000.0) ? r : 0.0;
}

PState Brain::toPState(const Body& b) const {
    PState s;
    s.x = b.x;
    s.y = b.y;
    if (b.velKnown) {
        s.vx = b.vx;
        s.vy = b.vy;
    }
    if (b.impKnown) {
        s.impVx = b.impVx;
        s.impVy = b.impVy;
    }
    s.grounded = b.grounded;
    s.hitstun = b.hitstun;
    s.stunLeftMs = std::max(0.0, stunLeftMs(b));
    if (b.dodgeKnown && b.dodging && b.gameNow != 0 && b.dodgeStart != 0) {
        const double el = b.dodgeEl >= 0.0 ? b.dodgeEl : clockDiff(b.gameNow, b.dodgeStart);
        const double len = b.dodgeLen != 0 ? static_cast<double>(b.dodgeLen) : dodgeLenMs_[b.grounded ? 0 : 1];
        s.dodgeLeftMs = std::clamp(len - el, 0.0, 500.0);
    } else if (b.dodgeKnown && b.dodging && b.dodgeEl >= 0.0 && b.dodgeLen != 0) {
        s.dodgeLeftMs = std::clamp(static_cast<double>(b.dodgeLen) - b.dodgeEl, 0.0, 500.0);
    }
    int sp = -1, wt = -1;
    if (b.heroId != 0 && legendStats(b.heroId, sp, wt)) {
        s.speedStat = sp;
        s.weightStat = wt;
    }
    return s;
}

void Brain::buildPaths(double now, const Body& me, const Body& opp) {
    if (now == pathNow_ || world_ == nullptr) return;
    pathNow_ = now;
    const PState os = toPState(opp);
    oppPathTrust_ = os.hitstun || os.stunLeftMs > 0.0 || os.dodgeLeftMs > 0.0;
    predictPath(os, *world_, 64, oppPath_);
    PState ms = toPState(me);
    if (assistHold_) {
        // v8.59 assist: our own body moves with the user's input; the held direction is assumed to stay held.
        ms.holdX = assistHx_;
        ms.fastFall = !me.grounded && assistHy_ < 0;
    }
    predictPath(ms, *world_, 64, mePath_);
}

void Brain::pathAt(const std::vector<PathPt>& path, const Body& b, double tMs, double& x, double& y, double& vx,
                   double& vy) {
    // path[i] = tick (i+1) (tMs = 16(i+1)); linear in between (ms). If the path ended, the last point.
    double px = b.x, py = b.y, pvx = b.velKnown ? b.vx : 0.0, pvy = b.velKnown ? b.vy : 0.0, pt = 0.0;
    for (const PathPt& p : path) {
        if (p.tMs >= tMs) {
            const double k = p.tMs > pt ? (tMs - pt) / (p.tMs - pt) : 1.0;
            x = px + (p.x - px) * k;
            y = py + (p.y - py) * k;
            vx = p.vx;
            vy = p.vy;
            return;
        }
        px = p.x;
        py = p.y;
        pvx = p.vx;
        pvy = p.vy;
        pt = p.tMs;
    }
    x = px;
    y = py;
    vx = pvx;
    vy = pvy;
}

void Brain::oppAt(double tMs, const Body& opp, double& x, double& y) const {
    double vx = 0.0, vy = 0.0;
    if (oppPathTrust_) {
        pathAt(oppPath_, opp, tMs, x, y, vx, vy);
    } else if (!opp.grounded) {
        pathAt(oppPath_, opp, std::min(tMs, simFreeAirMs_), x, y, vx, vy);
    } else {
        // Free on the ground: constant velocity, capped by max_predict_ms (fizik_tahmin.md: better than physics at the median; the error comes from input).
        const double tp = std::min(tMs, maxPredictMs_) / 1000.0;
        x = opp.x + (opp.velKnown ? opp.vx * tp : 0.0);
        y = opp.y;
    }
}

// v8.21 robust sim: second model for when the opponent path is unreliable (stunned / not a dodge). In air: constant velocity (no gravity;
// an opponent inside an attack can fall slower than ballistic, v8.16 match 46.2 s: 14 units in 61 ms). On ground: stays in place.
void Brain::oppAtAlt(double tMs, const Body& opp, double& x, double& y) const {
    if (!opp.grounded) {
        const double tp = std::min(tMs, simFreeAirMs_) / 1000.0;
        x = opp.x + (opp.velKnown ? opp.vx * tp : 0.0);
        y = opp.y + (opp.velKnown ? opp.vy * tp : 0.0);
    } else {
        x = opp.x;
        y = opp.y;
    }
}

const char* Brain::entryName(Entry e) {
    switch (e) {
        case Entry::Direct: return "direct";
        case Entry::Dash: return "dash";
        case Entry::Jump: return "jump";
        case Entry::JumpLate: return "jump-late";
        case Entry::AirJump: return "air jump";
        case Entry::DashJump: return "dash-jump";
        case Entry::FastFall: return "fast fall";
        case Entry::Count: break;
    }
    return "?";
}

Brain::Approach Brain::directApproach(double tA, const Body& me) const {
    Approach ap;
    ap.tA = tA;
    ap.x = me.x;
    ap.y = me.y;
    ap.air = !me.grounded;
    if (ap.air) {
        pathAt(mePath_, me, tA, ap.x, ap.y, ap.vx, ap.vy);
        ap.h = floorDepth(world_, ap.x, ap.y);
        // An air attack ends on landing: the first ground tick of our ballistic path after the attack start.
        for (const PathPt& p : mePath_) {
            if (p.grounded && p.tMs > tA) {
                ap.landMs = p.tMs;
                break;
            }
        }
    }
    return ap;
}

double Brain::simHitFrom(const std::vector<HitFrame>& fr, const Approach& ap, const Body& opp, int face, bool run,
                         double tMin, double tMax, double& rx, double& ry, bool& late) const {
    late = false;
    bool first = true;
    int lastTick = -1;
    for (const HitFrame& f : fr) {
        const double t = ap.tA + f.tMs;
        if (t > tMax) break;
        // Floor-variant air projectile: only the rows of the band that matches the floor depth at attack start; landing
        // is modeled in the table. For the others an air attack ends on landing.
        if (f.band && (!ap.air || ap.h < f.hMin || ap.h >= f.hMax)) continue;
        if (ap.air && !f.band && t >= ap.landMs) break;
        const bool newTick = f.tMs != lastTick;
        if (newTick && lastTick >= 0) first = false;
        lastTick = f.tMs;
        if (t < tMin) continue;
        // Reference foot (the attacker's foot at that tick in a body row, the target point pinned at tCapMs in a projectile row).
        // Ground: table drift (standing / running) + dash drift if any (at time tCapMs). Air: position at attack
        // start + the table's knockback + gravity drift (starting from vy=0) + the contribution of the initial velocity up to tCapMs
        // (linear superposition).
        double fx = 0.0, fy = 0.0;
        if (ap.air) {
            const double dt = f.tCapMs / 1000.0;
            fx = ap.x + face * f.ox + ap.vx * dt;
            // Floor-bound reference: the table assumes the floor at the middle of the band (h_temsil); the real floor is ap.y + ap.h.
            fy = f.floorRef ? ap.y + ap.h + (f.oy - 0.5 * (f.hMin + f.hMax)) : ap.y + f.oy + ap.vy * dt;
            // v8.30: loop that lasts until GroundPound lands (table oy 64 ticks); ends if the body has reached the floor.
            if (ap.clipFloor && !f.floorRef && ap.h < 1.0e4 && fy - ap.y > ap.h + 5.0) break;
        } else {
            double bx = ap.x;
            if (ap.slide != nullptr && !ap.slide->empty()) {
                double sx = 0, sy = 0, svx = 0, svy = 0;
                Body b0;
                b0.x = ap.x;
                b0.y = ap.y;
                pathAt(*ap.slide, b0, ap.tA + f.tCapMs, sx, sy, svx, svy);
                bx = sx;
            }
            fx = bx + face * (run ? f.oxRun : f.ox);
            fy = ap.y + f.oy;
        }
        double ox = 0.0, oy = 0.0;
        oppAt(t, opp, ox, oy);
        if (capsuleHit(hitCapsule(f, fx, fy, face), hurtCapsule(ox, oy), simShrink_)) {
            if (simRobust_ && !oppPathTrust_) {
                double ax = 0.0, ay = 0.0;
                oppAtAlt(t, opp, ax, ay);
                if (!capsuleHit(hitCapsule(f, fx, fy, face), hurtCapsule(ax, ay), simShrink_)) {
                    robustSeen_ = true;
                    continue;
                }
            }
            rx = ox - fx;
            ry = oy - fy;
            late = !first;
            return t;
        }
    }
    return -1.0;
}

bool Brain::dashAllowed(double now, const Body& me, const SelfDodge& sd, double gapMs) const {
    if (!dashOn_ || !me.grounded || !me.velKnown) return false;
    if (sd.ownAttack || sd.active || me.attackInst != 0 || me.hitstun || (me.state != 0 && me.state != 5)) return false;
    if (now - lastDashMs_ < (gapMs >= 0.0 ? gapMs : dashGapMs_)) return false;
    // Chase window: after our hit, direction + Dodge becomes a real (Fast) dodge and burns the dodge charge.
    if (now - ownDamageMs_ < chaseGuardMs_) return false;
    // After our own dodge: dodge duration + 240 ms with no dash (dash.md 2.3, ToDashDelay 15 frames).
    if (now - myDodgeStartMs_ < dodgeLenMs_[myDodgeAir_ ? 1 : 0] + 260.0) return false;
    return true;
}

double Brain::humanJitterMs() {
    // v8.49: uniform sample -> simple CLT approx (4 samples, mean -> normal-like)
    if (legitReactMaxMs_ <= 0.0) return 0.0;
    // mean of the sum of 4 samples: N(500, sigma~144/4^0.5) -> [0, maxMs]
    const double u = (rnd(0, 999) + rnd(0, 999) + rnd(0, 999) + rnd(0, 999)) / 4.0;
    return (u / 999.0) * legitReactMaxMs_;
}

double Brain::humanTapMs() {
    if (legitTapVaryMs_ <= 0.0) return tapMs_;
    const double delta = rnd(0, static_cast<int>(legitTapVaryMs_ * 2)) - legitTapVaryMs_;
    return std::max(16.0, tapMs_ + delta);
}

int Brain::rnd(int lo, int hi) {
    rng_ = rng_ * 1664525u + 1013904223u;
    if (hi <= lo) return lo;
    return lo + static_cast<int>((rng_ >> 8) % static_cast<std::uint32_t>(hi - lo + 1));
}

double Brain::oppThreat(const Body& me, const Body& opp, const MoveTable& mt) const {
    // If the opponent is running toward us (>= 500 units/s), use the running end, otherwise the standing end (effective reach).
    const int toMe = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1;
    const bool running = opp.velKnown && opp.vx * toMe >= 500.0;
    double r = 0.0;
    if (!opp.weapon.empty()) {
        for (const Move* m : mt.movesFor(opp.weapon, mt.heroName(opp.heroId))) {
            if (m->air() || m->heavy() || m->kind == "Recovery" || m->kind == "GroundPound") continue;
            const EffReach* er = mt.reach(m->power);
            r = std::max(r, er != nullptr ? (running ? er->xRun : er->xStill) : m->reach);
        }
    }
    if (r <= 0.0) r = 300.0;  // no table: around the running end of an unarmed side light
    return r + moveBodyHalf_;
}

void Brain::dashJump(double now, int dir, Pad& pad) {
    dash(now, dir, pad);
    // Dash impulse at T+16; first jump tick T+32 (dash.md 3), window r5B+160. Jump at T+60, direction held.
    const double jumpAt = now + dirLeadMs_ + 60.0;
    pad.tap(Act::Jump, jumpAt, tapMs_);
    commit2Dx_ = dir;
    commit2Dy_ = 0;
    commit2Until_ = jumpAt + tapMs_ + 25.0;
    lastJumpMs_ = now;
    ++dashJumps_;
}

void Brain::dash(double now, int dir, Pad& pad) {
    // The direction must be held on the tick when the Dodge press is processed (girdi.md): keep it ~1 tick after the Dodge too.
    pad.setDir(dir, 0);
    // v8.49 legit: dodge miss + jitter
    if (legitDodgeMissRate_ > 0.0 && rnd(0, 999) < static_cast<int>(legitDodgeMissRate_ * 1000)) {
        ++legitDodgeMiss_;
    } else {
        pad.tap(Act::Dodge, now + dirLeadMs_ + humanJitterMs(), humanTapMs());
    }
    commitDx_ = dir;
    commitDy_ = 0;
    commitUntil_ = now + dirLeadMs_ + 28.0;
    lastDashMs_ = now;
}

bool Brain::fitsDash(const Move& m, const EffReach& er, double tHitMs, const Body& me, const Body& opp, int dir,
                     double& rx, double& ry) const {
    const double tp = std::min(tHitMs, maxPredictMs_) / 1000.0;
    const double ox = opp.x + (opp.velKnown ? opp.vx * tp : 0.0);
    const double oy = opp.y + (opp.velKnown && !opp.grounded ? opp.vy * tp : 0.0);
    rx = ox - me.x;
    ry = oy - me.y;
    // Until the attack starts the dash advances ~2 ticks (78, 75.8 x 0.384 ~ 59 units); er.dashFirst is relative to the attack start.
    const double pre = 59.0;
    const double fx = rx * dir;
    const double x1 = pre + er.dashFirst;
    const double x0 = x1 - (m.reach - (m.hasXmin ? m.xmin : 0.0));
    const double endX = me.x + dir * (pre + er.dashFirst);
    if (endX < stageL_ + 30.0 || endX > stageR_ - 30.0) return false;  // so the dash + lunge does not throw us off the stage
    if (fx + hurtHalfW_ - marginX_ < x0 || fx - hurtHalfW_ + marginX_ > x1) return false;
    const double hy0 = m.ymin + hitboxDy_, hy1 = m.ymax + hitboxDy_;
    if (hy1 < ry - hurtH_ + marginY_ || hy0 > ry - marginY_) return false;
    return true;
}

bool Brain::fits(const Move& m, const EffReach* er, double tHitMs, const Body& me, const Body& opp, bool meAir,
                 int& face, double& rx, double& ry) const {
    // Constant velocity assumption (Chosen's own prediction works this way too); a long prediction is unreliable.
    const double tp = std::min(tHitMs, maxPredictMs_) / 1000.0;
    const double ox = opp.x + (opp.velKnown ? opp.vx * tp : 0.0);
    const double oy = opp.y + (opp.velKnown && !opp.grounded ? opp.vy * tp : 0.0);
    const double mx = me.x + (meAir && me.velKnown ? me.vx * tp : 0.0);
    const double my = me.y + (meAir && me.velKnown ? me.vy * tp : 0.0);
    rx = ox - mx;
    ry = oy - my;
    if (m.side()) {
        face = sgn(rx) != 0 ? sgn(rx) : me.facing;
    } else {
        // Neutral / down moves are pressed without a direction key: whatever the body facing is.
        if (!me.facingKnown) return false;
        face = me.facing;
    }
    const double fx = rx * face;
    // Lunge (effective reach): the move's own knockback carries the body forward until the first damage frame, and the hitbox slides too.
    // Ground move while running (forward >= 500 units/s, side move with forward held): the running value; for an air move
    // the standing value (thrust only), since our own velocity is already in the prediction (mx). No lunge if we are going backward.
    double disp = 0.0;
    if (er != nullptr) {
        const double fwdV = (me.velKnown ? me.vx : 0.0) * face;
        if (fwdV > -300.0) {
            const bool runFwd = !meAir && fwdV >= 500.0 && m.side();
            disp = std::clamp((runFwd ? er->xRun : er->xStill) - m.reach, 0.0, 700.0);
        }
    }
    const double x0 = (m.hasXmin ? m.xmin : 0.0) + disp;
    const double x1 = m.reach + disp;
    // Horizontal: the opponent body [fx - hw, fx + hw] and the hitbox [x0, x1] must overlap by at least marginX.
    if (fx + hurtHalfW_ - marginX_ < x0 || fx - hurtHalfW_ + marginX_ > x1) return false;
    // Vertical: hitbox [ymin, ymax] + hitboxDy (relative to the foot), opponent body [ry - hurtH, ry].
    const double hy0 = m.ymin + hitboxDy_, hy1 = m.ymax + hitboxDy_;
    if (hy1 < ry - hurtH_ + marginY_ || hy0 > ry - marginY_) return false;
    return true;
}

Brain::OppAtk Brain::oppAttack(double now, const Body& opp, const MoveTable& mt) const {
    OppAtk a;
    if (opp.attackInst == 0 || opp.attackInst != oppPhaseInst_) return a;
    const PowerInfo* p = mt.power(oppPhasePower_);
    if (p == nullptr) return a;
    a.known = true;
    const double el = now - oppPhaseStartMs_;
    const double totalMs = p->total * 16.0;
    if (p->charge) {
        // Charge: the duration depends on the player; the earliest first damage in the chain.
        a.startup = true;
        a.toDmgMs = p->chainFirst >= 0 ? p->chainFirst * 16.0 : -1.0;
    } else if (p->first >= 0 && el < p->first * 16.0) {
        a.startup = true;
        a.toDmgMs = p->first * 16.0 - el;
    } else if (p->first >= 0 && el <= (p->last + 2) * 16.0) {
        a.active = true;
    } else if (p->chainFirst >= 0) {
        if (p->first < 0) {
            a.startup = true;
            a.toDmgMs = std::max(0.0, totalMs - el) + p->chainFirst * 16.0;
        } else {
            a.active = true;  // multi-hit: there is still damage in the chain
        }
    } else if (spawnNoEndLag_ && oppInst_ == opp.attackInst && [&] {
                   // v8.36: the chain of the charged root power has no damage frame at all -> damage comes from a spawned object
                   // (Soldier signatures, weapon throw). This phase is not end lag: the object is still flying.
                   // Source: 2026-12-06 ranked (Cannon 1859 -> 1860, 1874 -> 1875): in these phases the "end lag"
                   // attack hit 1/6 in all logs (normal end lag 95/161); 1859/1874 hit in 5 of 5 trades.
                   const PowerInfo* r = mt.power(oppPower_);
                   return r != nullptr && r->charge && r->first < 0 && r->chainFirst < 0;
               }()) {
        a.active = true;
        ++spawnEndLagSkips_;
    } else {
        // In this phase the damage is over and there is no damage in the whiff chain: pure end lag.
        a.endLag = true;
        a.remainMs = std::max(0.0, totalMs - el) + p->rest * 16.0;
    }
    return a;
}

Brain::Window Brain::findOpening(double now, const Body& me, const Body& opp, const World& w, const MoveTable& mt,
                                 bool baitReady, bool allowCounter) const {
    Window win;
    char b[160];
    if (opp.state == 5) return win;  // spawn invulnerability
    const bool clock = me.gameNow != 0 && opp.gameNow != 0;
    // Opponent dodging: time our hit to the end of the dodge (hitting while invulnerable whiffs).
    if (opp.dodgeKnown && opp.dodging) {
        if (opp.dodgeEl >= 0.0 || (clock && opp.dodgeStart != 0)) {
            const double el = opp.dodgeEl >= 0.0 ? opp.dodgeEl : clockDiff(opp.gameNow, opp.dodgeStart);
            const double rem =
                (opp.dodgeLen != 0 ? static_cast<double>(opp.dodgeLen) : dodgeLenMs_[opp.grounded ? 0 : 1]) - el;
            if (rem > -60.0 && rem < 500.0) {
                win.open = Open::OppDodgeEnd;
                win.minT = std::max(0.0, rem) + 16.0;
                win.maxT = win.minT + 160.0;
                std::snprintf(b, sizeof(b), "opponent dodge ends in ~%.0f ms", rem);
                win.why = b;
            }
        }
        return win;
    }
    // Stunned (state 6 = being hit and sent flying also counts as stunned).
    if (opp.hitstun || opp.state == 6) {
        double rem = 400.0;
        if (clock && opp.stunEnd != 0) {
            const double r = clockDiff(opp.stunEnd, opp.gameNow);
            if (r > -60.0 && r < 3000.0) rem = r;
        }
        // If its dodge is ready it dodges as soon as the stun ends (Chosen: the exit dodge is planned at stunEnd-80, buffered,
        // pressed on the first tick after the stun ends; chosen_beyin.md) -> the hit must arrive before the stun ends. For afterwards,
        // wait for its dodge (OppDodgeEnd).
        const bool canDodgeOut = opp.dodgeKnown && !opp.dodgeCd;
        // v8.28: if the stun comes from our hit, follow-up window (source: 2026-12-06 offline tournament, 148 "no suitable
        // follow-up" events: with the opponent's dodge ready, in 25 of 120 events it dodged within +200 ms of stun end;
        // follow-up attacks within 600 ms hit 50/67).
        const bool ours = followOn_ && lastOwnHitInst_ != 0 && opp.hitBy && *opp.hitBy == lastOwnHitInst_ &&
                          now - ownHitMs_ < 2500.0;
        if (rem > 0.0) {
            win.open = ours ? Open::Follow : Open::Stun;
            win.locked = true;
            win.maxT = ours ? rem + followTail(canDodgeOut) : (canDodgeOut ? rem - 8.0 : rem + 40.0);
            std::snprintf(b, sizeof(b), "opponent stunned (%.0f ms left%s%s)", rem,
                          canDodgeOut ? ", dodge ready" : ", dodge on cooldown", ours ? ", our hit: follow-up" : "");
            win.why = b;
            if (win.maxT < 40.0) win.open = Open::None;
        }
        return win;
    }
    // v8.28: stun is over but the follow-up time has not run out (opponent did not dodge, is not attacking): keep following up.
    if (followOn_ && now < followUntilMs_ && opp.attackInst == 0 && opp.state == 0 && opp.hitBy &&
        *opp.hitBy == followInst_) {
        win.open = Open::Follow;
        win.maxT = followUntilMs_ - now;
        std::snprintf(b, sizeof(b), "follow-up: opponent left stun, %.0f ms window", win.maxT);
        win.why = b;
        if (win.maxT < 40.0) win.open = Open::None;
        return win;
    }
    if (opp.attackInst != 0) {
        const OppAtk a = oppAttack(now, opp, mt);
        if (a.endLag && a.remainMs > 50.0) {
            // Whiff / end lag: the opponent cannot do anything during this time.
            win.open = Open::EndLag;
            win.locked = true;
            // v8.21: margin is in the config (old fixed +30). 5 matches: hit after the window (margin < 0) 3/8.
            win.maxT = a.remainMs + endLagSlackMs_;
            std::snprintf(b, sizeof(b), "opponent in end lag (power %u, %.0f ms left)", oppPhasePower_, a.remainMs);
            win.why = b;
        } else if (a.startup && allowCounter && a.toDmgMs > 0.0) {
            // Startup: if our hit comes before theirs, their attack gets cut off.
            win.maxT = a.toDmgMs - counterMarginMs_;
            if (win.maxT >= 60.0) {
                win.open = Open::Counter;
                std::snprintf(b, sizeof(b), "opponent in startup (power %u, %.0f ms to damage)", oppPhasePower_, a.toDmgMs);
                win.why = b;
            }
        }
        return win;
    }
    const bool oppOff = !opp.grounded && !groundBelow(w, opp.x, opp.y);
    if (oppOff) {
        win.open = Open::OffStage;
        win.maxT = edgeOn_ ? std::max(300.0, edgeMaxHitMs_) : 300.0;
        win.why = "opponent offstage";
        return win;
    }
    if (opp.dodgeKnown && opp.dodgeCd) {
        win.open = Open::NoDodge;
        win.maxT = 350.0;
        win.why = "opponent's dodge is on cooldown";
        return win;
    }
    // CPU in the air, dodge ready, inside my reach box: it throws a reflex air dodge when my attack starts.
    if (dodgeBaitOn_ && opp.cpu && !opp.grounded && opp.dodgeKnown && !opp.dodgeCd &&
        std::fabs(opp.x - me.x) <= dodgeBaitRange_ && std::fabs(opp.y - me.y) <= dodgeBaitRange_ &&
        now - lastDodgeBaitMs_ > dodgeBaitGapMs_) {
        win.open = Open::DodgeBait;
        win.minT = 0.0;
        win.maxT = 1.0e9;
        win.why = "bait: CPU in the air, draw its dodge";
        return win;
    }
    if (baitReady) {
        win.open = Open::Bait;
        win.maxT = baitMaxMs_;
        win.why = "bait: quick strike (to draw a dodge / jump)";
    }
    return win;
}

// v8.48 move book distance bucket (|opponent dx| at decision time).
static const char* moveBookDist(double adx) { return adx < 200.0 ? "near" : (adx < 300.0 ? "mid" : "far"); }

bool Brain::tryAttack(double now, const Body& me, const Body& opp, const MoveTable& mt, Pad& pad, const Window& win,
                      double extraMs, std::string& note) {
    if (me.weapon.empty() || win.open == Open::None) return false;
    const auto list = mt.movesFor(me.weapon, mt.heroName(me.heroId));
    const bool inAir = !me.grounded;
    const bool bait = win.open == Open::DodgeBait;
    if (simOn_) buildPaths(now, me, opp);
    // v8.21: in openings where the opponent is free / inside an attack, the hit must hold in both opponent models.
    // Source: 5 matches, end lag 33 hits / 18 whiffs / 6 unprocessed (opponent in air 17/34), offstage 12/18, bait 8/15.
    simRobust_ = !assist_ && simRobustOn_ && (win.open == Open::EndLag || win.open == Open::Bait || win.open == Open::OffStage ||
                                  win.open == Open::NoDodge);
    robustSeen_ = false;
    const Move* best = nullptr;
    int bestFace = me.facing;
    double bestRx = 0, bestRy = 0, bestT = 0;
    bool bestFits = false;
    bool bestSim = false, bestLate = false;
    bool bestKill = false;
    bool bestAutoDown = false;  // v8.57 assist: down direction comes from us
    bool bestTurn = false;      // v8.61 assist: side direction comes from us (automatic turn)
    double bestNeed = -1.0;
    int killSlowNow = 0;  // KO threshold held but the hit is too late: no priority given
    // KO: if the opponent's damage exceeds threshold + margin, this move has priority (before the earliest hitters).
    // v8.14: priority only if the hit lands within kill_max_hit_ms or while the opponent is stunned (the window is
    // bounded by the stun end = real confirmation). Source: 2026-12-05 online match, KO picks 3/9 hits; 8 of them SSig (17 frames, +324..388 ms).
    // Hit rate by estimated hit time: <250 ms 33/44, >=250 ms 16/34, >=320 ms 5/18.
    auto killOf = [&](const Move& m, int face, double tHit, double& need) {
        need = opp.damage >= 0.0 ? killNeed(m, opp, mt, face) : -1.0;
        if (!(need > 0.0 && opp.damage >= need + killMargin_)) return false;
        if (killMaxHitMs_ > 0.0 && tHit > killMaxHitMs_ && !win.locked && !win.killOnly) {
            // v8.20: the post-dodge punish window is reliable (4 matches: <=250 ms 23/23, 251-380 ms 11/13 hits):
            // a KO move has priority up to kill_max_hit_ms_punish.
            const bool punish = (win.open == Open::OwnDodge || win.open == Open::Chase) && killPunishMaxMs_ > 0.0 &&
                                tHit <= killPunishMaxMs_;
            if (!punish) {
                ++killSlowNow;
                return false;
            }
        }
        return true;
    };
    // Combo context: the opponent is stunned by our last hit. Among the matching moves, learned success rate + exploration.
    const bool comboCtx = comboOn_ && !bait && lastOwnHitPower_ != 0 && opp.hitBy && *opp.hitBy == lastOwnHitInst_ &&
                          (opp.hitstun || opp.state == 6) && now - ownHitMs_ < 2500.0;
    double bestScore = -1.0;
    bool bestLearned = false;
    auto comboScore = [&](const Move& m) {
        if (!comboCtx) return 0.0;
        const ComboStat* st = book_.find(me.weapon, lastOwnHitPower_, m.power);
        const double cpu = st != nullptr ? st->cpuSeen * comboCpuWeight_ : 0.0;
        double nn = (st != nullptr ? st->tries : 0) + cpu;
        double hh = (st != nullptr ? st->hits : 0) + cpu;
        // v8.39 weighted by the same pair against this opponent (local book, reset when the opponent changes): the global book is mostly from CPU
        // matches. Source: 2026-12-06 online match, Bow SLight -> DLight was picked 8 times with global 47/70 (0.67),
        // 0/8 against this opponent (hit +292..338 ms, the opponent left stun with a %46 dodge).
        // v8.41 guide prior: 0.75..1.0 x guidePrior_ pseudo-tries by number of sources (true / string rate).
        if (guideOn_) {
            if (const Move* pm = mt.byPower(lastOwnHitPower_)) {
                if (const GuideCombo* g = guideFor(me.weapon, pm->kind, m.kind, opp.damage)) {
                    const double wgt = guidePrior_ * std::min(1.0, 0.5 + 0.25 * g->src);
                    nn += wgt;
                    hh += wgt * (g->isTrue ? guideTrueRate_ : guideStringRate_);
                }
            }
        }
        if (comboLocalOn_) {
            const auto it = localCombo_.find(std::make_tuple(me.weapon, lastOwnHitPower_, m.power));
            if (it != localCombo_.end() && it->second.first >= comboLocalMin_) {
                nn += comboLocalWeight_ * it->second.first;
                hh += comboLocalWeight_ * it->second.second;
            }
        }
        return (hh + 1.0) / (nn + 2.0) + comboExplore_ / std::sqrt(nn + 1.0);
    };
    // v8.15 combo starter: if the learned hit advantage (the opponent's remaining stun when our own attack ends) is enough for the hit time of this
    // weapon's fastest move, the move leaves a follow-up. If hit times are within
    // combo_starter_slack_ms, the starter is preferred over the earlier hitter (KO always first).
    double fastMs = 1.0e9;
    for (const Move* m : list) {
        if (m->kind == "Recovery" || m->kind == "GroundPound" || m->heavy()) continue;
        fastMs = std::min(fastMs, 16.0 + m->frame * 16.0);
    }
    auto isStarter = [&](const Move& m) {
        if (!starterOn_ || bait || fastMs > 1.0e8) return false;
        double adv = 0.0;
        if (!advOf(me.weapon, m.power, adv)) return false;
        if (!comboBufOn_) return adv - 8.0 >= fastMs;
        // v8.26: the buffered follow-up starts as soon as our attack ends -> the advantage must reach the first damage frame of the fastest light
        // move OTHER than this one (repeating the same move runs into the move cooldown).
        double fs = 1.0e9;
        for (const Move* o : list) {
            if (o == &m || o->kind == "Recovery" || o->kind == "GroundPound" || o->heavy()) continue;
            fs = std::min(fs, o->frame * 16.0);
        }
        return adv >= fs + 8.0;
    };
    // Fast repeat lock: if this pair, pressed as soon as our previous attack ended, was never processed (example: Bow NLight ->
    // NLight 3/3 unprocessed, 2026-12-05 offline match), this move is not chosen for the duration of the lock.
    bool quickLockedNow = false;
    auto quickLocked = [&](const Move& m) {
        if (!quickOn_ || ownEndPower_ == 0 || now - ownEndMs_ >= quickLockMs_) return false;
        const auto it = quick_.find({ownEndPower_, m.power});
        if (it == quick_.end() || it->second.first > 0 || it->second.second < quickMinFail_) return false;
        quickLockedNow = true;
        return true;
    };
    // v8.48 move book: while a human opponent is free (not locked: bait / opponent dodge cooldown / opponent dodge end /
    // counter hit / offstage / follow-up after leaving stun), a move that did not land from the same distance bucket AGAINST THIS OPPONENT or whose whiff was
    // punished is not chosen (except KO moves). Estimate = (this opponent + K x population rate) / (n + K);
    // dropped if hit - pun_weight x whiff+punish < min_net. Source: 2026-12-07 online match (Spear, loss): NLight bait from the far
    // bucket 11 picks, 1 hit, 9 whiff + punish. All online logs (31 matches, 1377 free tries; the result line maps to the last
    // attack), sim848b: this opponent + bucket, n>=3, K=2 -> dropped 111 tries hit %41 / whiff+punish %22, kept
    // 1266 tries %47 / %12. The book's out-of-match (general) history did not discriminate (dropped 334: %45 / %11, kept %47 / %14):
    // the decision comes only from this opponent; the general book = records + prior rate.
    const bool serbestWin = !win.locked && (win.open == Open::Bait || win.open == Open::NoDodge ||
                                            win.open == Open::OppDodgeEnd || win.open == Open::Counter ||
                                            win.open == Open::OffStage || win.open == Open::Follow);
    const bool kilitliWin = !serbestWin && (win.open == Open::Stun || win.open == Open::EndLag ||
                                            win.open == Open::OwnDodge || win.open == Open::Chase ||
                                            win.open == Open::Follow);
    const bool bookCls = moveBookOn_ && serbestWin && !opp.cpu && !me.weapon.empty();
    const char* bookDist = moveBookDist(std::fabs(opp.x - me.x));
    std::map<std::string, bool> bookMemo;
    std::string bookDiag;
    int bookBlockedN = 0;
    auto bookBlock = [&](const Move& m) {
        if (!bookCls) return false;
        const auto memo = bookMemo.find(m.kind);
        if (memo != bookMemo.end()) return memo->second;
        bool blk = false;
        const auto it = moveLocal_.find(std::make_tuple(me.weapon, m.kind, std::string("free"), std::string(bookDist)));
        if (it != moveLocal_.end() && it->second.n >= moveBookMinN_) {
            const MoveStat& l = it->second;
            const double k = moveBookPriorK_;
            const double hr = (l.hit + k * moveBookPopHit_) / (l.n + k);
            const double wr = (l.wpun + k * moveBookPopWpun_) / (l.n + k);
            blk = hr - moveBookPunW_ * wr < moveBookMinNet_;
            if (blk) {
                ++bookBlockedN;
                auto& e = moveBookBlockBy_[me.weapon + " " + m.kind + " " + bookDist];
                if (now - e.second > 500.0) ++e.first;
                e.second = now;
                if (bookDiag.size() < 200) {
                    char db[128];
                    std::snprintf(db, sizeof(db), "%s%s %s (this opponent %d tries: %d hits, %d whiff+punish)",
                                  bookDiag.empty() ? "" : ", ", m.kind.c_str(), bookDist, l.n, l.hit, l.wpun);
                    bookDiag += db;
                }
            }
        }
        bookMemo[m.kind] = blk;
        return blk;
    };
    auto better = [&](const Move& m, double tHit, bool kill, double sc) {
        if (assist_) {  // v8.56 assist: no fast repeat lock / book / KO-only; KO first, then the earliest hit
            if (best == nullptr) return true;
            if (kill != bestKill) return kill;
            if (sc >= 0.0 && bestScore >= 0.0 && std::fabs(sc - bestScore) > 0.02) return sc > bestScore;  // v8.60
            return tHit < bestT || (tHit == bestT && m.reach > best->reach);
        }
        if (quickLocked(m)) return false;
        if (win.killOnly && !kill) return false;
        if (!kill && bookBlock(m)) return false;
        if (best == nullptr) return true;
        if (kill != bestKill) return kill;
        if (comboCtx && std::fabs(sc - bestScore) > 0.02) return sc > bestScore;
        // v8.21: against a locked opponent (stun / end lag) and in post-dodge punish, if both hit within combo_adv_prefer_max_ms,
        // the one with the larger learned advantage (the opponent's remaining stun when our attack ends) wins: follow-up chance.
        // Source: post-dodge punish hit rate <= 250 ms 23/23 (4 matches): inside this limit the move choice is free.
        if (!kill && advPreferOn_ && (win.locked || win.open == Open::OwnDodge) && tHit <= advPreferMaxMs_ &&
            bestT <= advPreferMaxMs_) {
            double am = 0.0, ab = 0.0;
            if (advOf(me.weapon, m.power, am) && advOf(me.weapon, best->power, ab) && std::fabs(am - ab) > 16.0) {
                return am > ab;
            }
        }
        if (!kill && std::fabs(tHit - bestT) <= starterSlackMs_) {
            const bool sm = isStarter(m), sb = isStarter(*best);
            if (sm != sb) return sm;
        }
        return tHit < bestT || (tHit == bestT && m.reach > best->reach);
    };
    // v8.20: Recovery (neutral + heavy in air, hits upward) and GroundPound (down + heavy in air) only as a KO move:
    // I am in the air, above the stage (finisher_edge_pad inside the edge), the opening is reliable (locked opponent /
    // post-dodge punish / opponent dodge end) and the opponent's damage exceeds this move's threshold.
    const bool finWin = finisherOn_ && inAir && !bait && world_ != nullptr && opp.damage >= 0.0 &&
                        (win.locked || win.open == Open::OwnDodge || win.open == Open::OppDodgeEnd) &&
                        groundBelow(*world_, me.x, me.y) && me.x > stageL_ + finisherEdgePad_ &&
                        me.x < stageR_ - finisherEdgePad_;
    // v8.30: GroundPound is also a punish move without KO (ranked 2026-12-06: with the opponent right below us on the ground, with 282..459 ms
    // of end lag left the bot only "approached"; an opponent right below the edge was not hit either).
    // The body descends vertically (table ox 0) and ends on touching the floor: our landing point is safe floor + pad inside the edge.
    // Hit via frame-by-frame sim (floor-clipped); the KO threshold is not sought. Not on bait / CPU dodge bait / counter hit.
    const bool gpWin = gpPunishOn_ && inAir && !bait && world_ != nullptr && win.open != Open::Bait &&
                       win.open != Open::DodgeBait && win.open != Open::Counter &&
                       groundBelow(*world_, me.x, me.y) && me.x > stageL_ + finisherEdgePad_ &&
                       me.x < stageR_ - finisherEdgePad_;
    // v8.45 KO diagnostics. Source: 2026-12-07 online match (3-0): the opponent was above the signature KO threshold (108..146) for ~50 s on each of its stocks,
    // 13 of 69 picks were KO; across all online logs a KO-labeled hit within 2.5 s: KO 38/43, non-KO hit 29/834.
    // If a move that exceeds the KO threshold was not chosen, the first reason for dropping it is written to the pick line (for measurement, the decision does not change).
    std::string koDiag;
    int koCapN = 0;
    const int koFace = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : (me.facing != 0 ? me.facing : 1);
    auto koCap = [&](const Move& m) {
        if (!koDiagOn_ || opp.damage < 0.0) return false;
        const double n = killNeed(m, opp, mt, m.side() ? koFace : (me.facing != 0 ? me.facing : 1));
        return n > 0.0 && opp.damage >= n + killMargin_;
    };
    auto koRej = [&](const Move& m, bool cap, const char* why, double t) {
        if (!cap || koDiag.size() > 220) return;
        char kb[72];
        if (t >= 0.0) {
            std::snprintf(kb, sizeof(kb), "%s%s %s +%.0f", koDiag.empty() ? "" : ", ", m.kind.c_str(), why, t);
        } else {
            std::snprintf(kb, sizeof(kb), "%s%s %s", koDiag.empty() ? "" : ", ", m.kind.c_str(), why);
        }
        koDiag += kb;
    };
    for (const Move* m : list) {
        const bool special = m->kind == "Recovery" || m->kind == "GroundPound";
        // v8.55 assist: the move must be the one the game will pick with the direction the user holds (the direction key
        // is not touched). Side = left / right held; down = down only; neutral = no direction or up only.
        // Diagonal down + side: the game's priority was not measured, not pressed.
        bool autoDown = false;
        bool turn = false;  // v8.61
        if (assist_) {
            const bool sideM = m->side();
            const bool downM = m->down() || m->kind == "GroundPound";
            bool wantSide = assistHx_ != 0, wantDown = assistHy_ < 0;
            // v8.57: when no direction is held in the air, a down attack (DAir / ground pound) is also a candidate; the down key comes from us.
            if (assistAirDown_ && inAir && assistHx_ == 0 && assistHy_ == 0 && downM && !sideM) {
                wantDown = true;
                autoDown = true;
            }
            if (wantSide && wantDown) {
                // v8.56 diagonal: the type the game picks is measured from the user's own attacks (not pressed if there is no measurement).
                const int* dn = assistDiagN_[inAir ? 1 : 0][(m->heavy() || special) ? 1 : 0];
                const int dt = dn[0] + dn[1];
                const int d = dt == 0 ? -1 : (dn[1] * 10 >= dt * 7 ? 1 : (dn[0] * 10 >= dt * 7 ? 0 : -1));
                if (d < 0) continue;
                wantSide = d == 1;
                wantDown = d == 0;
            }
            // v8.61 automatic turn: a side move toward the opponent; if the user does not hold that direction, we press it.
            if (assistTurn_ && sideM && !downM) {
                const int tw = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : (me.facing != 0 ? me.facing : 1);
                if (assistHx_ != tw) {
                    turn = true;
                    wantSide = true;
                    wantDown = false;
                }
            }
            if (sideM != wantSide || downM != wantDown) continue;
            if (special && !assistSpecials_) continue;
            if (!special && m->heavy() && !assistSigs_) continue;
        }
        const bool gpPunish = gpWin && m->kind == "GroundPound" && opp.y > me.y + 40.0;
        const bool kc = koCap(*m);
        if (kc) ++koCapN;
        if (special && assist_) {
            // v8.56 assist: no window / KO condition for Recovery / GroundPound; only in the air and a sim hit.
            if (!inAir || (m->kind == "Recovery" && me.recoveryUsed != 0)) continue;
        } else if (special) {
            if (!finWin && !gpPunish) {
                koRej(*m, kc, "no finisher window", -1.0);
                continue;
            }
            if (m->kind == "Recovery" && me.recoveryUsed != 0) {
                koRej(*m, kc, "recovery spent", -1.0);
                continue;
            }
            if (m->kind == "GroundPound" && !gpPunish &&
                !(opp.y > me.y + 40.0 && (opp.grounded || groundBelow(*world_, opp.x, opp.y)))) {
                koRej(*m, kc, "opponent is not below", -1.0);
                continue;
            }
            const double pn = killNeed(*m, opp, mt, me.facing != 0 ? me.facing : 1);
            if (!gpPunish && !(pn > 0.0 && opp.damage >= pn + killMargin_)) continue;
        } else if (m->heavy()) {
            // Signatures are slow (12-30 frames): only on the ground, in a certain opening.
            // v8.19: no signatures on a KO hunt (opponent free, only its dodge is missing): 2/2 whiffed and were punished
            // (2026-12-05 v8.18 match, DSig +308 ms, NSig +368 ms).
            if (inAir || (!assist_ && (bait || win.open == Open::Bait || win.open == Open::OppDodgeEnd ||
                                       win.open == Open::OffStage || (win.killOnly && !win.locked)))) {
                koRej(*m, kc, inAir ? "no signature in the air" : "no signature in this opening", -1.0);
                continue;
            }
        } else if (m->air() != inAir) {
            koRej(*m, kc, inAir ? "I am in the air" : "I am on the ground", -1.0);
            continue;
        }
        if (bait && m->total * 16.0 > dodgeBaitMaxTotalMs_) {
            koRej(*m, kc, "too long for bait", -1.0);
            continue;
        }
        // v8.24: no DLight against an offstage opponent. Source: v8.22 109.9 s + v8.23 116.5 s, 2/2 whiffs (target dx 499 /
        // 421, in the air) and we were hit while the attack was still going in both.
        if (!assist_ && !offDLightOn_ && win.open == Open::OffStage && m->kind == "DLight") continue;
        const bool needDir = m->side() || m->down() || m->kind == "GroundPound";
        // The press is processed ~1 tick later (girdi.md), then frame by frame.
        // in assist the direction is already held by the user: the direction priority is not waited for.
        const double tA = extraMs + (needDir && (!assist_ || autoDown || turn) ? dirLeadMs_ : 0.0) + 16.0;
        double tHit = tA + m->frame * 16.0;
        int face = me.facing;
        double rx = 0, ry = 0;
        bool ok = false, late = false;
        double assistP = -1.0;  // v8.60
        const std::vector<HitFrame>* fr = simOn_ ? hit_.frames(m->power) : nullptr;
        const bool useSim = fr != nullptr && !fr->empty();
        if (useSim) {
            if (m->side()) {
                // Side move: the held direction = the opponent's side at the first hitbox moment.
                double ox = 0, oy = 0;
                oppAt(tA + fr->front().tMs, opp, ox, oy);
                face = sgn(ox - me.x) != 0 ? sgn(ox - me.x) : me.facing;
            }
            if (assist_ && m->side()) {
                // assist: side move in the user's direction; v8.61 on a turn, toward the opponent.
                face = turn ? (sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : me.facing) : assistHx_;
            }
            if (m->side() || me.facingKnown) {
                const double fwdV = (me.velKnown ? me.vx : 0.0) * face;
                const bool run = !inAir && fwdV >= 500.0 && m->side();
                Approach dap = directApproach(tA, me);
                dap.clipFloor = m->kind == "GroundPound";
                const double t = simHitFrom(*fr, dap, opp, face, run, win.minT,
                                            std::min(win.maxT, tA + 1200.0), rx, ry, late);
                ok = t >= 0.0;
                if (ok) tHit = t;
                if (ok && assist_ && assistModelOn_ && !assistW_.empty()) {
                    // v8.60: the second (robust) opponent model as a feature; probability model.
                    double r2x = 0, r2y = 0;
                    bool l2 = false;
                    const bool prevRobust = simRobust_;
                    simRobust_ = true;
                    const double t2 = simHitFrom(*fr, dap, opp, face, run, win.minT, std::min(win.maxT, tA + 1200.0),
                                                 r2x, r2y, l2);
                    simRobust_ = prevRobust;
                    assistP = assistProb(*m, t, t2 >= 0.0, inAir, me, opp, rx, ry);
                }
            }
            if (!ok && (tHit < win.minT || tHit > win.maxT)) {
                koRej(*m, kc, tHit > win.maxT ? "outside window" : "no sim hit", tHit);
                continue;
            }
        } else {
            if (tHit < win.minT || tHit > win.maxT) {
                koRej(*m, kc, "outside window", tHit);
                continue;
            }
            ok = fits(*m, mt.reach(m->power), tHit, me, opp, inAir, face, rx, ry);
        }
        // v8.34: if a ground attack would make me fall off the edge (the body slide ends outside the floor), do not pick it.
        if (ledgeGuardOn_ && !assist_ && !inAir && !m->air() && !special && world_ != nullptr && useSim) {
            // If it starts while running (forward speed >= 500, side move), the run variant (ox_run), otherwise the standing one (ox).
            const bool runL = me.velKnown && me.vx * face >= 500.0 && m->side();
            double fwd = 0.0;
            for (const HitFrame& hf : *fr) {
                if (!hf.proj()) fwd = std::max(fwd, runL ? hf.oxRun : hf.ox);
            }
            const double endX = me.x + face * (fwd + ledgePad_);
            const bool edgeOk = edgeOn_ && win.open == Open::OffStage && edgeTarget(me, opp, *world_);
            if (fwd > 0.0 && !groundBelow(*world_, endX, me.y - 10.0) && !edgeOk) {
                ++ledgeSkips_;
                koRej(*m, kc, "would fall off the edge", -1.0);
                continue;
            }
        }
        // v8.36: in an offstage attack the return budget is the move's OWN duration (including the whiff chain: total + rest).
        // Source: 2026-12-06 ranked, 49% KO: Spear NAir (232: 21 + chain 233: 25 frames = 736 ms) was picked with a fixed 450 ms
        // budget; the attack lasted ~670 ms, and the bot fell below the stage floor (y 2450) with 2 jumps still unused.
        // v8.43: an air attack started on the stage too: the same return check if the end position (including the whiff chain + the move's body drift) is not above the
        // floor. Source: 2026-12-07 online match, x 2194 (edge 2420), jump count 0:
        // the follow-up SAir (234 -> whiff 236, 49 frames) carried the body to x 2560, recovery did not come out until the whiff chain ended, KO.
        const bool offWin = win.open == Open::OffStage;
        if (edgeMoveBudgetOn_ && !assist_ && (offWin || airEndGuardOn_) && !me.grounded && world_ != nullptr) {
            const PowerInfo* pw = mt.power(m->power);
            const int frames = pw != nullptr ? pw->total + pw->rest : m->total;
            double fwdA = 0.0;
            if (!offWin && useSim) {
                for (const HitFrame& hf : *fr) {
                    if (!hf.proj()) fwdA = std::max(fwdA, hf.ox);
                }
            }
            if (frames > 0) {
                const double dur = frames * 16.0 + edgeMoveBudgetPadMs_;
                PState fm = toPState(me);
                double vx = 0, vy = 0;
                pathAt(mePath_, me, dur, fm.x, fm.y, vx, vy);
                fm.x += face * fwdA;
                fm.vx = vx;
                fm.vy = vy;
                const bool endOver = !offWin && groundBelow(*world_, fm.x, std::min(fm.y, me.y));
                const int used = me.airJumpsUsed >= 0 ? me.airJumpsUsed : jumpsSinceGround_;
                const int jl = std::max(0, 2 - used);
                const int rsv = jl >= 2 ? jl - 1 : jl;
                if (!endOver && !canReturn(*world_, fm, rsv) &&
                    !(me.recoveryUsed == 0 && canReturn(*world_, fm, jl))) {
                    if (offWin) {
                        ++edgeMoveBudgetSkips_;
                    } else {
                        ++airEndSkips_;
                    }
                    koRej(*m, kc, "no return", -1.0);
                    continue;
                }
            }
        }
        const bool learned = !assist_ && !ok && !bait && comboCtx && (m->side() || me.facingKnown) &&
                             learnedFits(*m, me, opp, m->side() ? (sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : me.facing)
                                                                 : me.facing);
        if (learned && m->side()) face = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : me.facing;
        if (learned && !m->side()) face = me.facing;
        if (!ok && !bait && !learned) {
            koRej(*m, kc, "no sim hit", -1.0);
            continue;
        }
        if (gpPunish && !ok) continue;  // v8.30: GroundPound only with a sim hit (no learned position)
        // v8.39 KO on bait: if the sim says hit and the KO threshold holds (killOf: <= kill_max_hit_ms), a KO move instead of a bait strike.
        // Source: 2026-12-06 online match (3-2 win), with opponent damage >= 130, 18 of 41 attacks were bait
        // (no KO by design: kill = !bait), 3 KO picks; the opponent died at 214 / 231 / 182 damage.
        double needB = -1.0;
        const bool killB = bait && killBaitOn_ && ok && killOf(*m, face, tHit, needB);
        if (bait) {
            // Bait: a hit is not required; if one matches, that one, otherwise the shortest move (least committed), facing the opponent.
            if (!ok) face = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : me.facing;
            const bool prefer = best == nullptr || (killB != bestKill ? killB
                                                                    : ((ok && !bestFits) ||
                                                                       (ok == bestFits && m->total < best->total)));
            if (!prefer) continue;
            bestFits = ok;
        }
        double need = needB;
        const int slowBefore = killSlowNow;
        bool kill = bait ? killB : killOf(*m, face, tHit, need);
        // v8.57 assist: the KO threshold (opponent damage >= the move's KO threshold + margin) is enough, no hit time cap.
        if (assist_ && !kill && need > 0.0 && opp.damage >= need + killMargin_) kill = true;
        // v8.57 assist: heavy key (signature / recovery / ground pound) only for KO; light in general.
        if (assist_ && assistHeavyKoOnly_ && (m->heavy() || special) && !kill) {
            koRej(*m, kc, "assist: heavy only for KO", tHit);
            continue;
        }
        if (!kill && killSlowNow > slowBefore) koRej(*m, kc, "slower than the KO cap", tHit);
        if (special && !kill && !gpPunish && !assist_) continue;
        // v8.21: signature only as a KO move. Source: 5 matches, signature 1 hit / 4 whiffs / 1 unprocessed (17-23 frames).
        // v8.36: in post-dodge punish (the opponent spent its dodge), if the sim says hit, a non-KO signature too. Source: all logs,
        // signatures in this opening 6 hits / 1 whiff / 1 unprocessed (SSig 829/840, DSig 1201); ranked 2026-12-06 last match:
        // 53 attacks, 0 signatures.
        const bool sigPunish = sigPunishOn_ && win.open == Open::OwnDodge && ok;
        if (sigKillOnly_ && !assist_ && !special && m->heavy() && !kill && !sigPunish) continue;
        if (sigPunish && m->heavy() && !kill) ++sigPunishPicks_;
        double liveP = -1.0;
        if (assist_ && assistLiveReady()) {
            // v8.63 live model: gate + selection criterion (the bench probability is recording only).
            if (assistFreeWin_ && (ok || learned)) assistFreeThreat_ = true;
            const bool oppDodging = opp.dodgeKnown && opp.dodging;
            const char* wn = liveWinName(win.open, assistFreeWin_, oppDodging);
            const char* simN = (useSim && ok) ? (oppPathTrust_ ? "physics path" : (opp.grounded ? "constant velocity" : "air path"))
                                              : "?";
            liveP = assistLiveProb(*m, tHit, rx * face, ry, wn, extraMs > 0.0, turn, useSim && ok && late, simN);
            if (assistFreeWin_ && assistDodgeGate_) liveP *= 1.0 - assistDodgeRate();
            if (liveP < assistLiveMinP_) {
                ++assistLowP_;
                koRej(*m, kc, assistFreeWin_ ? "assist: opponent dodge ready" : "assist: live probability low", tHit);
                continue;
            }
        } else if (assist_ && assistModelOn_ && !assistW_.empty()) {
            // v8.60: a candidate with no probability (no frame sim / sim does not hold) or below the threshold is not pressed.
            if (assistP < 0.0) {
                koRej(*m, kc, "assist: no probability", tHit);
                continue;
            }
            if (assistP < assistMinP_) {
                ++assistLowP_;
                koRej(*m, kc, "assist: probability low", tHit);
                continue;
            }
        }
        const double sc = (assist_ && liveP >= 0.0) ? liveP : ((assist_ && assistP >= 0.0) ? assistP : comboScore(*m));
        if (!bait && !better(*m, tHit, kill, sc)) continue;
        bestKill = kill;
        bestNeed = need;
        bestScore = sc;
        bestLearned = learned;
        bestAutoDown = autoDown;
        bestTurn = turn;
        if (assist_) {
            assistLastP_ = assistP;
            assistLastLive_ = liveP;
        }
        bestSim = useSim && ok;
        bestLate = bestSim && late;
        best = m;
        bestFace = face;
        bestRx = rx;
        bestRy = ry;
        bestT = tHit;
    }
    // If no ground move matched: ground dash + attack (dash.md 4). Dash press T = now + dirLead, attack T+40
    // (buffer; first attack tick T+32, |vx| >= 60 window until T+160 -> FireImpulseMaxX). Dash note of the effective reach
    // table: x_first@ms relative to the attack start. For a forward dash the facing must be toward the opponent.
    // If no ground KO move matched, a KO move with a dash is also tried (priority over a ground non-KO).
    bool viaDash = false;
    bool koJumpTried = false;  // v8.45 KO diagnostics: were the paths with a jump entry tried
    const Move* direct = best;
    // The dodge is delayed during a dash (v5 log: after a dash the dodge started at 60-77 ms, normal 14-30): a dash
    // attack only in an opening where the opponent cannot hit right away.
    const bool safeOpen = win.open == Open::Stun || win.open == Open::EndLag || win.open == Open::OppDodgeEnd ||
                          win.open == Open::OwnDodge || win.open == Open::Chase || win.open == Open::Follow;
    Entry bestEntry = Entry::Direct;
    int bestHold = 0;
    double bestLateRel = 0.0;
    // Entry paths (Phase 2): if no ground move matched (or for KO), attacks starting with dash / jump / late jump / dash-jump / air
    // jump / fast fall are tried with the same frame-by-frame simulation. Jump paths when the opponent
    // cannot hit right away (+ while its dodge is on cooldown); dash paths only with safeOpen (dodge delay).
    if (!assist_ && simOn_ && !bait && extraMs <= 0.0 && (best == nullptr || !bestKill) && world_ != nullptr) {
        const double T0 = dirLeadMs_ + 16.0;  // the first press at now + dirLead, seen by the game at the next sample
        const int toward = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : (me.facing != 0 ? me.facing : 1);
        // v8.18: in an offstage opening a jump entry is allowed and the attack may start outside the edge (if the edge
        // guard target is suitable). Both used to be off: the bot only tried a ground attack from the edge.
        const bool edgeAtk = edgeOn_ && win.open == Open::OffStage && edgeTarget(me, opp, *world_);
        // v8.45: KO attempt in a bait opening (KO on weak opening, KO move only) with a jump-entry air move too:
        // on the ground, the ground move that has a KO threshold for these weapons is mostly only the signature (forbidden on bait). Source: 2026-12-07
        // online match, 33 bait picks at opponent >= 130 damage, 32 of them without KO (Spear / Scythe NLight / SLight / DAir).
        const bool jumpOpen = safeOpen || win.open == Open::NoDodge || edgeAtk ||
                              (killJumpBaitOn_ && win.killOnly && win.open == Open::Bait);
        const double outLim = edgeAtk ? edgeOutMax_ : 30.0;
        auto consider = [&](const Move& m, const Approach& ap, int face) {
            const auto* fr = hit_.frames(m.power);
            if (fr == nullptr || fr->empty()) return;
            if (ap.x < stageL_ - outLim || ap.x > stageR_ + outLim) return;  // above the stage at attack start
            double rx = 0, ry = 0;
            bool late = false;
            const double t = simHitFrom(*fr, ap, opp, face, false, win.minT, std::min(win.maxT, ap.tA + 1200.0), rx,
                                        ry, late);
            if (t < 0.0) return;
            double need = -1.0;
            const bool kill = killOf(m, face, t, need);
            if (direct != nullptr && !kill) return;  // with a ground move available the path is only for KO
            const double sc = comboScore(m);
            if (!better(m, t, kill, sc)) return;
            bestKill = kill;
            bestNeed = need;
            bestScore = sc;
            bestLearned = false;
            bestSim = true;
            bestLate = late;
            best = &m;
            bestFace = face;
            bestRx = rx;
            bestRy = ry;
            bestT = t;
            bestEntry = ap.entry;
            bestHold = ap.dir;
            bestLateRel = ap.tAtkRel;
        };
        // Absolute-time path (ms, from now) -> state at the attack start + the first ground tick.
        auto airAt = [&](Entry e, const std::vector<PathPt>& path, double tA, int dir, double rel) {
            Approach ap;
            ap.entry = e;
            ap.tA = tA;
            ap.air = true;
            ap.dir = dir;
            ap.tAtkRel = rel;
            pathAt(path, me, tA, ap.x, ap.y, ap.vx, ap.vy);
            ap.h = floorDepth(world_, ap.x, ap.y);
            for (const PathPt& p : path) {
                if (p.grounded && p.tMs > tA) {
                    ap.landMs = p.tMs;
                    break;
                }
            }
            return ap;
        };
        // Air moves: the side move direction is the opponent's side at the first hitbox moment; neutral / down uses nFace.
        auto tryAir = [&](const Approach& ap, int hold, bool allowN, bool allowS, bool allowD, int nFace) {
            for (const Move* m : list) {
                if (!m->air()) continue;
                const auto* fr = hit_.frames(m->power);
                if (fr == nullptr || fr->empty()) continue;
                int face = nFace;
                if (m->side()) {
                    if (!allowS) continue;
                    double ox = 0, oy = 0;
                    const double tf = ap.tA + fr->front().tMs;
                    oppAt(tf, opp, ox, oy);
                    const double mx = ap.x + ap.vx * (tf - ap.tA) / 1000.0;
                    face = sgn(ox - mx) != 0 ? sgn(ox - mx) : nFace;
                    if (hold != 0 && face != hold) continue;  // same tick: held direction = attack direction
                } else if (m->down()) {
                    if (!allowD) continue;
                } else if (!allowN) {
                    continue;
                }
                if (face == 0) continue;
                consider(*m, ap, face);
            }
        };
        auto pathFromTable = [&](const std::vector<BodyPt>& tab, int dir, double landAfter) {
            std::vector<PathPt> out;
            for (std::size_t i = 0; i < tab.size(); ++i) {
                PathPt q;
                q.tMs = T0 + tab[i].tMs;
                q.x = me.x + dir * tab[i].dx;
                q.y = me.y + tab[i].dy;
                if (i > 0) {
                    const double dt = (tab[i].tMs - tab[i - 1].tMs) / 1000.0;
                    if (dt > 0.0) {
                        q.vx = dir * (tab[i].dx - tab[i - 1].dx) / dt;
                        q.vy = (tab[i].dy - tab[i - 1].dy) / dt;
                    }
                }
                q.grounded = tab[i].tMs > landAfter && tab[i].dy >= 0.0;
                out.push_back(q);
            }
            return out;
        };
        PState s0 = toPState(me);
        s0.impVx = s0.impVy = 0.0;
        s0.hitstun = false;
        s0.stunLeftMs = 0.0;
        s0.dodgeLeftMs = 0.0;
        {
            double vx = 0, vy = 0;
            pathAt(mePath_, me, T0, s0.x, s0.y, vx, vy);
            s0.vx = vx;
            s0.vy = me.grounded ? 0.0 : vy;
        }
        // a) Ground dash + ground attack: dash_yer table (attack T0+32, the dash slide lasts through the attack).
        if (entryOn_ && dashOkNow_ && safeOpen && !inAir && me.facingKnown && toward == me.facing) {
            slideTmp_ = pathFromTable(*entries_.get("dash_ground"), toward, 1.0e9);
            Approach ap;
            ap.entry = Entry::Dash;
            ap.tA = T0 + 32.0;
            ap.x = me.x;
            ap.y = me.y;
            ap.slide = &slideTmp_;
            ap.dir = toward;
            for (const Move* m : list) {
                if (m->air() || m->kind == "Recovery" || m->kind == "GroundPound") continue;
                if (m->heavy() && win.open == Open::OppDodgeEnd) continue;
                consider(*m, ap, toward);
            }
        }
        // v8.24: no jump / air jump / fast fall entry attack in an offstage opening
        // (bot.offstage_entry_attacks). Source: v8.17..v8.23 six matches, offstage with entry 1/6 hits, without entry 20/31;
        // in v8.23 two whiffs with an entry (120.5 s, 152.6 s) ended with being hit while the attack was still going.
        if (jumpOn_ && jumpOpen && me.facingKnown && (offEntryOn_ || win.open != Open::OffStage)) {
            koJumpTried = true;
            std::vector<PathPt> jp;
            if (!inAir) {
                // b) Jump on the ground: hold 0 (neutral) and toward the opponent. Same tick (T0+48) and late (T0+T_atk).
                for (const int hold : {0, toward}) {
                    PState s = s0;
                    s.grounded = true;
                    s.holdX = hold;
                    jumpPath(s, *world_, 56, jp);
                    for (PathPt& p : jp) p.tMs += T0;
                    const int nFace = hold != 0 ? hold : me.facing;
                    // Same tick: Dir(A)+Jump+Light; since A is the held direction, hold 0 -> neutral, hold direction -> side.
                    // Down + Jump drops through a soft platform: a down air attack only with a late jump.
                    tryAir(airAt(Entry::Jump, jp, T0 + 48.0, hold, 48.0), hold, hold == 0, hold != 0, false, nFace);
                    for (const double T : jumpLateMs_) {
                        tryAir(airAt(Entry::JumpLate, jp, T0 + T, hold, T), 0, true, true, true, nFace);
                    }
                }
                // c) Dash-jump + air attack (dash_jump_air table, attack T0+48).
                if (entryOn_ && dashOkNow_ && safeOpen && toward == me.facing) {
                    const auto dj = pathFromTable(*entries_.get("dash_jump_air"), toward, 48.0);
                    tryAir(airAt(Entry::DashJump, dj, T0 + 48.0, toward, 48.0), 0, true, true, true, toward);
                }
            } else {
                // d) Air jump (above the stage, if a jump is left): same tick, attack T0+48.
                if (me.airJumpsUsed >= 0 && me.airJumpsUsed < 2 && groundBelow(*world_, me.x, me.y)) {
                    for (const int hold : {0, toward}) {
                        PState s = s0;
                        s.grounded = false;
                        s.holdX = hold;
                        jumpPath(s, *world_, 56, jp);
                        for (PathPt& p : jp) p.tMs += T0;
                        tryAir(airAt(Entry::AirJump, jp, T0 + 48.0, hold, 48.0), hold, hold == 0, hold != 0, false,
                               hold != 0 ? hold : me.facing);
                    }
                }
                // e) Fast fall + DAir: Down is pressed now (T0 = +16), fast fall T0+48, DAir T0+64.
                if (me.velKnown && me.vy >= -38.0 * 24.0 && groundBelow(*world_, me.x, me.y)) {
                    PState s = toPState(me);
                    s.impVx = s.impVy = 0.0;
                    std::vector<PathPt> a, b2;
                    predictPath(s, *world_, 4, a);  // +16..+64: no fast fall yet
                    if (!a.empty()) {
                        PState f = s;
                        f.x = a.back().x;
                        f.y = a.back().y;
                        f.vx = a.back().vx;
                        f.vy = a.back().vy;
                        f.grounded = a.back().grounded;
                        f.fastFall = true;
                        predictPath(f, *world_, 52, b2);
                        for (PathPt p : b2) {
                            p.tMs += a.back().tMs;
                            a.push_back(p);
                        }
                        tryAir(airAt(Entry::FastFall, a, 80.0, 0, 64.0), 0, false, false, true, me.facing);
                    }
                }
            }
        }
    }
    if (!simOn_ && (best == nullptr || !bestKill) && dashOkNow_ && safeOpen && extraMs <= 0.0 && !inAir &&
        me.facingKnown) {
        const int dir = sgn(opp.x - me.x);
        if (dir != 0 && dir == me.facing) {
            for (const Move* m : list) {
                if (m->kind == "Recovery" || m->kind == "GroundPound" || m->air()) continue;
                if (m->heavy() && win.open == Open::OppDodgeEnd) continue;
                const EffReach* er = mt.reach(m->power);
                if (er == nullptr || er->dashFirst <= 0.0 || er->dashFirstMs <= 0.0) continue;
                const double tHit = dirLeadMs_ + 48.0 + er->dashFirstMs;
                if (tHit < win.minT || tHit > win.maxT) continue;
                double rx = 0, ry = 0;
                if (!fitsDash(*m, *er, tHit, me, opp, dir, rx, ry)) continue;
                double need = -1.0;
                const bool kill = killOf(*m, dir, tHit, need);
                if (direct != nullptr && !kill) continue;  // with a ground move available the dash is only for KO
                const double sc = comboScore(*m);
                if (!better(*m, tHit, kill, sc)) continue;
                bestKill = kill;
                bestNeed = need;
                bestScore = sc;
                bestLearned = false;
                bestSim = false;
                bestLate = false;
                best = m;
                bestFace = dir;
                bestRx = rx;
                bestRy = ry;
                bestT = tHit;
            }
            viaDash = best != direct;
        }
    }
    if (quickLockedNow && !quickLockPrev_) {
        ++quickLockSkips_;
        LOGI("  [bot] fast repeat lock: previous power %u ended +%.0f ms ago, unprocessed repeat move dropped%s",
             ownEndPower_, now - ownEndMs_, best == nullptr ? " (no other suitable move)" : "");
    }
    quickLockPrev_ = quickLockedNow;
    if (best == nullptr && bookBlockedN > 0 && now - moveBookLogMs_ > 1000.0) {
        moveBookLogMs_ = now;
        ++moveBookBlockNoAtk_;
        LOGI("  [bot] book: [%s] no attack, filtered: %s | weapon=%s opp dx=%.0f dy=%.0f", openName(win.open),
             bookDiag.c_str(), me.weapon.c_str(), opp.x - me.x, opp.y - me.y);
    }
    if (best == nullptr) {
        // v8.21: there was a candidate but it did not hold in the second opponent model (robust sim rejection); counted once per opening.
        if (simRobust_ && robustSeen_ && !robustPrev_) ++robustRejAll_;
        robustPrev_ = simRobust_ && robustSeen_;
        simRobust_ = false;
        return false;
    }
    robustPrev_ = false;
    simRobust_ = false;
    if (bait) {
        lastDodgeBaitMs_ = now;
        ++baitTries_;
        baitWatchUntil_ = now + 300.0;
        baitWatchSeen_ = false;
    }
    const bool bestSpecial = best->kind == "Recovery" || best->kind == "GroundPound";
    const Act key = (best->heavy() || bestSpecial) ? Act::Heavy : Act::Light;
    int dx = 0, dy = 0;
    if (best->side()) {
        dx = bestFace;
    } else if (best->down() || best->kind == "GroundPound") {
        dy = -1;
    }
    if (bestSpecial && !bestKill && best->kind == "GroundPound") {
        ++gpPunishPicks_;  // v8.30 GroundPound punish without KO
    } else if (bestSpecial) {
        ++finisherTries_;
        if (best->kind == "Recovery") lastRecoveryMs_ = now;
    }
    if (bestKill && bestT > killMaxHitMs_ && !win.locked && !win.killOnly) ++killPunishSlow_;
    const bool needDir = dx != 0 || dy != 0;
    // v8.49 legit: sample of the human reaction delay before an attack
    const double reactDelay = humanJitterMs();
    double pressAt = now + reactDelay + (needDir ? dirLeadMs_ : 0.0);
    if (bestEntry == Entry::Dash) viaDash = true;
    // Key sequences: config/bot_entry_paths.csv SECTION A. First press at now + dirLead (T0 = +16).
    const double p0 = now + reactDelay + dirLeadMs_;
    switch (bestEntry) {
        case Entry::Jump:
        case Entry::AirJump:
            // Dir(A) + Jump + Light in the same sample: Jump has priority, the attack is buffered, air attack at T0+48.
            pad.setDir(dx, dy);
            pad.tap(Act::Jump, p0, tapMs_);
            pressAt = p0;
            pad.tap(key, pressAt, tapMs_);
            commitDx_ = dx;
            commitDy_ = dy;
            commitUntil_ = pressAt + tapMs_ + 25.0;
            lastJumpMs_ = now;
            break;
        case Entry::JumpLate:
            // Jump (path direction held), attack direction ~1 sample before T_atk, attack at T0+T_atk.
            pad.setDir(bestHold, 0);
            pad.tap(Act::Jump, p0, tapMs_);
            pressAt = p0 + bestLateRel;
            pad.tap(key, pressAt, tapMs_);
            commitDx_ = bestHold;
            commitDy_ = 0;
            commitUntil_ = pressAt - 20.0;
            commit2Dx_ = dx;
            commit2Dy_ = dy;
            commit2Until_ = pressAt + tapMs_ + 25.0;
            lastJumpMs_ = now;
            break;
        case Entry::DashJump:
            // Dir(forward)+Dodge, Jump T0+16 (buffered during the dash lock, T0+32 unprepared), attack direction + Light ~T0+40.
            dash(now, bestHold, pad);
            pad.tap(Act::Jump, p0 + 16.0, tapMs_);
            pressAt = p0 + 40.0;
            pad.tap(key, pressAt, tapMs_);
            commit2Dx_ = dx;
            commit2Dy_ = dy;
            commit2Until_ = pressAt + tapMs_ + 25.0;
            lastJumpMs_ = now;
            ++dashJumps_;
            break;
        case Entry::FastFall:
            // Down now (fast fall T0+48), DAir Light +64 (Down stays held).
            pad.setDir(0, -1);
            pressAt = now + 64.0;
            pad.tap(key, pressAt, tapMs_);
            commitDx_ = 0;
            commitDy_ = -1;
            commitUntil_ = pressAt + tapMs_ + 25.0;
            break;
        case Entry::Dash:
        case Entry::Direct:
        case Entry::Count:
            if (viaDash) {
                // Stage 1: direction + Dodge (dash), the direction is held ~1 tick after the Dodge tick too.
                // Stage 2: attack direction (side: dash direction, neutral: empty, down: down) until the attack press ends.
                dash(now, bestFace, pad);
                pressAt = p0 + 40.0;
                pad.tap(key, pressAt, tapMs_);
                commit2Dx_ = dx;
                commit2Dy_ = dy;
                commit2Until_ = pressAt + tapMs_ + 25.0;
                ++dashAttacks_;
            } else if (assist_ && bestTurn) {
                // v8.61 automatic turn: the user's held direction keys (if any) are shown to the game as released, direction toward
                // the opponent + attack; the direction is released after the attack press, the user's keys are pressed again.
                // v8.62: even if the user is not pressing at that moment, movement keys (direction + up + jump) are swallowed during the turn.
                if (guard_ != nullptr && guard_->running() && !guard_->suppressing()) {
                    const auto held = guard_->beginSuppress(true);
                    for (const auto vk : held) input::sendKey(vk, false);
                    assistGuarded_ = true;
                    assistGuardFromMs_ = now;
                    assistGuardStartMs_ = -1.0;
                } else if (assistGuarded_) {
                    assistGuardFromMs_ = now;  // consecutive turns: the duration is counted from the new press
                    assistGuardStartMs_ = -1.0;
                }
                pad.setDir(bestFace, 0);
                pressAt = now + dirLeadMs_;
                pad.tap(key, pressAt, tapMs_);
                assistDirUntil_ = pressAt + tapMs_ + 25.0;
                ++assistTurns_;
            } else if (assist_ && bestAutoDown) {
                // v8.57 assist: down attack in the air, the user is not holding a direction: down comes from us, attack after dirLead.
                pad.setDir(0, -1);
                pressAt = now + dirLeadMs_;
                pad.tap(key, pressAt, tapMs_);
                assistDirUntil_ = pressAt + tapMs_ + 25.0;
            } else if (assist_) {
                // v8.55 assist: the direction is with the user, only the attack key. v8.56: no reaction delay, immediately.
                pressAt = now;
                pad.tap(key, pressAt, tapMs_);
            } else {
                pad.setDir(dx, dy);
                pad.tap(key, pressAt, tapMs_);
                commitDx_ = dx;
                commitDy_ = dy;
                commitUntil_ = pressAt + tapMs_ + 25.0;
            }
            break;
    }
    ++entryTries_[static_cast<int>(bestEntry)];
    lastAttackMs_ = now;
    if (win.open == Open::Bait) lastBaitMs_ = now;
    ++attacks_;
    ++byOpen_[win.open].first;
    char b[440];
    char pre[48] = "";
    if (viaDash && bestEntry == Entry::Direct) {
        std::snprintf(pre, sizeof(pre), "DASH + ");
    } else if (bestEntry == Entry::JumpLate) {
        std::snprintf(pre, sizeof(pre), "JUMP-LATE(%.0f) + ", bestLateRel);
    } else if (bestEntry != Entry::Direct) {
        std::snprintf(pre, sizeof(pre), "%s + ", entryName(bestEntry));
    }
    std::snprintf(b, sizeof(b), "%s%s%s%s (power %u, %d frames, hit +%.0f ms, reach %.0f..%.0f) target fx=%.0f ry=%.0f",
                  pre, best->kind.c_str(), best->sig.empty() ? "" : " ", best->sig.c_str(),
                  best->power, best->frame, bestT, best->hasXmin ? best->xmin : 0.0, best->reach, bestRx * bestFace,
                  bestRy);
    if (comboCtx) {
        const ComboStat* st = book_.find(me.weapon, lastOwnHitPower_, best->power);
        char cb[140];
        std::snprintf(cb, sizeof(cb), " | combo %s -> (book %d/%d, cpu %d, score %.2f%s)", lastOwnHitKind_.c_str(),
                      st != nullptr ? st->hits : 0, st != nullptr ? st->tries : 0, st != nullptr ? st->cpuSeen : 0,
                      bestScore, bestLearned ? ", LEARNED POSITION" : "");
        std::strncat(b, cb, sizeof(b) - std::strlen(b) - 1);
    }
    if (bestSim) {
        ++simAttacks_;
        if (bestLate) ++simLateAttacks_;
        char sb[96];
        std::snprintf(sb, sizeof(sb), " | sim%s%s", bestLate ? " (next active frame)" : "",
                      oppPathTrust_ ? " physics path" : (opp.grounded ? " constant velocity" : " air path"));
        std::strncat(b, sb, sizeof(b) - std::strlen(b) - 1);
    }
    if (bestKill) {
        ++killTries_;
        char kb[96];
        std::snprintf(kb, sizeof(kb), " | KO: opponent damage %.0f >= threshold %.0f + %.0f", opp.damage, bestNeed, killMargin_);
        std::strncat(b, kb, sizeof(b) - std::strlen(b) - 1);
    } else if (killSlowNow > 0) {
        ++killSlow_;
        char kb[96];
        std::snprintf(kb, sizeof(kb), " | KO move existed but hit > %.0f ms: no priority given", killMaxHitMs_);
        std::strncat(b, kb, sizeof(b) - std::strlen(b) - 1);
    }
    const bool bestStarter = !bestKill && isStarter(*best);
    if (bestStarter) {
        ++starterPicks_;
        const AdvStat* a = adv_.find(me.weapon, best->power);
        char sb[96];
        std::snprintf(sb, sizeof(sb), " | combo starter (avg advantage %+.0f ms, n=%d)", a != nullptr ? a->mean() : 0.0,
                      a != nullptr ? a->n : 0);
        std::strncat(b, sb, sizeof(b) - std::strlen(b) - 1);
    }
    own_ = OwnAtk{};
    own_.starter = bestStarter;
    if (ownEndPower_ != 0 && pressAt - ownEndMs_ < quickWinMs_) own_.quickPrev = ownEndPower_;
    own_.active = true;
    own_.pressMs = pressAt;
    own_.instBefore = me.attackInst;
    own_.open = win.open;
    own_.label = b;
    own_.key = key;
    own_.dx = dx;
    own_.dy = dy;
    own_.dash = viaDash;
    own_.kill = bestKill;
    if (bait && bestKill) ++killBaitPicks_;  // v8.39 KO on bait (applied attack)
    own_.power = best->power;
    own_.kind = best->kind + (best->sig.empty() ? "" : "/" + best->sig);
    own_.weapon = me.weapon;
    own_.learned = bestLearned;
    if (assist_ && !assistLiveFile_.empty()) {
        // v8.63 live recording: the same raw fields as tools/train_assist_live.py.
        char lr[320];
        const bool oppDodging = opp.dodgeKnown && opp.dodging;
        std::snprintf(lr, sizeof(lr), "%lld,%.0f,%s,%s,%u,%s,%.0f,%.0f,%.0f,%d,%d,%d,%s,%.3f,%.3f,%.3f", assistSession_,
                      now, me.weapon.c_str(), best->heavy() ? "Sig" : best->kind.c_str(), best->power,
                      liveWinName(win.open, assistFreeWin_, oppDodging), bestT, bestRx * bestFace, bestRy,
                      extraMs > 0.0 ? 1 : 0, bestTurn ? 1 : 0, bestLate ? 1 : 0,
                      bestSim ? (oppPathTrust_ ? "physics path" : (opp.grounded ? "constant velocity" : "air path")) : "?",
                      assistLastP_, assistLastLive_, assistFreeWin_ ? assistDodgeRate() : -1.0);
        own_.liveRow = lr;
    }
    if (moveBookLearn_ && !opp.cpu && !me.weapon.empty() && (serbestWin || kilitliWin)) {
        own_.bookKind = best->kind;
        own_.bookCls = serbestWin ? "free" : "locked";
        own_.bookDist = bookDist;
        own_.bookMs = now;
    }
    if (bookBlockedN > 0) ++moveBookBlockAtk_;
    own_.sim = bestSim;
    own_.simLate = bestLate;
    own_.entry = static_cast<int>(bestEntry);
    {
        const int f = bestFace != 0 ? bestFace : 1;
        own_.fx0 = (opp.x - me.x) * f;
        own_.ry0 = opp.y - me.y;
    }
    if (comboCtx) {
        own_.comboPrev = lastOwnHitPower_;
        own_.comboPrevKind = lastOwnHitKind_;
        own_.comboGap = now - ownHitMs_;
        if (bestLearned) ++comboLearned_;
    }
    note = std::string("[") + openName(win.open) + "] " + (win.why.empty() ? "" : win.why + ": ") + b + " #" +
           std::to_string(attacks_);
    if (koCapN > 0) {
        ++koPicksInRange_;
        if (!bestKill) {
            ++koMissPicks_;
            note += " | KO rejected: " + (koDiag.empty() ? std::string("no reason (entry path sim has no hit)") : koDiag);
            note += koJumpTried ? " (jump entry tried, KO did not hold)" : " (jump entry not tried)";
        }
    }
    if (bookBlockedN > 0) note += " | book dropped: " + bookDiag;
    return true;
}

bool Brain::assistStep(double now, const Body& me, const Body& opp, const World& w, const MoveTable& mt,
                       const SelfDodge& sd, Pad& pad, int hx, int hy, std::string& note) {
    trackOpp(now, me, opp);
    trackOwnAttack(now, me, opp);
    trackSelf(now, me, mt);
    moveBookResolve(now, false);
    stageL_ = w.stageL;
    stageR_ = w.stageR;
    world_ = &w;
    dashOkNow_ = false;
    // v8.63 opponent dodge rate (this opponent): the open measurement closes with a dodge or when assist_dodge_probe_ms elapses.
    if (opp.obj != assistRateObj_) {
        assistRateObj_ = opp.obj;
        assistProbeN_ = assistProbeDodge_ = 0;
        assistProbeT0_ = -1.0;
    }
    if (assistProbeT0_ >= 0.0) {
        const bool dodged = opp.dodgeKnown && opp.dodging;
        if (dodged || now - assistProbeT0_ > assistProbeMs_) {
            ++assistProbeN_;
            if (dodged) ++assistProbeDodge_;
            assistProbeT0_ = -1.0;
            if (assistProbeN_ <= 3 || assistProbeN_ % 10 == 0) {
                LOGI("  [assist] opponent dodge rate (free + in range): %d/%d dodge -> %.2f (prior included)",
                     assistProbeDodge_, assistProbeN_, assistDodgeRate());
            }
        }
    }
    if (me.weapon.empty()) return false;
    // v8.56 diagonal measurement: an attack started by the user (not our press), which type it fell into while side + down were held.
    // The first power of the new sample is the root power.
    if (me.attackInst != 0 && me.attackInst != assistSeenInst_) {
        assistSeenInst_ = me.attackInst;
        // v8.58: is the attack started by our press the power we picked? (if different, the direction / state was read wrongly)
        if (own_.inst == me.attackInst && own_.power != 0 && me.attack != 0 && me.attack != 0xFFFFFFFFu) {
            if (me.attack == own_.power) {
                ++assistSame_;
            } else {
                ++assistDiff_;
                const Move* gm = mt.byPower(me.attack);
                LOGI("  [assist] MISMATCH: picked %s (power %u), in-game power %u (%s) | held direction x=%d y=%d | %d/%d matched",
                     own_.kind.c_str(), own_.power, me.attack, gm != nullptr ? gm->kind.c_str() : "?", hx, hy,
                     assistSame_, assistSame_ + assistDiff_);
            }
        }
        // v8.59: who pressed does not matter (the assist's diagonal press is a measurement too); counter + majority.
        if (hx != 0 && hy < 0 && me.attack != 0 && me.attack != 0xFFFFFFFFu) {
            if (const Move* am = mt.byPower(me.attack)) {
                const bool sp = am->kind == "Recovery" || am->kind == "GroundPound";
                const int k = am->side() ? 1 : ((am->down() || am->kind == "GroundPound") ? 0 : -1);
                if (k >= 0) {
                    int* dn = assistDiagN_[me.grounded ? 0 : 1][(am->heavy() || sp) ? 1 : 0];
                    ++dn[k];
                    LOGI("  [assist] diagonal measurement: %s %s, side + down held -> %s | in this state side %d / down %d",
                         me.grounded ? "ground" : "air", (am->heavy() || sp) ? "heavy" : "light", am->kind.c_str(),
                         dn[1], dn[0]);
                }
            }
        }
    }
    // Do not press while my dodge / stun is going (the game does not process it).
    if ((sd.ok && sd.active) || me.state != 0 || me.hitstun) return false;
    if (own_.active && own_.inst == 0) return false;  // our last press has not started an attack yet
    if (assistGapMs_ > 0.0 && now - lastAttackMs_ < assistGapMs_) return false;
    if (opp.state != 0 && opp.state != 6) return false;  // KO / spawn
    if (!me.facingKnown) return false;
    // v8.56 combo buffer: when <= combo_buffer_lead_ms is left until my (or the bot's) attack ends, the follow-up is pressed now;
    // the game buffers it, the follow-up starts as soon as my attack ends. Once per attack sample.
    double extra = 0.0;
    if (me.attackInst != 0) {
        const double rem = ownRemainMs(now, me, mt);
        if (!comboBufOn_ || rem < 0.0 || rem > comboBufLeadMs_ || assistBufInst_ == me.attackInst) return false;
        extra = std::max(1.0, rem - 16.0);
    } else if (sd.ownAttack) {
        return false;
    }
    assistHx_ = hx;
    assistHy_ = hy;
    assistHold_ = true;
    pathNow_ = -1.0;  // v8.59: the path prediction is rebuilt this round with the user's direction
    struct HoldReset {  // the flag is cleared on every exit (including an early return)
        Brain* b;
        ~HoldReset() {
            b->assistHold_ = false;
            b->pathNow_ = -1.0;
        }
    } holdReset{this};
    // v8.56: the opening is only for the label and the earliest hit; we do not wait because the opponent's dodge is ready, no KO-only / bait.
    // If the opponent is dodging right now (invulnerable), the hit must come after the dodge ends.
    Window win = findOpening(now, me, opp, w, mt, false, true);
    assistFreeWin_ = false;
    assistFreeThreat_ = false;
    if (win.open == Open::None || win.open == Open::Bait || win.open == Open::DodgeBait) {
        if (!assistFree_ && win.open == Open::None) return false;
        win = Window{};
        win.open = Open::NoDodge;
        win.why = "assist: opponent free";
        assistFreeWin_ = !(opp.dodgeKnown && opp.dodging);
        if (opp.dodgeKnown && opp.dodging) {
            if (opp.dodgeLen == 0 || opp.dodgeEl < 0.0) return false;
            win.minT = std::max(0.0, static_cast<double>(opp.dodgeLen) - opp.dodgeEl) + 16.0;
            win.why = "assist: opponent dodge ending";
        }
    }
    win.killOnly = false;
    win.maxT = assistMaxHitMs_ > 0.0 ? assistMaxHitMs_ : 1200.0;
    if (win.maxT <= win.minT) return false;
    assist_ = true;
    assistHx_ = hx;
    assistHy_ = hy;
    const std::uint32_t curInst = me.attackInst;
    const bool hit = tryAttack(now, me, opp, mt, pad, win, extra, note);
    assist_ = false;
    assistHold_ = false;
    pathNow_ = -1.0;
    // v8.63: free + dodge ready + we had a hit candidate -> dodge rate measurement (whether we press or not).
    if (assistFreeWin_ && assistFreeThreat_ && opp.dodgeKnown && !opp.dodging && assistProbeT0_ < 0.0 &&
        now - assistLastProbeMs_ > 400.0) {
        assistProbeT0_ = now;
        assistLastProbeMs_ = now;
    }
    if (hit) {
        ++assistPicks_;
        if (assistDirUntil_ > 0.0 && pad.dirX() != 0) note += assistGuarded_ ? " | TURN (movement keys overridden)" : " | TURN";
        if (assistLastLive_ >= 0.0) {
            char pb[80];
            if (assistFreeWin_) {
                std::snprintf(pb, sizeof(pb), " | live %.2f (free, opponent dodge rate %.2f)", assistLastLive_,
                              assistDodgeRate());
            } else {
                std::snprintf(pb, sizeof(pb), " | live %.2f", assistLastLive_);
            }
            note += pb;
        }
        if (assistLastP_ >= 0.0) {
            char pb[48];
            std::snprintf(pb, sizeof(pb), " | prob %.2f", assistLastP_);
            note += pb;
        }
        if (curInst != 0) {
            assistBufInst_ = curInst;
            note = "[buffer] " + note;
        }
    }
    return hit;
}

void Brain::assistRelease(double now, Pad& pad) {
    if (assistDirUntil_ > 0.0 && now >= assistDirUntil_) {
        pad.setDir(0, 0);
        assistDirUntil_ = 0.0;
    }
    if (!assistGuarded_) return;
    // v8.62: did the attack start in the game (trackOwnAttack: own_.inst) or was the press not processed (own_ closed).
    if (assistGuardStartMs_ < 0.0 && (!own_.active || own_.inst != 0)) assistGuardStartMs_ = now;
    const bool done = now >= 1.0e17 || now - assistGuardFromMs_ >= assistTurnCapMs_ ||
                      (assistGuardStartMs_ >= 0.0 && now - assistGuardStartMs_ >= assistTurnHoldMs_);
    if (!done) return;
    assistGuarded_ = false;
    assistGuardStartMs_ = -1.0;
    pad.setDir(0, 0);
    assistDirUntil_ = 0.0;
    // After the suppression ends, movement keys that are still physically held are pressed again.
    if (guard_ != nullptr && guard_->suppressing()) {
        const auto still = guard_->endSuppress();
        for (const auto vk : still) input::sendKey(vk, true);
    }
}

const char* Brain::liveWinName(Open o, bool freeWin, bool oppDodging) {
    if (freeWin) return "free";
    switch (o) {
        case Open::NoDodge: return oppDodging ? "dodgeend" : "cooldown";
        case Open::EndLag: return "endlag";
        case Open::OppDodgeEnd: return "dodgeend";
        case Open::OffStage: return "offstage";
        case Open::Counter: return "counter";
        case Open::Follow: return "follow";
        case Open::Stun: return "stunned";
        default: return "cooldown";
    }
}

double Brain::assistLiveProb(const Move& m, double tHit, double fx, double ry, const char* winName, bool tampon,
                             bool turn, bool late, const char* sim) const {
    // Features are the same definition / scale as tools/train_assist_live.py feats(). The "free" / "cooldown" window is the baseline.
    auto w = [&](const std::string& n) {
        const auto it = assistLiveW_.find(n);
        return it == assistLiveW_.end() ? 0.0 : it->second;
    };
    const std::string k = m.heavy() ? std::string("Sig") : m.kind;
    const std::string sn = sim != nullptr ? sim : "?";
    const double tP = tHit / 100.0, afx = std::fabs(fx) / 100.0;
    const double z = w("bias") + w("tP") * tP + w("tP2") * tP * tP + w("afx") * afx + w("afx2") * afx * afx +
                     w("ary") * std::fabs(ry) / 100.0 + w("buffer") * (tampon ? 1.0 : 0.0) +
                     w("turn") * (turn ? 1.0 : 0.0) + w("late") * (late ? 1.0 : 0.0) +
                     w("sim_const") * (sn == "constant velocity" ? 1.0 : 0.0) + w("sim_phys") * (sn == "physics path" ? 1.0 : 0.0) +
                     w(std::string("w_") + winName) + w("k_" + k);
    return 1.0 / (1.0 + std::exp(-z));
}

void Brain::assistLiveWrite(const std::string& row, const char* res) const {
    if (assistLiveFile_.empty()) return;
    bool fresh = true;
    {
        std::ifstream t(assistLiveFile_);
        fresh = !t.good();
    }
    std::ofstream f(assistLiveFile_, std::ios::app);
    if (!f) return;
    if (fresh) f << "session,time_ms,weapon,kind,power,window,t,fx,ry,buffer,turn,late,sim,simp,livep,dodge_rate,result\n";
    f << row << ',' << res << '\n';
}

double Brain::assistProb(const Move& m, double tHit, bool robust, bool inAir, const Body& me, const Body& opp,
                         double rx, double ry) const {
    // Features are the same definition / scale as tools/train_assist_model.py feats().
    auto w = [&](const std::string& n) {
        const auto it = assistW_.find(n);
        return it == assistW_.end() ? 0.0 : it->second;
    };
    const std::string k = m.kind.find("Sig") != std::string::npos ? std::string("Sig") : m.kind;
    const double tP = tHit / 100.0;
    const double ovx = opp.velKnown ? opp.vx : 0.0, ovy = opp.velKnown ? opp.vy : 0.0;
    const double mvx = me.velKnown ? me.vx : 0.0, mvy = me.velKnown ? me.vy : 0.0;
    double z = w("bias") + w("tP") * tP + w("tP2") * tP * tP + w("robust") * (robust ? 1.0 : 0.0) +
               w("me_air") * (inAir ? 1.0 : 0.0) + w("opp_ground") * (opp.grounded ? 1.0 : 0.0) +
               w("opp_attacking") * (opp.attack != 0 ? 1.0 : 0.0) + w("opp_stunned") * (opp.hitstun ? 1.0 : 0.0) +
               w("opp_dodge_ready") * ((!opp.dodgeCd && !opp.dodging) ? 1.0 : 0.0) +
               w("opp_cpu") * (opp.cpu ? 1.0 : 0.0) + w("adx") * std::fabs(opp.x - me.x) / 100.0 +
               w("dy") * (opp.y - me.y) / 100.0 + w("arx") * std::fabs(rx) / 100.0 + w("ary") * std::fabs(ry) / 100.0 +
               w("opp_speed") * std::hypot(ovx, ovy) / 1000.0 + w("me_speed") * std::hypot(mvx, mvy) / 1000.0 +
               w("k_" + k);
    return 1.0 / (1.0 + std::exp(-z));
}

void Brain::assistEval(double now, const Body& me, const Body& opp, const World& w, const MoveTable& mt,
                       const std::vector<PathPt>& meTrue, const std::vector<PathPt>& oppTrue,
                       const std::vector<std::uint8_t>& oppDodge, std::string& out) {
    world_ = &w;
    stageL_ = w.stageL;
    stageR_ = w.stageR;
    const auto list = mt.movesFor(me.weapon, mt.heroName(me.heroId));
    if (list.empty() || oppTrue.empty()) return;
    const bool inAir = !me.grounded;
    pathNow_ = -1.0;
    buildPaths(now, me, opp);
    const std::vector<PathPt> mOpp = oppPath_, mMe = mePath_;
    const bool mTrust = oppPathTrust_;
    const double horizon = oppTrue.back().tMs;
    auto dodgeAt = [&](double t) {
        for (std::size_t i = 0; i < oppTrue.size(); ++i) {
            if (oppTrue[i].tMs >= t) return i < oppDodge.size() && oppDodge[i] != 0;
        }
        return false;
    };
    const int toward = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : (me.facing != 0 ? me.facing : 1);
    for (const Move* m : list) {
        const bool special = m->kind == "Recovery" || m->kind == "GroundPound";
        if (special) {
            if (!inAir) continue;
        } else if (m->heavy()) {
            if (inAir) continue;
        } else if (m->air() != inAir) {
            continue;
        }
        const std::vector<HitFrame>* fr = hit_.frames(m->power);
        if (fr == nullptr || fr->empty()) continue;
        const int face = m->side() ? toward : (me.facing != 0 ? me.facing : 1);
        const double tA = 16.0;
        const bool run = !inAir && me.velKnown && me.vx * face >= 500.0 && m->side();
        double rx = 0, ry = 0;
        bool late = false;
        // Prediction: the live assist's path model (assuming no direction is held).
        oppPath_ = mOpp;
        mePath_ = mMe;
        oppPathTrust_ = mTrust;
        Approach ap = directApproach(tA, me);
        ap.clipFloor = m->kind == "GroundPound";
        simRobust_ = false;
        const double tP = simHitFrom(*fr, ap, opp, face, run, 0.0, tA + 1200.0, rx, ry, late);
        const double prx = rx, pry = ry;
        double tR = -1.0;
        if (tP >= 0.0) {
            simRobust_ = true;
            tR = simHitFrom(*fr, ap, opp, face, run, 0.0, tA + 1200.0, rx, ry, late);
            simRobust_ = false;
        }
        // Actual: the future in the recording (two bodies). Contact does not count while the opponent is dodging.
        oppPath_ = oppTrue;
        mePath_ = meTrue;
        oppPathTrust_ = true;
        Approach at = directApproach(tA, me);
        at.clipFloor = ap.clipFloor;
        const double tMaxT = std::min(tA + 1200.0, horizon);
        double tT = -1.0, tMin = 0.0;
        bool dodged = false;
        for (int it = 0; it < 8; ++it) {
            const double t = simHitFrom(*fr, at, opp, face, run, tMin, tMaxT, rx, ry, late);
            if (t < 0.0) break;
            if (dodgeAt(t)) {
                dodged = true;
                tMin = t + 1.0;
                continue;
            }
            tT = t;
            break;
        }
        const double need = opp.damage >= 0.0 ? killNeed(*m, opp, mt, face) : -1.0;
        char b[420];
        std::snprintf(b, sizeof(b),
                      "%.1f,%s,%u,%s,%d,%d,%d,%.0f,%.0f,%.0f,%d,%.0f,%.0f,%.0f,"
                      "%.1f,%.1f,%.0f,%.0f,%.0f,%.0f,%d,%d,%d,%d,%d,%d,%u,%.0f,%.0f,%d,%.4f\n",
                      now, me.weapon.c_str(), m->power, m->kind.c_str(), inAir ? 1 : 0, face, m->frame, tP, tR, tT,
                      dodged ? 1 : 0, horizon, prx, pry, opp.x - me.x, opp.y - me.y, me.vx, me.vy, opp.vx, opp.vy,
                      opp.grounded ? 1 : 0, opp.dodging ? 1 : 0, opp.dodgeCd ? 1 : 0, opp.hitstun ? 1 : 0,
                      opp.state, opp.cpu ? 1 : 0, opp.attack, opp.damage, need, me.facing,
                      tP >= 0.0 && !assistW_.empty() ? assistProb(*m, tP, tR >= 0.0, inAir, me, opp, prx, pry) : -1.0);
        out += b;
    }
    oppPath_ = mOpp;
    mePath_ = mMe;
    oppPathTrust_ = mTrust;
    pathNow_ = -1.0;
}

void Brain::trackSelf(double now, const Body& me, const MoveTable& mt) {
    if (me.attackInst == 0) {
        if (myPhInst_ != 0) {
            myAtkEndMs_ = now;
            // Measured duration of the last phase (when it ends on a hit it may be shorter than the table total): used in later buffering
            // instead of the table. An attack cut off by being hit does not count.
            const double len = now - myPhStartMs_;
            const PowerInfo* p = mt.power(myPhPower_);
            if (p != nullptr && !p->charge && p->rest == 0 && !me.hitstun && me.state == 0 && len > 16.0 &&
                len < 1500.0) {
                const auto it = ownPhaseLen_.find(myPhPower_);
                const double tab = p->total * 16.0;
                if (ownPhaseLog_ && ownPhaseLogged_ < 60 && std::fabs(len - tab) > 24.0 &&
                    (it == ownPhaseLen_.end() || std::fabs(it->second - len) > 24.0)) {
                    ++ownPhaseLogged_;
                    LOGI("  [phase-me] power %u last phase: table %.0f ms, measured %.0f ms", myPhPower_, tab, len);
                }
                ownPhaseLen_[myPhPower_] = it == ownPhaseLen_.end() ? len : 0.5 * (it->second + len);
            }
        }
        myPhInst_ = 0;
        myPhPower_ = 0;
        return;
    }
    if (me.attackInst != myPhInst_ || me.attack != myPhPower_) {
        if (ownPhaseLog_ && me.attackInst == myPhInst_ && myPhPower_ != 0) {
            LOGI("  [phase-me] attack %u: power %u -> %u (previous phase %.0f ms)", me.attackInst, myPhPower_, me.attack,
                 now - myPhStartMs_);
        }
        myPhInst_ = me.attackInst;
        myPhPower_ = me.attack;
        myPhStartMs_ = now;
    }
}

double Brain::ownRemainMs(double now, const Body& me, const MoveTable& mt) const {
    if (me.attackInst == 0 || me.attackInst != myPhInst_) return -1.0;
    const PowerInfo* p = mt.power(myPhPower_);
    if (p == nullptr || p->charge) return -1.0;
    const double el = now - myPhStartMs_;
    if (p->first >= 0 && el <= (p->last + 1) * 16.0) return -1.0;  // damage frames are still going in this phase
    if (p->chainFirst >= 0) return -1.0;                             // there is more damage in the chain
    const auto it = ownPhaseLen_.find(myPhPower_);
    const double len = (p->rest == 0 && it != ownPhaseLen_.end()) ? it->second : p->total * 16.0;
    return std::max(0.0, len - el) + p->rest * 16.0;
}

bool Brain::advOf(const std::string& weapon, std::uint32_t power, double& ms) const {
    const AdvStat* a = adv_.find(weapon, power);
    if (a != nullptr && a->n >= starterMinN_) {
        ms = a->mean();
        return true;
    }
    const auto it = advPrior_.find({weapon, power});
    if (it == advPrior_.end()) return false;
    ms = it->second;
    return true;
}

void Brain::trackOwnAttack(double now, const Body& me, const Body& opp) {
    // v8.26: the hit advantage of a buffered follow-up attack is measured when the attack really ends (if the opponent is still
    // carrying that hit; not measured if the follow-up hit).
    if (advPendInst_ != 0 && me.attackInst != advPendInst_) {
        if (advOn_ && advPendPower_ != 0 && !advPendWeapon_.empty() && opp.hitBy && *opp.hitBy == advPendInst_ &&
            opp.gameNow != 0 && opp.stunEnd != 0 && opp.stunFromTimer) {
            const double r = clockDiff(opp.stunEnd, opp.gameNow);
            if (r > -3000.0 && r < 3000.0) {
                const bool st = opp.hitstun || opp.state == 6;
                const double adv = st ? std::max(r, 0.0) : std::min(r, 0.0);
                adv_.add(advPendWeapon_, advPendPower_, advPendKind_, adv);
                ++advSamples_;
                const AdvStat* a = adv_.find(advPendWeapon_, advPendPower_);
                LOGI("  [bot] advantage: %s %s (power %u) ended, opponent stun %+.0f ms | avg %+.0f ms (n=%d, %.0f..%.0f)",
                     advPendWeapon_.c_str(), advPendKind_.c_str(), advPendPower_, adv, a->mean(), a->n, a->mn, a->mx);
            }
        }
        advPendInst_ = 0;
    }
    if (!own_.active) return;
    if (own_.inst == 0) {
        if (me.attackInst != 0 && me.attackInst != own_.instBefore && now >= own_.pressMs - 5.0) {
            own_.inst = me.attackInst;
            if (own_.quickPrev != 0 && own_.power != 0) ++quick_[{own_.quickPrev, own_.power}].first;
        } else if (now - own_.pressMs > 250.0) {
            own_.active = false;
            ++unprocessed_;
            LOGI("  [bot] result: NOT_ACCEPTED [%s] %s (press did not start an attack)", openName(own_.open),
                 own_.label.c_str());
            if (!own_.liveRow.empty()) assistLiveWrite(own_.liveRow, "x");
            if (own_.quickPrev != 0 && own_.power != 0) {
                auto& q = quick_[{own_.quickPrev, own_.power}];
                ++q.second;
                LOGI("  [bot] fast repeat: power %u not processed right after power %u ended (this pair: processed %d, not processed %d)%s",
                     own_.quickPrev, own_.power, q.first, q.second,
                     quickOn_ && q.first == 0 && q.second >= quickMinFail_ ? " -> locked" : "");
            }
            // An unprocessed follow-up is also a try: the same pair should not be picked again and again via the exploration margin.
            if (comboOn_ && own_.comboPrev != 0 && own_.power != 0 && !own_.weapon.empty()) {
                ComboStat& st = book_.at(own_.weapon, own_.comboPrev, own_.power);
                if (st.prevKind.empty()) st.prevKind = own_.comboPrevKind;
                if (st.nextKind.empty()) st.nextKind = own_.kind;
                ++st.tries;
            }
        }
        return;
    }
    if (opp.hitBy && *opp.hitBy == own_.inst && !own_.hit) {
        own_.hit = true;
        // Chase dodge window (dash.md 7): 192 ms from the hit; cannot go back against the facing direction at the moment of the strike.
        ownHitMs_ = now;
        ownDamageMs_ = now;
        ownHitFace_ = me.facingKnown ? me.facing : sgn(opp.x - me.x);
        chaseUsed_ = false;
        lastOwnHitInst_ = own_.inst;
        lastOwnHitPower_ = own_.power;
        lastOwnHitKind_ = own_.kind;
    }
    if (me.attackInst == own_.inst) return;
    finishOwn(now, me, opp, true);
}

void Brain::finishOwn(double now, const Body& me, const Body& opp, bool ended) {
    (void)me;
    own_.active = false;
    ownEndMs_ = now;
    ownEndPower_ = own_.power;
    if (own_.hit) {
        if (own_.starter) ++starterHits_;
        if (!ended) {
            advPendInst_ = own_.inst;
            advPendPower_ = own_.power;
            advPendWeapon_ = own_.weapon;
            advPendKind_ = own_.kind;
        }
        // v8.15 hit advantage: the opponent's remaining stun on the tick our attack ends (game clock). Measured only if the opponent
        // we hit still carries our hit and its stun timer is on the same base as the game clock
        // (offline the base differs: no sample is taken). Negative = the stun ended before our attack ended.
        if (ended && advOn_ && own_.power != 0 && !own_.weapon.empty() && opp.hitBy && *opp.hitBy == own_.inst &&
            opp.gameNow != 0 && opp.stunEnd != 0 && opp.stunFromTimer) {
            const double r = clockDiff(opp.stunEnd, opp.gameNow);
            if (r > -3000.0 && r < 3000.0) {
                const bool st = opp.hitstun || opp.state == 6;
                const double adv = st ? std::max(r, 0.0) : std::min(r, 0.0);
                adv_.add(own_.weapon, own_.power, own_.kind, adv);
                ++advSamples_;
                const AdvStat* a = adv_.find(own_.weapon, own_.power);
                LOGI("  [bot] advantage: %s %s (power %u) ended, opponent stun %+.0f ms | avg %+.0f ms (n=%d, %.0f..%.0f)",
                     own_.weapon.c_str(), own_.kind.c_str(), own_.power, adv, a->mean(), a->n, a->mn, a->mx);
            }
        }
        // The chase window also counts from the END of the attack that hit (measurement: 2026-12-05 offline match, a dash pressed at +249 ms
        // from the last damage / +0 ms from the attack end became a real dodge at +46 ms; in online matches 9 dodges were seen
        // 48-205 ms after the "sonuc: ISABET" line).
        ownDamageMs_ = now;
        ++hits_;
        ++byOpen_[own_.open].second;
        if (own_.dash) ++dashHits_;
        if (own_.kill) ++killHits_;
        if (own_.sim) ++simHits_;
        if (own_.simLate) ++simLateHits_;
        if (own_.entry >= 0 && own_.entry < static_cast<int>(Entry::Count)) ++entryHits_[own_.entry];
    } else {
        lastWhiffMs_ = now;
    }
    LOGI("  [bot] result: %s [%s] %s | total %d/%d hits", own_.hit ? "HIT" : "WHIFF", openName(own_.open),
         own_.label.c_str(), hits_, attacks_);
    if (!own_.liveRow.empty()) assistLiveWrite(own_.liveRow, own_.hit ? "1" : "0");
    if (!own_.bookKind.empty()) {
        // v8.48: the punish window runs from the decision time to max(end, +move_book_pun_ms); being hit is resolved in stepCore.
        MovePend p;
        p.weapon = own_.weapon;
        p.kind = own_.bookKind;
        p.cls = own_.bookCls;
        p.dist = own_.bookDist;
        p.atMs = own_.bookMs;
        p.untilMs = std::max(now, own_.bookMs + moveBookPunMs_);
        p.hit = own_.hit;
        movePend_.push_back(p);
        moveBookResolve(now, false);
    }
    if (comboOn_ && own_.comboPrev != 0 && own_.power != 0 && !own_.weapon.empty()) {
        ComboStat& st = book_.at(own_.weapon, own_.comboPrev, own_.power);
        if (st.prevKind.empty()) st.prevKind = own_.comboPrevKind;
        if (st.nextKind.empty()) st.nextKind = own_.kind;
        ++st.tries;
        ++comboTries_;
        {
            auto& lc = localCombo_[std::make_tuple(own_.weapon, own_.comboPrev, own_.power)];
            ++lc.first;
            if (own_.hit) ++lc.second;
        }
        if (guideOn_ && !own_.comboPrevKind.empty()) {
            if (const GuideCombo* g = guideFor(own_.weapon, own_.comboPrevKind, own_.kind, -1.0)) {
                ++guideTries_;
                if (own_.hit) ++guideHits_;
                if (g->isTrue) {
                    ++guideTrueTries_;
                    if (own_.hit) ++guideTrueHits_;
                }
            }
        }
        if (own_.hit) {
            ++st.hits;
            ++comboHits_;
            st.gapSum += own_.comboGap;
            st.fxSum += own_.fx0;
            st.rySum += own_.ry0;
        }
        LOGI("  [bot] combo: %s %s(%u) -> %s(%u) %s%s | book %d/%d hits, cpu %d", own_.weapon.c_str(),
             own_.comboPrevKind.c_str(), own_.comboPrev, own_.kind.c_str(), own_.power, own_.hit ? "HIT" : "WHIFF",
             own_.learned ? " (learned position)" : "", st.hits, st.tries, st.cpuSeen);
    }
    if (!own_.hit && lastOwnHitInst_ != 0 && own_.comboPrev != 0) {
        // The follow-up whiffed: the chain is over.
        lastOwnHitPower_ = 0;
    }
    // v8.21 combo chain: every hit that lands while the opponent is in the stun of our previous hit extends the chain (the follow-up window is
    // bounded by the stun end: a real combo). Readable on a single line.
    if (own_.hit && own_.comboPrev != 0 && chainLen_ >= 1) {
        ++chainLen_;
        chainStr_ += " -> " + own_.kind;
        if (chainLen_ == 2) ++chains_;
        chainMax_ = std::max(chainMax_, chainLen_);
        LOGI("  [bot] COMBO x%d: %s %s | opponent damage %.0f", chainLen_, own_.weapon.c_str(), chainStr_.c_str(),
             opp.damage);
    } else if (own_.hit) {
        chainLen_ = 1;
        chainStr_ = own_.kind;
    } else {
        chainLen_ = 0;
        chainStr_.clear();
    }
    if (attacks_ % 10 == 0) logSummary("interim");
}

void Brain::trackOpp(double now, const Body& me, const Body& opp) {
    // v8.15 diagnostics: the derived opponent dodge state. The start and the cooldown end (start returns to 0) are logged;
    // the measured cooldown is verified against the one measured on our own dodge (game cd 1264..1552 ms).
    if (opp.dodgeKnown) {
        if (opp.obj != oppDodgeObj_) {
            oppDodgeObj_ = opp.obj;
            oppDodgeStartSeen_ = opp.dodgeStart;
            oppDodgeFresh_ = false;
        } else if (opp.dodgeStart != oppDodgeStartSeen_) {
            if (opp.dodgeStart != 0) {
                ++oppDodges_;
                oppDodgeFresh_ = true;
                oppDodgeRiseMs_ = now;
                LOGI("  [bot] opponent dodge: started (%s, duration %u ms, elapsed %.0f ms)", opp.grounded ? "ground" : "air",
                     opp.dodgeLen, opp.dodgeEl);
            } else if (oppDodgeFresh_) {
                const double cd = now - oppDodgeRiseMs_;
                ++oppCdN_;
                oppCdMin_ = std::min(oppCdMin_, cd);
                oppCdMax_ = std::max(oppCdMax_, cd);
                oppDodgeFresh_ = false;
                LOGI("  [bot] opponent dodge: cooldown ended (%.0f ms after the start)", cd);
            }
            oppDodgeStartSeen_ = opp.dodgeStart;
        }
    }
    if (opp.attackInst == 0) {
        oppInst_ = 0;
        oppPower_ = 0;
        oppPhaseInst_ = 0;
        oppPhasePower_ = 0;
        return;
    }
    if (opp.attackInst != oppInst_) {
        oppInst_ = opp.attackInst;
        oppPower_ = opp.attack;
        oppAtkStartMs_ = now;
        const int f = opp.facingKnown && opp.facing != 0 ? opp.facing : (sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1);
        oppStartFx_ = (me.x - opp.x) * f;
        oppStartRy_ = me.y - opp.y;
        oppAtkX_ = opp.x;
        oppAtkY_ = opp.y;
        oppAtkVx_ = opp.velKnown ? opp.vx : 0.0;
        oppAtkVy_ = opp.velKnown ? opp.vy : 0.0;
        oppAtkAir_ = !opp.grounded;
        oppAtkFace_ = f;
        if (spamOn_) noteSpam(now, opp);
    } else if (oppPower_ == 0 || oppPower_ == 0xFFFFFFFFu) {
        oppPower_ = opp.attack;
    }
    // Phase: the power id changes within the same sample (ScytheSide -> ScytheSideMiss).
    if (opp.attackInst != oppPhaseInst_ || opp.attack != oppPhasePower_) {
        oppPhaseInst_ = opp.attackInst;
        oppPhasePower_ = opp.attack;
        oppPhaseStartMs_ = now;
    }
}

// v8.37 spam read: the root power of each attack start of the opponent (target object) is counted within the bot.spam_window_ms window.
// Source: v8.36 ranked Cannon match (son.log, 172 attacks): CannonSide 2128 x33 (7 hits; 25 passed to the whiff phase 2130),
// CannonNeutral 2124 x29 (4 hits; 25 to 2127), end lag punish in the whiff phases 2/50. Attacks with at least 2 prior samples of the same
// root power in the 15 s window: 73/172.
void Brain::noteSpam(double now, const Body& opp) {
    if (opp.obj != spamObj_) {
        spamLog_.clear();
        spamObj_ = opp.obj;
        spamRoot_ = 0;
    }
    while (!spamLog_.empty() && now - spamLog_.front().t > spamWindowMs_) spamLog_.pop_front();
    const std::uint32_t root = opp.attack;
    int prior = 0;
    for (const SpamRec& r : spamLog_) {
        if (r.root == root) ++prior;
    }
    spamLog_.push_back({root, now});
    spamCurInst_ = opp.attackInst;
    spamCurPrior_ = prior;
    // Most frequent root power (including this attack); at least spamMinPrior_ + 1 samples.
    std::uint32_t best = 0;
    int bestN = 0;
    for (const SpamRec& a : spamLog_) {
        int n = 0;
        for (const SpamRec& b : spamLog_) {
            if (b.root == a.root) ++n;
        }
        if (n > bestN) {
            bestN = n;
            best = a.root;
        }
    }
    spamRoot_ = bestN >= spamMinPrior_ + 1 ? best : 0;
    spamRootN_ = bestN;
    if (prior >= spamMinPrior_) {
        ++spamSeen_;
        LOGI("  [bot] spam read: opponent power %u, within the last %.0f s the %d-th time (most frequent %u x%d)", root, spamWindowMs_ / 1000.0,
             prior + 1, spamRoot_, spamRootN_);
    }
}

// v8.48 move book: pending attack records. Punish = a new hit after the decision, before the window ends.
void Brain::moveBookResolve(double now, bool flushAll) {
    for (auto it = movePend_.begin(); it != movePend_.end();) {
        const bool pun = meHitMs_ > it->atMs && meHitMs_ <= it->untilMs;
        if (pun || flushAll || now > it->untilMs) {
            moveBookCommit(*it, pun);
            it = movePend_.erase(it);
        } else {
            ++it;
        }
    }
}

void Brain::moveBookCommit(const MovePend& p, bool pun) {
    const bool wp = pun && !p.hit;
    auto add = [&](MoveStat& s) {
        ++s.n;
        if (p.hit) ++s.hit;
        if (wp) ++s.wpun;
        if (pun) ++s.pun;
    };
    MoveStat& l = moveLocal_[std::make_tuple(p.weapon, p.kind, p.cls, p.dist)];
    add(l);
    if (moveBookLearn_) add(moveBook_.at(p.weapon, p.kind, p.cls, p.dist));
    ++moveBookAdds_;
    if (wp) ++moveBookWpun_;
    const MoveStat g = moveBook_.get(p.weapon, p.kind, p.cls, p.dist);
    LOGI("  [bot] book: %s %s %s %s -> %s%s | this opponent %d/%d hits, %d whiff+punish | book %d/%d, %d", p.weapon.c_str(),
         p.kind.c_str(), p.cls.c_str(), p.dist.c_str(), p.hit ? "HIT" : "WHIFF", pun ? " + we were hit" : "", l.hit, l.n,
         l.wpun, g.hit, g.n, g.wpun);
}

void Brain::observeCpuCombo(double now, const Body& me, const Body& opp, const MoveTable& mt) {
    const std::uint32_t hb = me.hitBy ? *me.hitBy : 0;
    if (hb != 0 && hb != meHitBy_) {
        meHitMs_ = now;  // v8.48 move book punish
        // New hit. Is it the opponent's current attack (root power known)?
        if (hb == oppInst_ && oppPower_ != 0 && oppPower_ != 0xFFFFFFFFu && !opp.weapon.empty()) {
            const Move* mv = mt.byPower(oppPower_);
            const std::string kind = mv != nullptr ? mv->kind + (mv->sig.empty() ? "" : "/" + mv->sig) : "?";
            // If it came while the stun of the previous hit was going: a real follow-up (combo).
            if (comboOn_ && cpuHitPower_ != 0 && meWasStunned_ && now - cpuHitMs_ < 2500.0 &&
                opp.weapon == cpuHitWeapon_) {
                ComboStat& st = book_.at(opp.weapon, cpuHitPower_, oppPower_);
                if (st.prevKind.empty()) st.prevKind = cpuHitKind_;
                if (st.nextKind.empty()) st.nextKind = kind;
                ++st.cpuSeen;
                st.cpuGapSum += std::max(0.0, oppAtkStartMs_ - cpuHitMs_);
                st.cpuFxSum += oppStartFx_;
                st.cpuRySum += oppStartRy_;
                ++cpuCombos_;
                LOGI("  [bot] opponent combo: %s %s(%u) -> %s(%u), follow-up +%.0f ms, at start we were fx=%.0f ry=%.0f "
                     "| book cpu %d, ours %d/%d",
                     opp.weapon.c_str(), cpuHitKind_.c_str(), cpuHitPower_, kind.c_str(), oppPower_,
                     oppAtkStartMs_ - cpuHitMs_, oppStartFx_, oppStartRy_, st.cpuSeen, st.hits, st.tries);
            }
            cpuHitPower_ = oppPower_;
            cpuHitKind_ = kind;
            cpuHitWeapon_ = opp.weapon;
            cpuHitMs_ = now;
        } else {
            cpuHitPower_ = 0;
        }
    }
    meHitBy_ = hb;
    meWasStunned_ = me.hitstun || me.state == 6;
}

bool Brain::escapeSim(double now, const Body& me, const Body& opp, const World& w, bool offstage, int side, Pad& pad,
                      std::string& why) {
    if (!escSimOn_ || !simOn_ || world_ == nullptr || opp.attackInst == 0 || opp.attackInst != oppInst_) return false;
    const std::vector<HitFrame>* fr = hit_.frames(oppPower_);
    if (fr == nullptr || fr->empty()) return false;
    buildPaths(now, me, opp);

    // Attacker: the state at the attack start (trackOpp), frame table "standing, no direction key" + initial velocity.
    Approach ap;
    ap.tA = oppAtkStartMs_ - now;
    ap.x = oppAtkX_;
    ap.y = oppAtkY_;
    ap.vx = oppAtkVx_;
    ap.vy = oppAtkVy_;
    ap.air = oppAtkAir_;
    if (ap.air) {
        ap.h = floorDepth(world_, ap.x, ap.y);
        PState os;
        os.x = ap.x;
        os.y = ap.y;
        os.vx = ap.vx;
        os.vy = ap.vy;
        std::vector<PathPt> op;
        predictPath(os, *world_, 64, op);
        for (const PathPt& p : op) {
            if (p.grounded) {
                ap.landMs = ap.tA + p.tMs;
                break;
            }
        }
    }
    const bool run = !ap.air && std::fabs(ap.vx) >= 500.0;
    const int face = oppAtkFace_ != 0 ? oppAtkFace_ : 1;

    // Input delay: a held direction / jump is seen by the game on the next tick (16 ms); ballistic until then.
    // If a dodge is going (v8.7, escDelayMs_), the path starts from the dodge end.
    const double kLag = 16.0 + escDelayMs_;
    Body b0 = me;
    PState s0 = toPState(me);
    s0.impVx = s0.impVy = 0.0;
    s0.hitstun = false;
    s0.stunLeftMs = 0.0;
    s0.dodgeLeftMs = 0.0;
    {
        double vx = 0, vy = 0;
        pathAt(mePath_, me, kLag, s0.x, s0.y, vx, vy);
        s0.vx = vx;
        s0.vy = vy;
        s0.grounded = !mePath_.empty() ? mePath_.front().grounded : me.grounded;
        if (s0.grounded) s0.vy = 0.0;
        b0.x = s0.x;
        b0.y = s0.y;
        b0.vx = s0.vx;
        b0.vy = s0.vy;
        b0.velKnown = true;
    }

    // Smallest gap of the path to the hitbox frames (units; <= 0 is a hit). A margin that grows with time for the attacker's drift.
    // shift: path T0 (ms, from now); before T0 the body follows the ballistic path (mePath_).
    double tThreatEnd = -1.0;  // v8.23: the last threat frame on the horizon (ms from now)
    auto gapOf = [&](const std::vector<PathPt>& path, double shift, double& tWorst) {
        double best = 1.0e9;
        tWorst = -1.0;
        for (const HitFrame& f : *fr) {
            const double t = ap.tA + f.tMs;
            if (t < 0.0) continue;
            if (t > escHorizonMs_) break;
            if (f.band && (!ap.air || ap.h < f.hMin || ap.h >= f.hMax)) continue;
            if (ap.air && !f.band && t >= ap.landMs) break;
            if (t > tThreatEnd) tThreatEnd = t;
            double mx = 0, my = 0, mvx = 0, mvy = 0;
            if (t < shift) {
                pathAt(mePath_, me, t, mx, my, mvx, mvy);
            } else {
                pathAt(path, b0, t, mx, my, mvx, mvy);
            }
            const Capsule hurt = hurtCapsule(mx, my);
            const double drift = std::min(escDriftCap_, escDriftRate_ * (t - ap.tA));
            for (int k = 0; k < (run ? 2 : 1); ++k) {
                double fx = 0, fy = 0;
                if (ap.air) {
                    const double dt = f.tCapMs / 1000.0;
                    fx = ap.x + face * f.ox + ap.vx * dt;
                    fy = f.floorRef ? ap.y + ap.h + (f.oy - 0.5 * (f.hMin + f.hMax)) : ap.y + f.oy + ap.vy * dt;
                } else {
                    fx = ap.x + face * (k == 1 ? f.oxRun : f.ox);
                    fy = ap.y + f.oy;
                }
                const double g = capsuleGap(hitCapsule(f, fx, fy, face), hurt) - drift;
                if (g < best) {
                    best = g;
                    tWorst = t;
                }
            }
        }
        return best;
    };

    struct Cand {
        std::string name;
        int hold = 0;
        bool ff = false;
        bool jump = false;
        bool dashC = false;
        double cost = 0.0;
        double gap = 0.0, tw = -1.0;
        int kind = 0;  // 0 direction, 1 fast fall, 2 jump, 3 dash
    };
    std::vector<Cand> cs;
    const int away = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : (side != 0 ? side : 1);
    const int holds[3] = {away, 0, -away};
    const char* hn[3] = {"away", "no direction", "toward opponent"};
    const double hc[3] = {0.0, 5.0, escTowardCost_};
    const int jumpsUsed = me.airJumpsUsed >= 0 ? me.airJumpsUsed : jumpsSinceGround_;
    const bool overStage = groundBelow(w, me.x, me.y);
    const bool canJump = now - lastJumpMs_ > jumpGapMs_ &&
                         (me.grounded || (2 - jumpsUsed >= 2) || (2 - jumpsUsed >= 1 && overStage));
    for (int i = 0; i < 3; ++i) {
        if (evadeMode_ && i == 2) continue;  // v8.23 evade first: no candidate toward the opponent
        Cand c;
        c.name = me.grounded ? (i == 1 ? "stand" : std::string("walk ") + hn[i]) : std::string("air ") + hn[i];
        c.hold = holds[i];
        c.cost = hc[i];
        cs.push_back(c);
        if (!me.grounded && !offstage) {
            Cand d = c;
            d.name = std::string("fast fall + ") + hn[i];
            d.ff = true;
            d.kind = 1;
            cs.push_back(d);
        }
        if (canJump) {
            Cand j = c;
            j.name = std::string("jump + ") + hn[i];
            j.jump = true;
            j.kind = 2;
            j.cost += me.grounded ? 10.0 : escJumpCost_;
            cs.push_back(j);
        }
    }
    const std::vector<BodyPt>* dashTab = entryOn_ ? entries_.get("dash_ground") : nullptr;
    // v8.23: a dash candidate also against an airborne attacker (bot.escape_dash_any). Source: v8.22 match 156.1 s, dodge
    // on cooldown, opponent in the air (dx -245, dy -510): "walk away -125, jump + away 11", we were hit; the dash covered
    // 262 units in 160 ms (~2x walking). No dash in evade-first mode: the Dodge key must stay free for auto-dodge.
    // v8.24: a dash candidate in evade-first mode too, only at the start of the attack (first 80 ms): the dash lock is 112 ms, afterwards
    // auto-dodge can still press. Cost 20: if walking is clear too, walk.
    if ((!evadeMode_ || (evadeDashOn_ && now - oppAtkStartMs_ < 80.0)) && escDelayMs_ <= 0.0 && me.grounded &&
        dashOkNow_ && dashTab != nullptr && (escDashAny_ || (opp.grounded && std::fabs(opp.y - me.y) < 100.0))) {
        Cand c;
        if (evadeMode_) c.cost = 20.0;
        c.name = "back dash";
        c.hold = away;
        c.dashC = true;
        c.kind = 3;
        cs.push_back(c);
    }

    // v8.6: when unarmed, a bonus for the candidate that goes toward the weapon (if gaps are equal, approach the weapon).
    if (escPickBonus_ > 0.0 && me.weapon == "Unarmed" && pickOk_ && std::fabs(pickX_ - me.x) > 40.0) {
        const int toItem = sgn(pickX_ - me.x);
        for (Cand& c : cs) {
            if (c.hold == toItem) c.cost -= escPickBonus_;
        }
    }
    std::vector<PathPt> path;
    for (Cand& c : cs) {
        double shift = kLag;
        path.clear();
        if (c.dashC) {
            // dash_yer: the Dodge press at now + dir_lead, seen by the game one tick later (T0); the table is relative to T0.
            shift = dirLeadMs_ + 16.0;
            for (const BodyPt& q : *dashTab) {
                PathPt p;
                p.tMs = shift + q.tMs;
                p.x = me.x + c.hold * q.dx;
                p.y = me.y + q.dy;
                p.grounded = true;
                path.push_back(p);
            }
        } else {
            PState s = s0;
            s.holdX = c.hold;
            s.fastFall = c.ff;
            if (c.jump) {
                jumpPath(s, w, 48, path);
            } else {
                predictPath(s, w, 48, path);
            }
            for (PathPt& p : path) p.tMs += kLag;
            PathPt p0;  // T0 point (so that intermediate evaluation is correct)
            p0.tMs = kLag;
            p0.x = s0.x;
            p0.y = s0.y;
            p0.vx = s0.vx;
            p0.vy = s0.vy;
            p0.grounded = s0.grounded;
            path.insert(path.begin(), p0);
        }
        c.gap = gapOf(path, shift, c.tw);
        // Path that leaves the stage: penalize if its end is outside the stage and there is no floor below.
        if (!path.empty()) {
            const PathPt& e = path.back();
            if ((e.x < w.stageL - 30.0 || e.x > w.stageR + 30.0) && !groundBelow(w, e.x, e.y)) c.cost += 300.0;
        }
    }
    if (cs.empty()) return false;
    // If no frames are left (damage phase passed / beyond the horizon) there is no decision: old rule.
    if (cs.front().gap >= 1.0e8) return false;
    std::size_t bi = 0;
    for (std::size_t i = 1; i < cs.size(); ++i) {
        if (cs[i].gap - cs[i].cost > cs[bi].gap - cs[bi].cost) bi = i;
    }
    const Cand& c = cs[bi];
    if (evadeMode_) {
        // v8.23 evade first: only if there is a clearly clean path; otherwise the caller waits in place (auto-dodge presses).
        if (c.gap - c.cost < evadeMinGap_) {
            // v8.24: rejected candidates are logged too (once per attack): for threshold calibration.
            if (opp.attackInst != evadeNoInst_ && opp.attackInst != evadeInst_) {
                evadeNoInst_ = opp.attackInst;
                std::string all;
                for (const Cand& q : cs) {
                    char e[80];
                    std::snprintf(e, sizeof(e), "%s%s %.0f-%.0f", all.empty() ? "" : ", ", q.name.c_str(), q.gap, q.cost);
                    all += e;
                }
                LOGI("  [bot] evade first: NONE (threshold %.0f) candidates (power %u, attack +%.0f ms, opponent %s dx=%.0f dy=%.0f): %s",
                     evadeMinGap_, oppPower_, std::max(0.0, now - oppAtkStartMs_), ap.air ? "air" : "ground",
                     opp.x - me.x, opp.y - me.y, all.c_str());
            }
            return false;
        }
        if (c.dashC && opp.attackInst != evadeInst_) ++evadeDashes_;
        evadeInst_ = opp.attackInst;
        evadeUntil_ = now + std::max(0.0, tThreatEnd) + 32.0;
    }
    if (c.dashC) {
        dash(now, c.hold, pad);
        ++dashMoves_;
    } else {
        pad.setDir(c.hold, c.ff ? -1 : 0);
        if (c.jump) {
            pad.tap(Act::Jump, now + std::max(0.0, escDelayMs_ - 32.0), tapMs_);
            lastJumpMs_ = now;
            if (!me.grounded) ++jumpsSinceGround_;
        }
    }
    if (evadeMode_ ? opp.attackInst != evadeLogInst_ : opp.attackInst != escInst_) {
        if (evadeMode_) {
            evadeLogInst_ = opp.attackInst;
            ++evades_;
        } else {
            escInst_ = opp.attackInst;
            ++escSims_;
            ++escPicks_[c.kind];
        }
        std::string all;
        for (const Cand& q : cs) {
            char e[80];
            const int qc = static_cast<int>(std::lround(q.cost));
            std::snprintf(e, sizeof(e), "%s%s %.0f%s", all.empty() ? "" : ", ", q.name.c_str(), q.gap,
                          qc != 0 ? ((qc > 0 ? "-" : "+") + std::to_string(std::abs(qc))).c_str() : "");
            all += e;
        }
        LOGI("  [bot] %s candidates (power %u, attack +%.0f ms, opponent %s dx=%.0f dy=%.0f): %s",
             evadeMode_ ? "evade first: CHOSEN" : "escape", oppPower_, std::max(0.0, now - oppAtkStartMs_),
             ap.air ? "air" : "ground", opp.x - me.x, opp.y - me.y, all.c_str());
    }
    char b[200];
    std::snprintf(b, sizeof(b), "%s (sim, power %u): %s, gap %.0f @+%.0f ms | %s %.0f",
                  evadeMode_ ? "evade first, dodge in reserve" : "no dodge, escape", oppPower_,
                  c.name.c_str(), c.gap, c.tw, cs.front().name.c_str(), cs.front().gap);
    why = b;
    return true;
}

bool Brain::escape(double now, const Body& me, const Body& opp, const World& w, bool offstage, int side, Pad& pad,
                   std::string& why) {
    state_ = State::Escape;
    // v8.6: if we are standing on the weapon, grab it while escaping too (Throw; the escape direction / jump is pressed separately on the same tick).
    if (pickupInEscape_ && me.weapon == "Unarmed" && pickOk_ && std::fabs(pickX_ - me.x) < 60.0 &&
        std::fabs(pickY_ - me.y) < 120.0 && now - lastPickupMs_ > 300.0) {
        pad.tap(Act::Throw, now, tapMs_);
        lastPickupMs_ = now;
        pickPressMs_ = now;
        ++pickPresses_;
        LOGI("  [bot] grabbing the weapon while escaping (%s)", pickCrate_ ? "crate" : "item");
    }
    const int jumpsUsed = me.airJumpsUsed >= 0 ? me.airJumpsUsed : jumpsSinceGround_;
    // If we are at the edge, running back would throw us off the stage: escape upward in place (the trajectory changes anyway).
    const double nx = me.x + side * 150.0;
    if (nx < w.stageL + 40.0 || nx > w.stageR - 40.0) side = 0;
    if (escapeSim(now, me, opp, w, offstage, side, pad, why)) return true;
    const double jumpAt = now + std::max(0.0, escDelayMs_ - 32.0);  // if a dodge is going, inside the buffer (v8.7)
    if (escDelayMs_ <= 0.0 && me.grounded && dashOkNow_ && side != 0 && opp.grounded && std::fabs(opp.y - me.y) < 100.0) {
        // On the ground, the opponent on the same floor: back away with a dash (a back dash covers ~341 units in 320 ms, costs no dodge).
        dash(now, side, pad);
        ++dashMoves_;
        why = "no dodge, attack incoming: back away with a dash";
        return true;
    }
    if (me.grounded) {
        pad.setDir(side, 0);
        if (now - lastJumpMs_ > jumpGapMs_) {
            pad.tap(Act::Jump, jumpAt, tapMs_);
            lastJumpMs_ = now;
            why = "no dodge, attack incoming: jump away (trajectory changed)";
        } else {
            why = "no dodge, attack incoming: back away";
        }
        return true;
    }
    if (!offstage && jumpsUsed == 0 && opp.y >= me.y - 40.0 && now - lastJumpMs_ > 400.0) {
        // Keep one air jump (for recovery): only if both are idle.
        pad.setDir(side, 0);
        pad.tap(Act::Jump, jumpAt, tapMs_);
        lastJumpMs_ = now;
        why = "no dodge: jump and escape in the air";
        return true;
    }
    if (!offstage && opp.y < me.y - 40.0) {
        pad.setDir(side, -1);  // opponent above: fast fall
        why = "no dodge: fast fall and back away";
        return true;
    }
    pad.setDir(side, 0);
    why = "no dodge: back away in the air";
    return true;
}

// The best item on the ground: inside the stage, distance + (if not a crate) pickup_noncrate_cost. Crate -> weapon 10/10,
// non-crate -> gadget 5/6 (v8 + v8.1 + v8.2 logs, the weapon after the "go to crate" / "go to weapon" decision).
void Brain::choosePickup(const Body& me, const World& w, const std::vector<Item>& items) {
    pickOk_ = false;
    pickCount_ = 0;
    double best = 1.0e18;
    for (const auto& it : items) {
        if (it.x < w.stageL || it.x > w.stageR) continue;
        ++pickCount_;
        // v8.46: an item walked toward for pickup_stuck_ms with no progress is banned for pickup_ban_ms.
        if (lastStepMs_ < pickBanUntil_ && std::fabs(it.x - pickBanX_) < 80.0 && std::fabs(it.y - pickBanY_) < 160.0) {
            continue;
        }
        const double d = std::fabs(it.x - me.x) + std::fabs(it.y - me.y) + (it.crate ? 0.0 : pickupNonCrateCost_);
        if (d < best) {
            best = d;
            pickOk_ = true;
            pickX_ = it.x;
            pickY_ = it.y;
            pickCrate_ = it.crate;
        }
    }
}

// Unarmed time (Unarmed or a gadget in hand: the move table is empty). Waiting for KO / spawn closes the interval.
void Brain::trackUnarmed(double now, const Body& me) {
    const bool alive = me.state == 0 || me.state == 5 || me.state == 6;
    const bool bare = alive && (me.weapon == "Unarmed" || !gadgetHeld_.empty());
    if (bare && unarmedSinceMs_ < 0.0) {
        unarmedSinceMs_ = now;
    } else if (!bare && unarmedSinceMs_ >= 0.0) {
        const double d = now - unarmedSinceMs_;
        unarmedSinceMs_ = -1.0;
        unarmedTotalMs_ += d;
        unarmedLongestMs_ = std::max(unarmedLongestMs_, d);
        ++unarmedStints_;
        if (d >= 3000.0) {
            LOGI("  [bot] unarmed for %.1f s (%s)", d / 1000.0,
                 alive ? ("weapon: " + me.weapon).c_str() : "KO / spawn");
        }
    }
    // If a weapon arrived within 500 ms after the press, count it as picked up.
    if (pickPressMs_ > 0.0 && now - pickPressMs_ < 500.0 && me.weapon != "Unarmed" && !me.weapon.empty()) {
        ++pickGot_;
        pickPressMs_ = -1.0e9;
    }
}

// v8.39 opponent read: what the opponent (target object) did within the first read_exit_ms after leaving stun: dodge / jump / attack /
// nothing. Source: 2026-12-06 online match recording (kayit-20261206-222726): 46 exits: dodge 21, jump 15, nothing 9,
// attack 1 (350 ms). The +220 ms tail of the v8.28 follow-up window was a CPU measurement (CPU 25 dodges in 120 exits).
// When the opponent changes (2v2 target / new match) the read and the local combo book are reset.
void Brain::readOpponent(double now, const Body& opp) {
    if (opp.obj != readObj_) {
        readObj_ = opp.obj;
        readExit_[0] = readExit_[1] = readExit_[2] = readExit_[3] = 0;
        readWatchUntil_ = -1.0;
        readStunPrev_ = false;
        localCombo_.clear();
        moveLocal_.clear();  // v8.48: the this-opponent layer of the move book
    }
    const bool stun = opp.hitstun || opp.state == 6;
    if (readStunPrev_ && !stun && (opp.state == 0 || opp.state == 5)) readWatchUntil_ = now + readExitMs_;
    readStunPrev_ = stun;
    if (readWatchUntil_ < 0.0) return;
    int act = -1;  // 0 dodge, 1 jump, 2 attack, 3 nothing
    if (stun) {
        readWatchUntil_ = -1.0;  // hit again: no sample
        return;
    }
    if (opp.dodgeKnown && opp.dodging) act = 0;
    else if (opp.attackInst != 0) act = 2;
    else if (opp.velKnown && !opp.grounded && opp.vy < -600.0) act = 1;
    else if (now >= readWatchUntil_) act = 3;
    if (act < 0) return;
    readWatchUntil_ = -1.0;
    ++readExit_[act];
    const int n = readExit_[0] + readExit_[1] + readExit_[2] + readExit_[3];
    static const char* const kAct[4] = {"dodge", "jump", "attack", "nothing"};
    LOGI("  [bot] opponent read: exit from stun %s | %d samples: dodge %d, jump %d, attack %d, nothing %d%s", kAct[act],
         n, readExit_[0], readExit_[1], readExit_[2], readExit_[3],
         readDodgesOut() ? " -> follow-up only inside the stun (dodge end punish)" : "");
}

bool Brain::readDodgesOut() const {
    const int n = readExit_[0] + readExit_[1] + readExit_[2] + readExit_[3];
    return readOn_ && n >= readMinN_ && (readExit_[0] + 1.0) / (n + 2.0) >= readDodgeRate_;
}

void Brain::step(double now, const Body& me, const Body& opp, const World& w, const std::vector<Item>& items,
                 const MoveTable& mt, const SelfDodge& sd, const Threat& th, Pad& pad) {
    stepDt_ = (now - lastStepMs_ < 100.0) ? now - lastStepMs_ : 0.0;
    if (me.state == 0 || me.state == 5 || me.state == 6) (me.grounded ? groundMs_ : airMs_) += stepDt_;
    lastStepMs_ = now;
    goalX_ = std::numeric_limits<double>::quiet_NaN();
    // v8.38 weapon denial: the opponent's KO / spawn wait time and the throw result (every step; section 5 may return early).
    if (opp.state == 3 || opp.state == 4) {
        if (oppDeadSinceMs_ < 0.0) oppDeadSinceMs_ = now;
    } else {
        oppDeadSinceMs_ = -1.0;
    }
    if (denyCheckMs_ > 0.0 && now >= denyCheckMs_) {
        // 1.5 s after the throw, the number of items on stage; if it is larger than the count at throw time minus what we picked up in between,
        // the thrown weapon stayed on the stage.
        const int expect = denyCountAt_ - (pickGot_ - denyGotAt_);
        if (pickCount_ > expect) {
            ++denyStayed_;
            LOGW("  [bot] weapon denial: the thrown weapon stayed on stage (items %d, expected %d)", pickCount_, expect);
        } else {
            LOGI("  [bot] weapon denial: the thrown weapon left the stage (items %d, expected %d)", pickCount_, expect);
        }
        denyCheckMs_ = -1.0;
    }
    readOpponent(now, opp);
    stepCore(now, me, opp, w, items, mt, sd, th, pad);
    unstick(now, me, w, sd, pad);
    landFast(now, me, opp, w, sd, pad);
    platformDrop(now, me, opp, w, sd, pad);
    platformClimb(now, me, opp, w, sd, pad);
    applyBrake(now, me, opp, pad);
    travelDash(now, me, opp, w, sd, pad);
    trackDodgeUse(now, me, opp, sd);
}

// v8.21 fast movement on the ground: if we are walking toward a target (goalX_) in this step and the path is long, chain dash. A dash does not
// spend the dodge charge (dash.md) but the dodge is delayed 60-77 ms during a dash (v5 live measurement): while the opponent is free, the end of the dash must not be
// closer to it than travel_dash_safe_gap. Game lock: 112 ms from the previous dash impulse (dash.md 2.3).
// Path table (bot_entry_paths.csv dash_yer): 262 units in 160 ms (running covers ~187 in the same time).
void Brain::travelDash(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad) {
    const int dir = pad.dirX();
    if (dir != travelDir_) {
        travelDir_ = dir;
        travelSinceMs_ = now;
    }
    if (!travelOn_ || !moveOn_ || dir == 0 || pad.dirY() != 0 || !w.ok || !std::isfinite(goalX_)) return;
    if (state_ != State::Pickup && state_ != State::EdgeGuard && state_ != State::Hold && state_ != State::Approach) {
        return;
    }
    if (now < commitUntil_ || now < commit2Until_ || now < brakeUntilMs_ || own_.active) return;
    if (now - travelSinceMs_ < travelHoldMs_) return;
    if (!dashAllowed(now, me, sd, travelGapMs_)) return;
    const double rem = (goalX_ - me.x) * dir;
    if (rem < travelMin_) return;  // short path: the dash overshoots the target
    const double endX = me.x + dir * travelLen_;
    if (endX < w.stageL + edgeMargin_ || endX > w.stageR - edgeMargin_) return;
    // v8.41: dash momentum: 2026-12-06 online, edge-wait target 2210 (edge 2240), the dash end was assumed to be 2085 but
    // the bot was still moving at v 1360 at x 2155 -> fell off the stage at 2290, spent two jumps + recovery.
    if (endX + dir * travelEdgeClear_ < w.stageL || endX + dir * travelEdgeClear_ > w.stageR) {
        ++travelEdgeSkips_;
        return;
    }
    const bool oppLive = opp.ok && (opp.state == 0 || opp.state == 5 || opp.state == 6);
    const bool oppStun = opp.hitstun || opp.state == 6;
    if (oppLive && !oppStun) {
        const double dNow = std::hypot(opp.x - me.x, opp.y - me.y);
        const double dEnd = std::hypot(opp.x - endX, opp.y - me.y);
        const bool away = dEnd > dNow;
        if (dEnd < travelSafeGap_ && !(away && opp.attackInst == 0 && dNow >= travelSafeGap_ * 0.5)) return;
        // Accelerating toward the opponent without our dodge: only if very far.
        if (!away && sd.ok && !sd.ready() && dEnd < travelSafeGap_ + 300.0) return;
    }
    // v8.50 dash jump: extend the dash with a jump on a long path. Jump travelJumpDelayMs_ after the dash press:
    // the dash's horizontal momentum carries into the jump, landFast holds down at the apex and brings us down early.
    // Starts from the ground only (an air dash costs a charge anyway) and there must be floor at the landing point.
    bool useJump = false;
    if (travelJumpOn_ && me.grounded && rem >= travelJumpMinRem_ && now - travelJumpMs_ >= travelJumpGapMs_) {
        const double jx = me.x + dir * travelJumpLen_;
        if (jx > w.stageL + edgeMargin_ && jx < w.stageR - edgeMargin_ && groundBelow(w, jx, me.y)) {
            useJump = true;
        } else {
            ++travelJumpSkips_;
        }
    }
    dash(now, dir, pad);
    ++travelDashes_;
    if (useJump) {
        const double jumpAt = now + dirLeadMs_ + travelJumpDelayMs_;
        pad.tap(Act::Jump, jumpAt, tapMs_);
        commit2Dx_ = dir;
        commit2Dy_ = 0;
        commit2Until_ = jumpAt + tapMs_ + 25.0;
        lastJumpMs_ = now;
        travelJumpMs_ = now;
        ++travelDashJumps_;
        // v8.52 DJFF: down is pressed as soon as the jump commit ends (the apex is NOT waited for).
        if (djffOn_) {
            djffFromMs_ = commit2Until_ + djffDelayMs_;
            djffUntilMs_ = jumpAt + djffMaxMs_;
        }
        // v8.53b start measurement
        if (djLogOn_) {
            djDashMs_ = now;
            djJumpAt_ = jumpAt;
            djDownMs_ = -1.0e12;
            djAirMs_ = -1.0e12;
            djApexMs_ = -1.0e12;
            djX0_ = me.x;
            djY0_ = me.y;
            djApexY_ = me.y;
            djTracking_ = true;
        }
    }
    if (now - travelLogMs_ > 700.0) {
        LOGI("  [bot] fast movement: %s #%d (%.0f units to target, direction %+d) | me (%.0f,%.0f) v(%.0f,%.0f) | opp dx=%.0f",
             useJump ? "dash jump" : "dash", useJump ? travelDashJumps_ : travelDashes_, rem, dir, me.x, me.y, me.vx,
             me.vy, opp.x - me.x);
    }
    travelLogMs_ = now;
}

// v8.21 "hold": if dodgeCall said "running would get hit, holding still would not", the direction key toward the opponent is released. Moving away /
// an empty direction stays as is. The released-key path was computed without fast-fall in threatSim: the down key is released too.
bool Brain::canBrake(double now, const Body& me) const {
    if (me.hitstun || (me.state != 0 && me.state != 5)) return false;
    if (now < commitUntil_ || now < commit2Until_ || own_.active || me.attackInst != 0) return false;
    if (now - lastDashMs_ < 420.0) return false;  // a dash slide does not stop by releasing the key (the path model does not know this)
    // Direction is not released while recovering offstage.
    if (!me.grounded && (world_ == nullptr || !groundBelow(*world_, me.x, me.y))) return false;
    return true;
}

void Brain::brake(double now, double untilMs) const {
    if (now >= brakeUntilMs_) {
        ++brakes_;
        brakeSetMs_ = now;
    }
    brakeUntilMs_ = std::max(brakeUntilMs_, untilMs);
}

void Brain::applyBrake(double now, const Body& me, const Body& opp, Pad& pad) {
    if (now >= brakeUntilMs_) return;
    if (now < commitUntil_ || now < commit2Until_ || own_.active || me.attackInst != 0) return;
    const int toOpp = sgn(opp.x - me.x);
    if (pad.dirX() != 0 && pad.dirX() == toOpp) {
        pad.setDir(0, pad.dirY() < 0 ? 0 : pad.dirY());
        ++brakeTicks_;
    }
}

// v8.18 edge guard helpers.
bool Brain::edgeTarget(const Body& me, const Body& opp, const World& w) const {
    return edgeReject(me, opp, w) == nullptr;
}

const char* Brain::edgeReject(const Body& me, const Body& opp, const World& w) const {
    if (!edgeOn_) return "edge guard off";
    if (opp.grounded || groundBelow(w, opp.x, opp.y)) return "opponent above ground";
    if (opp.state != 0 && opp.state != 6) return "opponent KO / spawn";  // KO / spawn / not invulnerable
    const double out = opp.x < w.stageL ? w.stageL - opp.x : (opp.x > w.stageR ? opp.x - w.stageR : 0.0);
    // v8.41: the opponent's air options ran out (2 jumps + recovery used): reach widens. Source: research/rehber/
    // research_tactics.md (wiki.gg Movement + 2023 "Roadmap to Diamond": when options run out, a single clean hit ~KO; as options
    // shrink, pressure). Our own return is still guarded by canReturn every tick.
    const bool spent = edgeSpentScale_ > 1.0 && opp.airJumpsUsed >= 2 && opp.recoveryUsed > 0;
    const double sc = spent ? edgeSpentScale_ : 1.0;
    if (out > edgeOutMax_ * sc) return "too far outside (out_max)";
    if (opp.y < w.mainY - edgeAboveMax_) return "too high (above_max)";
    if (opp.y > w.mainY + edgeBelowMax_ * sc) return "too low (below_max)";
    if (me.damage >= 0.0 && me.damage > edgeMaxOwnDamage_) return "my damage is high";
    if (me.weapon.empty()) return "weapon not read";
    if (!edgeUnarmed_ && me.weapon == "Unarmed") return "unarmed";
    return nullptr;
}

bool Brain::canReturn(const World& w, PState s, int jumpsLeft) { return returnMs(w, s, jumpsLeft, 0) >= 0.0; }

// v8.34: recovery direction by simulation. Both directions (held constant) are tried; the one that lands on a walkable surface and lands
// earlier is chosen. Source: 2026-12-06 two-island map vs the Chosen bot (left 330..1330 y=1850, main 1800..3020
// y=2120): "stage middle" (1675) fell into the gap, 2 of 3 stocks (+1 accident) because of this; recovery was 39% of the match time.
// If neither lands, 0 (the caller falls back to the old direction).
int Brain::recoverDir(const World& w, const PState& s, int jumpsLeft, int prev, double* landMs) {
    const double tl = returnMs(w, s, jumpsLeft, -1), tr = returnMs(w, s, jumpsLeft, 1);
    int d = 0;
    double t = -1.0;
    if (tl >= 0.0 && tr >= 0.0) {
        // On a tie (80 ms) the previous direction: prevents jitter between ticks.
        if (std::fabs(tl - tr) <= 80.0 && prev != 0) {
            d = prev;
        } else {
            d = tl < tr ? -1 : 1;
        }
        t = d < 0 ? tl : tr;
    } else if (tl >= 0.0) {
        d = -1;
        t = tl;
    } else if (tr >= 0.0) {
        d = 1;
        t = tr;
    }
    if (landMs != nullptr) *landMs = t;
    return d;
}

double Brain::returnMs(const World& w, PState s, int jumpsLeft, int fixedHold) {
    const double cx = (w.stageL + w.stageR) / 2.0;
    s.hitstun = false;
    s.stunLeftMs = 0.0;
    s.dodgeLeftMs = 0.0;
    s.impVx = s.impVy = 0.0;
    s.fastFall = false;
    s.grounded = false;
    std::vector<PathPt> p;
    double base = 0.0;  // time elapsed until the peak of the previous jumps
    auto lands = [&](const std::vector<PathPt>& path) {
        for (const PathPt& q : path) {
            if (q.grounded && q.x >= w.stageL - 5.0 && q.x <= w.stageR + 5.0) return base + q.tMs;
        }
        return -1.0;
    };
    for (int guard = 0; guard < 4; ++guard) {
        s.holdX = fixedHold != 0 ? fixedHold : (sgn(cx - s.x) != 0 ? sgn(cx - s.x) : 1);
        p.clear();
        predictPath(s, w, 64, p);
        if (const double t = lands(p); t >= 0.0) return t;
        if (jumpsLeft <= 0) return -1.0;
        --jumpsLeft;
        p.clear();
        jumpPath(s, w, 56, p);
        if (const double t = lands(p); t >= 0.0) return t;
        const PathPt* top = nullptr;
        for (const PathPt& q : p) {
            if (top == nullptr || q.y < top->y) top = &q;
        }
        if (top == nullptr) return -1.0;
        base += top->tMs;
        s.x = top->x;
        s.y = top->y;
        s.vx = top->vx;
        s.vy = top->vy;
    }
    return -1.0;
}

// v8.46 transit-to-target simulation (tick by tick). Rule (sim and application are the same, transitStep):
//   - no horizontal direction until above the target surface by lvlMargin (rise vertically), then toward the target (dir);
//   - while falling (vy >= 0), if we are below this level, an air jump (up to the airJumps allowance); jumpNow: jump now.
// Landing time in ms on top of the target segment (within the x range, within 25 units of y); -1 for landing elsewhere / the death line.
// Source: 2026-12-07 online match, main 740..2420 y 1850, island 2640..3120 y 1270: going to the crate on the island, the bot swung for 5 s at x 2420
// between "go to crate" (right) / "recovery: drift back to stage" (left), 22.5 s unarmed, lost a stock.
// --transit-test: a ground jump peaks at ~360 units; a jump with right held catches the island's lower corner (2640,1492),
// so there is no horizontal direction below the level.
bool Brain::transitJumpRule(double x, double y, double vy, const Segment& tg, double lvlMargin) {
    const double top = std::min(tg.y1, tg.y2);
    const bool landing = x >= tg.x1 && x <= tg.x2 && y <= top + 5.0;  // I am above the target: landing in progress
    return vy >= 0.0 && y > top - lvlMargin && !landing;
}

// Horizontal direction: none below the target level; above it toward the item's x (reversed once past it: do not overshoot the island).
int Brain::transitHoldRule(double x, double y, double goalX, const Segment& tg, double lvlMargin) {
    if (y > std::min(tg.y1, tg.y2) - lvlMargin) return 0;
    return std::fabs(goalX - x) > 15.0 ? sgn(goalX - x) : 0;
}

double Brain::reachSegMs(const World& w, PState s, int airJumps, bool jumpNow, double goalX, const Segment& tg,
                         double lvlMargin, std::vector<PathPt>* trace) {
    if (trace != nullptr) trace->clear();
    s.hitstun = false;
    s.stunLeftMs = 0.0;
    s.dodgeLeftMs = 0.0;
    s.impVx = s.impVy = 0.0;
    s.fastFall = false;
    const double top = std::min(tg.y1, tg.y2);
    const double deathY = w.camB + w.killB;
    auto segY = [&](double x) {
        return tg.x2 > tg.x1 ? tg.y1 + (tg.y2 - tg.y1) * (x - tg.x1) / (tg.x2 - tg.x1) : top;
    };
    std::vector<PathPt> tmp;
    double t = 0.0;
    bool doJump = jumpNow;
    for (int i = 0; i < 220;) {
        s.holdX = transitHoldRule(s.x, s.y, goalX, tg, lvlMargin);
        if (doJump) {
            jumpPath(s, w, 2, tmp);  // 1 tick at the old velocity, then the jump impulse
            doJump = false;
        } else {
            predictPath(s, w, 1, tmp);
        }
        if (tmp.empty()) return -1.0;
        const PathPt& q = tmp.back();
        t += 16.0 * static_cast<double>(tmp.size());
        i += static_cast<int>(tmp.size());
        s.x = q.x;
        s.y = q.y;
        s.vx = q.vx;
        s.vy = q.vy;
        s.grounded = q.grounded;
        s.impVx = s.impVy = 0.0;
        if (trace != nullptr) {
            PathPt tp = q;
            tp.tMs = t;
            tp.stunned = doJump;  // trace: whether a jump was pressed this step (the stunned field is reused)
            trace->push_back(tp);
        }
        if (q.grounded) {
            return (q.x >= tg.x1 - 5.0 && q.x <= tg.x2 + 5.0 && std::fabs(q.y - segY(q.x)) <= 25.0) ? t : -1.0;
        }
        if (w.camB != 0.0 && s.y > deathY) return -1.0;
        if (airJumps > 0 && transitJumpRule(s.x, s.y, s.vy, tg, lvlMargin)) {
            --airJumps;
            doJump = true;
        }
    }
    return -1.0;
}

namespace {
// First walkable segment below the item at (x, y) (the item's foot may be buried up to 20 units); nullptr if none.
const Segment* itemSeg(const World& w, double x, double y) {
    const Segment* best = nullptr;
    double bd = 1.0e9;
    for (const auto& s : w.segs) {
        if (!s.walkable() || x < s.x1 || x > s.x2) continue;
        const double sy = (s.x2 > s.x1) ? s.y1 + (s.y2 - s.y1) * (x - s.x1) / (s.x2 - s.x1) : std::min(s.y1, s.y2);
        if (sy < y - 20.0 || !safeFloor(w, x, sy)) continue;
        if (sy - y < bd) {
            bd = sy - y;
            best = &s;
        }
    }
    return best;
}
}  // namespace

// v8.46 progress toward the item: while the target stays the same, if the closest distance does not improve by 40 units for pickup_stuck_ms the item is
// banned for pickup_ban_ms (choosePickup picks another item).
void Brain::pickProgress(double now, const Body& me) {
    const double d = std::hypot(pickX_ - me.x, pickY_ - me.y);
    if (std::fabs(pickX_ - pickTrackX_) > 40.0 || std::fabs(pickY_ - pickTrackY_) > 120.0 || now - pickTrackMs_ > 1000.0) {
        pickTrackX_ = pickX_;
        pickTrackY_ = pickY_;
        pickBest_ = d;
        pickBestMs_ = now;
    }
    pickTrackMs_ = now;
    if (d < pickBest_ - 40.0) {
        pickBest_ = d;
        pickBestMs_ = now;
    } else if (now - pickBestMs_ > pickStuckMs_) {
        pickBanX_ = pickX_;
        pickBanY_ = pickY_;
        pickBanUntil_ = now + pickBanMs_;
        ++pickBans_;
        pickBestMs_ = now;
        LOGW("  [bot] item ban #%d: no progress toward (%.0f,%.0f) for %.0f ms (closest %.0f units), other items for %.0f ms",
             pickBans_, pickX_, pickY_, pickStuckMs_, pickBest_, pickBanMs_);
    }
}

// v8.46 when offstage (no floor below me), unarmed, and the chosen item is on another walkable floor: hold direction toward the item
// + remaining air jumps; if the simulation lands on top of that floor, go to the target instead of recovering. Otherwise
// returns false (normal recovery). Same jump policy as the sim: the no-jump path does not land on the target and we fall.
bool Brain::transitStep(double now, const Body& me, const Body& opp, const World& w, int jumpsLeft, Pad& pad) {
    if (!transitOn_ || !pickOk_ || me.weapon != "Unarmed" || me.hitstun || (me.state != 0 && me.state != 5) ||
        !me.velKnown || !w.ok) {
        transitPrev_ = false;
        return false;
    }
    const Segment* tg = itemSeg(w, pickX_, pickY_);
    if (tg == nullptr) {
        transitPrev_ = false;
        return false;
    }
    const PState s = toPState(me);
    const int jl = std::max(0, jumpsLeft);
    const double t = reachSegMs(w, s, jl, false, pickX_, *tg, transitLevel_);
    if (t < 0.0) {
        if (transitPrev_) {
            ++transitNoReach_;
            LOGI("  [bot] transit abandoned: landing on the target floor does not hold (%d jumps) | me (%.0f,%.0f) v(%.0f,%.0f)",
                 jl, me.x, me.y, me.vx, me.vy);
        }
        transitPrev_ = false;
        return false;
    }
    pickProgress(now, me);
    // Same rule as the sim: no horizontal direction below the target level; jump if we are below the level while falling.
    const bool below = me.y > std::min(tg->y1, tg->y2) - transitLevel_;
    pad.setDir(transitHoldRule(me.x, me.y, pickX_, *tg, transitLevel_), 0);
    goalX_ = pickX_;
    state_ = State::Pickup;
    std::string why = "transit to target: ";
    if (jl > 0 && transitJumpRule(me.x, me.y, me.vy, *tg, transitLevel_) && now - lastJumpMs_ > jumpGapMs_) {
        pad.tap(Act::Jump, now, tapMs_);
        lastJumpMs_ = now;
        ++jumpsSinceGround_;
        ++transitJumps_;
        why += "jump (" + std::to_string(jl - 1) + " left)";
    } else {
        why += below ? "rise to level" : "drift to target";
    }
    char b[96];
    std::snprintf(b, sizeof(b), ", target floor x %.0f..%.0f y %.0f, landing +%.0f ms", tg->x1, tg->x2,
                  std::min(tg->y1, tg->y2), t);
    why += b;
    // Landing on the same floor (I am above it / slightly above) does not count as a transit.
    const bool real = me.x < tg->x1 || me.x > tg->x2 || std::min(tg->y1, tg->y2) < me.y - 100.0;
    if (!transitPrev_ && real) {
        ++transits_;
        LOGI("  [bot] transit #%d: item (%.0f,%.0f), me (%.0f,%.0f), landing with %d jumps +%.0f ms", transits_, pickX_,
             pickY_, me.x, me.y, jl, t);
    }
    transitPrev_ = true;
    say(now, why, me, opp);
    return true;
}

// v8.17 frame-by-frame threat test. For each damage frame, the attacker's foot position at that moment:
//   current real position + (table(frame) - table(now))   [body row and a projectile not yet pinned]
//   start + table(frame)                                   [pinned projectile: reference froze at time tCap]
// Before the first damage frame the table gives no displacement: both the linear and the "has not moved at all yet" assumptions are
// tried and the smallest gap is taken. My own path: the current pad direction and no direction key (the smaller of the two).
// No landing cut-off (unlike the escape simulation): a wrong "started in air" / landing reading erases frames, hiding them,
// which leads to a hit; the remaining frames of a landed air attack keep counting as a threat (safe side).
Brain::ThreatSim Brain::threatSim(double now, const Body& me, const Body& opp, std::uint32_t power, double sinceMs,
                                  int holdX, bool fastFall, double margin, double projExtra,
                                  const std::vector<PathPt>* ownPath, double fromMs, double horizonMs) const {
    ThreatSim r;
    if (!simOn_ || world_ == nullptr || opp.attackInst == 0) return r;
    const std::vector<HitFrame>* fr = hit_.frames(power);
    const bool mine = oppInst_ == opp.attackInst;
    if ((fr == nullptr || fr->empty()) && mine && oppPower_ != power) fr = hit_.frames(oppPower_);
    if (fr == nullptr || fr->empty()) return r;

    double sx = 0, sy = 0, svx = 0, svy = 0, e = 0;
    bool air = false;
    int face = 1;
    const double eDet = now - sinceMs;
    if (mine) {
        sx = oppAtkX_;
        sy = oppAtkY_;
        svx = oppAtkVx_;
        svy = oppAtkVy_;
        air = oppAtkAir_;
        face = oppAtkFace_ != 0 ? oppAtkFace_ : 1;
        e = now - oppAtkStartMs_;
        if (eDet > e && eDet < e + 100.0) e = eDet;  // if the detector saw the attack earlier, use its clock
    } else if (eDet >= 0.0 && eDet <= 48.0) {
        sx = opp.x;
        sy = opp.y;
        svx = opp.velKnown ? opp.vx : 0.0;
        svy = opp.velKnown ? opp.vy : 0.0;
        air = !opp.grounded;
        face = opp.facingKnown && opp.facing != 0 ? opp.facing : (sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1);
        e = eDet;
    } else {
        return r;
    }
    if (e < 0.0) e = 0.0;
    const double h = air ? floorDepth(world_, sx, sy) : 0.0;
    const bool run = !air && std::fabs(svx) >= 500.0;
    auto bandOff = [&](const HitFrame& f) { return f.band && (!air || h < f.hMin || h >= f.hMax); };

    // Attacker displacement from the body rows (over time).
    struct Disp {
        double t, ox, oxRun, oy;
    };
    std::vector<Disp> body;
    for (const HitFrame& f : *fr) {
        if (f.proj()) {
            r.proj = true;
            continue;
        }
        if (bandOff(f)) continue;
        if (body.empty() || body.back().t != f.tMs) body.push_back({static_cast<double>(f.tMs), f.ox, f.oxRun, f.oy});
    }
    auto dispAt = [&](double tau, int k, bool lin, double& dx, double& dy) {
        dx = dy = 0.0;
        if (body.empty()) return;
        auto ox = [&](const Disp& d) { return k == 1 ? d.oxRun : d.ox; };
        if (tau <= body.front().t) {
            if (!lin) return;
            const double q = body.front().t > 0.0 ? std::clamp(tau / body.front().t, 0.0, 1.0) : 1.0;
            dx = q * ox(body.front());
            dy = q * body.front().oy;
            return;
        }
        for (std::size_t i = 1; i < body.size(); ++i) {
            if (tau <= body[i].t) {
                const double q = (tau - body[i - 1].t) / std::max(1.0, body[i].t - body[i - 1].t);
                dx = ox(body[i - 1]) + q * (ox(body[i]) - ox(body[i - 1]));
                dy = body[i - 1].oy + q * (body[i].oy - body[i - 1].oy);
                return;
            }
        }
        dx = ox(body.back());
        dy = body.back().oy;
    };
    // Anchor correction (variant: k = standing / running, lin = linear before the first frame / no movement at all).
    struct Var {
        int k;
        double cx, cy;
    };
    std::vector<Var> vars;
    const bool pre = !body.empty() && e < body.front().t &&
                     (std::fabs(body.front().ox) > 1.0 || std::fabs(body.front().oxRun) > 1.0 || std::fabs(body.front().oy) > 1.0);
    for (int k = 0; k < (run ? 2 : 1); ++k) {
        for (int li = 0; li < (pre ? 2 : 1); ++li) {
            double dx = 0, dy = 0;
            dispAt(e, k, li == 0, dx, dy);
            double mx = sx + face * dx, my = sy + dy;
            if (air) {
                mx += svx * e / 1000.0;
                my += svy * e / 1000.0;
            }
            vars.push_back({k, opp.x - mx, opp.y - my});
        }
    }

    // My own path.
    std::vector<PathPt> pa, pb;
    if (ownPath != nullptr) {
        pa = *ownPath;
    } else {
        PState s = toPState(me);
        s.holdX = holdX;
        s.fastFall = fastFall && !me.grounded;
        predictPath(s, *world_, 48, pa);
        if (holdX != 0 || s.fastFall) {
            s.holdX = 0;
            s.fastFall = false;
            predictPath(s, *world_, 48, pb);
        }
    }
    r.known = true;
    for (const HitFrame& f : *fr) {
        const double t = f.tMs - e;
        if (t < -32.0) continue;
        if (t > (horizonMs > 0.0 ? horizonMs : escHorizonMs_)) break;
        if (bandOff(f)) continue;
        const bool fixed = f.proj() && f.tCapMs <= e;  // projectile reference already pinned: start model
        const double tt = std::max(0.0, t);
        if (tt < fromMs) continue;
        Capsule hurt[2];
        int nh = 0;
        {
            double mx = 0, my = 0, mvx = 0, mvy = 0;
            pathAt(pa, me, tt, mx, my, mvx, mvy);
            hurt[nh++] = hurtCapsule(mx, my);
            if (!pb.empty()) {
                pathAt(pb, me, tt, mx, my, mvx, mvy);
                hurt[nh++] = hurtCapsule(mx, my);
            }
        }
        double g = 1.0e9;
        double gs = 1.0e9;  // v8.21: the key-released path (hurt[1]) separately
        const std::size_t vc0 = visCap_ != nullptr ? visCap_->size() : 0;
        for (const Var& v : vars) {
            double fx = 0, fy = 0;
            if (air) {
                const double dt = f.tCapMs / 1000.0;
                fx = sx + face * f.ox + svx * dt;
                fy = f.floorRef ? sy + h + (f.oy - 0.5 * (f.hMin + f.hMax)) : sy + f.oy + svy * dt;
            } else {
                fx = sx + face * (v.k == 1 ? f.oxRun : f.ox);
                fy = sy + f.oy;
            }
            if (!fixed) {
                fx += v.cx;
                if (!f.floorRef) fy += v.cy;
            }
            const Capsule hc = hitCapsule(f, fx, fy, face);
            if (visCap_ != nullptr) visCap_->push_back({hc.ax, hc.ay, hc.bx, hc.by, hc.r, vis::kOppHit, tt, false});
            for (int i = 0; i < nh; ++i) g = std::min(g, capsuleGap(hc, hurt[i]));
            if (nh == 2) gs = std::min(gs, capsuleGap(hc, hurt[1]));
        }
        // Drift allowance: for an anchored frame from now until that frame (until the pin moment for a projectile); for a pinned projectile
        // from the start until the pin.
        const double span = fixed ? f.tCapMs : std::max(0.0, (f.proj() ? f.tCapMs : f.tMs) - e);
        const double eff = g - std::min(escDriftCap_, escDriftRate_ * span) - (f.proj() ? projExtra : 0.0);
        if (nh == 2) {
            const double es = gs - std::min(escDriftCap_, escDriftRate_ * span) - (f.proj() ? projExtra : 0.0);
            r.stopPath = true;
            r.gapStop = std::min(r.gapStop, es);
            if (es <= margin && r.tFirstStop < 0.0) r.tFirstStop = tt;
        }
        r.any = true;
        r.tEnd = std::max(r.tEnd, tt);
        if (eff < r.gap) {
            r.gap = eff;
            r.raw = g;
            r.tGap = tt;
        }
        if (eff <= margin) {
            if (r.tFirst < 0.0) r.tFirst = tt;
            r.tLast = tt;
            if (visCap_ != nullptr) {
                for (std::size_t i = vc0; i < visCap_->size(); ++i) (*visCap_)[i].reach = true;
            }
        }
    }
    return r;
}

// ---- v8.26 visual layer ----
void Brain::visTrack(double now, const Body& me, const Body& opp, const World* w) {
    if (w != nullptr) world_ = w;
    auto upd = [&](VisAtk& a, const Body& b, const Body& other) {
        if (b.attackInst == 0) {
            a.inst = 0;
            return;
        }
        if (b.attackInst == a.inst) return;
        a.inst = b.attackInst;
        a.power = b.attack;
        a.ms = now;
        a.x = b.x;
        a.y = b.y;
        a.vx = b.velKnown ? b.vx : 0.0;
        a.vy = b.velKnown ? b.vy : 0.0;
        a.air = !b.grounded;
        const int toward = sgn(other.x - b.x) != 0 ? sgn(other.x - b.x) : 1;
        a.face = b.facingKnown && b.facing != 0 ? b.facing : toward;
    };
    upd(visMy_, me, opp);
    upd(visOpp_, opp, me);
}

// Hitbox frames relative to the attacker's start state, anchored to the attacker's CURRENT position (threatSim's "linear"
// variant; drawing only, not a decision).
void Brain::visHits(const VisAtk& a, const Body& b, double now, int kind, std::vector<vis::Cap>& out) const {
    if (a.inst == 0 || world_ == nullptr || a.inst != b.attackInst) return;
    const std::vector<HitFrame>* fr = hit_.frames(a.power);
    if ((fr == nullptr || fr->empty()) && b.attack != 0 && b.attack != 0xFFFFFFFFu) fr = hit_.frames(b.attack);
    if (fr == nullptr || fr->empty()) return;
    const double e = std::max(0.0, now - a.ms);
    const double h = a.air ? floorDepth(world_, a.x, a.y) : 0.0;
    const bool run = !a.air && std::fabs(a.vx) >= 500.0;
    auto bandOff = [&](const HitFrame& f) { return f.band && (!a.air || h < f.hMin || h >= f.hMax); };
    double pox = 0.0, poy = 0.0, pt = 0.0, dx = 0.0, dy = 0.0;
    bool done = false;
    for (const HitFrame& f : *fr) {
        if (f.proj() || bandOff(f)) continue;
        const double ox = run ? f.oxRun : f.ox;
        if (!done && e <= f.tMs) {
            const double q = f.tMs > pt ? (e - pt) / (f.tMs - pt) : 1.0;
            dx = pox + q * (ox - pox);
            dy = poy + q * (f.oy - poy);
            done = true;
        }
        pox = ox;
        poy = f.oy;
        pt = f.tMs;
    }
    if (!done) {
        dx = pox;
        dy = poy;
    }
    double mx = a.x + a.face * dx, my = a.y + dy;
    if (a.air) {
        mx += a.vx * e / 1000.0;
        my += a.vy * e / 1000.0;
    }
    const double cx = b.x - mx, cy = b.y - my;
    for (const HitFrame& f : *fr) {
        const double t = f.tMs - e;
        if (t < -16.0) continue;
        if (t > 640.0) break;
        if (bandOff(f)) continue;
        const bool fixed = f.proj() && f.tCapMs <= e;
        double fx = 0.0, fy = 0.0;
        if (a.air) {
            const double dt = f.tCapMs / 1000.0;
            fx = a.x + a.face * f.ox + a.vx * dt;
            fy = f.floorRef ? a.y + h + (f.oy - 0.5 * (f.hMin + f.hMax)) : a.y + f.oy + a.vy * dt;
        } else {
            fx = a.x + a.face * (run ? f.oxRun : f.ox);
            fy = a.y + f.oy;
        }
        if (!fixed) {
            fx += cx;
            if (!f.floorRef) fy += cy;
        }
        const Capsule hc = hitCapsule(f, fx, fy, a.face);
        out.push_back({hc.ax, hc.ay, hc.bx, hc.by, hc.r, kind, std::max(0.0, t), false});
    }
}

void Brain::visOppHits(double now, const Body& opp, std::vector<vis::Cap>& out) const {
    visHits(visOpp_, opp, now, vis::kOppHit, out);
}

void Brain::visFill(double now, const Body& me, const Body& opp, const MoveTable& mt, bool botOn, vis::Frame& f) const {
    auto fig = [](const Body& b, vis::Fighter& o) {
        o.ok = b.ok;
        o.x = b.x;
        o.y = b.y;
        o.vx = b.velKnown ? b.vx : 0.0;
        o.vy = b.velKnown ? b.vy : 0.0;
        o.facing = b.facing != 0 ? b.facing : 1;
        o.grounded = b.grounded;
        o.hitstun = b.hitstun;
        o.dodging = b.dodgeKnown && b.dodging;
        o.dodgeCd = b.dodgeKnown && b.dodgeCd;
        o.damage = b.damage;
        o.attack = b.attack;
        o.weapon = b.weapon;
    };
    fig(me, f.me);
    fig(opp, f.opp);
    auto hurt = [&](const Body& b, int kind) {
        const Capsule c = hurtCapsule(b.x, b.y);
        f.caps.push_back({c.ax, c.ay, c.bx, c.by, c.r, kind, 0.0, false});
    };
    hurt(me, vis::kMyHurt);
    hurt(opp, vis::kOppHurt);
    visHits(visMy_, me, now, vis::kMyHit, f.caps);

    auto copyPath = [](const std::vector<PathPt>& p, std::vector<vis::Pt>& o) {
        for (std::size_t i = 0; i < p.size() && i < 40; ++i) o.push_back({p[i].x, p[i].y, p[i].stunned});
    };
    if (botOn && now - pathNow_ < 50.0) {
        copyPath(mePath_, f.mePath);
        copyPath(oppPath_, f.oppPath);
    } else if (world_ != nullptr) {
        std::vector<PathPt> p;
        predictPath(toPState(me), *world_, 40, p);
        copyPath(p, f.mePath);
        predictPath(toPState(opp), *world_, 40, p);
        copyPath(p, f.oppPath);
    }
    f.dodgeLenGround = dodgeLenMs_[0];
    f.dodgeLenAir = dodgeLenMs_[1];
    if (f.sdActive) {
        if (me.dodgeLen != 0 && me.dodgeEl >= 0.0) {
            f.dodgeLeftMs = std::max(0.0, static_cast<double>(me.dodgeLen) - me.dodgeEl);
        } else {
            f.dodgeLeftMs = std::max(0.0, dodgeLenMs_[me.grounded ? 0 : 1] - (now - myDodgeStartMs_));
        }
    }
    if (botOn) {
        f.state = stateName();
        f.why = visWhy_;
        f.open = visOpen_;
        if (now - own_.pressMs < 1500.0) f.own = own_.label + (own_.hit ? " (hit)" : "");
        f.attacks = attacks_;
        f.hits = hits_;
    }
    // KO thresholds: moves of the weapon I hold, relative to the opponent's current position (bot_ko_thresholds.csv model).
    const int face = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : (me.facing != 0 ? me.facing : 1);
    std::map<std::string, double> best;
    for (const Move* m : mt.movesFor(me.weapon, mt.heroName(me.heroId))) {
        const double need = killNeed(*m, opp, mt, face);
        if (need <= 0.0) continue;
        const auto it = best.find(m->kind);
        if (it == best.end() || need < it->second) best[m->kind] = need;
    }
    for (const auto& [k, need] : best) f.kills.push_back({k, need});
    std::sort(f.kills.begin(), f.kills.end(), [](const vis::KillRow& a, const vis::KillRow& b) { return a.need < b.need; });
    if (f.kills.size() > 7) f.kills.resize(7);
}

// v8.22 directional air dodge. On the ground, direction + Dodge = dash (not invulnerable), so air only.
// Candidate paths: in place (v = 0, air dodge duration), away, inward (toward / through the opponent). Directional dodge is Standard type:
// constant speed for dodge_dir_ms = Fast speed (66 sideways) x multiplier; the multiplier in 3 live samples is 0.56 / 0.57 / 0.67 (x) -
// 0.74 (y) (research/giris_yollari.md 7-8, H44 momentum multiplier NOT EXPLAINED) -> tried with both extremes, the worse one
// counts. Score: smallest effective gap to the hitbox in the frames after invulnerability ends.
int Brain::dodgeDir(double now, const Body& me, const Body& opp, std::uint32_t power, double sinceMs,
                    std::string& why, int* dyOut) const {
    why.clear();
    if (dyOut != nullptr) *dyOut = 0;
    dfolSetMs_ = -1.0e9;
    if (!dodgeDirOn_ || world_ == nullptr || me.grounded || me.hitstun || (me.state != 0 && me.state != 5)) return 0;
    // In the chase window, direction + Dodge becomes the Fast type (304 ms, speed 66): different model, dodge in place.
    if (now - ownDamageMs_ < chaseGuardMs_ + 60.0) return 0;
    if (!groundBelow(*world_, me.x, me.y)) return 0;  // offstage: the recovery logic decides
    // v8.24 chain jump: this attack needs the whole air dodge (in place, 352 ms); directional is 224 ms.
    if (chainJumpInst_ != 0 && opp.attackInst == chainJumpInst_) {
        ++chainSpots_;
        why = "dodge direction: IN PLACE (chain attack: the whole air dodge is needed)";
        return 0;
    }
    // v8.23 landing guard: if we land before the press is processed, direction + Dodge on the ground becomes a DASH (not invulnerable).
    // Source: v8.22 match 112.3 s, "INWARD" was pressed while falling at 1360 units/s, 122 units above the floor; 67 ms later the
    // bot was on the ground, the dodge did not start, x slid -257 (dash), and it was hit +104 ms after the press. The duration is computed without gravity
    // (the real landing is earlier), so the threshold is wide.
    if (dodgeDirLandMs_ > 0.0 && me.velKnown && me.vy > 1.0) {
        const double h = floorDepth(world_, me.x, me.y);
        const double tl = h / me.vy * 1000.0;
        if (tl < dodgeDirLandMs_) {
            if (now - dirLandGuardMs_ > 300.0) ++dirLandGuards_;
            dirLandGuardMs_ = now;
            char lb[160];
            std::snprintf(lb, sizeof(lb),
                          "dodge direction: IN PLACE (landing guard: %.0f units to the floor, fall %.0f units/s, ~%.0f ms)", h,
                          me.vy, tl);
            why = lb;
            return 0;
        }
    }
    bool touched = false;  // last eval: touched the ground during the dodge
    const auto evalT0 = std::chrono::steady_clock::now();
    auto eval = [&](int dx, double mult, double len, int down = 0, int fx = 0, bool ff = false) {
        PState s = toPState(me);
        s.hitstun = false;
        s.stunLeftMs = 0.0;
        s.impVx = s.impVy = 0.0;
        s.exVx = s.exVy = 0.0;
        // v8.37 post-dodge follow-up: hold / fast fall are ignored in predictPath during the dodge (Predict.cpp tick:
        // holdX '!dodging', gravity + fastFall '!dodging') and applied once the dodge ends.
        s.holdX = fx;
        s.fastFall = ff;
        s.grounded = false;
        s.vx = dx * dodgeDirSpeed_ * mult * 24.0;
        s.vy = 0.0;
        if (down != 0) {
            // v8.36 down / diagonal down: x 0.7071 per diagonal axis, y component x 0.9 (DodgeTypes; the measured
            // SideUp sample (31.1, 28.07) = 66 x 0.7071 x 0.667 / x 0.9 matches exactly). Pure down y 0.9 STATIC.
            const double diag = dx != 0 ? 0.7071 : 1.0;
            s.vx *= diag;
            s.vy = dodgeDirSpeed_ * dodgeDownY_ * diag * mult * 24.0;
        }
        s.dodgeLeftMs = len;
        std::vector<PathPt> p;
        predictPath(s, *world_, 56, p);
        touched = false;
        if (down != 0) {
            for (const PathPt& q : p) {
                if (q.tMs > len + dodgeDirLatMs_) break;
                if (q.grounded) touched = true;
            }
            if (touched) return -1.0e9;  // lands on the ground during the dodge: behavior unknown (UNSET), no candidate
        }
        if (fx != 0 || ff) {
            // The follow-up path must stay over the stage: horizontal hold must not pass the edge margin, fast fall must not land where there is no floor.
            const double tEnd = dodgeDirLatMs_ + len + dodgeDirLookMs_;
            for (const PathPt& q : p) {
                if (q.tMs > tEnd) break;
                if (fx != 0 && (q.x < stageL_ + dodgeDirEdgePad_ || q.x > stageR_ - dodgeDirEdgePad_)) return -1.0e9;
                if (!q.grounded && !groundBelow(*world_, q.x, q.y)) return -1.0e9;
            }
        }
        const ThreatSim ts = threatSim(now, me, opp, power, sinceMs, 0, false, 40.0, 40.0, &p, dodgeDirLatMs_ + len,
                                       dodgeDirLatMs_ + len + dodgeDirLookMs_);
        if (!ts.known) return -1.0e9;
        return std::min(ts.gap, 999.0);
    };
    const int toward = sgn(opp.x - me.x) != 0 ? sgn(opp.x - me.x) : 1;
    // v8.37 follow-up candidates: 0 = neutral (old behavior), 1 = hold away, 2 = fast fall, 3 = away + fast fall.
    // Candidate score = score of the best follow-up; if it is not at least dfolMinGain_ better than neutral, stay neutral.
    struct Fu {
        int fx;
        bool ff;
    };
    const Fu fus[4] = {{0, false}, {-toward, false}, {0, true}, {-toward, true}};
    auto best = [&](auto&& f, int& fi) {
        fi = 0;
        const double s0 = f(0, false);
        if (!dfolOn_ || s0 < -1.0e8 || s0 >= 999.0) return s0;
        double b = s0;
        for (int i = 1; i < 4; ++i) {
            const double si = f(fus[i].fx, fus[i].ff);
            if (si > b) {
                b = si;
                fi = i;
            }
        }
        if (b < s0 + dfolMinGain_) {
            fi = 0;
            return s0;
        }
        return b;
    };
    int fSpot = 0, fAway = 0, fIn = 0, fDown = 0, fDownAway = 0, fDownIn = 0;
    const double sSpot = best([&](int fx, bool ff) { return eval(0, 0.0, dodgeLenMs_[1], 0, fx, ff); }, fSpot);
    if (sSpot < -1.0e8) return 0;  // no frame table / attack reference
    auto dirScore = [&](int dx, int& fi) {
        fi = 0;
        const double endX = me.x + dx * dodgeDirSpeed_ * dodgeDirMultHi_ * 0.384 * (dodgeDirLenMs_ / 16.0);
        if (endX < stageL_ + dodgeDirEdgePad_ || endX > stageR_ - dodgeDirEdgePad_) return -1.0e9;
        return best(
            [&](int fx, bool ff) {
                return std::min(eval(dx, dodgeDirMultLo_, dodgeDirLenMs_, 0, fx, ff),
                                eval(dx, dodgeDirMultHi_, dodgeDirLenMs_, 0, fx, ff));
            },
            fi);
    };
    const double sAway = dirScore(-toward, fAway), sIn = dirScore(toward, fIn);
    // v8.36 down candidates: while the opponent attacks upward from below, the in-place / horizontal dodge stays in the column.
    auto downScore = [&](int dx, int& fi) {
        fi = 0;
        if (!dodgeDownOn_) return -1.0e9;
        const double endX = me.x + dx * dodgeDirSpeed_ * dodgeDirMultHi_ * 0.7071 * 0.384 * (dodgeDirLenMs_ / 16.0);
        if (dx != 0 && (endX < stageL_ + dodgeDirEdgePad_ || endX > stageR_ - dodgeDirEdgePad_)) return -1.0e9;
        return best(
            [&](int fx, bool ff) {
                return std::min(eval(dx, dodgeDirMultLo_, dodgeDirLenMs_, 1, fx, ff),
                                eval(dx, dodgeDirMultHi_, dodgeDirLenMs_, 1, fx, ff));
            },
            fi);
    };
    const double sDown = downScore(0, fDown), sDownAway = downScore(-toward, fDownAway),
                 sDownIn = downScore(toward, fDownIn);
    int pick = 0, pickDy = 0, pickFu = fSpot;
    if (dodgeDirPrefer_ && sIn >= dodgeDirInSafe_) {
        pick = toward;
        pickFu = fIn;
    } else if (dodgeDirPrefer_ && sAway >= dodgeDirSafe_) {
        pick = -toward;
        pickFu = fAway;
    } else if (sSpot <= 40.0) {
        // If hit when the in-place dodge ends: use a better direction if there is one (v8.36: including down / diagonal down).
        struct C {
            double sc;
            int dx, dy, fu;
        };
        const C cs[] = {{sAway, -toward, 0, fAway}, {sIn, toward, 0, fIn}, {sDown, 0, -1, fDown},
                        {sDownAway, -toward, -1, fDownAway}, {sDownIn, toward, -1, fDownIn}};
        const C* bc = &cs[0];
        for (const C& c : cs) {
            if (c.sc > bc->sc) bc = &c;
        }
        if (bc->sc > sSpot + 30.0) {
            pick = bc->dx;
            pickDy = bc->dy;
            pickFu = bc->fu;
        }
    }
    {
        const double us =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - evalT0).count();
        dirEvalUsSum_ += us;
        dirEvalUsMax_ = std::max(dirEvalUsMax_, us);
        ++dirEvalN_;
    }
    static const char* const kFuName[4] = {"none", "hold away", "fast fall", "away + fast fall"};
    if (pickFu != 0) {
        dfolSetMs_ = now;
        dfolDx_ = fus[pickFu].fx;
        dfolDy_ = fus[pickFu].ff ? -1 : 0;
        dfolInst_ = opp.attackInst;
        dfolName_ = kFuName[pickFu];
        ++dfolPicks_;
    }
    if (pickDy != 0) {
        ++dirDownDodges_;
        if (dyOut != nullptr) *dyOut = pickDy;
    }
    char b[300];
    auto fmt = [](double v, char* o, std::size_t n) {
        if (v < -1.0e8) std::snprintf(o, n, "none");
        else if (v >= 999.0) std::snprintf(o, n, "clear");
        else std::snprintf(o, n, "%.0f", v);
    };
    char a1[16], a2[16], a3[16], a4[16], a5[16], a6[16];
    fmt(sSpot, a1, sizeof(a1));
    fmt(sAway, a2, sizeof(a2));
    fmt(sIn, a3, sizeof(a3));
    fmt(sDown, a4, sizeof(a4));
    fmt(sDownAway, a5, sizeof(a5));
    fmt(sDownIn, a6, sizeof(a6));
    const char* pn = pickDy != 0 ? (pick == 0 ? "DOWN" : (pick == toward ? "DOWN + INWARD" : "DOWN + AWAY"))
                                 : (pick == 0 ? "IN PLACE" : (pick == toward ? "INWARD (toward opponent)" : "AWAY"));
    std::snprintf(b, sizeof(b),
                  "dodge direction: %s, then %s | smallest gap after dodge (with best follow-up): in place %s, away %s, "
                  "inward %s, down %s, down-away %s, down-inward %s (power %u)",
                  pn, kFuName[pickFu], a1, a2, a3, a4, a5, a6, power);
    why = b;
    return pickDy != 0 && pick == 0 ? 2 : pick;  // 2 = pure down (dx 0); the caller looks at dyOut
}

void Brain::noteDirDodge(double now, int dx, double x) const {
    dirDodgeMs_ = now;
    dirDodgeDx_ = dx;
    dirDodgeX0_ = x;
    ++dirDodges_;
}

// v8.17 empty-dodge measurement. If our own dodge started while the opponent's attack is ongoing, the smallest gap between the
// hitbox (at the attacker's REAL position) and my body (real position + the position when I pressed dodge) is tracked over the
// attack's damage frames; classified when the attack ends. Limit: if the dodge displaced me (directional / air), a "needed"
// dodge can look empty; so the position at press time also counts.
void Brain::closeDodgeObs() {
    if (obsInst_ != 0 && obsDodged_) {
        if (obsFrames_ == 0) {
            ++dodgeUnmeasured_;
            LOGI("  [bot] dodge measurement: NOT MEASURED (power %u, pressed at attack +%.0f ms): no damage frame seen "
                 "(not in table / attack ended before its damage frame)",
                 obsPower_, obsDodgeAt_);
        } else if (obsGap_ > emptyMargin_) {
            ++dodgeEmpty_;
            emptyGapSum_ += obsGap_;
            LOGW("  [bot] dodge measurement: EMPTY (power %u, pressed at attack +%.0f ms): hitbox closest %.0f units (+%.0f ms, "
                 "%d frames) > %.0f",
                 obsPower_, obsDodgeAt_, obsGap_, obsGapT_, obsFrames_, emptyMargin_);
        } else {
            ++dodgeNeeded_;
            LOGI("  [bot] dodge measurement: needed (power %u, pressed at attack +%.0f ms): hitbox gap %.0f (+%.0f ms)",
                 obsPower_, obsDodgeAt_, obsGap_, obsGapT_);
        }
    }
    obsInst_ = 0;
    obsDodged_ = false;
}

void Brain::trackDodgeUse(double now, const Body& me, const Body& opp, const SelfDodge& sd) {
    if (!emptyOn_) return;
    const bool dg = sd.ok && sd.active;
    const bool rise = dg && !obsSdPrev_;
    obsSdPrev_ = dg;
    if (obsInst_ != 0 && opp.attackInst != obsInst_) closeDodgeObs();
    if (opp.attackInst == 0 || opp.attackInst != oppInst_) return;
    if (obsInst_ != oppInst_) {
        obsInst_ = oppInst_;
        obsPower_ = oppPower_;
        obsGap_ = 1.0e9;
        obsGapT_ = -1.0;
        obsFrames_ = 0;
        obsDodged_ = false;
    }
    const double e = now - oppAtkStartMs_;
    if (rise && !obsDodged_) {
        obsDodged_ = true;
        obsDodgeAt_ = e;
        obsDodgeX_ = me.x;
        obsDodgeY_ = me.y;
    }
    const std::vector<HitFrame>* fr = hit_.frames(oppPower_);
    if (fr == nullptr) return;
    const int face = oppAtkFace_ != 0 ? oppAtkFace_ : 1;
    const double h = oppAtkAir_ ? floorDepth(world_, oppAtkX_, oppAtkY_) : 0.0;
    for (const HitFrame& f : *fr) {
        if (f.tMs < e - 16.0) continue;
        if (f.tMs > e + 16.0) break;
        if (f.band && (!oppAtkAir_ || h < f.hMin || h >= f.hMax)) continue;
        double fx = opp.x, fy = opp.y;
        if (f.proj()) {
            if (oppAtkAir_) {
                const double dt = f.tCapMs / 1000.0;
                fx = oppAtkX_ + face * f.ox + oppAtkVx_ * dt;
                fy = f.floorRef ? oppAtkY_ + h + (f.oy - 0.5 * (f.hMin + f.hMax)) : oppAtkY_ + f.oy + oppAtkVy_ * dt;
            } else {
                fx = oppAtkX_ + face * f.ox;
                fy = oppAtkY_ + f.oy;
            }
        }
        const Capsule hc = hitCapsule(f, fx, fy, face);
        double g = capsuleGap(hc, hurtCapsule(me.x, me.y));
        if (obsDodged_) g = std::min(g, capsuleGap(hc, hurtCapsule(obsDodgeX_, obsDodgeY_)));
        ++obsFrames_;
        if (g < obsGap_) {
            obsGap_ = g;
            obsGapT_ = e;
        }
    }
}

// v8.16 fast landing. Source: 2026-12-05 v8.15 match (Werewolf, CPU opponent, 87 s): bot spent 66.9 s in the air / 20.1 s on the ground;
// uninterrupted air streaks of 7-10 s, 600-1100 units above the ground. Result: air dodge (game cd 2960 ms, 5 times),
// 8 attacks through the grounded opponent's 52 end-lag window, 5 hits + KO from the opponent's up heavy strike (power 343
// x4, KO from above at 203 damage with power 394), signatures (ground moves) were never usable. Rule: while in the air, over the
// stage, falling, with no air work to do (approach / wait / edge wait), hold Down (fast fall).
// Not applied if the opponent is above (aiming to stay in the air) or attacks from right below.
// v8.38 drop through platform: when standing on a soft (one-way) platform and the opponent is below, hold Down (Down while standing drops
// through a soft platform). Source: 2026-12-06 online match (kayit-20261206-215047, floor y 570 + soft 220 / 0): with the opponent
// below, the bot stayed at platform level for 41.2 s; 35 of 48 platform drops were in the 'yaklas' (approach) state, 26 during fast fall
// (vy > 1000) -> holding Down in the air does NOT pass through the platform. Crossing with Down while standing: 288.04 s (y 219 on ground -> 222, 225).
// moveTo only pressed horizontal direction. No drop if the opponent attacks from below (close); there must be floor below the platform.
void Brain::platformDrop(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad) {
    bool on = false;
    const Segment* st = nullptr;
    if (dropOn_ && w.ok && me.grounded && !me.hitstun && (me.state == 0 || me.state == 5) &&
        (state_ == State::Approach || state_ == State::Hold || state_ == State::EdgeGuard) && !sd.active &&
        !sd.ownAttack && me.attackInst == 0 && !own_.active && now >= commitUntil_ && now >= commit2Until_ &&
        pad.dirY() == 0) {
        st = standingSeg(w, me.x, me.y);
        const bool oppLive = opp.state == 0 || opp.state == 5 || opp.state == 6;
        const bool oppHotNear = opp.attackInst != 0 && std::fabs(opp.x - me.x) < dropHotDx_;
        if (st != nullptr && st->soft() && (st->type & 1u) == 0 && oppLive && opp.y > me.y + dropMinDy_ &&
            !oppHotNear && groundBelow(w, me.x, me.y + 30.0)) {
            on = true;
        }
    }
    if (on) {
        pad.setDir(pad.dirX(), -1);
        if (!dropPrev_) {
            ++drops_;
            LOGI("  [bot] drop through platform: soft platform y %.0f, opponent %.0f units below (dx %.0f)", me.y, opp.y - me.y,
                 opp.x - me.x);
        }
    }
    dropPrev_ = on;
}

// v8.38 climb onto platform: with the opponent on a soft platform (grounded) more than climb_min_dy above, ground jump + air jumps near
// the apex (at most 2), direction toward the platform's x range; no Down (a soft platform is passed from below and landed on).
// Source: 2026-12-06 offline match (user screenshot "cannot move"): 1072.8..1090.9 s bot
// (2266, 1849) on the ground, opponent dx -31 dy -700 on a soft platform; the decision "opponent above: jump" = ground jump only
// (~400 units: v 55.56 reg, gravity 1.44 / tick), no air jump was ever pressed -> 18 s jump-fall loop.
void Brain::platformClimb(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad) {
    const bool okState = state_ == State::Approach || state_ == State::Hold;
    if (!climbOn_ || !w.ok || me.hitstun || (me.state != 0 && me.state != 5) || sd.active || sd.ownAttack ||
        me.attackInst != 0 || own_.active || !okState) {
        climbing_ = false;
        return;
    }
    const bool oppLive = opp.state == 0 || opp.state == 5 || opp.state == 6;
    const Segment* os = opp.grounded ? standingSeg(w, opp.x, opp.y) : nullptr;
    if (!oppLive || os == nullptr || !os->soft() || (os->type & 1u) != 0 || opp.y > me.y - climbMinDy_ ||
        std::fabs(opp.x - me.x) > climbMaxDx_) {
        climbing_ = false;
        return;
    }
    const double a = os->x1 + 40.0, b = os->x2 - 40.0;
    const double tx = a < b ? std::clamp(opp.x, a, b) : 0.5 * (os->x1 + os->x2);
    const double py = (os->x2 > os->x1) ? os->y1 + (os->y2 - os->y1) * (tx - os->x1) / (os->x2 - os->x1) : os->y1;
    const int dir = std::fabs(tx - me.x) > 30.0 ? sgn(tx - me.x) : 0;
    const int jumpsUsed = me.airJumpsUsed >= 0 ? me.airJumpsUsed : jumpsSinceGround_;
    if (me.grounded) {
        if (now - climbStartMs_ > 300.0) climbing_ = false;
        if (climbing_) {
            pad.setDir(dir, 0);
            return;
        }
        // if stepCore pressed "opponent above: jump" on the same tick (lastJumpMs_ == now), that jump counts as the first of the climb.
        const bool coreJumped = lastJumpMs_ == now;
        if (std::fabs(tx - me.x) < climbStartDx_ && opp.attackInst == 0 &&
            (coreJumped || (now >= commitUntil_ && now >= commit2Until_ && now - lastJumpMs_ > 250.0))) {
            pad.setDir(dir, 0);
            if (!coreJumped) pad.tap(Act::Jump, now, tapMs_);
            lastJumpMs_ = now;
            climbing_ = true;
            climbStartMs_ = now;
            climbAirJumps_ = 0;
            ++climbs_;
            LOGI("  [bot] platform climb #%d: opponent %.0f units above, soft platform y %.0f (x %.0f..%.0f), target x %.0f",
                 climbs_, me.y - opp.y, py, os->x1, os->x2, tx);
        }
        return;
    }
    if (!climbing_) return;
    if (now - climbStartMs_ > climbMaxMs_) {
        climbing_ = false;
        return;
    }
    pad.setDir(dir, 0);
    // We are below the platform top and near the apex (rise speed below climb_apex_vy): air jump.
    // If the ballistic apex clears the platform top by climb_clear, the jump is not spent (--climb-test: 1 air jump apex
    // 713 units, platform 700; without the rule the 2nd jump is also pressed, landing +992 -> +1840 ms).
    bool clears = false;
    if (me.velKnown && world_ != nullptr) {
        PState bs = toPState(me);
        bs.holdX = dir;
        bs.fastFall = false;
        std::vector<PathPt> bp;
        predictPath(bs, *world_, 40, bp);
        for (const PathPt& q : bp) {
            if (q.y < py - climbClear_) {
                clears = true;
                break;
            }
            if (q.vy > 0.0) break;
        }
    }
    if (!clears && me.y > py - 2.0 && me.velKnown && me.vy > -climbApexVy_ && jumpsUsed < 2 &&
        now - lastJumpMs_ > 150.0) {
        pad.tap(Act::Jump, now, tapMs_);
        lastJumpMs_ = now;
        ++climbAirJumps_;
        ++climbAirTotal_;
    }
    if (me.y < py - 5.0 && me.velKnown && me.vy >= 0.0 && !climbAbove_) {
        climbAbove_ = true;
        ++climbReached_;
        LOGI("  [bot] platform climb: got on top of the platform (%d air jumps, %.0f ms)", climbAirJumps_,
             now - climbStartMs_);
    }
    if (me.y >= py - 5.0) climbAbove_ = false;
}

void Brain::landFast(double now, const Body& me, const Body& opp, const World& w, const SelfDodge& sd, Pad& pad) {
    bool on = false;
    // v8.52 DJFF: while the dash jump window is open, the apex is not awaited and Down is pressed immediately.
    // The window closes on touching the ground (loop: dash -> jump -> down -> land -> repeat).
    if (me.grounded) {
        djffUntilMs_ = -1.0e9;
        djffPrev_ = false;
        // v8.53b: on landing, write the real timeline of the dash -> landing loop once
        if (djTracking_ && djDashMs_ > -1.0e11) {
            LOGI("  [bot] DJFF measurement: dash+0 -> jump +%.0f (planned) | takeoff +%.0f | down +%.0f | apex +%.0f "
                 "(height %.0f) | landing +%.0f ms | horizontal %.0f units",
                 djJumpAt_ - djDashMs_, djAirMs_ > -1.0e11 ? djAirMs_ - djDashMs_ : -1.0,
                 djDownMs_ > -1.0e11 ? djDownMs_ - djDashMs_ : -1.0,
                 djApexMs_ > -1.0e11 ? djApexMs_ - djDashMs_ : -1.0, djY0_ - djApexY_, now - djDashMs_,
                 std::fabs(me.x - djX0_));
            djTracking_ = false;
        }
    } else if (djTracking_) {
        if (djAirMs_ < -1.0e11) djAirMs_ = now;
        if (me.y < djApexY_) {
            djApexY_ = me.y;
            djApexMs_ = now;
        }
    }
    const bool djffWin = djffOn_ && !me.grounded && now >= djffFromMs_ && now <= djffUntilMs_ && !me.hitstun &&
                         (me.state == 0 || me.state == 5) && !sd.active && !sd.ownAttack && me.attackInst == 0 &&
                         !own_.active;
    if (djffWin) {
        on = true;
        if (!djffPrev_) {
            ++djffs_;
            if (djTracking_ && djDownMs_ < -1.0e11) djDownMs_ = now;
        }
        djffPrev_ = true;
    } else if (landOn_ && !me.grounded && !me.hitstun && (me.state == 0 || me.state == 5) &&
        (landAnyState_ ? (state_ != State::Recover && state_ != State::Escape)
                       : (state_ == State::Approach || state_ == State::Hold || state_ == State::EdgeGuard ||
                          state_ == State::Pickup)) && !sd.active &&
        now - edgeAirLeaveMs_ > 60.0 && !sd.ownAttack && me.attackInst == 0 && !own_.active && now >= commitUntil_ && now >= commit2Until_ &&
        pad.dirY() == 0 && me.velKnown && me.vy >= 0.0 && w.ok && groundBelow(w, me.x, me.y)) {
        const double h = floorDepth(&w, me.x, me.y);
        const bool oppAbove = opp.y < me.y - landOppAbove_;
        const bool oppHotBelow = opp.attackInst != 0 && opp.y > me.y && std::fabs(opp.x - me.x) < landClearDx_;
        on = h > landMinHeight_ && h < 1.0e4 && !oppAbove && !oppHotBelow;
    }
    if (!djffWin) djffPrev_ = false;
    if (on) {
        pad.setDir(pad.dirX(), -1);
        landFastMs_ += stepDt_;
        if (!landPrev_) ++landFasts_;
    }
    landPrev_ = on;
}

void Brain::unstick(double now, const Body& me, const World& w, const SelfDodge& sd, Pad& pad) {
    const int dir = pad.dirX();
    // Stunned / dodging / own attack / spawning: no progress is expected even with direction held. Recovery (offstage)
    // uses its own jump logic.
    const bool free = !me.hitstun && (me.state == 0 || me.state == 5) && !sd.active && me.attackInst == 0 &&
                      state_ != State::Recover;
    if (!free || dir == 0 || dir != wallDir_) {
        wallDir_ = free ? dir : 0;
        wallSinceMs_ = now;
        wallX0_ = me.x;
        wallLogged_ = false;
        return;
    }
    // Position frozen but the read velocity is high = stale data (2026-12-05 v8.15 match: for 17.4-19.4 s the position
    // (1527,1761) v(1020,1178) was read as constant, the bot jumped 11 times for nothing). On a real wall the velocity is ~0.
    // v8.17: horizontal velocity (not total velocity): a vertically falling body does not advance in x, that is not frozen data (24
    // false "position frozen" in the v8.16 match, example 15.7 s velocity (241,-1089)).
    if (me.velKnown && std::fabs(me.vx) > 300.0 && std::fabs(me.x - wallX0_) <= 12.0 &&
        now - wallSinceMs_ > wallQuickMs_) {
        if (!wallStalePrev_) {
            ++wallStale_;
            LOGW("  [bot] position frozen: %.0f ms at the same x but velocity (%.0f,%.0f) -> not counted as a wall | me (%.0f,%.0f)",
                 now - wallSinceMs_, me.vx, me.vy, me.x, me.y);
        }
        wallStalePrev_ = true;
        return;
    }
    wallStalePrev_ = false;
    if (std::fabs(me.x - wallX0_) > 12.0) {
        wallSinceMs_ = now;
        wallX0_ = me.x;
        if (wallLogged_) {
            LOGI("  [bot] wall cleared (%.0f ms): me (%.0f,%.0f)", now - wallEpisodeMs_, me.x, me.y);
            wallLogged_ = false;
        }
        return;
    }
    if (!wallOn_) return;
    const bool touch = (dir < 0 && me.wall == 1) || (dir > 0 && me.wall == 2);
    const bool geo = w.ok && wallAhead(w, me.x, me.y, dir, wallLook_);
    const double stall = now - wallSinceMs_;
    if (stall < ((touch || geo) ? wallQuickMs_ : wallBlindMs_)) return;
    if (!wallLogged_) {
        wallLogged_ = true;
        wallEpisodeMs_ = now;
        ++wallEpisodes_;
        LOGI("  [bot] wall: dir %+d, no progress for %.0f ms (contact %d, segment ahead %d) -> jump | me (%.0f,%.0f) %s",
             dir, stall, me.wall, geo ? 1 : 0, me.x, me.y, me.grounded ? "ground" : "air");
    }
    const bool rising = me.velKnown && me.vy < -250.0;
    if (!rising && now - lastJumpMs_ > wallJumpGapMs_ && now >= commitUntil_) {
        pad.tap(Act::Jump, now, tapMs_);
        lastJumpMs_ = now;
        ++wallJumps_;
    }
}

void Brain::stepCore(double now, const Body& me, const Body& opp, const World& w, const std::vector<Item>& items,
                     const MoveTable& mt, const SelfDodge& sd, const Threat& th, Pad& pad) {
    visOpen_ = "-";
    trackOpp(now, me, opp);
    trackOwnAttack(now, me, opp);
    // v8.28 follow-up: while the opponent is stunned by our hit, update the follow-up end (stun end + tail).
    if (followOn_ && lastOwnHitInst_ != 0 && opp.hitBy && *opp.hitBy == lastOwnHitInst_ &&
        (opp.hitstun || opp.state == 6) && now - ownHitMs_ < 2500.0) {
        const bool canDodgeOut = opp.dodgeKnown && !opp.dodgeCd;
        const double until = now + stunLeftMs(opp) + followTail(canDodgeOut);
        if (followInst_ != lastOwnHitInst_) {
            followInst_ = lastOwnHitInst_;
            ++followWindows_;
        }
        followUntilMs_ = until;
    }
    if (opp.dodgeKnown && opp.dodging) followUntilMs_ = -1.0e12;  // dodged: the OppDodgeEnd penalty takes over
    trackSelf(now, me, mt);
    observeCpuCombo(now, me, opp, mt);
    moveBookResolve(now, false);
    saveCombos(now, false);
    // Gadget hold: when it leaves the hand, log how it left (thrown, or dropped when hit).
    if (me.weapon != gadgetHeld_) {
        if (!gadgetHeld_.empty()) {
            const bool thrown = lastThrowMs_ >= gadgetSinceMs_ && now - lastThrowMs_ < 600.0;
            LOGI("  [bot] gadget %s left the hand (held %.0f ms): %s", gadgetHeld_.c_str(), now - gadgetSinceMs_,
                 thrown ? "thrown" : (me.hitstun || me.state == 6 ? "dropped when hit" : "left without a throw"));
        }
        if (hornPending_) {
            LOGI("  [bot] horn: %s key, left the hand %.0f ms after the press (weapon %s, my power %u)",
                 hornKey_ == 0 ? "light" : "heavy", now - hornPressMs_, me.weapon.c_str(), me.attack);
            hornPending_ = false;
        }
        gadgetHeld_.clear();
        if (gadgetOn_ && isGadget(me.weapon, mt, me.heroId)) {
            gadgetHeld_ = me.weapon;
            gadgetSinceMs_ = now;
            ++gadgetSeen_;
        }
    }
    // v8.42 horn result: if my own attack power was read after the press, the key is right; otherwise try the next key.
    if (hornPending_ && me.weapon == hornName_) {
        if (me.attack != 0 && me.attack != 0xFFFFFFFFu && me.attack != hornPrevAttack_) {
            ++hornOk_[hornKey_];
            hornWorks_ = true;
            hornPending_ = false;
            LOGI("  [bot] horn: with the %s key power %u started (after %.0f ms) | light %d/%d, heavy %d/%d",
                 hornKey_ == 0 ? "light" : "heavy", me.attack, now - hornPressMs_, hornOk_[0], hornTries_[0], hornOk_[1],
                 hornTries_[1]);
        } else if (now - hornPressMs_ > hornCheckMs_) {
            hornPending_ = false;
            LOGI("  [bot] horn: the %s key did not start a power within %.0f ms (my power %u)", hornKey_ == 0 ? "light" : "heavy",
                 hornCheckMs_, me.attack);
            if (!hornWorks_ && hornKey_ < 2) ++hornKey_;
        }
    }
    if (me.grounded) jumpsSinceGround_ = 0;
    stageL_ = w.stageL;
    stageR_ = w.stageR;
    world_ = &w;
    trackUnarmed(now, me);
    choosePickup(me, w, items);
    // The opponent's damage counter went up: our strike (or projectile) hit -> the chase window restarted.
    if (opp.damage >= 0.0) {
        if (prevOppDamage_ >= 0.0 && opp.damage > prevOppDamage_ + 0.01) ownDamageMs_ = now;
        prevOppDamage_ = opp.damage;
    }
    {
        const bool guard = now - ownDamageMs_ < chaseGuardMs_;
        if (guard && !chaseGuardPrev_) ++chaseGuardWindows_;
        chaseGuardPrev_ = guard;
    }
    dashOkNow_ = dashAllowed(now, me, sd) && now >= brakeUntilMs_;
    if (now < baitWatchUntil_ && !baitWatchSeen_ && opp.dodgeKnown && opp.dodging) {
        baitWatchSeen_ = true;
        ++baitCaught_;
        LOGI("  [bot] bait taken: CPU dodged (%d/%d), wait for the end of the dodge", baitCaught_, baitTries_);
    }

    // Our own dodge: start / end edges (auto-dodge presses it). The duration is measured.
    bool dodgeJustEnded = false;
    if (sd.ok) {
        if (sd.active && !lastSdActive_) {
            myDodgeStartMs_ = now;
            myDodgeAir_ = !me.grounded;
            myDodgeDir_ = now - dirDodgeMs_ < 250.0;
            // v8.37: if dodgeDir picked a follow-up for this dodge (at most 150 ms before the press), arm it.
            dfolArmed_ = dfolOn_ && now - dfolSetMs_ < 150.0;
            dfolUntil_ = 1.0e18;
            dfolCounted_ = false;
            dfolSetMs_ = -1.0e9;
            // Did a dash press turn into a dodge? (measurement of the chase window guard)
            if (!chaseDodge_ && now - lastDashMs_ < 160.0 && now - ownDamageMs_ < 450.0) {
                ++strayChase_;
                LOGW("  [bot] WARNING: dash press turned into a real dodge (+%.0f ms after the dash, +%.0f ms after the last damage, "
                     "guard %.0f ms): dodge right burned",
                     now - lastDashMs_, now - ownDamageMs_, chaseGuardMs_);
            }
            // An air dodge we pressed ourselves for recovery is not for punishing.
            punishTried_ = now - lastAirDodgeMs_ < 400.0;
        } else if (!sd.active && lastSdActive_ && myDodgeStartMs_ > 0.0) {
            dodgeJustEnded = true;
            const double len = now - myDodgeStartMs_;
            double& L = dodgeLenMs_[myDodgeAir_ ? 1 : 0];
            if (chaseDodge_) {
                LOGI("  [bot] chase dodge ended: %.0f ms", len);
            } else if (myDodgeDir_) {
                // A directional dodge duration must not corrupt the in-place dodge duration (dodgeLenMs_); displacement is for verification.
                ++dirDodgeSeen_;
                LOGI("  [bot] directional dodge ended: %.0f ms (expected %.0f), x %+.0f units (requested direction %+d)", len,
                     dodgeDirLenMs_, me.x - dirDodgeX0_, dirDodgeDx_);
            } else if (len > 200.0 && len < 500.0) {
                if (std::fabs(len - L) > 24.0) {
                    LOGI("  [bot] dodge duration measured (%s): %.0f ms (previous %.0f)", myDodgeAir_ ? "air" : "ground", len,
                         L);
                }
                L = len;
            }
        }
        lastSdActive_ = sd.active;
    }
    // If the punish strike stayed in the buffer (dodge lasted longer than predicted, buffer 4 ticks = 48 ms), press again when the dodge ends.
    if (dodgeJustEnded && own_.active && own_.open == Open::OwnDodge && own_.inst == 0 && !own_.retapped &&
        now - own_.pressMs > 40.0) {
        const bool dir = own_.dx != 0 || own_.dy != 0;
        pad.setDir(own_.dx, own_.dy);
        pad.tap(own_.key, now + (dir ? dirLeadMs_ : 0.0), tapMs_);
        own_.retapped = true;
        own_.pressMs = now + (dir ? dirLeadMs_ : 0.0);
        commitDx_ = own_.dx;
        commitDy_ = own_.dy;
        commitUntil_ = own_.pressMs + tapMs_ + 25.0;
        LOGI("  [bot] punish strike pressed again when the dodge ended");
    }

    // v8.42: offstage (no floor to land on below me), combo follow-up only if I can return with a spare jump after the edge guard budget.
    // Source: 2026-12-07 online match, a stock was lost at 21 damage: in edge guard after "return budget ran out"
    // the combo buffer pressed a second DAir (this block runs before the offstage step,
    // skipping the return check) -> x 52, y 2396 (546 below the floor).
    const auto comboOffOk = [&]() -> bool {
        if (!comboOffGuardOn_ || me.grounded || groundBelow(w, me.x, me.y)) return true;
        buildPaths(now, me, opp);
        PState fut = toPState(me);
        double fvx = 0, fvy = 0;
        pathAt(mePath_, me, edgeBudgetMs_, fut.x, fut.y, fvx, fvy);
        fut.vx = fvx;
        fut.vy = fvy;
        const int ju = me.airJumpsUsed >= 0 ? me.airJumpsUsed : jumpsSinceGround_;
        const int jl = std::max(0, 2 - ju);
        const int reserve = jl >= 2 ? jl - 1 : jl;
        const bool ok = canReturn(w, fut, reserve) || (me.recoveryUsed == 0 && canReturn(w, fut, jl));
        if (!ok) ++comboOffBlocked_;
        return ok;
    };
    // v8.26 combo buffer: if the buffered follow-up was lost (my previous attack ended later than predicted; buffer 48 ms) and
    // the opponent's stun still suffices, press once more.
    if (own_.active && own_.buffered && own_.inst == 0 && !own_.retapped && me.attackInst == 0 &&
        now - myAtkEndMs_ >= 24.0 && now - own_.pressMs >= 24.0) {
        const Move* mv = mt.byPower(own_.power);
        const double need = mv != nullptr ? mv->frame * 16.0 + 16.0 : 1.0e9;
        const bool canDodgeOut = opp.dodgeKnown && !opp.dodgeCd;
        own_.retapped = true;
        const double tail = followOn_ ? followTail(canDodgeOut) : (canDodgeOut ? comboBufTailMs_ : 40.0);
        if ((opp.hitstun || opp.state == 6) && stunLeftMs(opp) + tail >= need && comboOffOk()) {
            const bool dir = own_.dx != 0 || own_.dy != 0;
            pad.setDir(own_.dx, own_.dy);
            pad.tap(own_.key, now + (dir ? dirLeadMs_ : 0.0), tapMs_);
            own_.pressMs = now + (dir ? dirLeadMs_ : 0.0);
            commitDx_ = own_.dx;
            commitDy_ = own_.dy;
            commitUntil_ = own_.pressMs + tapMs_ + 25.0;
            ++comboBufRetaps_;
            LOGI("  [bot] combo buffer: follow-up did not start, pressed again after my attack ended (opponent stun %.0f ms)",
                 stunLeftMs(opp));
        } else {
            LOGI("  [bot] combo buffer: follow-up did not start, opponent stun is not enough (%.0f ms): not pressed again",
                 stunLeftMs(opp));
        }
    }
    // v8.26 combo buffer: when my hitting attack has <= combo_buffer_lead_ms left, before the opponent's stun ends, press the
    // follow-up that will hit now (the game buffer is 4 ticks = 48 ms; the move starts as soon as my attack ends).
    if (comboBufOn_ && own_.active && own_.inst != 0 && own_.hit && me.attackInst == own_.inst && !sd.active &&
        (opp.hitstun || opp.state == 6) && opp.hitBy && *opp.hitBy == own_.inst && now >= commitUntil_ &&
        now >= commit2Until_) {
        const double remOwn = ownRemainMs(now, me, mt);
        const double sr = stunLeftMs(opp);
        if (remOwn >= 0.0 && remOwn <= comboBufLeadMs_ && sr > remOwn + 32.0 && comboOffOk()) {
            const bool canDodgeOut = opp.dodgeKnown && !opp.dodgeCd;
            Window cw;
            cw.open = followOn_ ? Open::Follow : Open::Stun;
            cw.locked = true;
            cw.maxT = followOn_ ? sr + followTail(canDodgeOut) : (canDodgeOut ? sr + comboBufTailMs_ : sr + 40.0);
            char cb[176];
            std::snprintf(cb, sizeof(cb), "combo buffer: %s ends in %.0f ms, opponent stun %.0f ms%s",
                          own_.kind.c_str(), remOwn, sr, canDodgeOut ? "" : " (dodge on cooldown)");
            cw.why = cb;
            const OwnAtk prev = own_;
            std::string cnote;
            if (tryAttack(now, me, opp, mt, pad, cw, std::max(1.0, remOwn - 16.0), cnote)) {
                OwnAtk next = own_;
                next.buffered = true;
                next.quickPrev = prev.power;
                own_ = prev;
                finishOwn(now, me, opp, false);
                own_ = next;
                ++comboBufs_;
                state_ = State::Attack;
                say(now, cnote, me, opp);
                return;
            }
            if (comboBufNoInst_ != prev.inst) {
                comboBufNoInst_ = prev.inst;
                ++comboBufNoMove_;
                LOGI("  [bot] combo buffer: no suitable follow-up (%s, %.0f ms until my attack ends, opponent stun %.0f ms, "
                     "opponent dx=%.0f dy=%.0f)",
                     prev.kind.c_str(), remOwn, sr, opp.x - me.x, opp.y - me.y);
            }
        }
    }
    // v8.26 Scythe "active input": on grounded SLight / DLight the direction is read AFTER the hold binds. Direction held ->
    // the sweeping variant (ScytheSideForward / ScytheDownHitForward), no direction -> the variant that allows a follow-up (ScytheSideHit /
    // ScytheDownHit; source: brawlhalla.wiki.gg/wiki/Scythe, power names bot_powers.csv). Direction is released during the base phase.
    if (scytheNeutralOn_ && own_.active && own_.inst != 0 && me.attackInst == own_.inst && me.attack == own_.power &&
        me.grounded && own_.weapon == "Scythe" && (own_.kind == "SLight" || own_.kind == "DLight") &&
        now >= commitUntil_ && now >= commit2Until_) {
        if (scytheNeutralInst_ != own_.inst) {
            scytheNeutralInst_ = own_.inst;
            ++scytheNeutral_;
        }
        pad.setDir(0, 0);
        return;
    }

    // While a strike / dodge press is in progress the chosen direction is held (the direction key must be held on the press tick).
    if (now < commitUntil_) {
        pad.setDir(commitDx_, commitDy_);
        return;
    }
    if (now < commit2Until_) {
        pad.setDir(commit2Dx_, commit2Dy_);
        return;
    }

    const double cx = (w.stageL + w.stageR) / 2.0;
    const int toCenter = sgn(cx - me.x) != 0 ? sgn(cx - me.x) : 1;
    const double panic = w.aiOk ? w.panicLine : w.mainY + 500.0;
    const bool overStage = me.x >= w.stageL - 10.0 && me.x <= w.stageR + 10.0;
    // Offstage: no floor to land on below us (being in the air over a platform / over the stage is not offstage).
    const bool offstage = !me.grounded && (!groundBelow(w, me.x, me.y) || me.y >= panic);
    const int jumpsUsed = me.airJumpsUsed >= 0 ? me.airJumpsUsed : jumpsSinceGround_;
    const int jumpsLeft = 2 - jumpsUsed;  // at most 2 air jumps (_-43A #3086)
    std::string why;

    // 0. KO / respawn wait (state 6 = hit and launched: handled like stun)
    if (me.state != 0 && me.state != 5 && me.state != 6) {
        pad.setDir(0, 0);
        state_ = State::Wait;
        say(now, "waiting for respawn (state " + std::to_string(me.state) + ")", me, opp);
        return;
    }
    // 1. Stunned: movement is locked, steer toward the stage (DI).
    if (me.hitstun || me.state == 6) {
        int di = offstage || !overStage ? toCenter : 0;
        // v8.34: DI offstage also follows the simulation direction (do not DI toward the void).
        if (di != 0 && recSimOn_) {
            const int sd2 = recoverDir(w, toPState(me), std::max(0, jumpsLeft), recDirPrev_);
            if (sd2 != 0) di = sd2;
        }
        pad.setDir(di, 0);
        state_ = State::Stun;
        say(now, "stunned: steer toward the stage", me, opp);
        return;
    }
    // 2. Recovery: in the air and no floor below us.
    // v8.46: if unarmed and the chosen item is on a separate floor outside the main floor's x range (island) and the sim holds
    // the landing on that floor, transit to the target first. Returning to the main floor stays in normal recovery (recovery / wall / air dodge).
    if (offstage && me.y < panic && pickOk_ && w.mainR > w.mainL) {
        const Segment* tgo = itemSeg(w, pickX_, pickY_);
        if (tgo != nullptr && (tgo->x2 < w.mainL || tgo->x1 > w.mainR) && transitStep(now, me, opp, w, jumpsLeft, pad)) {
            return;
        }
    }
    if (offstage) {
        // v8.18 edge guard: if the opponent is also offstage and the target is suitable, hit / approach them first. Condition: from my
        // ballistic state edgeBudget ms later, I can return to the stage keeping one jump in reserve (1 of 2 if I have 2).
        // Recovery, air dodge and wall are not counted in the budget (reserve).
        if (edgeTarget(me, opp, w) && jumpsLeft >= 1 && me.y <= w.mainY + edgeDepthMax_ && me.y < panic - 60.0) {
            buildPaths(now, me, opp);
            PState fut = toPState(me);
            {
                double vx = 0, vy = 0;
                pathAt(mePath_, me, edgeBudgetMs_, fut.x, fut.y, vx, vy);
                fut.vx = vx;
                fut.vy = vy;
            }
            const int reserve = jumpsLeft >= 2 ? jumpsLeft - 1 : jumpsLeft;
            PState drift = toPState(me);
            {
                double vx = 0, vy = 0;
                pathAt(mePath_, me, edgeDriftMs_, drift.x, drift.y, vx, vy);
                drift.vx = vx;
                drift.vy = vy;
            }
            if (canReturn(w, drift, reserve)) {
                edgeOffMs_ += stepDt_;
                if (!edgeOffPrev_) {
                    edgeOffPrev_ = true;
                    ++edgeChases_;
                }
                // I cannot jump during the attack: after the attack budget I must be able to return with a reserve, or (if recovery is ready) with all
                // my jumps.
                const bool atkSafe =
                    canReturn(w, fut, reserve) || (me.recoveryUsed == 0 && canReturn(w, fut, jumpsLeft));
                const bool canAtk = !sd.ownAttack && !own_.active && now - lastAttackMs_ > attackGapMs_ &&
                                    !(sd.ok && sd.active);
                if (canAtk && !atkSafe) ++edgeAtkBlocked_;
                if (canAtk && atkSafe) {
                    Window ew;
                    ew.open = Open::OffStage;
                    ew.maxT = edgeMaxHitMs_;
                    ew.why = "edge guard";
                    std::string en;
                    if (tryAttack(now, me, opp, mt, pad, ew, 0.0, en)) {
                        ++edgeAttacks_;
                        state_ = State::Attack;
                        say(now, en + " | edge guard (offstage)", me, opp);
                        return;
                    }
                }
                state_ = State::EdgeGuard;
                const double d = opp.x - me.x;
                pad.setDir(std::fabs(d) > 40.0 ? sgn(d) : 0, 0);
                // v8.34 jump while chasing: if the opponent is above me and I am falling, use the extra jumps beyond the reserve to rise
                // (1 of 2 jumps; the remaining 1 + recovery are for returning).
                const bool fallingNow = me.velKnown && me.vy > 0.0;
                if (edgeChaseJumpOn_ && jumpsLeft >= 2 && fallingNow && opp.y < me.y - 60.0 &&
                    now - lastJumpMs_ > jumpGapMs_ && !own_.active) {
                    pad.tap(Act::Jump, now, tapMs_);
                    lastJumpMs_ = now;
                    ++jumpsSinceGround_;
                    ++edgeChaseJumps_;
                    say(now, "edge guard: jump to rise toward the opponent", me, opp);
                    return;
                }
                say(now, "edge guard: approach the opponent offstage", me, opp);
                return;
            }
            if (edgeOffPrev_) {
                ++edgeAborts_;
                LOGI("  [bot] edge guard: return budget ran out (%d jumps left), return to the stage | me (%.0f,%.0f) "
                     "+%.0f ms later (%.0f,%.0f) v(%.0f,%.0f)",
                     jumpsLeft, me.x, me.y, edgeDriftMs_, drift.x, drift.y, drift.vx, drift.vy);
            }
        }
        edgeOffPrev_ = false;
        state_ = State::Recover;
        // If we are below the stage, first exit past the nearest edge, then rise.
        // v8.34: "below" and the escape edge use the main floor range (mainL..mainR); stageL/R also covers distant islands.
        // If I am outside the main floor, steer toward the middle of the main floor.
        const double mL = w.mainR > w.mainL ? w.mainL : w.stageL, mR = w.mainR > w.mainL ? w.mainR : w.stageR;
        const double mcx = (mL + mR) / 2.0;
        const int toMain = sgn(mcx - me.x) != 0 ? sgn(mcx - me.x) : toCenter;
        const bool under = me.y > w.mainY + 5.0 && me.x > mL + 20.0 && me.x < mR - 20.0;
        const int oldDir = under ? ((me.x - mL < mR - me.x) ? -1 : 1) : (overStage ? toCenter : toMain);
        // v8.34: direction from the simulation (both directions, with the remaining jumps; landing on a walkable surface / landing earlier).
        int dir = oldDir;
        if (recSimOn_) {
            double land = -1.0;
            const int sd2 = recoverDir(w, toPState(me), std::max(0, jumpsLeft), recDirPrev_, &land);
            if (sd2 != 0) {
                if (sd2 != oldDir) ++recSimFlips_;
                dir = sd2;
            } else {
                ++recSimNone_;
                // v8.36: no landing found + I am below floor level + outside the edge of the main floor: drifting toward the stage
                // (goes underneath, hits the ceiling). Stay outside, rise first. Source: 2026-12-06 ranked 49% KO,
                // box map (floor 200..2000, base 2450): slid from x 159 to 210, hit the ceiling at y 2571; the old rule swung left-right: at
                // x < 220 "toward the middle of the main floor", at x > 220 "to the nearest edge".
                if (recOutsideOn_ && !under && me.y > w.mainY + 5.0 && (me.x < mL || me.x > mR)) {
                    const int out = me.x < mL ? -1 : 1;
                    const double gap = me.x < mL ? mL - me.x : me.x - mR;
                    // v8.43: if I am level with the main floor's side wall, hold toward the wall (wall jump). Source:
                    // 2026-12-07 online match, right edge (main 740..2420, wall x 2420 y 1850..2380, island 2640.. on the right):
                    // an SAir miss chain carried me to x 2560, this rule set the direction to 0; at x 2560 fell straight for 3 s, KO at 78 damage.
                    double wt = 0.0, wb = 0.0;
                    bool wall = false;
                    if (recWallOn_ && gap <= recWallMaxGap_) {
                        const double ex = out < 0 ? mL : mR;
                        for (const Segment& sg : w.segs) {
                            if ((sg.type & 1u) == 0 || std::fabs(sg.x1 - sg.x2) > 2.0 || std::fabs(sg.x1 - ex) > 30.0) {
                                continue;
                            }
                            wt = std::min(sg.y1, sg.y2);
                            wb = std::max(sg.y1, sg.y2);
                            if (wb - wt >= 60.0 && me.y >= wt - 20.0 && me.y <= wb + recWallBelow_) {
                                wall = true;
                                break;
                            }
                        }
                    }
                    if (wall) {
                        dir = -out;
                        if (!recWallPrev_) ++recWallHolds_;
                    } else {
                        dir = gap < recOutsideClear_ ? out : 0;
                        ++recOutsideHolds_;
                    }
                    recWallPrev_ = wall;
                }
            }
        }
        recDirPrev_ = dir;
        // v8.41: I am above stage level and can land without any jump (drifting toward the stage): jump and
        // recovery are saved. Source: 2026-12-06 online match, 5 of 11 recoveries were pressed 650-700 units above the floor,
        // 16-30 units outside the edge ("suddenly jumps up and heavy-attacks in the air").
        bool driftOk = false;
        if (recDriftOn_ && me.wall == 0 && !under && me.y < w.mainY - recDriftAbove_ && me.y < panic) {
            const double cxs = (w.stageL + w.stageR) / 2.0;
            const int hold = sgn(cxs - me.x) != 0 ? sgn(cxs - me.x) : 1;
            const double t = returnMs(w, toPState(me), 0, hold);
            if (t >= 0.0 && t <= recDriftMaxMs_) {
                driftOk = true;
                dir = hold;
            }
        }
        if (driftOk && !recDriftPrev_) ++recDriftHolds_;
        recDriftPrev_ = driftOk;
        const bool canRise = (!under || me.y >= panic) && !driftOk;
        pad.setDir(dir, 0);
        const bool rising = me.velKnown && me.vy < -150.0;
        if (me.wall != 0 && now - lastJumpMs_ > jumpGapMs_) {
            pad.tap(Act::Jump, now, tapMs_);
            lastJumpMs_ = now;
            why = "jump off the wall";
        } else if (canRise && !rising && jumpsLeft > 0 && now - lastJumpMs_ > jumpGapMs_) {
            pad.tap(Act::Jump, now, tapMs_);
            lastJumpMs_ = now;
            ++jumpsSinceGround_;
            why = "jump (" + std::to_string(jumpsLeft - 1) + " left)";
        } else if (canRise && !rising && jumpsLeft <= 0 && me.recoveryUsed == 0 && now - lastRecoveryMs_ > 600.0 &&
                   now - lastJumpMs_ > 120.0 && sd.ok && sd.active) {
            // v8.42: my own air dodge is in progress: in the game a heavy press turns into a gravity cancel and yields a signature (2026-12-07:
            // a heavy pressed during a dodge while recovering -> KatarSmashNeutralElf in the air, ~350 ms empty fall, recovery
            // 1.5 s late). Wait until the dodge ends.
            if (!recDodgeWaitPrev_) ++recDodgeWaits_;
            recDodgeWaitPrev_ = true;
            why = "recovery: wait for my own dodge to end (avoid a gravity cancel)";
        } else if (canRise && !rising && jumpsLeft <= 0 && me.recoveryUsed == 0 && now - lastRecoveryMs_ > 600.0 &&
                   now - lastJumpMs_ > 120.0) {
            recDodgeWaitPrev_ = false;
            // In the air, side + heavy = recovery (Chosen's order, chosen.md).
            pad.tap(Act::Heavy, now + dirLeadMs_, tapMs_);
            commitDx_ = dir;
            commitDy_ = 0;
            commitUntil_ = now + dirLeadMs_ + tapMs_ + 25.0;
            lastRecoveryMs_ = now;
            why = "recovery (side + heavy)";
        } else if (canRise && !rising && jumpsLeft <= 0 && me.recoveryUsed != 0 && me.y > w.mainY && sd.ready() &&
                   now - lastAirDodgeMs_ > 1000.0) {
            // Last resort: dodge toward the stage + up.
            pad.setDir(dir, 1);
            // v8.49 legit miss/jitter
            if (!(legitDodgeMissRate_ > 0.0 && rnd(0, 999) < static_cast<int>(legitDodgeMissRate_ * 1000))) {
                const double jit = humanJitterMs();
                pad.tap(Act::Dodge, now + dirLeadMs_ + jit, humanTapMs());
            } else { ++legitDodgeMiss_; }
            commitDx_ = dir;
            commitDy_ = 1;
            commitUntil_ = now + dirLeadMs_ + humanTapMs() + 25.0;
            lastAirDodgeMs_ = now;
            why = "air dodge (up + stage)";
        } else {
            why = driftOk ? "slide back to the stage (jump / recovery saved)"
                          : (under ? "slide from under the stage to the edge" : (rising ? "rising, slide to the stage" : "slide to the stage"));
        }
        say(now, why, me, opp);
        return;
    }

    const double dxOpp = opp.x - me.x;
    const double dyOpp = opp.y - me.y;
    const double safeL = w.stageL + edgeMargin_;
    const double safeR = w.stageR - edgeMargin_;
    auto moveTo = [&](double tx, double tol) {
        tx = std::clamp(tx, safeL, safeR);
        const double d = tx - me.x;
        pad.setDir(std::fabs(d) > tol ? sgn(d) : 0, 0);
        goalX_ = tx;
    };
    // Our side relative to the opponent (+1 = we are on the right).
    const int side = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : -toCenter;
    const bool oppActive = opp.state == 0 || opp.state == 5 || opp.state == 6;
    const bool canAttack = !sd.ownAttack && !own_.active && now - lastAttackMs_ > attackGapMs_;
    std::string note;

    // 3. Our own dodge is in progress (auto-dodge pressed): stop; punish_lead_ms before it ends, a buffered punish strike
    //    (the buffer is 4 ticks = 48 ms after the dodge ends; one pressed earlier is lost, measured: 4/4 not processed in v2).
    const double myLen =
        chaseDodge_ ? chaseLenMs_ : (myDodgeDir_ ? dodgeDirLenMs_ : dodgeLenMs_[myDodgeAir_ ? 1 : 0]);
    const bool punishNow =
        (sd.ok && sd.active && myLen - (now - myDodgeStartMs_) <= punishLeadMs_) || dodgeJustEnded;
    if (!punishTried_ && punishNow) {
        punishTried_ = true;
        const double rem = sd.active ? std::max(0.0, myLen - (now - myDodgeStartMs_)) : 0.0;
        // Is the opponent still hitting? If the first phase goes to the dodge, a miss chain continues (example: Spear SLight 226 -> 227,
        // second phase +416 ms; in v3 it hit twice after the dodge ended). Then it is not a punish: either hit first or escape.
        const OppAtk poa = oppAttack(now, opp, mt);
        const bool oppHot =
            poa.known && (poa.active || (poa.startup && poa.toDmgMs >= 0.0 && poa.toDmgMs < rem + 350.0));
        if (oppActive && opp.state != 5 && !(opp.dodgeKnown && opp.dodging) && !poa.active) {
            Window win;
            win.open = chaseDodge_ ? Open::Chase : Open::OwnDodge;
            win.maxT = rem + 420.0;
            if (poa.endLag) {
                win.maxT = rem + poa.remainMs + 30.0;
                win.locked = true;  // opponent in end lag: a slow KO (signature) inside the window is allowed
            }
            if (chaseDodge_ && (opp.hitstun || opp.state == 6)) {
                // Chase: hit before the opponent's stun ends (if their dodge is ready, their exit dodge comes at the stun end).
                const double sr = stunLeftMs(opp);
                if (sr > 0.0) win.maxT = std::min(win.maxT, sr + (opp.dodgeKnown && !opp.dodgeCd ? -8.0 : 40.0));
            }
            // Must hit before the opponent's next damage (a hit opponent's attack is cut off).
            if (poa.startup && poa.toDmgMs >= 0.0) win.maxT = std::min(win.maxT, poa.toDmgMs - counterMarginMs_);
            win.why = std::string(chaseDodge_ ? "chase dodge" : "dodge") + " ending (" +
                      std::to_string(static_cast<int>(rem)) + " ms)";
            if (win.maxT > win.minT + 16.0 && tryAttack(now, me, opp, mt, pad, win, rem, note)) {
                state_ = State::Punish;
                if (dfolArmed_) ++dfolPunished_;
                dfolArmed_ = false;
                say(now, note, me, opp);
                return;
            }
        }
        if (oppHot && !sd.ownAttack && !(dfolArmed_ && opp.attackInst == dfolInst_)) {
            // v8.7: if the dodge is still in progress, the path is computed from the dodge end, the jump is pressed into the buffer (last 32 ms) and
            // the chosen direction is held until the dodge ends (before, the next tick's "dodge in progress" reset the direction).
            escDelayMs_ = (endEscOn_ && sd.active) ? rem : 0.0;
            escape(now, me, opp, w, offstage, side, pad, why);
            escDelayMs_ = 0.0;
            if (endEscOn_ && sd.active) {
                endEscDx_ = pad.dirX();
                endEscDy_ = pad.dirY();
                endEscUntil_ = now + rem + 60.0;
                endEscWhy_ = why;
                ++endEscHolds_;
            }
            say(now, "dodge ending, opponent attack in progress (chain): " + why, me, opp);
            return;
        }
        state_ = State::Guard;
        pad.setDir(0, 0);
        say(now, "after dodge: no suitable move in range", me, opp);
        if (sd.active) return;
    }
    if (sd.ok && sd.active) {
        if (now < endEscUntil_) {
            state_ = State::Escape;
            pad.setDir(endEscDx_, endEscDy_);
            say(now, "dodge in progress, escape when it ends: " + endEscWhy_, me, opp);
            return;
        }
        // v8.37 post-dodge follow-up: the follow-up direction is pressed in the last dfolLeadMs_ of the dodge and is held when it ends.
        if (dfolArmed_ && opp.attackInst == dfolInst_ && myLen - (now - myDodgeStartMs_) <= dfolLeadMs_) {
            state_ = State::Escape;
            pad.setDir(dfolDx_, dfolDy_);
            say(now, std::string("dodge in progress, follow-up when it ends: ") + dfolName_, me, opp);
            return;
        }
        state_ = State::Guard;
        pad.setDir(0, 0);
        say(now, chaseDodge_ ? "chase dodge in progress" : "dodge in progress", me, opp);
        return;
    }
    endEscUntil_ = -1.0e9;
    chaseDodge_ = false;
    // v8.37 post-dodge follow-up: after the dodge ends, held for bot.dodge_dir_look_ms (the window the sim looks at) as long as the same attack
    // continues and has not entered end lag. Down is not held on the ground (it would drop through a soft platform).
    if (dfolArmed_) {
        if (dodgeJustEnded || dfolUntil_ > 1.0e17) dfolUntil_ = now + dodgeDirLookMs_;
        const OppAtk fa = oppAttack(now, opp, mt);
        const bool live = now < dfolUntil_ && opp.attackInst == dfolInst_ && !(fa.known && fa.endLag) &&
                          !me.hitstun && (me.state == 0 || me.state == 5);
        const int fy = me.grounded ? 0 : dfolDy_;
        if (live && (dfolDx_ != 0 || fy != 0)) {
            if (!dfolCounted_) {
                dfolCounted_ = true;
                ++dfolUsed_;
            }
            state_ = State::Escape;
            pad.setDir(dfolDx_, fy);
            say(now, std::string("post-dodge follow-up: ") + dfolName_, me, opp);
            return;
        }
        dfolArmed_ = false;
    }

    // 4. The auto-dodge's pending threat.
    //    If the dodge is ready: stand still (do not lock the dodge, do not dash).
    //    If no dodge: first a counter hit (if ours lands first), otherwise change trajectory and escape.
    const OppAtk oa = oppAttack(now, opp, mt);
    // 4a. v8.23 escape first: while the dodge is ready, instead of waiting in place, if the escape sim finds a clearly clean path (walk / jump,
    //     not toward the opponent, not a dash), apply it. The dodge is not spent: the auto-dodge frame sim re-asks every turn with the held direction,
    //     keeps the dodge if the path is clean, presses again if not (direction keys are released before pressing).
    //     Source: v8.20 + v8.21 + v8.22 matches, escape sim with no dodge: of 12 escapes chosen with a ground gap >= 40,
    //     none were hit (in the air 2 hits in 16, both power 6 / 13: air is off by default). In v8.22, 7 of the 11
    //     hits were "dodge was not ready", 2 were on the ground 4-6 ms after the dodge ended (chain phase; the bot had waited
    //     150 ms in place and then dodged).
    if (evadeOn_ && sd.ok && sd.ready() && !sd.ownAttack && !oa.endLag && opp.attackInst != 0 &&
        ((th.pending && th.inGate && !th.vetoed) || (opp.attackInst == evadeInst_ && now < evadeUntil_)) &&
        (me.grounded || evadeAir_ || opp.attackInst == evadeInst_)) {
        std::string ew;
        evadeMode_ = true;
        const bool ev = escapeSim(now, me, opp, w, offstage, side, pad, ew);
        evadeMode_ = false;
        if (ev) {
            state_ = State::Escape;
            say(now, ew, me, opp);
            return;
        }
    }
    // 4b. v8.24 chain attack: if the detector's learned (latest - earliest hit + tail) is longer than the duration a ground dodge can cover
    //     (288 - press margin) and fits in the air dodge (352): jump right away; the auto-dodge presses in the air
    //     (in place, full duration). Source: power 383, v8.22 132.1 s + v8.23 92.4 s / 94.9 s: a dodge pressed on the ground at +119..+121 ms
    //     covered +125..+413, we were hit at +416 / +417 / +423 ms (3/3); earliest hit +169 ms (5 samples).
    //     No hits on dodges thrown in the air at the same power (v8.22 129.2 s, v8.23 148.2 s).
    if (chainJumpOn_ && hitSpan_ && sd.ok && sd.ready() && !sd.ownAttack && me.grounded && th.pending && th.inGate &&
        !th.vetoed && !oa.endLag && opp.attackInst != 0 && opp.attackInst == oppInst_ &&
        opp.attackInst != chainJumpInst_ && now - lastJumpMs_ > jumpGapMs_) {
        double mn = 0.0, lt = 0.0;
        const double el = now - oppAtkStartMs_;
        if (hitSpan_(th.power, mn, lt) && lt > mn) {
            const double need = lt - mn + chainTailMs_;
            if (need > dodgeLenMs_[0] - chainLeadMs_ && need <= dodgeLenMs_[1] - chainLeadMs_ &&
                mn - el >= chainJumpMinMs_) {
                chainJumpInst_ = opp.attackInst;
                ++chainJumps_;
                pad.setDir(0, 0);
                pad.tap(Act::Jump, now, tapMs_);
                lastJumpMs_ = now;
                state_ = State::Guard;
                LOGI("  [bot] chain attack (power %u, learned hit +%.0f..+%.0f ms, now +%.0f ms): ground dodge "
                     "(%.0f ms) does not cover, jump + air dodge (%.0f ms)",
                     th.power, mn, lt, el, dodgeLenMs_[0], dodgeLenMs_[1]);
                say(now, "chain attack: jump, wait ready for the air dodge", me, opp);
                return;
            }
        }
    }
    if (th.pending && th.inGate && !th.vetoed && !oa.endLag) {
        if (sd.ready() || th.awaiting || !sd.ok) {
            state_ = State::Guard;
            pad.setDir(0, 0);
            say(now, "opponent attack: wait ready for the auto-dodge", me, opp);
            return;
        }
        if (canAttack) {
            const Window cw = findOpening(now, me, opp, w, mt, false, true);
            if (cw.open == Open::Counter && tryAttack(now, me, opp, mt, pad, cw, 0.0, note)) {
                state_ = State::Attack;
                say(now, note, me, opp);
                return;
            }
        }
        if (!sd.ownAttack) {
            escape(now, me, opp, w, offstage, side, pad, why);
            say(now, why, me, opp);
            return;
        }
    }

    // 4b. Gadget in hand: the move table is empty, no attack. If the opponent is at the same level (or gadget_force_ms elapsed)
    //     hold toward the opponent and throw (direction key held on the press tick: dir_lead). If the opponent is dodging or in respawn
    //     invulnerability (state 5), wait.
    // v8.42 horn: throwing is a weak shot; when played, a helper character crosses the stage and pushes the opponent it touches. Which
    // key plays it is not in the sources [MISSING]: light is tried, then heavy, the result is read from my own power (attack).
    if (hornOn_ && gadgetHeld_ == hornName_ && hornKey_ < 2 && oppActive && !sd.ownAttack) {
        if (hornPending_) {
            state_ = State::Attack;
            if (!hornPendingSaid_) {
                hornPendingSaid_ = true;
                say(now, "horn: waiting for the key result", me, opp);
            }
            return;
        }
        if (now - hornPressMs_ > hornCheckMs_ + 200.0) {
            const Act k = hornKey_ == 0 ? Act::Light : Act::Heavy;
            pad.setDir(0, 0);
            pad.tap(k, now, tapMs_);
            hornPressMs_ = now;
            hornPrevAttack_ = me.attack;
            hornPending_ = true;
            hornPendingSaid_ = false;
            ++hornTries_[hornKey_];
            state_ = State::Attack;
            char hb[128];
            std::snprintf(hb, sizeof(hb), "horn play: %s key (try %d)", hornKey_ == 0 ? "light" : "heavy",
                          hornTries_[hornKey_]);
            say(now, hb, me, opp);
            return;
        }
    }
    if (!gadgetHeld_.empty() && oppActive && opp.state != 5 && !sd.ownAttack && now - lastThrowMs_ > 400.0) {
        const double adx = std::fabs(dxOpp);
        const double ady = std::fabs(dyOpp);
        const bool aligned = adx <= gadgetMaxDx_ && ady <= gadgetMaxDy_;
        const bool force = now - gadgetSinceMs_ >= gadgetForceMs_;
        const bool oppDodging = opp.dodgeKnown && opp.dodging;
        if ((aligned && !oppDodging) || force) {
            const int toward = sgn(dxOpp) != 0 ? sgn(dxOpp) : -side;
            pad.setDir(toward, 0);
            pad.tap(Act::Throw, now + dirLeadMs_, tapMs_);
            commitDx_ = toward;
            commitDy_ = 0;
            commitUntil_ = now + dirLeadMs_ + tapMs_ + 25.0;
            lastThrowMs_ = now;
            ++gadgetThrows_;
            if (!aligned || oppDodging) ++gadgetForced_;
            state_ = State::Attack;
            char gb[160];
            std::snprintf(gb, sizeof(gb), "gadget throw (%s, %s): dx=%.0f dy=%.0f, held %.0f ms", gadgetHeld_.c_str(),
                          aligned && !oppDodging ? "aligned" : "forced", dxOpp, dyOpp, now - gadgetSinceMs_);
            say(now, gb, me, opp);
            return;
        }
    }

    // 5. If unarmed, go to the weapon on the ground (item choice choosePickup: crate priority).
    //    Always if the opponent is farther than pickup_free_dx (or absent) (v8.5 rule). v8.6: also when the opponent is near; but not if the opponent
    //    is attacking (8 escapes) or the weapon is next to / behind the opponent (the path passes the opponent); if there is a strong
    //    opening (stun / end lag / counter hit / opponent dodge end), hit first at 7.
    //    Source: v8.2 log 60-86 s, with opponent |dx| 96-360 the decision flip-flopped between get weapon / approach / stop,
    //    26.5 s unarmed, 3 hits taken + KO.
    auto doPickup = [&](const char* tag) {
        // v8.46: transit rule in the air too (over the stage): after the ground jump no horizontal direction until target level.
        if (!me.grounded && (std::fabs(pickX_ - me.x) >= 60.0 || std::fabs(pickY_ - me.y) >= 120.0) &&
            transitStep(now, me, opp, w, jumpsLeft, pad)) {
            return;
        }
        state_ = State::Pickup;
        const double tx = std::clamp(pickX_, w.stageL + 15.0, w.stageR - 15.0);
        const double d = tx - me.x;
        pad.setDir(std::fabs(d) > 25.0 ? sgn(d) : 0, 0);
        goalX_ = tx;
        char pb[160];
        if (std::fabs(pickX_ - me.x) < 60.0 && std::fabs(pickY_ - me.y) < 120.0 && now - lastPickupMs_ > 300.0) {
            pad.tap(Act::Throw, now, tapMs_);
            lastPickupMs_ = now;
            pickPressMs_ = now;
            ++pickPresses_;
            std::snprintf(pb, sizeof(pb), "pick up the weapon (%s)%s", pickCrate_ ? "crate" : "item", tag);
        } else {
            // v8.14: the weapon is on a lower level (we stand on the platform above it): drop with Down on a soft platform, walk to the nearest
            // edge on a solid one. Source: 2026-12-05 online match 284-301 s, the bot waited at v=0 on the platform 350 units above the weapon
            // (dx 7..24, dy 350); stayed unarmed for 21.8 s.
            const char* lvl = "";
            if (pickDropOn_ && me.grounded && pickY_ > me.y + 150.0 && std::fabs(pickX_ - me.x) < 140.0) {
                const Segment* st = standingSeg(w, me.x, me.y);
                if (st != nullptr && st->soft()) {
                    pad.setDir(std::fabs(d) > 25.0 ? sgn(d) : 0, -1);
                    lvl = " [lower level: drop from platform]";
                } else if (st != nullptr) {
                    const double eL = st->x1 - 40.0, eR = st->x2 + 40.0;
                    const double ex = std::fabs(me.x - eL) <= std::fabs(eR - me.x) ? eL : eR;
                    pad.setDir(sgn(ex - me.x), 0);
                    lvl = " [lower level: drop from edge]";
                }
            }
            // v8.46 transit (from the ground): if the item is on another floor, a ground jump only when the sim holds the landing on the target floor
            // (first with 1 air jump in reserve, with all jumps when closer than 60 units to the edge). If it does not hold at the edge either,
            // stop at the edge; with no progress, item ban (pickProgress).
            bool transitGround = false;
            if (transitOn_ && me.grounded && me.velKnown && w.ok) {
                const Segment* tg = itemSeg(w, pickX_, pickY_);
                const Segment* st = standingSeg(w, me.x, me.y);
                const int hold = sgn(pickX_ - me.x);
                // An item on a lower level (same x range, below) uses the old way (drop from platform); only items above or
                // beyond this floor's edge.
                const bool beyond = st != nullptr && (pickX_ < st->x1 || pickX_ > st->x2);
                const bool higher = tg != nullptr && std::min(tg->y1, tg->y2) < me.y - 40.0;
                if (tg != nullptr && st != nullptr && tg != st && hold != 0 && (beyond || higher)) {
                    transitGround = true;
                    PState gs = toPState(me);
                    gs.grounded = true;
                    const int airJ = 2;  // on the ground: at most 2 air jumps (_-43A #3086)
                    const double edgeGap = hold > 0 ? st->x2 - me.x : me.x - st->x1;
                    const bool atEdge = edgeGap < 60.0;
                    const bool okRes = reachSegMs(w, gs, airJ - 1, true, pickX_, *tg, transitLevel_) >= 0.0;
                    const bool okAll =
                        !okRes && atEdge && reachSegMs(w, gs, airJ, true, pickX_, *tg, transitLevel_) >= 0.0;
                    if ((okRes || okAll) && now - lastJumpMs_ > jumpGapMs_) {
                        pad.setDir(hold, 0);
                        pad.tap(Act::Jump, now, tapMs_);
                        lastJumpMs_ = now;
                        ++transitGround_;
                        lvl = okRes ? " [transit: jump, 1 air jump in reserve]" : " [transit: jump from the edge]";
                    } else if (atEdge && !okRes && !okAll) {
                        pad.setDir(0, 0);  // landing on the target floor does not hold: no jumping off the edge
                        lvl = " [landing on the target floor does not hold: wait at the edge]";
                    } else {
                        pad.setDir(hold, 0);
                        lvl = " [transit: walk to the edge]";
                    }
                }
            }
            pickProgress(now, me);
            std::snprintf(pb, sizeof(pb), "%s (dx %.0f dy %.0f)%s%s", pickCrate_ ? "go to the crate" : "go to the weapon",
                          pickX_ - me.x, pickY_ - me.y, tag, lvl);
            if (!transitGround && pickY_ < me.y - 150.0 && me.grounded && now - lastJumpMs_ > 600.0) {
                pad.tap(Act::Jump, now, tapMs_);
                lastJumpMs_ = now;
            }
        }
        say(now, pb, me, opp);
    };
    bool pickLater = false;
    if (me.weapon == "Unarmed" && pickOk_) {
        const double adx = std::fabs(dxOpp);
        if (!oppActive || adx > pickupFreeDx_) {
            pickBlockedPrev_ = false;
            doPickup("");
            return;
        }
        if (pickupPriority_) {
            const int toItem = sgn(pickX_ - me.x);
            const bool oppInWay = toItem != 0 && toItem == sgn(dxOpp) && std::fabs(dyOpp) < 200.0 &&
                                  std::fabs(pickX_ - me.x) > adx - pickupPassDx_;
            const bool oppBusy = opp.attackInst != 0 && (oa.startup || oa.active);
            if (!oppInWay && !oppBusy) {
                pickLater = true;
                pickBlockedPrev_ = false;
            } else {
                if (!pickBlockedPrev_) {
                    ++pickBlocked_;
                    LOGI("  [bot] weapon pickup postponed: %s (weapon dx %.0f, opponent dx %.0f)",
                         oppBusy ? "opponent attacking" : "opponent in the way", pickX_ - me.x, dxOpp);
                }
                pickBlockedPrev_ = true;
            }
        }
    } else {
        pickBlockedPrev_ = false;
    }
    // 6. No opponent (KO / respawn): wait in the middle.
    // v8.38 weapon denial: while the opponent is in KO / respawn wait, if there are items on stage, throw what I hold off the stage from the edge of the main
    // floor; once unarmed, 5 picks up the ones on the ground; repeat while items remain. In the end I hold a weapon, no items on stage.
    // Source: 2026-12-06 online match: on 3 opponent KOs the bot waited a total of ~9 s "come to the middle" (KO -> respawn end
    // 2975 / 4736 / 4735 ms). If the time is not enough (path + throw + return to the item > remaining) it is not thrown.
    if (denyOn_ && (opp.state == 3 || opp.state == 4) && pickOk_ && me.weapon != "Unarmed" && !me.weapon.empty() &&
        !sd.ownAttack && me.attackInst == 0 && !own_.active && w.mainR > w.mainL + 200.0 &&
        now - lastDenyThrowMs_ > 500.0) {
        const double eL = w.mainL + denyEdgeIn_, eR = w.mainR - denyEdgeIn_;
        const bool goL = std::fabs(me.x - eL) + std::fabs(pickX_ - eL) <= std::fabs(me.x - eR) + std::fabs(pickX_ - eR);
        const double ex = goL ? eL : eR;
        const int out = goL ? -1 : 1;
        const double left = denyDeadMs_ - (now - oppDeadSinceMs_);
        const double need = (std::fabs(me.x - ex) + std::fabs(pickX_ - ex)) / denyRunSpeed_ * 1000.0 +
                            (std::fabs(me.y - w.mainY) > 30.0 ? 300.0 : 0.0) + (pickY_ < w.mainY - 150.0 ? 400.0 : 0.0) +
                            denyThrowMs_;
        if (left >= need) {
            state_ = State::Pickup;
            const bool onMain = me.grounded && std::fabs(me.y - w.mainY) < 15.0;
            char db[200];
            if (onMain && std::fabs(me.x - ex) < 30.0) {
                pad.setDir(out, 0);
                pad.tap(Act::Throw, now + dirLeadMs_, tapMs_);
                commitDx_ = out;
                commitDy_ = 0;
                commitUntil_ = now + dirLeadMs_ + tapMs_ + 25.0;
                lastDenyThrowMs_ = now;
                denyCheckMs_ = now + 1500.0;
                denyCountAt_ = pickCount_;
                denyGotAt_ = pickGot_;
                ++denyThrows_;
                std::snprintf(db, sizeof(db),
                              "weapon denial: throw what I hold (%s) off the stage (%s edge), %d items on stage, ~%.0f ms left",
                              me.weapon.c_str(), goL ? "left" : "right", pickCount_, left);
            } else {
                const Segment* sg = me.grounded ? standingSeg(w, me.x, me.y) : nullptr;
                const bool soft = sg != nullptr && sg->soft() && (sg->type & 1u) == 0 && !onMain;
                pad.setDir(std::fabs(ex - me.x) > 20.0 ? sgn(ex - me.x) : 0, soft ? -1 : 0);
                goalX_ = ex;
                std::snprintf(db, sizeof(db), "weapon denial: go to the edge (dx %.0f%s), %d items on stage, ~%.0f ms left",
                              ex - me.x, soft ? ", drop from platform" : "", pickCount_, left);
            }
            if (!denyPrev_) ++denyRuns_;
            denyPrev_ = true;
            say(now, db, me, opp);
            return;
        }
        if (denyPrev_ || !denySkipPrev_) {
            ++denyNoTime_;
            LOGI("  [bot] weapon denial: not enough time (left %.0f ms < needed %.0f ms)", left, need);
        }
        denySkipPrev_ = true;
    } else {
        denySkipPrev_ = false;
    }
    denyPrev_ = false;
    if (!oppActive) {
        state_ = State::Hold;
        // v8.51: no standing still. Move back and forth around the center (dash dance): travelDash throws dash / dash jump
        // on the trips, the bot stays ready and hard to read.
        double tx = cx;
        if (idleMoveOn_) {
            if (now - idleFlipMs_ > idleMoveFlipMs_) {
                idleDir_ = -idleDir_;
                idleFlipMs_ = now;
                ++idleMoves_;
            }
            tx = cx + idleDir_ * idleMoveRange_;
        }
        moveTo(tx, 30.0);
        say(now, idleMoveOn_ ? "opponent waiting for respawn: dash dance" : "opponent waiting for respawn: come to the middle", me, opp);
        return;
    }

    // 7. Attack: only when there is an opening (or a rare bait), the earliest hit that fits the window.
    //    Counter hit when the dodge is not ready (or the dodge was saved).
    // v8.25 rage: for a hit on a free opponent, our own dodge does not need to be ready.
    const bool baitReady = (rageOn_ || sd.ready()) && now - lastBaitMs_ > baitGapMs_ && now - lastWhiffMs_ > whiffGapMs_;
    const bool allowCounter = !sd.ready() || counterWhenReady_ || th.vetoed;
    // v8.22: bait attack is off (bot.bait_attack). The approach ("approach for bait") continues: if the opponent attacks, dodge + punish.
    // Source: 6 matches, bait 9 hits / 9 whiffs; in the v8.21 match both of the 2 empty baits were punished.
    const bool baitAtk = baitReady && baitAttackOn_;
    Window win = findOpening(now, me, opp, w, mt, baitAtk, allowCounter);
    if (win.open == Open::DodgeBait && !sd.ready()) win.open = Open::None;  // leave the dodge for the counter-attack after the bait
    visOpen_ = openName(win.open);
    // Unarmed (with a weapon on the ground): do not attack on weak openings. v8 + v8.1 + v8.2 logs unarmed: opponent dodge
    // cooldown 5/13 hits (8 misses), CPU dodge bait 0/1; going offstage unarmed also risks recovery.
    const bool unarmedWeak = unarmedStrict_ && me.weapon == "Unarmed" && pickOk_ &&
                             (win.open == Open::NoDodge || win.open == Open::OffStage || win.open == Open::DodgeBait);
    if (unarmedWeak) {
        if (!unarmedWeakPrev_) ++unarmedWeakSkips_;
        win.open = Open::None;
    }
    unarmedWeakPrev_ = unarmedWeak;
    // Opponent near but the way is open (5): if there is no strong opening, go to the weapon.
    if (pickLater && win.open != Open::Stun && win.open != Open::EndLag && win.open != Open::Counter &&
        win.open != Open::OppDodgeEnd && win.open != Open::Follow) {
        doPickup(" [opponent near, path open]");
        return;
    }
    // The opponent has no dodge but can attack: if ours is also unavailable (cooldown / our own power) he wins the first hit.
    // In this case neither attack nor approach; at 10 "dodge not ready: wait out of range" runs.
    // v8.16 KO hunt. Source: v8.15 match, from second 77 the opponent was above the signature KO thresholds (99 -> 181),
    // 0 KO attempts for 46 s: on a free opponent the hit ceiling is 200 ms, signatures are 17-23 frames (+290..390 ms).
    // While the opponent's dodge is on cooldown and will still be on cooldown at the hit moment (elapsed + ceiling < the shortest measured
    // cooldown; measured on the opponent 1241..3055 ms), only moves that exceed the KO threshold are tried, with the kill_fish_max_hit_ms
    // ceiling. The opponent can still jump / attack: a hit is not guaranteed [ASSUMPTION: ceiling].
    if (killFishOn_ && canAttack && win.open == Open::NoDodge && opp.damage >= 0.0 && opp.dodgeEl >= 0.0 &&
        opp.dodgeEl + killFishMaxMs_ < oppCdMinMs_ && now - lastWhiffMs_ > whiffGapMs_ &&
        (!killFishNeedsDodge_ || !sd.ok || sd.ready())) {
        Window kw = win;
        kw.killOnly = true;
        kw.maxT = killFishMaxMs_;
        if (tryAttack(now, me, opp, mt, pad, kw, 0.0, note)) {
            ++killFish_;
            state_ = State::Attack;
            char kb[96];
            std::snprintf(kb, sizeof(kb), " | KO hunt #%d (opponent dodge started %.0f ms ago)", killFish_, opp.dodgeEl);
            say(now, note + kb, me, opp);
            return;
        }
    }
    const bool noDodgeVeto = noDodgeNeedsOwn_ && win.open == Open::NoDodge && sd.ok && !sd.ready();
    if (noDodgeVeto) {
        if (!noDodgeVetoPrev_) ++noDodgeVetoes_;
        win.open = Open::None;
    }
    noDodgeVetoPrev_ = noDodgeVeto;
    // v8.42: unreduced window for a KO attempt (below, for an airborne opponent NoDodge -> none / becomes bait).
    const Window killWin = win;
    // v8.19: the opponent's dodge is on cooldown but he is free (jumps / attacks). Normal attack in this opening:
    // v8.15..v8.18 matches total 4/22 hits, in 10 of the 18 misses we were hit within 0.9 s (opponent in the air: 1/11, 7 punishes).
    // Now not attacked; if the opponent is on the ground and bait is ready, a fast bait strike (ground bait 6/8 hits). KO hunt is above.
    // v8.40: when open, a normal attack if the opponent is on the ground (or nododge_attack_air); an airborne opponent takes the old way (bait / none).
    const bool noDodgeFull = noDodgeAttackOn_ && (opp.grounded || noDodgeAirOn_);
    if (noDodgeFull && win.open == Open::NoDodge) {
        if (!noDodgeAtkPrev_) ++noDodgeAtk_;
        noDodgeAtkPrev_ = true;
    } else {
        noDodgeAtkPrev_ = false;
    }
    if (!noDodgeFull && win.open == Open::NoDodge) {
        const bool toBait = baitAtk && (opp.grounded || baitAirOn_);
        if (!noDodgeOffPrev_) {
            ++noDodgeOff_;
            if (toBait) ++noDodgeToBait_;
        }
        noDodgeOffPrev_ = true;
        if (toBait) {
            win.open = Open::Bait;
            win.minT = 0.0;
            win.maxT = baitMaxMs_;
            win.locked = false;
            win.why = "bait: fast strike (opponent's dodge on cooldown, on the ground)";
        } else {
            win.open = Open::None;
        }
    } else {
        noDodgeOffPrev_ = false;
    }
    // v8.21: no bait strike on an airborne opponent. Source: 5 matches, bait with the opponent in the air 1/4, on the ground 7/11.
    if (!baitAirOn_ && win.open == Open::Bait && !opp.grounded) {
        if (!baitAirPrev_) ++baitAirSkips_;
        baitAirPrev_ = true;
        win.open = Open::None;
    } else {
        baitAirPrev_ = false;
    }
    // Right after a whiffed strike only certain openings (stun / end lag / dodge end / counter hit).
    const bool weakOpen = win.open == Open::NoDodge || win.open == Open::OffStage || win.open == Open::Bait;
    if (weakOpen && now - lastWhiffMs_ < whiffGapMs_) win.open = Open::None;
    // Hit ceiling (v8.5): when the opponent is free (dodge cooldown / dodge end / bait / offstage) an attack that hits late
    // mostly whiffs and is punished in our end lag. Source: v8 + v8.1 + v8.2 logs;
    // "opponent dodge cooldown" hit <200 ms 6/10, >=200 ms 12/37 (in 13 of them it whiffed + we were hit within 1.5 s).
    // Separate ceiling for stun (default off): the stun windows in those logs were broken (always 400 ms), now
    // the real remaining time is used. No ceiling on a locked opponent (end lag, post-dodge punish).
    Window wa = win;
    double hitCap = -1.0;
    if (win.open == Open::Stun) {
        hitCap = maxHitStunMs_;
    } else if (win.open == Open::OffStage && edgeOn_) {
        // v8.18: an offstage opponent has to return to the stage; a whiff is hard to punish. Separate ceiling.
        hitCap = edgeMaxHitMs_;
    } else if (win.open == Open::NoDodge || win.open == Open::OppDodgeEnd || win.open == Open::Bait ||
               win.open == Open::OffStage) {
        hitCap = maxHitFreeMs_;
    }
    const bool capped = hitCap > 0.0 && wa.maxT > hitCap;
    if (capped) wa.maxT = hitCap;
    bool capSkip = false;
    // v8.21: no press on the landing tick (touched the ground, vertical velocity not yet zeroed). Source: 3 of the 7 unprocessed
    // presses in 5 matches were in this state (I am on the ground, vy 1100..1680).
    const bool landTick = landGuardVy_ > 0.0 && me.grounded && me.velKnown && me.vy > landGuardVy_;
    if (landTick && canAttack && wa.open != Open::None && !landGuardPrev_) ++landGuards_;
    landGuardPrev_ = landTick;
    // v8.42 KO on a weak opening. Source: 2026-12-07 online match (3-1), the opponent's last stock 161 -> 274 damage over 25 s;
    // in that time the bait window (ceiling bait_max_ms) and the 200 ms hit ceiling left the KO moves (Spear SAir +244 ms)
    // out: selections were NLight / DAir (no KO), "KO hunt 0 attempts". Only a move that exceeds the KO threshold,
    // hit <= kill_open_max_hit_ms (default 250: KO selection hit rate < 250 ms 33/44, >= 250 ms 16/34).
    if (killOpenOn_ && canAttack && !landTick && opp.damage >= 0.0 && now - lastWhiffMs_ > whiffGapMs_ &&
        (killWin.open == Open::Bait || killWin.open == Open::NoDodge || killWin.open == Open::OppDodgeEnd)) {
        Window kw = killWin;
        kw.killOnly = true;
        kw.locked = false;
        kw.maxT = (killWin.open == Open::Bait || killWin.open == Open::NoDodge)
                      ? killOpenMaxMs_
                      : std::min(killWin.maxT, killOpenMaxMs_);
        if (kw.maxT > kw.minT && tryAttack(now, me, opp, mt, pad, kw, 0.0, note)) {
            ++killOpen_;
            capSkipPrev_ = false;
            state_ = State::Attack;
            char kb[96];
            std::snprintf(kb, sizeof(kb), " | KO on weak opening #%d (opponent damage %.0f)", killOpen_, opp.damage);
            say(now, note + kb, me, opp);
            return;
        }
    }
    if (canAttack && !landTick && wa.open != Open::None && wa.maxT > wa.minT) {
        if (tryAttack(now, me, opp, mt, pad, wa, 0.0, note)) {
            capSkipPrev_ = false;
            state_ = State::Attack;
            say(now, note, me, opp);
            return;
        }
        capSkip = capped;
    }
    if (capSkip && !capSkipPrev_) {
        ++capSkips_;
        LOGI("  [bot] hit ceiling: in the [%s] opening no hit within +%.0f ms (window %.0f ms), not attacked",
             openName(win.open), hitCap, std::min(win.maxT, 99999.0));
    }
    capSkipPrev_ = capSkip;
    // 7b. Chase dodge (dash.md 7): <= 192 ms after our own hit, while the dodge is on cooldown (once per cooldown, does not
    //     extend its end). The opponent is stunned long but cannot be hit directly / with a dash: approach with Dodge + forward (up),
    //     when the dodge ends the punish block at 3 hits with Open::Chase. Sideways on the ground = a real side dodge (224 ms).
    if (chaseOn_ && !chaseUsed_ && (win.open == Open::Stun || (win.open == Open::Follow && (opp.hitstun || opp.state == 6))) &&
        now - ownHitMs_ <= 165.0 && sd.ok && sd.cooldown &&
        !sd.active && !sd.ownAttack && me.attackInst == 0 && !own_.active) {
        const double sr = stunLeftMs(opp);
        if (sr >= chaseMinStunMs_) {
            int cdx = sgn(dxOpp);
            if (cdx == -ownHitFace_) cdx = 0;  // backward relative to the facing direction at the hit moment: no chase
            int cdy = (dyOpp < -80.0 || cdx == 0) ? 1 : 0;
            if (cdx == 0 && cdy == 0) cdy = 1;
            chaseUsed_ = true;
            chaseDodge_ = true;
            ++chaseTries_;
            pad.setDir(cdx, cdy);
            // v8.49 legit miss/jitter (chase dodge)
            if (!(legitDodgeMissRate_ > 0.0 && rnd(0, 999) < static_cast<int>(legitDodgeMissRate_ * 1000))) {
                pad.tap(Act::Dodge, now + dirLeadMs_ + humanJitterMs(), humanTapMs());
            } else { ++legitDodgeMiss_; }
            commitDx_ = cdx;
            commitDy_ = cdy;
            commitUntil_ = now + dirLeadMs_ + tapMs_ + 25.0;
            state_ = State::Attack;
            char cb[160];
            std::snprintf(cb, sizeof(cb), "chase dodge #%d: %.0f ms after the hit, opponent stunned %.0f ms, direction (%d,%d)",
                          chaseTries_, now - ownHitMs_, sr, cdx, cdy);
            say(now, cb, me, opp);
            return;
        }
    }

    // 8. Opponent attacking (preparing / active) but not a threat or the dodge was saved: do not walk into it.
    if (opp.attackInst != 0 && win.open != Open::EndLag) {
        const Move* om = mt.byPower(oppPower_);
        double oppReach = (om != nullptr ? om->reach : 200.0) + hurtHalfW_ + 60.0;
        // v8.37 spam read: if the repeated move has a miss branch (chain phase with no damage frames = pure end lag) and the path
        // we walk toward the opponent passes the remaining damage frames with a gap >= bot.spam_approach_gap, approach instead of stopping /
        // backing off: be in punish range when the miss phase starts (the end lag opening at 7).
        const bool spamNow = spamOn_ && spamCurInst_ == opp.attackInst && spamCurPrior_ >= spamMinPrior_;
        bool spamTry = false;
        if (spamNow && spamApproachOn_ && oppPhasePower_ == oppPower_ && (oa.startup || oa.active) && !oppAtkAir_ &&
            me.grounded && std::fabs(dyOpp) < 150.0 && !sd.active && !sd.ownAttack && me.attackInst == 0 &&
            !own_.active && world_ != nullptr) {
            const PowerInfo* pi = mt.power(oppPower_);
            // Miss branch: after this power ends the chain has rest frames and no damage frames at all (bot_powers.csv;
            // example CannonSide 2128 -> CannonSideMiss 2130: rest 15, chainFirst -1).
            if (pi != nullptr && !pi->charge && pi->rest > 0 && pi->chainFirst < 0) {
                spamTry = true;
                const int toward = sgn(dxOpp) != 0 ? sgn(dxOpp) : -side;
                const double endX = me.x + toward * 300.0;
                if (std::fabs(dxOpp) > spamApproachStop_ && endX > safeL && endX < safeR) {
                    PState ps = toPState(me);
                    ps.holdX = toward;
                    std::vector<PathPt> path;
                    predictPath(ps, *world_, 48, path);
                    const ThreatSim ts =
                        threatSim(now, me, opp, oppPower_, oppAtkStartMs_, toward, false, 40.0, 40.0, &path);
                    if (ts.known && !ts.proj && (!ts.any || ts.gap >= spamApproachGap_)) {
                        if (!spamApproachPrev_ || spamApproachInst_ != opp.attackInst) {
                            ++spamApproaches_;
                            spamApproachInst_ = opp.attackInst;
                        }
                        spamApproachPrev_ = true;
                        state_ = State::Approach;
                        pad.setDir(toward, 0);
                        char sb[220];
                        std::snprintf(sb, sizeof(sb),
                                      "spam read: power %u (time #%d) will pass empty (path gap %s), approach for "
                                      "the miss phase (%d frames)",
                                      oppPower_, spamCurPrior_ + 1,
                                      !ts.any ? "no damage frames left" : std::to_string(static_cast<int>(ts.gap)).c_str(),
                                      pi->rest);
                        say(now, sb, me, opp);
                        return;
                    }
                    if (ts.known && !spamUnsafePrev_) ++spamApproachUnsafe_;
                    spamUnsafePrev_ = ts.known;
                }
            }
        }
        if (!spamTry) spamUnsafePrev_ = false;
        spamApproachPrev_ = false;
        // If the effective range of the repeated move (running, up to the last damage frame) is longer than the static range, use it.
        if (spamNow) {
            if (const EffReach* er = mt.reach(oppPower_)) {
                if (er->xEndRun > 0.0) oppReach = std::max(oppReach, er->xEndRun + hurtHalfW_ + 20.0);
            }
        }
        // Next phase of the chain (its hitbox is not in the table, mostly thrown forward): a wider margin.
        if (oppPhasePower_ != oppPower_ && (oa.startup || oa.active)) oppReach += 200.0;
        if (!sd.ready() && sd.ok && std::fabs(dxOpp) < oppReach && !sd.ownAttack && (oa.startup || oa.active)) {
            escape(now, me, opp, w, offstage, side, pad, why);
            say(now, why, me, opp);
            return;
        }
        state_ = State::Hold;
        if (std::fabs(dxOpp) < oppReach) {
            moveTo(opp.x + side * oppReach, 20.0);
            // On the ground and with dash free, leave with a back dash (~2x faster than walking; a whiff is punished in end lag
            // with dash + attack). There must be stage behind; back dash once per 640 ms.
            const double backX = me.x + side * 380.0;
            if (moveOn_ && me.grounded && dashOkNow_ && backX > safeL && backX < safeR &&
                now - lastBackDashMs_ > 700.0 && (oa.startup || oa.active)) {
                dash(now, side, pad);
                lastBackDashMs_ = now;
                ++backDashes_;
                say(now, "opponent attacking: leave his range with a back dash", me, opp);
                return;
            }
        } else {
            pad.setDir(0, 0);
        }
        say(now, "opponent attacking: stay outside his range", me, opp);
        return;
    }

    // 9. Opponent offstage: wait at the edge (when he approaches, the "offstage" opening at 7 hits).
    if (win.open == Open::OffStage || (!opp.grounded && !groundBelow(w, opp.x, opp.y))) {
        state_ = State::EdgeGuard;
        // v8.18: if the target is suitable, leave the edge (if the opponent is above stage level, jumping at the edge); otherwise wait within
        // edge_guard_stand_margin of the edge (old: edge_margin = 80, ground attacks did not reach offstage).
        const int es = opp.x < cx ? -1 : 1;
        const double ledge = es < 0 ? w.stageL : w.stageR;
        // v8.33: also in the air (over the stage, with at least one air jump) leave the edge; once offstage the return
        // budget (canReturn) in step 2 takes over.
        const char* rej = edgeReject(me, opp, w);
        const bool airOk = !me.grounded && edgeAirLeaveOn_ && jumpsLeft >= 1 && !me.hitstun &&
                           groundBelow(w, me.x, me.y);
        const bool dodgeOn = sd.ok && sd.active;
        const bool leave = rej == nullptr && (me.grounded || airOk) && !dodgeOn;
        if (!leave) {
            const char* wr = rej != nullptr ? rej
                             : dodgeOn     ? "dodge active"
                             : jumpsLeft < 1 ? "airborne, no jumps left"
                                             : "airborne (other)";
            edgeWaitMs_[wr] += stepDt_;
        }
        if (leave) {
            const double toLedge = (ledge - me.x) * es;
            pad.setDir(es, 0);
            goalX_ = ledge;
            if (now - edgeLeaveMs_ > 700.0) {
                ++edgeLeaves_;
                if (!me.grounded) ++edgeAirLeaves_;
            }
            edgeLeaveMs_ = now;
            if (!me.grounded) edgeAirLeaveMs_ = now;
            if (me.grounded && toLedge < 60.0 && opp.y < w.mainY - 60.0 && now - lastJumpMs_ > jumpGapMs_) {
                pad.tap(Act::Jump, now, tapMs_);
                lastJumpMs_ = now;
                ++edgeJumpOffs_;
            }
            say(now, "edge guard: go offstage", me, opp);
            return;
        }
        if (edgeOn_) {
            // v8.41: in the air (sliding momentum) wait further inside the edge. Source: 2026-12-06 online, in the air
            // "kenar bekle" (edge wait) x 2104 -> 2267 (edge 2240, vx +753) left the stage, was lost, and pressed recovery.
            const double sm = me.grounded ? edgeStandMargin_ : std::max(edgeStandMargin_, edgeAirStandMargin_);
            const double tx = es < 0 ? w.stageL + sm : w.stageR - sm;
            const double d = tx - me.x;
            pad.setDir(std::fabs(d) > 15.0 ? sgn(d) : 0, 0);
            goalX_ = tx;
        } else {
            moveTo(opp.x < cx ? safeL : safeR, 20.0);
        }
        say(now, "opponent offstage: wait at the edge", me, opp);
        return;
    }

    // 10. Distance: if there is an opening (the move did not fit yet) approach without looking at our own dodge state;
    //     if bait is ready enter bait range; if we have no dodge stay a bit farther; otherwise wait out of range.
    double want = spacing_;
    // 10'. With no dodge, an opening is chased only if we can arrive and hit before it closes. Source: v8.1 + v8.2 logs,
    //      20 hits taken within 1.5 s after an "approach opening" decision while the dodge was on cooldown (decision -> hit 145-1218 ms).
    //      Travel time = (2D distance - reach) / speed; the opening win.maxT is in ms from now.
    std::string skipWhy;
    const bool noDodgeNow = sd.ok && !sd.ready();
    if (win.open != Open::None && noDodgeChaseCheck_ && noDodgeNow) {
        const double dd = std::hypot(dxOpp, dyOpp);
        const double travel = std::max(0.0, dd - chaseReach_) / chaseSpeed_ * 1000.0;
        if (win.maxT < travel + chaseHitMs_) {
            char cb[220];
            std::snprintf(cb, sizeof(cb),
                          "dodge not ready, opening (%s, %.0f ms) will not make it (travel ~%.0f + hit %.0f ms): wait out of "
                          "range",
                          openName(win.open), win.maxT, travel, chaseHitMs_);
            skipWhy = cb;
            if (!chaseSkipPrev_) ++chaseSkips_;
            win.open = Open::None;
        }
    }
    chaseSkipPrev_ = !skipWhy.empty();
    if (win.open != Open::None) {
        want = 50.0;
        char ab[96];
        std::snprintf(ab, sizeof(ab), "opening (%s, %.0f ms left): approach", openName(win.open),
                      std::min(win.maxT, 99999.0));
        why = ab;
    } else if (rageOn_) {
        // v8.25 rage: enter hit range even with no opening (whether or not the dodge is ready).
        want = rageRange_;
        why = "rage: pressure, enter hit range";
    } else if (!sd.ready() && sd.ok) {
        want = spacing_ + noDodgeSpacing_;  // v8.23: 60 -> bot.no_dodge_spacing_extra
        why = skipWhy.empty() ? "dodge not ready: wait out of range" : skipWhy;
    } else if (baitReady) {
        want = 70.0;
        why = "approach for bait";
    } else {
        why = "wait out of range";
    }
    state_ = State::Approach;
    // 10a. Movement layer: no opening, both of us on the ground, on the same floor.
    double threat = oppThreat(me, opp, mt) + movePad_;
    // v8.37 spam read: if the effective range of the opponent's most frequent (>= spam_min_prior + 1 within bot.spam_window_ms) ground move
    // (if running, up to the last damage frame) is larger than the threat range, the edge is placed just outside that range: the move
    // passes empty, in the miss phase the approach at 8 + the end-lag punish at 7.
    bool spamSpace = false;
    if (spamOn_ && spamSpaceOn_ && spamRoot_ != 0 && spamObj_ == opp.obj) {
        const Move* fm = mt.byPower(spamRoot_);
        const EffReach* er = mt.reach(spamRoot_);
        if (fm != nullptr && er != nullptr && !fm->air() && er->xStill > 0.0) {
            const int toMe = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1;
            const bool running = opp.velKnown && opp.vx * toMe >= 500.0;
            const double fr = running ? er->xEndRun : std::max(er->xStill, er->xEndRun - std::max(0.0, er->xRun - er->xStill));
            const double ft = fr + moveBodyHalf_ + movePad_ + spamSpacePad_;
            if (ft > threat) {
                threat = ft;
                spamSpace = true;
            }
        }
    }
    if (spamSpace && !spamSpacePrev_) ++spamSpacings_;
    spamSpacePrev_ = spamSpace;
    if (rageOn_ && win.open == Open::None) {
        if (!ragePushPrev_) ++ragePushes_;
        ragePushPrev_ = true;
    } else {
        ragePushPrev_ = false;
    }
    if (!rageOn_ && moveOn_ && win.open == Open::None && me.grounded && opp.grounded && std::fabs(dyOpp) < 150.0 &&
        !sd.ownAttack) {
        const int toward = sgn(dxOpp) != 0 ? sgn(dxOpp) : -side;
        const double d = std::fabs(dxOpp);
        // Back dash ~380 units; leave ~120 margin to the edge afterwards (risk of being pinned to the edge and KO'd).
        const double backX = me.x - toward * 500.0;
        const bool backRoom = backX > safeL && backX < safeR;
        const double fwdEnd = me.x + toward * 450.0;
        char mb[200];
        if (nextBaitInMs_ < 0.0) nextBaitInMs_ = now + rnd(moveBaitGapMin_, moveBaitGapMax_);
        if (!sd.ready() && sd.ok) {
            // No dodge: stay outside the range; if inside, back dash.
            moveTo(opp.x + side * (threat + 80.0), 20.0);
            std::snprintf(mb, sizeof(mb), "dodge not ready: stay outside threat range %.0f (d %.0f)", threat, d);
            why = skipWhy.empty() ? std::string(mb) : skipWhy + " | " + mb;
            if (d < threat && dashOkNow_ && backRoom && now - lastBackDashMs_ > 700.0) {
                dash(now, -toward, pad);
                lastBackDashMs_ = now;
                ++backDashes_;
                why += ", back dash";
            }
        } else if (now < baitInUntil_) {
            // Entered range: if the CPU attacks, auto-dodge + punish; if not, leave when the time is up.
            pad.setDir(d > threat - 140.0 ? toward : 0, 0);
            std::snprintf(mb, sizeof(mb), "enter range (lure the CPU): d %.0f / threat %.0f", d, threat);
            why = mb;
        } else if (d < threat - 50.0) {
            // We are inside his range and there is no opening: to the edge with a back dash (dash dance), walk if not possible. If there is
            // no room behind (stage edge) do not go back: stand still, if he attacks dodge + punish.
            if (backRoom) {
                moveTo(opp.x + side * (threat + 20.0), 20.0);
            } else {
                pad.setDir(0, 0);
            }
            std::snprintf(mb, sizeof(mb), "inside his range (d %.0f < %.0f): %s", d, threat,
                          backRoom ? "leave" : "no stage behind, wait in place");
            why = mb;
            if (dashOkNow_ && backRoom && now - lastBackDashMs_ > 700.0) {
                dash(now, -toward, pad);
                lastBackDashMs_ = now;
                ++backDashes_;
                why += " (back dash)";
            }
        } else if (d - 450.0 > threat + 60.0 && dashOkNow_ && fwdEnd > safeL && fwdEnd < safeR) {
            // Far: approach with a dash, the dash ends outside the range (the dodge is delayed during a dash).
            moveTo(opp.x + side * (threat + 20.0), 20.0);
            dash(now, toward, pad);
            ++dashMoves_;
            std::snprintf(mb, sizeof(mb), "approach with a dash (d %.0f, threat %.0f)", d, threat);
            why = mb;
        } else if (d <= threat + 160.0 && now >= nextBaitInMs_) {
            // At the edge, dodge ready: enter the range for a short time.
            baitInUntil_ = now + moveBaitInMs_;
            nextBaitInMs_ = now + moveBaitInMs_ + rnd(moveBaitGapMin_, moveBaitGapMax_);
            ++baitIns_;
            pad.setDir(toward, 0);
            std::snprintf(mb, sizeof(mb), "enter range #%d (d %.0f, threat %.0f)", baitIns_, d, threat);
            why = mb;
        } else {
            moveTo(opp.x + side * (threat + 20.0), 20.0);
            std::snprintf(mb, sizeof(mb), "wait at the edge of the threat range (d %.0f, threat %.0f)", d, threat);
            why = mb;
        }
        say(now, why, me, opp);
        return;
    }
    moveTo(opp.x + side * want, 20.0);
    // v8.53a entangled: once the target distance is within tolerance moveTo presses no direction and the opening window does not
    // fill so no attack comes out -> the bot locks up (measured: dx 40, v 0, for seconds).
    // When very close and unable to attack for a while, open working distance with a back dash; jump if there is no room behind.
    if (stallFixOn_ && me.grounded && opp.grounded && !sd.ownAttack && !own_.active && me.attackInst == 0 &&
        now >= commitUntil_ && now >= commit2Until_ && std::fabs(dxOpp) < stallMinDx_ &&
        now - lastAttackMs_ > stallMs_ && now - lastStallFixMs_ > stallGapMs_) {
        const int away = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1;
        const double backX = me.x + away * 420.0;
        lastStallFixMs_ = now;
        ++stallFixes_;
        if (dashOkNow_ && backX > safeL && backX < safeR) {
            dash(now, away, pad);
            why += ", entangled: back dash";
        } else {
            pad.tap(Act::Jump, now, tapMs_);
            lastJumpMs_ = now;
            why += ", entangled: jump";
        }
    }
    // If far, approach on the ground with a dash (does not spend the dodge cooldown; dash ~441 units in 320 ms). In an opening from
    // dash_approach_min, with no opening if the target distance exceeds the dash length. The dodge must be ready
    // (dodge locked for 16 ms at the dash start).
    {
        const int ddir = sgn(dxOpp);
        const double gap = std::fabs(dxOpp);
        // The dodge is delayed during a dash: when the opponent is free the distance after the dash must stay outside his effective range (~600);
        // only when the opponent cannot hit (stun / end lag / in dodge) dash from the opening distance.
        const bool oppBusy = win.open == Open::Stun || win.open == Open::EndLag || win.open == Open::OppDodgeEnd ||
                             win.open == Open::Follow;
        const bool isFar = oppBusy ? gap > dashApproachMin_
                                   : (rageOn_ ? gap > rageDashMin_ : gap - 450.0 > std::min(dashSafeGap_, threat + 60.0));
        const double endX = me.x + ddir * 450.0;
        if (dashOkNow_ && isFar && ddir != 0 && (sd.ready() || rageOn_) && std::fabs(dyOpp) < 200.0 && endX > safeL &&
            endX < safeR) {
            dash(now, ddir, pad);
            ++dashMoves_;
            why += ", with a dash";
        }
    }
    // Jump if the opponent is above: immediately in an opening, rarely if he stands on a platform above.
    const bool oppAbove = dyOpp < -120.0 && std::fabs(dxOpp) < 260.0;
    const bool rageJump = rageOn_ && win.open == Open::None && now - lastJumpMs_ > rageJumpGapMs_;
    if (me.grounded && oppAbove && now >= commitUntil_ &&
        ((win.open != Open::None && now - lastJumpMs_ > 500.0) ||
         (opp.grounded && sd.ready() && now - lastJumpMs_ > 1200.0) || rageJump)) {
        if (rageJump) ++rageJumps_;
        const int jd = sgn(dxOpp);
        if (moveOn_ && dashOkNow_ && jd != 0 && std::fabs(dxOpp) > 120.0) {
            dashJump(now, jd, pad);
            why += ", opponent above: dash-jump";
        } else {
            pad.tap(Act::Jump, now, tapMs_);
            lastJumpMs_ = now;
            why += ", opponent above: jump";
        }
    }
    // Opponent in the air and far (horizontal 350..900, above): approach with a dash-jump.
    if (moveOn_ && me.grounded && !opp.grounded && dashOkNow_ && sd.ready() && now >= commitUntil_ &&
        now - lastJumpMs_ > 900.0 && dyOpp < -60.0 && std::fabs(dxOpp) > 350.0 && std::fabs(dxOpp) < 900.0) {
        const int jd = sgn(dxOpp);
        const double endX = me.x + jd * 450.0;
        if (endX > safeL && endX < safeR) {
            dashJump(now, jd, pad);
            why += ", opponent in the air: approach with a dash-jump";
        }
    }
    say(now, why, me, opp);
}

// ---------------------------------------------------------------- Controller

Controller::Controller(Process& proc, const Config& cfg)
    : proc_(proc),
      keys_(loadKeyMap(cfg, cfg.str("input.keybinds_file") ? strs::widen(*cfg.str("input.keybinds_file"))
                                                           : keybinds::defaultPath())),
      pad_(keys_, gapOf(cfg)),
      brain_(cfg),
      worldReader_(proc, cfg) {
    // v8.49b legit taunt/emote
    {
        const auto solPath = keybinds::defaultPath();
        auto readTaunt = [&](const std::string& slot) -> std::uint16_t {
            const auto kv = cfg.u64("bot.legit_taunt_" + slot + "_vk");
            if (kv && *kv > 0 && *kv < 255) return static_cast<std::uint16_t>(*kv);
            const auto sn = cfg.str("bot.legit_taunt_" + slot + "_sol");
            if (sn && !sn->empty() && !solPath.empty()) {
                const int v = keybinds::readBindVk(solPath, *sn);
                if (v > 0) return static_cast<std::uint16_t>(v);
            }
            return 0;
        };
        legitTauntStartVk_ = readTaunt("start");
        legitTauntEndVk_   = readTaunt("end");
        legitTauntKillVk_  = readTaunt("kill");
        legitTauntKillRate_ = cfg.f64Or("bot.legit_taunt_kill_rate", 0.3);
        if (legitTauntStartVk_ || legitTauntEndVk_ || legitTauntKillVk_) {
            LOGI("[bot] v8.49b legit taunt: hello vk=0x%02X | gg vk=0x%02X | kill vk=0x%02X (%%%.0f)",
                 legitTauntStartVk_, legitTauntEndVk_, legitTauntKillVk_, legitTauntKillRate_ * 100.0);
        } else {
            LOGI("[bot] v8.49b legit taunt: OFF (no taunt vk assigned)");
        }
    }
    // v8.58 assist read keys: bot.sol_<name> (example left1) -> the 1st / 2nd / 3rd slot of the same name.
    {
        const std::wstring solPath = cfg.str("input.keybinds_file") ? strs::widen(*cfg.str("input.keybinds_file"))
                                                                    : keybinds::defaultPath();
        static const char* an[kActCount] = {"up", "down", "left", "right", "jump", "light", "heavy", "dodge", "throw"};
        const bool mouse = cfg.boolOr("bot.assist_mouse", true);
        std::string desc;
        for (int i = 0; i < kActCount; ++i) {
            auto add = [&](int vk) {
                if (vk <= 0 || vk >= 255) return;
                for (const auto v : assistVks_[i]) {
                    if (v == vk) return;
                }
                assistVks_[i].push_back(static_cast<std::uint16_t>(vk));
            };
            add(keys_.vk[i]);
            const auto sn = cfg.str(std::string("bot.sol_") + an[i]);
            if (sn && sn->size() >= 2 && !solPath.empty()) {
                const std::string stem = sn->substr(0, sn->size() - 1);
                for (const char* s : {"1", "2", "3"}) add(keybinds::readBindVk(solPath, stem + s));
            }
            if (mouse && i == static_cast<int>(Act::Light)) add(VK_LBUTTON);
            if (mouse && i == static_cast<int>(Act::Heavy)) add(VK_RBUTTON);
            if (i == static_cast<int>(Act::Jump) || i == static_cast<int>(Act::Dodge) || i == static_cast<int>(Act::Throw))
                continue;
            char b[48];
            std::snprintf(b, sizeof(b), "%s%s=", desc.empty() ? "" : " ", an[i]);
            desc += b;
            for (std::size_t k = 0; k < assistVks_[i].size(); ++k) {
                std::snprintf(b, sizeof(b), "%s%02X", k ? "/" : "", assistVks_[i][k]);
                desc += b;
            }
        }
        LOGI("  [assist] physical keys read (slots 1/2/3 + mouse): %s", desc.c_str());
    }
    velScale_ = cfg.f64Or("bot.vel_scale", 24.0);
    rec_.configure(cfg.boolOr("record.enabled", true), cfg.str("record.dir").value_or("recordings"),
                   cfg.f64Or("record.interval_ms", 16.0));
    offRegVx_ = cfg.u64("memory.off_reg_vx");
    offRegVy_ = cfg.u64("memory.off_reg_vy");
    offRegImpX_ = cfg.u64("memory.off_reg_impx");
    offRegImpY_ = cfg.u64("memory.off_reg_impy");
    offFacing_ = cfg.u64("memory.off_facing");
    offGroundSeg_ = cfg.u64("memory.off_ground_segment");
    offSegType_ = cfg.u64("memory.off_seg_type");
    offJumpsA_ = cfg.u64("memory.off_air_jumps_a");
    offJumpsB_ = cfg.u64("memory.off_air_jumps_b");
    offPowerState_ = cfg.u64("memory.off_power_state");
    offRecoveryUsed_ = cfg.u64("memory.off_recovery_used");
    offWall_ = cfg.u64("memory.off_wall");
    offHitstun_ = cfg.u64("memory.off_hitstun");
    offWeapon_ = cfg.u64("memory.off_t2e_weapon");
    offWeaponType_ = cfg.u64("memory.off_weapon_itemtype");
    offTypeName_ = cfg.u64("memory.off_itemtype_name");
    offHero_ = cfg.u64("memory.off_entity_hero");
    offHeroId_ = cfg.u64("memory.off_hero_id");
    offGameItems_ = cfg.u64("memory.off_game_items");
    offItemsVec_ = cfg.u64("memory.off_items_vec");
    offGameCam_ = cfg.u64("memory.off_game_camera");
    offCamView_ = cfg.u64("memory.off_camera_view");
    offItemX_ = cfg.u64("memory.off_item_x");
    offItemY_ = cfg.u64("memory.off_item_y");
    offItemSkip_ = cfg.u64("memory.off_item_skip");
    offItemState_ = cfg.u64("memory.off_item_state");
    offItemType_ = cfg.u64("memory.off_item_itemtype");
    offTypeCrate_ = cfg.u64("memory.off_itemtype_crate");
    offDodgeActive_ = cfg.u64("memory.off_dodge_active");
    offDodgeCooldown_ = cfg.u64("memory.off_dodge_cooldown");
    offDodgeStart_ = cfg.u64("memory.off_dodge_start");
    offDodgeLen_ = cfg.u64("memory.off_dodge_len");
    oppDodgeDerive_ = cfg.boolOr("bot.opp_dodge_derive", true);
    offStunEnd_ = cfg.u64("memory.off_stun_end");
    offStunStart_ = cfg.u64("memory.off_stun_start");
    offStunDur_ = cfg.u64("memory.off_stun_dur");
    offGameClock_ = cfg.u64("memory.off_game_clock");
    offGameNetDelay_ = cfg.u64("memory.off_game_netdelay");
    if (const auto alt = cfg.str("memory.off_game_clock_alt")) {
        std::string tok;
        for (std::size_t i = 0; i <= alt->size(); ++i) {
            const char ch = i < alt->size() ? (*alt)[i] : ',';
            if (ch == ',' || ch == ' ' || ch == '\t') {
                if (!tok.empty()) {
                    char* end = nullptr;
                    const auto v = std::strtoull(tok.c_str(), &end, 0);
                    if (end != nullptr && *end == '\0' && v != 0 && v < 0x10000) clockAlt_.push_back(v);
                }
                tok.clear();
            } else {
                tok += ch;
            }
        }
    }
    offBrain_ = cfg.u64("memory.off_bot_brain");
    offBrainPlan_ = cfg.u64("memory.off_brain_plan");
    offPlanHit_ = cfg.u64("memory.off_plan_hit");
    offPlanPower_ = cfg.u64("memory.off_plan_power");
    offPlanSub_ = cfg.u64("memory.off_plan_subpower");
    offDamage_ = cfg.u64("memory.off_damage");
    usePlan_ = cfg.boolOr("bot.dodge_use_cpu_plan", true);

    std::string why;
    const std::string mv = cfg.str("bot.moves_file").value_or("bot_moves.csv");
    const std::string hr = cfg.str("bot.heroes_file").value_or("bot_legends.csv");
    const bool movesOk = moves_.load(mv, hr, why);
    const std::string pw = cfg.str("bot.powers_file").value_or("bot_powers.csv");
    std::string pwhy;
    if (moves_.loadPowers(pw, pwhy)) {
        LOGI("  [bot] power phase table: %zu powers (%s)", moves_.powerCount(), pw.c_str());
    } else {
        LOGW("  [bot] %s: the opponent's end lag / startup will be unknown", pwhy.c_str());
    }
    vetoOn_ = cfg.boolOr("bot.dodge_veto", true);
    hurtHalfW_ = cfg.f64Or("bot.hurt_half_width", 35.0);
    hurtH_ = cfg.f64Or("bot.hurt_height", 150.0);
    hitboxDy_ = cfg.f64Or("bot.hitbox_dy", -80.0);
    slackBase_ = slackOf(cfg, "bot.veto_slack", {90.0, 60.0, 120.0, 120.0});
    slackRecovery_ = slackOf(cfg, "bot.veto_slack_recovery", {300.0, 80.0, 450.0, 120.0});
    slackGroundPound_ = slackOf(cfg, "bot.veto_slack_groundpound", {120.0, 120.0, 120.0, 900.0});
    slackDownAir_ = slackOf(cfg, "bot.veto_slack_dair", {120.0, 80.0, 100.0, 350.0});
    slackHeavy_ = slackOf(cfg, "bot.veto_slack_heavy", {450.0, 120.0, 250.0, 250.0});
    chainSlackX_ = cfg.f64Or("bot.veto_chain_x", 350.0);
    pressLeadMs_ = cfg.f64Or("bot.dodge_press_lead_ms", 110.0);
    dashTimingOn_ = cfg.boolOr("bot.dodge_dash_timing", true);
    dashMinActiveFr_ = static_cast<int>(cfg.f64Or("bot.dodge_dash_min_active_frames", 18.0));
    dashContact_ = cfg.f64Or("bot.dodge_dash_contact", 150.0);
    dashMinClose_ = cfg.f64Or("bot.dodge_dash_min_close", 600.0);
    LOGI("  [bot] v8.43 dash dodge timing: %s (no table, >= %d frames active, closing speed >= %.0f/s: once the contact distance %.0f is"
         " reached)", dashTimingOn_ ? "ON" : "off", dashMinActiveFr_, dashMinClose_, dashContact_);
    dodgeSimOn_ = cfg.boolOr("bot.dodge_sim", true);
    learnedWindowOn_ = cfg.boolOr("bot.veto_learned_window", true);
    tgtSmartOn_ = cfg.boolOr("bot.target_smart", true);
    tgtKeepBonus_ = cfg.f64Or("bot.target_keep_bonus", 150.0);
    tgtStunBonus_ = cfg.f64Or("bot.target_stun_bonus", 200.0);
    tgtMateBonus_ = cfg.f64Or("bot.target_mate_bonus", 100.0);
    tgtMateRange_ = cfg.f64Or("bot.target_mate_range", 500.0);
    tableEndOn_ = cfg.boolOr("bot.veto_table_end", true);
    tableEndSlackMs_ = cfg.f64Or("bot.veto_table_end_slack_ms", 0.0);
    dodgeSimMargin_ = cfg.f64Or("bot.dodge_sim_margin", 40.0);
    dodgeSimProjExtra_ = cfg.f64Or("bot.dodge_sim_proj_extra", 40.0);
    dodgeSimProj_ = cfg.boolOr("bot.dodge_sim_projectile", true);
    leadAdaptOn_ = cfg.boolOr("bot.dodge_lead_adapt", true);
    pressLeadMinMs_ = cfg.f64Or("bot.dodge_press_lead_min_ms", 56.0);
    leadTailMs_ = cfg.f64Or("bot.dodge_lead_tail_ms", 32.0);
    LOGI("[bot] v8.22 dodge: adaptive press time %s (floor %.0f ms, tail margin %.0f ms)",
         leadAdaptOn_ ? "on" : "off", pressLeadMinMs_, leadTailMs_);
    pressLeadMinHumanMs_ = cfg.f64Or("bot.dodge_press_lead_min_ms_human", 0.0);
    LOGI("[bot] v8.47 dodge: adaptive press floor for a human (non-CPU) opponent %.0f ms%s", pressLeadMinHumanMs_,
         pressLeadMinHumanMs_ > pressLeadMinMs_ ? "" : " (off: the CPU floor is used)");
    dodgeBrakeOn_ = cfg.boolOr("bot.dodge_brake", true);
    dodgeBrakeMargin_ = cfg.f64Or("bot.dodge_brake_margin", 80.0);
    dodgeStaleWaitMs_ = cfg.f64Or("bot.dodge_stale_wait_ms", 24.0);
    LOGI("[bot] v8.21 dodge: stop (instead of dodging) %s (gap on the key-released path > %.0f) | first-round hold %.0f ms",
         dodgeBrakeOn_ ? "on" : "off", dodgeBrakeMargin_, dodgeStaleWaitMs_);
    LOGI("[bot] dodge frame sim: %s (margin %.0f, projectile %s +%.0f, press: %.0f ms before contact)", dodgeSimOn_ ? "on" : "off",
         dodgeSimMargin_, dodgeSimProj_ ? "included" : "excluded", dodgeSimProjExtra_, pressLeadMs_);
    stunWaitOn_ = cfg.boolOr("bot.dodge_wait_in_stun", true);
    stunWaitMinMs_ = cfg.f64Or("bot.dodge_wait_in_stun_min_ms", 24.0);
    respawnWaitOn_ = cfg.boolOr("bot.dodge_wait_in_respawn", true);
    holdExtraMs_ = cfg.f64Or("bot.dodge_hold_extra_ms", 120.0);
    learnedSlack_ = cfg.f64Or("bot.veto_learned_slack", 80.0);
    chargeMinFrames_ = static_cast<int>(cfg.f64Or("bot.dodge_charge_min_frames", 5.0));
    releaseLeadMs_ = cfg.f64Or("bot.dodge_release_lead_ms", 50.0);
    chargeHoldCap_ = cfg.boolOr("bot.dodge_charge_hold_cap", false);
    chargeFastTable_ = cfg.boolOr("bot.dodge_charge_fast_table", true);
    noMoveTiming_ = cfg.boolOr("bot.dodge_no_move_timing", true);
    phaseLog_ = cfg.boolOr("bot.phase_log", true);
    {
        const std::string vf = cfg.str("bot.variant_file").value_or("bot_power_variants.csv");
        std::string vwhy;
        if (moves_.loadVariants(vf, vwhy)) {
            LOGI("  [bot] variant power table: %zu variants bound to the root move (%s)", moves_.variantCount(),
                 vf.c_str());
        } else {
            LOGW("  [bot] %s: Exhaust / GC / Momentum variants will stay motionless (no geometry)", vwhy.c_str());
        }
    }
    LOGI("  [bot] charge dodge: if >= %d frames on release, hold until release (learned ceiling %s), in the release "
         "phase press %.0f ms before the damage; faster charge: %s | motionless power: %s",
         chargeMinFrames_, chargeHoldCap_ ? "applied" : "not applied", releaseLeadMs_,
         chargeFastTable_ ? "by the first damage time without charge" : "at +0 ms", noMoveTiming_ ? "power table frames" : "press immediately");
    vetoHurtHalfW_ = cfg.f64Or("bot.veto_hurt_half_width", 72.5);
    vetoHurtH_ = cfg.f64Or("bot.veto_hurt_height", 160.0);
    effMarginX_ = cfg.f64Or("bot.veto_eff_margin_x", 40.0);
    effMarginY_ = cfg.f64Or("bot.veto_eff_margin_y", 40.0);
    useEff_ = cfg.boolOr("bot.use_effective_reach", true);
    const std::string er = cfg.str("bot.reach_file").value_or("bot_effective_reach.csv");
    std::string ewhy;
    if (moves_.loadReach(er, ewhy)) {
        LOGI("  [bot] effective range table: %zu powers (%s)", moves_.reachCount(), er.c_str());
    } else {
        useEff_ = false;
        LOGW("  [bot] %s: dodge decision and attack selection will use the static hitbox + margins", ewhy.c_str());
    }
    const std::string kf = cfg.str("bot.kill_file").value_or("bot_ko_thresholds.csv");
    std::string kwhy;
    if (moves_.loadKill(kf, kwhy)) {
        LOGI("  [bot] KO threshold table: %zu powers (%s)%s", moves_.killCount(), kf.c_str(),
             offDamage_ ? "" : " | memory.off_damage UNSET: opponent damage unknown, KO selection off");
    } else {
        LOGW("  [bot] %s: KO finisher selection off", kwhy.c_str());
    }
    LOGI("  [bot] dodge decision: veto %s | margin horizontal/back/up/down: normal %.0f/%.0f/%.0f/%.0f recovery "
         "%.0f/%.0f/%.0f/%.0f heavy %.0f/%.0f/%.0f/%.0f | press: %.0f ms before damage",
         vetoOn_ ? "on" : "off", slackBase_.x, slackBase_.back, slackBase_.up, slackBase_.down, slackRecovery_.x,
         slackRecovery_.back, slackRecovery_.up, slackRecovery_.down, slackHeavy_.x, slackHeavy_.back, slackHeavy_.up,
         slackHeavy_.down, pressLeadMs_);

    // Cannot play without movement + light attack + map + move table.
    const bool core = keys_.of(Act::Left) && keys_.of(Act::Right) && keys_.of(Act::Light) && keys_.of(Act::Jump);
    configured_ = core && worldReader_.configured() && movesOk && offGroundSeg_.has_value();
    std::string m = keys_.missing();
    keyNote_ = m.empty() ? "all keys present" : "missing key: " + m;
    if (!worldReader_.configured()) {
        std::string k;
        for (const auto& s : worldReader_.missing()) k += s + " ";
        keyNote_ += ", map offsets missing: " + k;
    }
    if (!movesOk) keyNote_ += ", " + why;
    for (int i = 0; i < kActCount; ++i) {
        char vk[8] = "NONE";
        if (keys_.vk[i]) std::snprintf(vk, sizeof(vk), "0x%02X", keys_.vk[i]);
        LOGI("  [bot] key %-5s = %s %s", actName(static_cast<Act>(i)), vk, keys_.source[i].c_str());
    }
    if (movesOk) LOGI("  [bot] move table: %zu moves (%s)", moves_.size(), mv.c_str());
    std::string unk;
    if (!offDodgeActive_ && oppDodgeDerive_ && offDodgeStart_ && offDodgeLen_) {
        LOGI("  [bot] opponent dodge state: derived (start +0x%llX != 0 -> cooldown; elapsed time < duration +0x%llX -> "
             "dodge in progress)%s",
             static_cast<unsigned long long>(*offDodgeStart_), static_cast<unsigned long long>(*offDodgeLen_),
             offDodgeCooldown_ ? " | the cooldown bool is ORed in" : "");
    } else if (!offDodgeActive_ || !offDodgeCooldown_ || !offDodgeStart_) {
        unk += " opp-dodge";
    }
    if (!offStunEnd_ && (!offStunStart_ || !offStunDur_)) unk += " stun-end";
    LOGI("  [bot] stun end: %s", offStunStart_ && offStunDur_ ? "timer (_-46g + _-D3z)"
                                         : (offStunEnd_ ? "_-j41 (may be in the past while the stun lasts)" : "NONE"));
    if (!offGameClock_ || !offGameNetDelay_) unk += " game-clock";
    if (!unk.empty()) LOGI("  [bot] UNSET (these fields are treated as unknown):%s", unk.c_str());
}

Controller::VetoSlack Controller::slackOf(const Config& cfg, const char* key, VetoSlack def) {
    const auto s = cfg.str(key);
    if (!s) return def;
    VetoSlack v = def;
    if (std::sscanf(s->c_str(), "%lf , %lf , %lf , %lf", &v.x, &v.back, &v.up, &v.down) != 4) {
        LOGW("  [bot] %s = '%s' could not be read (expected: horizontal,back,up,down), using the default", key,
             s->c_str());
        return def;
    }
    return v;
}

const Controller::VetoSlack& Controller::slackFor(const Move& m) const {
    if (m.kind == "Recovery") return slackRecovery_;
    if (m.kind == "GroundPound") return slackGroundPound_;
    if (m.heavy()) return slackHeavy_;
    if (m.kind == "DAir") return slackDownAir_;
    return slackBase_;
}

// On the attacker's facing axis: fx + = in front, fy + = below (foot level, y down +). Relative velocity constant:
// the opponent's velocity continues; mine either continues or stops (the bot stops while waiting for the dodge), the union of the two is taken.
// Hitbox [x_min - body - back, reach + body + margin] x [y_min + dy - up, y_max + dy + down],
// my body [fy - height, fy]. Checked at the start and end of the window (linear motion: what is between is covered too).
bool Controller::canReach(const Move& m, const Body& me, const Body& opp, double t0, double t1, const VetoSlack& s,
                          std::string& why) const {
    const int toMe = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1;
    const int face = opp.facingKnown ? opp.facing : toMe;
    const double fx = (me.x - opp.x) * face;
    const double fy = me.y - opp.y;
    const double ovx = opp.velKnown ? opp.vx : 0.0, ovy = opp.velKnown ? opp.vy : 0.0;
    const double mvx = me.velKnown ? me.vx : 0.0, mvy = me.velKnown ? me.vy : 0.0;
    t0 = std::max(0.0, t0);
    t1 = std::clamp(t1, t0, t0 + 1500.0);
    double xlo = 1.0e18, xhi = -1.0e18, ylo = 1.0e18, yhi = -1.0e18;
    for (const double t : {t0, t1}) {
        for (const double k : {0.0, 1.0}) {
            const double x = fx + (k * mvx - ovx) * face * t / 1000.0;
            const double y = fy + (k * mvy - ovy) * t / 1000.0;
            xlo = std::min(xlo, x);
            xhi = std::max(xhi, x);
            ylo = std::min(ylo, y);
            yhi = std::max(yhi, y);
        }
    }
    const double hx0 = (m.hasXmin ? m.xmin : 0.0) - hurtHalfW_ - s.back;
    const double hx1 = m.reach + hurtHalfW_ + s.x;
    const double hy0 = m.ymin + hitboxDy_ - s.up;
    const double hy1 = m.ymax + hitboxDy_ + s.down;
    char b[240];
    if (xhi < hx0) {
        std::snprintf(b, sizeof(b), "behind him: fx %.0f..%.0f < hitbox back %.0f (facing %+d%s)", xlo, xhi, hx0, face,
                      opp.facingKnown ? "" : " ?");
        why = b;
        return false;
    }
    if (xlo > hx1) {
        std::snprintf(b, sizeof(b), "too far horizontally: fx %.0f..%.0f > reach %.0f + body %.0f + margin %.0f (facing %+d%s)", xlo,
                      xhi, m.reach, hurtHalfW_, s.x, face, opp.facingKnown ? "" : " ?");
        why = b;
        return false;
    }
    if (yhi < hy0) {
        std::snprintf(b, sizeof(b), "above: my foot fy %.0f..%.0f < hitbox top %.0f", ylo, yhi, hy0);
        why = b;
        return false;
    }
    if (ylo - hurtH_ > hy1) {
        std::snprintf(b, sizeof(b), "below: my head fy %.0f > hitbox bottom %.0f", ylo - hurtH_, hy1);
        why = b;
        return false;
    }
    std::snprintf(b, sizeof(b), "fx %.0f..%.0f in [%.0f,%.0f] fy %.0f..%.0f in [%.0f,%.0f] facing %+d%s", xlo, xhi, hx0,
                  hx1, ylo, yhi, hy0, hy1 + hurtH_, face, opp.facingKnown ? "" : " ?");
    why = b;
    return true;
}

Controller::Ref Controller::refOf(double now, const Body& opp, const Body& me) const {
    Ref r;
    if (atkInst_ != 0 && atkInst_ == opp.attackInst) {
        r.x = atkX_;
        r.y = atkY_;
        r.face = atkFace_;
        r.fwdV = atkFwdV_;
        r.vy = atkVy_;
        r.age = std::max(0.0, now - atkMs_);
        r.start = true;
        return r;
    }
    r.x = opp.x;
    r.y = opp.y;
    r.vy = opp.velKnown ? opp.vy : 0.0;
    const int toMe = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1;
    r.face = opp.facingKnown ? opp.facing : toMe;
    r.fwdV = (opp.velKnown ? opp.vx : 0.0) * r.face;
    return r;
}

double Controller::fwdReach(const EffReach& R, double v, bool first) {
    // Speed in units/s (vx*24): Speed7 run 48.85 -> ~1172, dash 78 -> 1872 (dash.md).
    const bool dash = v >= 1500.0 && R.dashFirst > 0.0;
    const bool run = v >= 500.0;
    if (first) return dash ? R.dashFirst + 30.0 : (run ? R.xRun : R.xStill);
    if (dash) return std::max(R.dashMax + 30.0, R.xEndRun);
    if (run) return R.xEndRun;
    return std::max(R.xStill, R.xEndRun - std::max(0.0, R.xRun - R.xStill));
}

bool Controller::effReachOk(const EffReach& R, const Move* m, const Body& me, const Ref& ref, double t0, double t1,
                            double reachFwd, std::string& why) const {
    const double mvx = me.velKnown ? me.vx : 0.0, mvy = me.velKnown ? me.vy : 0.0;
    t0 = std::max(0.0, t0);
    t1 = std::clamp(t1, t0, t0 + 1500.0);
    double xlo = 1.0e18, xhi = -1.0e18, ylo = 1.0e18, yhi = -1.0e18;
    for (const double t : {t0, t1}) {
        for (const double k : {0.0, 1.0}) {
            const double x = (me.x + k * mvx * t / 1000.0 - ref.x) * ref.face;
            const double y = me.y + k * mvy * t / 1000.0 - ref.y;
            xlo = std::min(xlo, x);
            xhi = std::max(xhi, x);
            ylo = std::min(ylo, y);
            yhi = std::max(yhi, y);
        }
    }
    const double back = (m != nullptr && m->hasXmin) ? std::min(m->xmin, 0.0) : -60.0;
    const double hx0 = back - vetoHurtHalfW_ - effMarginX_;
    const double hx1 = reachFwd + vetoHurtHalfW_ + effMarginX_;
    // The table's y is for an attacker with no vertical velocity at the start. The hitbox of an attacker rising / falling in the air
    // shifts by vy * (age + t) (v5 log: a rising NAir from below 3 times, a falling one from above 1 time were called "will not reach" and hit).
    // Gravity reduces the rise and increases the fall: rise linear (overcounted, safe side), fall + 30%.
    double dyLo = 0.0, dyHi = 0.0;
    for (const double t : {t0, t1}) {
        const double d = ref.vy * (ref.age + t) / 1000.0;
        dyLo = std::min(dyLo, d);
        dyHi = std::max(dyHi, d > 0.0 ? d * 1.3 : d);
    }
    const double hy0 = R.ymin + dyLo - effMarginY_;
    const double hy1 = R.downToGround ? 1.0e6 : R.ymax + dyHi + effMarginY_;
    char b[240];
    const char* src = ref.start ? "relative to the start" : "relative to the current position";
    if (xhi < hx0) {
        std::snprintf(b, sizeof(b), "behind him: fx %.0f..%.0f < %.0f (%s, facing %+d)", xlo, xhi, hx0, src, ref.face);
        why = b;
        return false;
    }
    if (xlo > hx1) {
        std::snprintf(b, sizeof(b), "too far horizontally: fx %.0f..%.0f > tip %.0f + body %.0f + margin %.0f (%s, facing %+d)", xlo, xhi,
                      reachFwd, vetoHurtHalfW_, effMarginX_, src, ref.face);
        why = b;
        return false;
    }
    if (yhi < hy0) {
        std::snprintf(b, sizeof(b), "above: my foot fy %.0f..%.0f < hitbox top %.0f (%s)", ylo, yhi, hy0, src);
        why = b;
        return false;
    }
    if (ylo - vetoHurtH_ > hy1) {
        std::snprintf(b, sizeof(b), "below: my head fy %.0f > hitbox bottom %.0f (%s)", ylo - vetoHurtH_, hy1, src);
        why = b;
        return false;
    }
    std::snprintf(b, sizeof(b), "fx %.0f..%.0f in [%.0f,%.0f] fy %.0f..%.0f (%s, facing %+d)", xlo, xhi, hx0, hx1, ylo, yhi,
                  src, ref.face);
    why = b;
    return true;
}

double Controller::hitHorizonMs(std::uint32_t power) const {
    const PowerInfo* pi = moves_.power(power);
    if (pi == nullptr) return -1.0;
    if (pi->charge) return (pi->total + std::max(pi->chainFirst, 0) + 6) * 16.0;
    double h = -1.0;
    if (pi->first >= 0) h = (std::max(pi->last, pi->first) + 1) * 16.0;
    if (pi->chainFirst >= 0) h = std::max(h, (pi->total + pi->chainFirst + 5) * 16.0);
    return h;
}

// v8.22: just before the auto-dodge presses the Dodge key. If in the air and the frame sim picked a direction, the direction is left held
// (directional dodge); otherwise the direction keys are released (on the ground direction + Dodge = dash).
bool Controller::beforeDodge(double now, double holdMs) {
    if (!active_) return false;
    int dx = 0, dy = 0;
    std::string why;
    if (lastOk_ && now - lastCallMs_ < 80.0) {
        dx = brain_.dodgeDir(now, lastMe_, lastOpp_, lastCallPower_, lastCallSince_, why, &dy);
        if (dx == 2) dx = 0;
    }
    if (dx != 0 || dy != 0) {
        pad_.forceDir(dx, dy, now + holdMs + 30.0);
        pad_.tick(now, !dry_);
        brain_.noteDirDodge(now, dx, lastMe_.x);
        LOGI("  [bot] %s", why.c_str());
        return true;
    }
    pad_.suppressDirs(now + holdMs + 30.0);
    pad_.tick(now, !dry_);
    if (!why.empty()) LOGI("  [bot] %s", why.c_str());
    return false;
}

Controller::DodgeCall Controller::dodgeCall(double now, std::uint32_t power, std::uintptr_t obj, double sinceMs,
                                            double learnedMaxDist, std::string& why, double& keepAliveMs,
                                            double& hitInMs) const {
    keepAliveMs = -1.0;
    hitInMs = -1.0;
    if (!vetoOn_ || !on_ || !active_ || !lastOk_ || obj != lastOpp_.obj) return DodgeCall::Press;
    const Move* m = moves_.byPower(power);
    const Body& me = lastMe_;
    const Body& opp = lastOpp_;
    const double elapsed = now - sinceMs;
    char b[200];
    auto keepTo = [&](double tFromNow) { keepAliveMs = std::max(keepAliveMs, elapsed + tFromNow + 150.0); };
    lastCallPower_ = power;
    lastCallSince_ = sinceMs;
    lastCallMs_ = now;
    // v8.22 adaptive press time: if the threat continues spanMs after the first contact, the press is delayed so that the dodge (fixed duration)
    // covers it too; floor dodge_press_lead_min_ms. Source: v8.21 match, on the ground we were hit 3 times after the dodge ended
    // (+305 / +314 / +347 ms after the press; dodge 288 ms); press -> dodge start over 160 samples p50 13, p95 30 ms.
    auto leadFor = [&](double spanMs) {
        double lead = pressLeadMs_;
        if (!leadAdaptOn_ || spanMs <= 0.0) return lead;
        const double len = brain_.dodgeLen(!me.grounded);
        if (spanMs + leadTailMs_ + lead > len) {
            // v8.47: for a non-CPU opponent the floor is bot.dodge_press_lead_min_ms_human (online, of 79 dodges pressed with a 56-79 ms margin, 39
            // were hit before they started; with a 110 ms margin 17 of 332). Source in the config.
            const bool human = !opp.cpu && pressLeadMinHumanMs_ > pressLeadMinMs_;
            const double floorMs = std::min(human ? pressLeadMinHumanMs_ : pressLeadMinMs_, pressLeadMs_);
            const double want = len - spanMs - leadTailMs_;
            lead = std::clamp(want, floorMs, pressLeadMs_);
            if (now - leadAdaptMs_ > 400.0) {
                ++leadAdapts_;
                if (human && want < floorMs) ++leadHumanFloors_;
            }
            leadAdaptMs_ = now;
        }
        return lead;
    };

    // Our own stun (hitstun / launched): the game does not process a dodge; the press goes to waste and the repeat right is used up.
    // It is pressed when the stun ends (Wait: the hold ceiling does not apply). Source: v8.2 log 82.2 s, a dodge pressed
    // while stunned was not processed for 98 ms, we were hit.
    if (stunWaitOn_ && (me.hitstun || me.state == 6)) {
        double sl = 300.0;
        if (me.gameNow != 0 && me.stunEnd != 0) {
            const double r = clockDiff(me.stunEnd, me.gameNow);
            sl = (r > -60.0 && r < 3000.0) ? r : 0.0;
        }
        if (sl > stunWaitMinMs_) {
            keepTo(sl + 300.0);
            std::snprintf(b, sizeof(b), "own stun: %.0f ms left, the game does not process a dodge", sl);
            why = b;
            return DodgeCall::Wait;
        }
    }
    // Respawn / KO state (state 3 = respawn platform): the game does not process a dodge and we cannot be hit. Source: v8.2 log 80.1 s,
    // 3 dodges pressed in state 3 were "NOT PROCESSED (13d=4)". Normal decision once back to state 0 / 5 / 6.
    if (respawnWaitOn_ && me.state != 0 && me.state != 5 && me.state != 6) {
        keepTo(400.0);
        std::snprintf(b, sizeof(b), "respawn / KO state (state %d): the game does not process a dodge", static_cast<int>(me.state));
        why = b;
        return DodgeCall::Wait;
    }

    // v8.17 frame-by-frame threat test: if there is a table + reference, the decision comes from it (instead of the rough box, learned far hit
    // and CPU plan). Does not hit -> withhold (re-asked every turn); hits -> press pressLead before contact.
    // Hold without a ceiling (HoldCharge): the ceiling would press early by the learned time according to distance, and at that moment where the attacker
    // is going is not yet known (v8.16 match: 17 of 21 holds were cut at the ceiling).
    // Charged root power excluded: the table assumes the shortest charge, frame times do not match the real release moment.
    if (dodgeSimOn_) {
        const PowerInfo* spi = moves_.power(power);
        // v8.21: in the first turn of an attack the opponent state (lastOpp_) does not yet carry this attack; the sim returns "unknown"
        // and the old rough box presses immediately. Source: v8.17 / v8.18 / v8.20 matches, 11 of the 11 dodges pressed at +0..2 ms
        // were without the sim; in v8.20 two were measured empty (hitbox 111 and 202 units). The decision is left to the next turn.
        if (dodgeStaleWaitMs_ > 0.0 && opp.attackInst == 0 && elapsed >= 0.0 && elapsed < dodgeStaleWaitMs_) {
            keepTo(60.0);
            if (now - staleWaitMs_ > 200.0) ++staleWaits_;
            staleWaitMs_ = now;
            why = "opponent state not updated yet (first turn of the attack): decision next turn";
            return DodgeCall::HoldCharge;
        }
        if (spi == nullptr || !spi->charge) {
            const Brain::ThreatSim ts = brain_.threatSim(now, me, opp, power, sinceMs, pad_.dirX(),
                                                         pad_.dirY() < 0, dodgeSimMargin_, dodgeSimProjExtra_);
            // If no frames are left in the horizon (table ended / clock drift) the sim does not decide: old rule.
            if (ts.known && ts.any && (dodgeSimProj_ || !ts.proj)) {
                if (ts.tFirst < 0.0) {
                    keepTo(ts.tEnd);
                    std::snprintf(b, sizeof(b), "frame sim: will not hit, closest gap %.0f (raw %.0f, +%.0f ms) > margin %.0f",
                                  ts.gap, ts.raw, ts.tGap, dodgeSimMargin_);
                    why = b;
                    return DodgeCall::Veto;
                }
                // v8.21 stop: contact only on the path with the direction key held; the key-released path is clean with dodge_brake_margin.
                // Source: v8.20 match, 5 of 7 empty dodges were pressed while running toward the opponent; the real hitbox
                // gap measured from the position at the press was 44..216 units (stopping would have been enough).
                if (dodgeBrakeOn_ && ts.stopPath && ts.tFirstStop < 0.0 && ts.gapStop > dodgeBrakeMargin_ &&
                    brain_.canBrake(now, me)) {
                    brain_.brake(now, now + ts.tEnd + 48.0);
                    keepTo(ts.tEnd);
                    if (now - brakeVetoMs_ > 300.0) ++brakeVetoes_;
                    brakeVetoMs_ = now;
                    std::snprintf(b, sizeof(b),
                                  "frame sim: STOP (instead of dodging), if I run it hits at +%.0f ms, if I stop the closest gap %.0f > %.0f",
                                  ts.tFirst, ts.gapStop, dodgeBrakeMargin_);
                    why = b;
                    return DodgeCall::Veto;
                }
                hitInMs = ts.tFirst;
                // v8.24: the threat duration is extended by the latest hit learned by the detector (the sim does not see the later phases of the chain:
                // for power 383 it said "threat lasts 32 / 144 / 256 ms", the hit came at +416..+423 ms).
                double span = ts.tLast - ts.tFirst;
                bool chainSpan = false;
                double lateIn = -1.0;  // learned latest hit + tail (ms from now)
                {
                    double lmn = 0.0, llt = 0.0;
                    if (hitSpan_ && hitSpan_(power, lmn, llt) && llt > lmn) {
                        lateIn = llt + brain_.chainTail() - elapsed;
                        if (lateIn - ts.tFirst > span) {
                            span = lateIn - ts.tFirst;
                            chainSpan = true;
                            if (now - chainLeadAtMs_ > 600.0) ++chainLeads_;
                            chainLeadAtMs_ = now;
                        }
                    }
                }
                double simLead = leadFor(span);
                if (chainSpan) {
                    // Let the dodge also cover the late hit: earliest start = late hit - (duration - 32); press -> start
                    // ~10 ms (p50 13, p95 30). Floor 40 ms; if it cannot be covered (ground dodge) the press time does not change.
                    const double startMin = lateIn - (brain_.dodgeLen(!me.grounded) - 32.0);
                    const double leadMax = ts.tFirst - (startMin - 10.0);
                    if (leadMax < simLead && leadMax >= 16.0) simLead = std::max(40.0, leadMax);
                }
                if (ts.tFirst > simLead) {
                    keepTo(ts.tEnd + 64.0);
                    std::snprintf(b, sizeof(b),
                                  "frame sim: contact at +%.0f ms (closest gap %.0f, threat lasts %.0f ms%s), will press %.0f ms before",
                                  ts.tFirst, ts.gap, std::max(0.0, span), chainSpan ? ", including the learned late hit" : "",
                                  simLead);
                    why = b;
                    return DodgeCall::HoldCharge;
                }
                std::snprintf(b, sizeof(b), "frame sim: contact at +%.0f ms, closest gap %.0f (raw %.0f, +%.0f ms)",
                              ts.tFirst, ts.gap, ts.raw, ts.tGap);
                why = b;
                return DodgeCall::PressNow;
            }
        }
    }

    // The hit time the opponent CPU planned for this attack (brain D5O.v5w): the most precise timing.
    // Chosen computes this from my ballistic path; if I changed my path it may whiff -> geometry with a wide margin.
    if (usePlan_ && cpuInst_ != 0 && cpuInst_ == opp.attackInst && me.gameNow != 0) {
        const double tHit = clockDiff(cpuHitGame_, me.gameNow);
        if (tHit > -48.0 && tHit < 2000.0) {
            std::string gw = "not in the move table";
            const EffReach* PR = useEff_ ? moves_.reach(power) : nullptr;
            if (PR != nullptr) {
                const Ref ref = refOf(now, opp, me);
                if (!effReachOk(*PR, m, me, ref, tHit - 48.0, tHit + 48.0, fwdReach(*PR, ref.fwdV, false) + 60.0, gw)) {
                    std::snprintf(b, sizeof(b), "CPU plan expects a hit at +%.0f ms but the path changed: ", tHit);
                    why = b + gw;
                    return DodgeCall::Veto;
                }
            } else if (m != nullptr) {
                VetoSlack ws = slackFor(*m);
                ws.x += 120.0;
                ws.back += 60.0;
                ws.up += 100.0;
                ws.down += 100.0;
                if (cpuSub_ != 0 && cpuSub_ != power) ws.x += chainSlackX_;  // sub-power that hits (chain phase)
                if (!canReach(*m, me, opp, tHit - 32.0, tHit + 48.0, ws, gw)) {
                    std::snprintf(b, sizeof(b), "CPU plan expects a hit at +%.0f ms but the path changed: ", tHit);
                    why = b + gw;
                    return DodgeCall::Veto;
                }
            }
            hitInMs = std::max(0.0, tHit);
            // v8.22: the damage frames (first..last) of the current phase as the threat duration (example: power 27, frames 7..26 = 304 ms).
            double planSpan = 0.0;
            if (opp.attackInst != 0 && phObj_ == opp.obj && phInst_ == opp.attackInst && phPower_ != 0 &&
                phPower_ != 0xFFFFFFFFu) {
                const PowerInfo* cp = moves_.power(phPower_);
                if (cp != nullptr && cp->first >= 0 && cp->last > cp->first) planSpan = (cp->last - cp->first) * 16.0;
            }
            const double planLead = leadFor(planSpan);
            if (tHit > planLead) {
                keepTo(tHit + 64.0);
                std::snprintf(b, sizeof(b), "CPU plan: power %u hits at +%.0f ms, will press %.0f ms before | ", cpuPower_,
                              tHit, planLead);
                why = b + gw;
                return DodgeCall::Hold;
            }
            std::snprintf(b, sizeof(b), "CPU plan: power %u hits at +%.0f ms | ", cpuPower_, tHit);
            why = b + gw;
            return DodgeCall::PressNow;
        }
    }

    const PowerInfo* pi = moves_.power(power);
    const bool phaseOk = opp.attackInst != 0 && phObj_ == opp.obj && phInst_ == opp.attackInst && phPower_ != 0 &&
                         phPower_ != 0xFFFFFFFFu;
    const PowerInfo* cur = phaseOk ? moves_.power(phPower_) : nullptr;
    const double sincePhase = now - phSinceMs_;
    // Charge released (v8.14): the root power's charge phase, not the current phase. The opponent picks the charge time; times measured
    // from the attack start (learned duration, hold ceiling, last damage of the effective range table) are invalid. Timing is from
    // the release phase's own frames; press is PressNow (the learned time is not awaited), hold without ceiling.
    const bool released = pi != nullptr && pi->charge && cur != nullptr && phPower_ != power && !cur->charge;
    const DodgeCall pressCall = released ? DodgeCall::PressNow : DodgeCall::Press;
    const DodgeCall holdCall = released ? DodgeCall::HoldCharge : DodgeCall::Hold;
    const DodgeCall chargeCall = chargeHoldCap_ ? DodgeCall::Hold : DodgeCall::HoldCharge;

    if (m == nullptr) {
        // Not in the move table (throw, unarmed Smash, a signature not entered in the table): no geometry. If it has frames in the power table
        // (bot_powers.csv) timing follows that; otherwise old behavior (press immediately).
        // Source: 2026-12-05 online match, power 306 (first damage frame 24 = 384 ms) pressed at +0 ms, hit at +472 ms after the dodge
        // ended; 3317 (charge) pressed 3 times at +0..7 ms.
        if (!noMoveTiming_ || pi == nullptr) return DodgeCall::Press;
        const bool adv = cur != nullptr && phPower_ != power;
        const PowerInfo* ph = adv ? cur : pi;
        const double tph = adv ? sincePhase : elapsed;
        if (ph->charge) {
            if (ph->chainFirst >= chargeMinFrames_) {
                keepTo(1400.0);
                std::snprintf(b, sizeof(b), "power %u charging (not in the move table): hits at +%d ms after release, "
                                            "will press on release",
                              power, ph->chainFirst * 16);
                why = b;
                return chargeCall;
            }
            why = "charge, release time unknown (not in the move table)";
            return DodgeCall::Press;
        }
        double tn = -1.0e9;
        if (ph->first >= 0) {
            tn = ph->first * 16.0 - tph;
        } else if (ph->chainFirst >= 0) {
            tn = (ph->total + ph->chainFirst) * 16.0 - tph;
        } else {
            why = "not in the move table, damage frame unknown";
            return pressCall;
        }
        // v8.43 untabled move with a long active window (dash signature): even when the damage frame arrives, if the body is far, wait until contact.
        // Source: 2026-12-07 online match, Seven (Roboengineer) SpearSmashSidePU 2940 -> 2941 (damage frames 6..37,
        // 592 ms active): dodges pressed at the first damage frame of 2941 were hit twice after the dodge ended (distance 591 -> 104 / 897 ->
        // 119, +303 ms after the press; dodge 288 ms). Distance at the moment of the hit 119 / 127 -> contact distance dodge.dash_contact.
        if (dashTimingOn_ && ph->first >= 0 && ph->last - ph->first >= dashMinActiveFr_ && opp.velKnown) {
            const double endIn = (ph->last + 1) * 16.0 - tph;
            const double ddx = me.x - opp.x, ddy = me.y - opp.y;
            const double dd = std::hypot(ddx, ddy);
            const double mvx = me.velKnown ? me.vx : 0.0, mvy = me.velKnown ? me.vy : 0.0;
            const double close = dd > 1.0 ? ((opp.vx - mvx) * ddx + (opp.vy - mvy) * ddy) / dd : 0.0;
            if (endIn > 0.0 && dd > dashContact_ && close >= dashMinClose_) {
                const double tc = (dd - dashContact_) / close * 1000.0;
                const double lead = released ? releaseLeadMs_ : pressLeadMs_;
                if (tc > lead && tc < endIn + 150.0) {
                    hitInMs = tc;
                    keepTo(tc + 200.0);
                    if (lastDashHoldPower_ != (adv ? phPower_ : power) || now - lastDashHoldMs_ > 1500.0) ++dashHolds_;
                    lastDashHoldPower_ = adv ? phPower_ : power;
                    lastDashHoldMs_ = now;
                    std::snprintf(b, sizeof(b), "power %u dash (untabled, %d frames active): distance %.0f, closing speed %.0f/s, "
                                                "contact ~+%.0f ms, will press %.0f ms before",
                                  adv ? phPower_ : power, ph->last - ph->first + 1, dd, close, tc, lead);
                    why = b;
                    return holdCall;
                }
            }
        }
        hitInMs = std::max(0.0, tn);
        if (tn > (released ? releaseLeadMs_ : pressLeadMs_ + holdExtraMs_)) {
            keepTo(tn + 200.0);
            std::snprintf(b, sizeof(b), "power %u (not in the move table, no geometry) first damage +%.0f ms: early",
                          adv ? phPower_ : power, tn);
            why = b;
            return holdCall;
        }
        std::snprintf(b, sizeof(b), "power %u (not in the move table, no geometry) first damage +%.0f ms",
                      adv ? phPower_ : power, tn);
        why = b;
        return pressCall;
    }
    const double dist = std::hypot(opp.x - me.x, opp.y - me.y);
    const VetoSlack& s = slackFor(*m);
    // v8.34: the "measured far hit" exception only within the learned hit time window (latest hit + chain
    // tail). Source: 2026-12-06 today's 6 logs, all 5 dodges pressed with this exception were EMPTY (0 needed); all
    // pressed at attack +354..+513 ms, after the learned latest hit (power 6 / 38 / 46 x2 / 76).
    bool learnedTimeOk = true;
    if (learnedWindowOn_ && hitSpan_) {
        double lmn = 0.0, llt = 0.0;
        if (hitSpan_(power, lmn, llt)) {
            const double lastHit = std::max(lmn, llt) + brain_.chainTail();
            if (elapsed > lastHit) {
                learnedTimeOk = false;
                ++learnedLateVetoes_;
            }
        }
    }
    // v8.36: if the last damage frame in the table has passed (no charge, no damage in the miss chain) there is no learned far-hit
    // exception either. Source: 2026-12-06 last ranked match, Cannon SLight 2128 (damage frames 11..16 = 176..272 ms):
    // the frame sim said "will not hit" at +64 / +90 ms (gap 59 / 53), the exception pressed at +290 / +288 ms, both EMPTY
    // (hitbox 186 / 119 units). In the same match the 7 hits of 2128 were +139..+214 ms.
    if (learnedTimeOk && tableEndOn_ && pi != nullptr && !pi->charge && pi->first >= 0 && pi->chainFirst < 0 &&
        elapsed > (pi->last + 1) * 16.0 + tableEndSlackMs_) {
        learnedTimeOk = false;
        ++tableEndVetoes_;
    }

    // Damage window (ms from now) [t0, t1]; if the first phase misses, the chain's next phase [c0, c1].
    double t0 = 0.0, t1 = 0.0, c0 = -1.0e9, c1 = -1.0e9;
    bool charging = false;
    int afterRelease = -1;  // frames to the first damage after the charge is released
    // A variant power (Exhaust / GC / Momentum) uses the root move's geometry; frames from the variant's own row.
    const int mFrame = (m->power != power && pi != nullptr && pi->first >= 0) ? pi->first : m->frame;
    if (cur != nullptr && phPower_ != power) {
        // The phase advanced (charge released or miss chain): this phase's own timing.
        if (cur->charge) {
            charging = true;
            afterRelease = cur->chainFirst;
        } else if (cur->first >= 0) {
            t0 = cur->first * 16.0 - sincePhase;
            t1 = (cur->last + 1) * 16.0 - sincePhase;
            if (cur->chainFirst >= 0) {
                c0 = (cur->total + cur->chainFirst) * 16.0 - sincePhase;
                c1 = c0 + 5 * 16.0;
            }
        } else if (cur->chainFirst >= 0) {
            t0 = (cur->total + cur->chainFirst) * 16.0 - sincePhase;
            t1 = t0 + 5 * 16.0;
        } else {
            std::snprintf(b, sizeof(b), "moved to a damageless phase (power %u -> %u): end of the miss", power, phPower_);
            why = b;
            return DodgeCall::Veto;
        }
    } else if (pi != nullptr && pi->charge) {
        charging = true;
        afterRelease = pi->chainFirst;
    } else {
        t0 = mFrame * 16.0 - elapsed;
        int lastF = std::max(m->activeEnd, mFrame);
        if (pi != nullptr && pi->first >= 0) lastF = std::max(lastF, pi->last);
        t1 = (lastF + 1) * 16.0 - elapsed;
        if (pi != nullptr && pi->first >= 0 && pi->chainFirst >= 0) {
            c0 = (pi->total + pi->chainFirst) * 16.0 - elapsed;
            c1 = c0 + 5 * 16.0;
        }
    }

    std::string w;
    if (charging) {
        // Release moment unknown: geometry with a wide margin (heavy), over the charge (at most ~1.2 s).
        const double a0 = std::max(0, afterRelease) * 16.0;
        if (!canReach(*m, me, opp, a0, a0 + 1200.0, slackHeavy_, w)) {
            why = m->kind + " charge: " + w;
            return DodgeCall::Veto;
        }
        if (afterRelease >= chargeMinFrames_) {
            keepTo(1400.0);
            std::snprintf(b, sizeof(b), "%s charging: hits at +%d ms after release, will press on release | ",
                          m->kind.c_str(), afterRelease * 16);
            why = b + w;
            return chargeCall;
        }
        // If the reaction after release is not enough (< dodge_charge_min_frames frames): press by the earliest no-charge hit time
        // (m->frame = first damage frame without charge). Since the dodge lasts ~288 ms this press covers a chargeless release and
        // a charge extended up to ~190 ms. The old behavior was pressing at +0 ms: it hit when the dodge ended
        // (2026-12-05 online match: power 3291 table 336 ms / measured +346 ms, power 3331 measured +373 ms).
        if (chargeFastTable_) {
            const double tMin = mFrame * 16.0 - elapsed;
            hitInMs = std::max(0.0, tMin);
            if (tMin > pressLeadMs_) {
                keepTo(tMin + 300.0);
                std::snprintf(b, sizeof(b), "%s charge (release +%d ms, reaction not enough): first no-charge damage +%.0f ms, "
                                            "will press %.0f ms before | ",
                              m->kind.c_str(), afterRelease * 16, tMin, pressLeadMs_);
                why = b + w;
                return DodgeCall::Hold;
            }
            std::snprintf(b, sizeof(b), "%s charge (release too fast), first no-charge damage +%.0f ms: ", m->kind.c_str(),
                          tMin);
            why = b + w;
            return DodgeCall::Press;
        }
        why = m->kind + " charge (release too fast): " + w;
        return DodgeCall::Press;
    }
    // Press margin in the release phase: the dodge starts ~11-36 ms after the press (measured); in phases with a long active window
    // an early press exposes the end of the dodge (power 3293 -> 3333: 80..352 ms active, a dodge pressed at +0 ended at +303,
    // hit at +303).
    const double firstLead = released ? releaseLeadMs_ : pressLeadMs_ + holdExtraMs_;
    const double lateLead = released ? releaseLeadMs_ : pressLeadMs_;

    // If there is an effective range (including lunge / run / dash, relative to the attack's start point) it is used.
    if (const EffReach* R = useEff_ ? moves_.reach(power) : nullptr) {
        const Ref ref = refOf(now, opp, me);
        const double x1 = fwdReach(*R, ref.fwdV, true), xE = fwdReach(*R, ref.fwdV, false);
        // R->lastMs is from the attack start (with the table's charge assumption): invalid if the charge was released.
        const double tEnd = released ? t1 : std::max(t1, R->lastMs >= 0.0 ? R->lastMs - elapsed : t1);
        std::string w1, wa;
        bool r1 = t1 >= -16.0 && effReachOk(*R, m, me, ref, t0 - 32.0, t1, x1 + 30.0, w1);
        if (!r1 && learnedMaxDist > 0.0 && dist <= learnedMaxDist + learnedSlack_ && learnedTimeOk) {
            std::string lw;
            if (effReachOk(*R, m, me, ref, t0 - 32.0, std::max(tEnd, c1), 1.0e6, lw)) {
                r1 = true;
                std::snprintf(b, sizeof(b), "measured far hit %.0f >= distance %.0f - %.0f | ", learnedMaxDist, dist,
                              learnedSlack_);
                w1 = b + lw;
            }
        }
        if (r1) {
            hitInMs = std::max(0.0, t0);
            if (t0 > firstLead) {
                keepTo(t1);
                std::snprintf(b, sizeof(b), "%s first damage +%.0f ms: early | ", m->kind.c_str(), t0);
                why = b + w1;
                return holdCall;
            }
            why = m->kind + " [effective " + std::to_string(static_cast<int>(x1)) + "]: " + w1;
            return pressCall;
        }
        const double endT = std::max(tEnd, c1);
        if (endT >= -16.0 && effReachOk(*R, m, me, ref, t0 - 32.0, endT, xE, wa)) {
            // Contact moment: if the next phase of the miss chain is known, its start; otherwise reach is assumed to
            // grow linearly between first..last damage.
            double tc = c0;
            if (released) {
                tc = t0;  // release phase is short: do not wait for reach growth
            } else if (!(c0 > t0)) {
                const double need = std::fabs((me.x - ref.x) * ref.face) - vetoHurtHalfW_;
                const double f = std::clamp((need - x1) / std::max(1.0, xE - x1), 0.0, 1.0);
                tc = t0 + f * (tEnd - t0);
            }
            keepTo(endT);
            hitInMs = std::max(0.0, tc);
            if (tc > lateLead) {
                std::snprintf(b, sizeof(b), "%s first damage will not reach (effective %.0f), can reach at +%.0f ms (farthest %.0f) | ",
                              m->kind.c_str(), x1, tc, xE);
                why = b + w1;
                return holdCall;
            }
            why = m->kind + " late phase: " + wa;
            return pressCall;
        }
        std::snprintf(b, sizeof(b), "%s effective range (first %.0f, farthest %.0f, attacker speed %.0f): ", m->kind.c_str(),
                      x1, xE, ref.fwdV);
        why = b + wa;
        return DodgeCall::Veto;
    }

    std::string w1;
    bool r1 = false;
    if (t1 < -16.0) {
        w1 = "first damage frames have passed";
    } else {
        r1 = canReach(*m, me, opp, t0 - 32.0, t1, s, w1);
    }
    // Measured far hit: this power started from this distance and hit. If direction and vertical fit, the horizontal margin is unlimited.
    if (!r1 && learnedMaxDist > 0.0 && dist <= learnedMaxDist + learnedSlack_ && learnedTimeOk) {
        VetoSlack ls = s;
        ls.x = 1.0e6;
        std::string lw;
        if (canReach(*m, me, opp, t0 - 32.0, std::max(t1, c1), ls, lw)) {
            r1 = true;
            std::snprintf(b, sizeof(b), "measured far hit %.0f >= distance %.0f - %.0f | ", learnedMaxDist, dist,
                          learnedSlack_);
            w1 = b + lw;
        }
    }
    if (r1) {
        hitInMs = std::max(0.0, t0);
        if (t0 > firstLead) {
            keepTo(t1);
            std::snprintf(b, sizeof(b), "%s first damage +%.0f ms: early | ", m->kind.c_str(), t0);
            why = b + w1;
            return holdCall;
        }
        why = m->kind + ": " + w1;
        return pressCall;
    }
    if (c1 >= -16.0) {
        VetoSlack s2 = s;
        s2.x += chainSlackX_;
        s2.up += 100.0;
        s2.down += 100.0;
        std::string w2;
        if (canReach(*m, me, opp, c0 - 32.0, c1, s2, w2)) {
            keepTo(c1);
            hitInMs = std::max(0.0, c0);
            if (c0 > lateLead) {
                std::snprintf(b, sizeof(b), "%s first phase will not reach, the chain's next phase can hit at +%.0f ms | ",
                              m->kind.c_str(), c0);
                why = b + w1;
                return holdCall;
            }
            why = m->kind + " chain phase: " + w2;
            return pressCall;
        }
        why = m->kind + ": " + w1 + "; the chain does not reach either: " + w2;
        return DodgeCall::Veto;
    }
    why = m->kind + ": " + w1;
    return DodgeCall::Veto;
}

void Controller::logDefense(const char* why) const {
    if (entSeen_ == nullptr) return;
    LOGI("[defense] summary (%s): %s", why, entSeen_->defenseSummary().c_str());
    LOGI("[defense] summary v8.47 (%s): adaptive press %d times, raised to the floor (%.0f ms) on a human opponent %d", why,
         leadAdapts_, pressLeadMinHumanMs_, leadHumanFloors_);
}

std::string Controller::assistProbe(double now, const Body& me, const Body& opp, const World& w, int hx, int hy) {
    brain_.reset();
    world_ = w;
    std::string note;
    const SelfDodge sd{true, false, false, false};
    const bool hit = brain_.assistStep(now, me, opp, world_, moves_, sd, pad_, hx, hy, note);
    pad_.releaseAll();  // tick was not called: no key was sent, the queue is cleared
    return hit ? note : std::string("-");
}

void Controller::setAssist(bool on, double now) {
    if (assist_ == on) return;
    assist_ = on;
    brain_.assistRelease(1.0e18, pad_);  // v8.61: pending direction / press is released
    if (!on_) {
        brain_.reset();
        pad_.releaseAll();
        active_ = false;
    }
    LOGI("[assist] auto attack %s%s", on ? "ON" : "OFF", on_ ? " (the bot plays while the bot is on)" : "");
    (void)now;
}

void Controller::setOn(bool on, double now) {
    if (on_ == on) return;
    if (!on) {
        brain_.logSummary("bot turned off");
        brain_.logKarne("bot turned off");
        rec_.close();
        logDefense("bot turned off");
        brain_.saveCombos(now, true);
        LOGI("[bot] dodge derivation (all bodies): elapsed time from the game clock %d, from the local edge %d readings",
             dodgeClockUsed_, dodgeEdgeUsed_);
        LOGI("[clock] summary: source %s, dodge edge verification %d/%d consistent (largest difference %.0f ms)",
             clockSrc_ == -2 ? "NONE" : (clockSrc_ < 0 ? "primary" : "backup"), clockOk_, clockChecks_, clockErrMax_);
        LOGI("[bot] CPU plan: captured %d, no plan %d, mismatched %d", planStats_[0], planStats_[1], planStats_[2]);
        LOGI("[bot] v8.34 dodge: learned far-hit exception outside the time window %d calls (went the veto way), frame sim "
             "STOP %d, first-round hold %d",
             learnedLateVetoes_, brakeVetoes_, staleWaits_);
        LOGI("[bot] v8.36 dodge: table damage frames ended, learned exception off %d calls", tableEndVetoes_);
        LOGI("[bot] v8.43 dodge: dash contact hold %d attacks", dashHolds_);
        LOGI("[bot] v8.36 target: %d switches (%d within 500 ms)", tgtSwitches_, tgtQuickSwitches_);
    }
    on_ = on;
    brain_.reset();
    pad_.releaseAll();
    gateCheckedMs_ = -1.0e9;
    active_ = false;
    LOGI("[bot] %s (%s)", on_ ? "ON" : "OFF", keyNote_.c_str());
    (void)now;
}

bool Controller::gateAllows(double now, EntityAttackDetector* ent, const MatchTracker& match) {
    (void)match;
    if (now - gateCheckedMs_ < 500.0) return gateOk_;
    gateCheckedMs_ = now;
    bool ok = true;
    const auto me = match.read(ent->localEntity());
    if (!me.ok || !me.flagsKnown) {
        ok = false;
        gateWhy_ = "my own flag could not be read";
    } else if (!me.flagLocal) {
        ok = false;
        gateWhy_ = "my own character is not local";
    }
    gateOk_ = ok;
    if (ok) gateWhy_.clear();
    return ok;
}

std::optional<std::uintptr_t> Controller::ptr(std::uintptr_t a) const {
    const auto v = proc_.read<std::uint64_t>(a);
    if (!v) return std::nullopt;
    const std::uint64_t p = *v & ~std::uint64_t{7};
    if (!canonical(p)) return std::nullopt;
    return static_cast<std::uintptr_t>(p);
}

std::string Controller::readString(std::uintptr_t s) const {
    if (s == 0) return {};
    if (const auto it = strCache_.find(s); it != strCache_.end()) return it->second;
    const auto len = proc_.read<std::int32_t>(s + kStrLen);
    const auto flags = proc_.read<std::uint32_t>(s + kStrFlags);
    if (!len || !flags || *len <= 0 || *len > 64) return {};
    const bool wide = (*flags & 1u) != 0;
    const bool dep = ((*flags >> 1) & 3u) == 2u;
    std::uint64_t buf = 0;
    if (dep) {
        const auto master = ptr(s + kStrMaster);
        const auto off = proc_.read<std::uint64_t>(s + kStrBuf);
        if (!master || !off) return {};
        const auto mb = proc_.read<std::uint64_t>(*master + kStrBuf);
        if (!mb || !canonical(*mb)) return {};
        buf = *mb + *off;
    } else {
        const auto b = proc_.read<std::uint64_t>(s + kStrBuf);
        if (!b || !canonical(*b)) return {};
        buf = *b;
    }
    std::string out;
    for (std::int32_t i = 0; i < *len; ++i) {
        std::uint32_t ch = 0;
        if (wide) {
            const auto c = proc_.read<std::uint16_t>(static_cast<std::uintptr_t>(buf + 2ull * i));
            if (!c) return {};
            ch = *c;
        } else {
            const auto c = proc_.read<std::uint8_t>(static_cast<std::uintptr_t>(buf + i));
            if (!c) return {};
            ch = *c;
        }
        out.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
    }
    strCache_[s] = out;
    return out;
}

bool Controller::readBody(EntityAttackDetector* ent, std::uintptr_t obj, Body& b) {
    b = Body{};
    b.obj = obj;
    entscan::EntitySnapshot s{};
    if (obj == 0 || !ent->readSnapshot(obj, s)) return false;
    b.ok = true;
    b.x = s.x;
    b.y = s.y;
    b.state = s.stateId;
    b.game = s.game;
    if (const auto p = ent->attackPowerOf(obj)) b.attack = *p;
    if (const auto i = ent->attackInstOf(obj)) b.attackInst = *i;
    b.hitBy = ent->hitByOf(obj);
    if (offRegVx_ && offRegVy_) {
        const auto vx = ent->regValue(obj, *offRegVx_);
        const auto vy = ent->regValue(obj, *offRegVy_);
        if (vx && vy && std::isfinite(*vx) && std::isfinite(*vy) && std::fabs(*vx) < 1000.0 &&
            std::fabs(*vy) < 1000.0) {
            b.vx = *vx * velScale_;
            b.vy = *vy * velScale_;
            b.velKnown = true;
        }
    }
    if (offRegImpX_ && offRegImpY_) {
        const auto ix = ent->regValue(obj, *offRegImpX_);
        const auto iy = ent->regValue(obj, *offRegImpY_);
        if (ix && iy && std::isfinite(*ix) && std::isfinite(*iy) && std::fabs(*ix) < 1000.0 &&
            std::fabs(*iy) < 1000.0) {
            b.impVx = *ix * velScale_;
            b.impVy = *iy * velScale_;
            b.impKnown = true;
        }
    }
    if (offGroundSeg_) {
        if (const auto g = proc_.read<std::uint64_t>(obj + *offGroundSeg_)) {
            const std::uint64_t p = *g & ~std::uint64_t{7};
            b.grounded = p != 0;
            if (b.grounded && offSegType_) {
                b.groundType = proc_.read<std::uint32_t>(static_cast<std::uintptr_t>(p) + *offSegType_).value_or(0);
            }
        }
    }
    if (offFacing_) {
        if (const auto v = proc_.read<std::uint32_t>(obj + *offFacing_)) {
            b.facing = hiddenBool(*v) ? -1 : 1;  // 1 = left
            b.facingKnown = true;
        }
    }
    if (offJumpsA_ && offJumpsB_) {
        const auto a = proc_.read<std::uint32_t>(obj + *offJumpsA_);
        const auto c = proc_.read<std::uint32_t>(obj + *offJumpsB_);
        if (a && c) {
            const std::uint32_t used = *a ^ *c;
            b.airJumpsUsed = used <= 3 ? static_cast<int>(used) : -1;
        }
    }
    if (offWall_) {
        const auto v = proc_.read<std::uint32_t>(obj + *offWall_);
        b.wall = (v && *v <= 2) ? static_cast<int>(*v) : 0;
    }
    if (offHitstun_) {
        if (const auto v = proc_.read<std::uint32_t>(obj + *offHitstun_)) b.hitstun = hiddenBool(*v);
    }
    if (offDodgeActive_ && offDodgeCooldown_ && offDodgeStart_) {
        const auto a = proc_.read<std::uint32_t>(obj + *offDodgeActive_);
        const auto c = proc_.read<std::uint32_t>(obj + *offDodgeCooldown_);
        const auto st = proc_.read<std::uint32_t>(obj + *offDodgeStart_);
        if (a && c && st) {
            b.dodgeKnown = true;
            b.dodging = hiddenBool(*a);
            b.dodgeCd = hiddenBool(*c);
            b.dodgeStart = *st;
        }
    }
    // Stun end: timer _-46g (game clock at the moment of the hit) + _-D3z (duration ms). _-j41 stayed in the past while the stun
    // lasted: in the v8 / v8.1 / v8.2 logs 41 of 41 stun windows fell to the 400 ms default.
    b.stunFromTimer = false;
    if (offStunStart_ && offStunDur_) {
        const auto st = proc_.read<std::uint32_t>(obj + *offStunStart_);
        const auto du = proc_.read<std::uint32_t>(obj + *offStunDur_);
        if (st && du && *st != 0 && *du > 0 && *du < 5000) {
            b.stunEnd = *st + *du;
            b.stunFromTimer = true;
        }
    }
    if (!b.stunFromTimer && offStunEnd_) b.stunEnd = proc_.read<std::uint32_t>(obj + *offStunEnd_).value_or(0);
    // CPU: the attack chosen by the brain and its planned hit time (chosen_beyin.md 1.2; on a human the brain is null).
    if (offBrain_ && offBrainPlan_ && offPlanHit_ && offPlanPower_) {
        if (const auto br = ptr(obj + *offBrain_); br && *br != 0) {
            b.cpu = true;
            if (const auto pl = ptr(*br + *offBrainPlan_); pl && *pl != 0) {
                const auto h = proc_.read<std::int32_t>(*pl + *offPlanHit_);
                const auto p = proc_.read<std::uint32_t>(*pl + *offPlanPower_);
                if (h && p) {
                    b.planHit = *h;
                    b.planPower = *p;
                }
                if (offPlanSub_) b.planSub = proc_.read<std::uint32_t>(*pl + *offPlanSub_).value_or(0);
            }
        }
    }
    if (offGameClock_ && offGameNetDelay_ && s.game != 0) {
        const std::uintptr_t g = s.game & ~std::uintptr_t{7};
        auto c = proc_.read<std::uint32_t>(g + *offGameClock_);
        const auto d = proc_.read<std::uint32_t>(g + *offGameNetDelay_);
        int src = -1;
        if (c && *c == 0) {
            // 2026-12-06 offline: +0x16C stayed 0 for the whole match (the position cache froze and the bot gave away 3 stocks). At the same time
            // the +0x128 / +0x13C / +0x1A0 ms counter (consistent with the dodge start 151600 within ~0.8 s). Verification: [clock] lines.
            for (std::size_t i = 0; i < clockAlt_.size(); ++i) {
                const auto a = proc_.read<std::uint32_t>(g + clockAlt_[i]);
                if (a && *a != 0) {
                    c = a;
                    src = static_cast<int>(i);
                    break;
                }
            }
        }
        if (c && d && *c != 0) {
            b.gameNow = (*c & ~std::uint32_t{15}) + *d;  // hareket.md: t = (36y & ~15) + 71w
            if (src != clockSrc_) {
                clockSrc_ = src;
                if (src < 0) {
                    LOGI("  [clock] game clock: primary +0x%llX", static_cast<unsigned long long>(*offGameClock_));
                } else {
                    LOGW("  [clock] game clock: primary +0x%llX = 0, BACKUP +0x%llX in use (value %u)",
                         static_cast<unsigned long long>(*offGameClock_),
                         static_cast<unsigned long long>(clockAlt_[src]), *c);
                }
            }
        }
    }
    // v8.15: while off_dodge_active is UNSET (cf3f40cb) the dodge state is derived; the same rule measured in the detector for our own dodge
    // (start is written to the game clock at the dodge start, returns to 0 when the cooldown ends: 8/8 dodges;
    // the dodge itself lasts off_dodge_len ms). The opponent body is the same class (Entity), same fields: DERIVATION, not measured
    // directly on the opponent -> verified by the "opponent dodge:" log lines and the cooldown range in the summary.
    // Elapsed time: if game clock - start is plausible (0..3000 ms) from that; otherwise (offline: the clock base differs) the local clock
    // since the rising edge of start on this body.
    if (!b.dodgeKnown && oppDodgeDerive_ && offDodgeStart_ && offDodgeLen_) {
        const auto st = proc_.read<std::uint32_t>(obj + *offDodgeStart_);
        const auto ln = proc_.read<std::uint32_t>(obj + *offDodgeLen_);
        if (st && ln) {
            const double nowMs = lg::elapsed_ms();
            if (dodgeEdge_.size() > 64) dodgeEdge_.clear();
            DodgeEdge& e = dodgeEdge_[obj];
            if (nowMs - e.lastMs > 150.0) e.seen = false;  // this body has not been read for a while: the edge is unreliable
            if (*st == 0 || !e.seen) {
                e.riseMs = -1.0e12;
            } else if (*st != e.start) {
                e.riseMs = nowMs;
            }
            e.start = *st;
            e.lastMs = nowMs;
            e.seen = true;
            b.dodgeKnown = true;
            b.dodgeStart = *st;
            b.dodgeLen = (*ln > 1 && *ln <= 2000) ? *ln : 0;
            b.dodgeCd = *st != 0;
            if (offDodgeCooldown_) {
                if (const auto c = proc_.read<std::uint32_t>(obj + *offDodgeCooldown_)) {
                    b.dodgeCd = b.dodgeCd || hiddenBool(*c);
                }
            }
            if (*st != 0) {
                const double ce = b.gameNow != 0 ? clockDiff(b.gameNow, *st) : -1.0e12;
                if (ce > -50.0 && ce < 3000.0) {
                    b.dodgeEl = std::max(ce, 0.0);
                    ++dodgeClockUsed_;
                } else if (e.riseMs > -1.0e11) {
                    b.dodgeEl = nowMs - e.riseMs;
                    ++dodgeEdgeUsed_;
                }
                b.dodging = b.dodgeEl >= 0.0 && b.dodgeLen != 0 && b.dodgeEl < static_cast<double>(b.dodgeLen);
            }
        }
    }
    if (offPowerState_) {
        if (const auto t2e = ptr(obj + *offPowerState_)) {
            if (offRecoveryUsed_) {
                if (const auto r = proc_.read<std::uint32_t>(*t2e + *offRecoveryUsed_)) {
                    b.recoveryUsed = *r <= 1 ? static_cast<int>(*r) : -1;
                }
            }
            if (offWeapon_ && offWeaponType_ && offTypeName_) {
                if (const auto raw = proc_.read<std::uint64_t>(*t2e + *offWeapon_)) {
                    const std::uint64_t u6e = *raw & ~std::uint64_t{7};
                    if (u6e == 0) {
                        b.weapon = "Unarmed";
                    } else if (const auto it = ptr(static_cast<std::uintptr_t>(u6e) + *offWeaponType_)) {
                        if (const auto sp = ptr(*it + *offTypeName_)) b.weapon = readString(*sp);
                    }
                }
            }
        }
    }
    if (offHero_ && offHeroId_) {
        if (const auto h = ptr(obj + *offHero_)) b.heroId = proc_.read<std::uint32_t>(*h + *offHeroId_).value_or(0);
    }
    return true;
}

void Controller::readItems(double now, std::uintptr_t game) {
    if (now - itemsMs_ < 100.0) return;
    itemsMs_ = now;
    items_.clear();
    if (!offGameItems_ || !offItemsVec_ || !offItemX_ || !offItemY_ || !offItemSkip_ || !offItemState_) return;
    const auto mgr = ptr(game + *offGameItems_);
    if (!mgr) return;
    const auto vec = ptr(*mgr + *offItemsVec_);
    if (!vec) return;
    const auto len = proc_.read<std::uint32_t>(*vec + kVecLength);
    const auto back = proc_.read<std::uint64_t>(*vec + kVecBacking);
    if (!len || !back || !canonical(*back) || *len > 256) return;
    for (std::uint32_t i = 0; i < *len; ++i) {
        const auto at = proc_.read<std::uint64_t>(static_cast<std::uintptr_t>(*back + kVecAtoms + 8ull * i));
        if (!at || (*at & 7) != 1) continue;
        const auto o = static_cast<std::uintptr_t>(*at & ~std::uint64_t{7});
        const auto skip = proc_.read<std::uint32_t>(o + *offItemSkip_);
        const auto st = proc_.read<std::uint32_t>(o + *offItemState_);
        if (!skip || *skip != 0 || !st || *st == 7) continue;  // deleted / picked up
        const auto x = proc_.read<double>(o + *offItemX_);
        const auto y = proc_.read<double>(o + *offItemY_);
        if (!x || !y || !std::isfinite(*x) || !std::isfinite(*y)) continue;
        Item it;
        it.x = *x;
        it.y = *y;
        if (offItemType_ && offTypeCrate_) {
            if (const auto t = ptr(o + *offItemType_)) it.crate = proc_.read<std::uint32_t>(*t + *offTypeCrate_).value_or(0) != 0;
        }
        if (esp_ != nullptr && offItemType_ && offTypeName_) {
            if (const auto t = ptr(o + *offItemType_)) {
                if (const auto sp = ptr(*t + *offTypeName_)) it.name = readString(*sp);
            }
        }
        items_.push_back(it);
    }
}

void Controller::update(double now, EntityAttackDetector* ent, const MatchTracker& match, bool foreground) {
    if (ent != nullptr) entSeen_ = ent;
    if ((!on_ && !assist_) || !configured_) {
        pad_.tick(now, false);
        if (configured_) watchVis(now, ent, match, "");
        return;
    }
    std::string block;
    if (ent == nullptr || ent->localEntity() == 0 || ent->opponents().empty()) {
        block = "no match";
    } else if (!foreground) {
        block = "game is not in the foreground";
    } else if (match.resultScreen()) {
        // v8.29: the match ended; do not keep pressing keys on the results screen (live: 90 s of "come to the middle").
        // v8.49b legit: gg taunt
        if (on_ && !legitTauntResultSent_ && legitTauntEndVk_) {
            const double delay = 300.0 + tauntRnd(200, 1200);
            legitTauntSchedule(now + delay, legitTauntEndVk_);
            legitTauntResultSent_ = true;
            LOGI("[bot] legit: gg scheduled (+%.0f ms)", delay);
        }
        block = "match ended (results screen), waiting for a new match";
    } else if (!gateAllows(now, ent, match)) {
        block = gateWhy_;
    }
    Body me, opp;
    if (block.empty() && !readBody(ent, ent->localEntity(), me)) block = "my own character could not be read";
    if (block.empty()) {
        if (!worldReader_.read(me.game, world_, worldWhy_)) block = "map: " + worldWhy_;
    }
    if (block.empty()) {
        double best = 1.0e18;
        visFoes_.clear();
        // v8.36 target selection (2v2). Source: 2026-12-06 ranked 2v2 (kayit-20261206-211558): the old "nearest opponent"
        // made 106 target switches in 195 s (35 of them back within 500 ms), with the bot active the target was in KO / respawn /
        // respawn invulnerability for 322 frames (~5.2 s). Score = distance; with a live opponent, dead / spawning opponents are eliminated;
        // bonus for the current target, a stunned opponent and an opponent near a teammate (bonuses NOT MEASURED LIVE).
        std::vector<Body> cands;
        for (const auto o : ent->opponents()) {
            Body b;
            if (!readBody(ent, o, b)) continue;
            if (esp_ != nullptr) {
                Body vb = b;
                if (const auto mf = match.read(vb.obj); mf.ok) vb.damage = mf.damage;
                visFoes_.push_back(vb);
            }
            cands.push_back(b);
        }
        auto live = [](const Body& b) { return b.state == 0 || b.state == 6; };
        bool anyLive = false;
        for (const Body& b : cands) anyLive = anyLive || live(b);
        std::vector<Body> mates;
        if (tgtSmartOn_ && cands.size() > 1 && tgtMateBonus_ > 0.0) {
            for (const auto m : ent->mates()) {
                Body mb;
                if (readBody(ent, m, mb) && live(mb)) mates.push_back(mb);
            }
        }
        for (const Body& b : cands) {
            double sc = std::hypot(b.x - me.x, b.y - me.y);
            if (tgtSmartOn_ && cands.size() > 1) {
                if (anyLive && !live(b)) sc += 1.0e9;
                if (b.obj == tgtObj_) sc -= tgtKeepBonus_;
                if (b.hitstun || b.state == 6) sc -= tgtStunBonus_;
                for (const Body& mb : mates) {
                    if (std::hypot(mb.x - b.x, mb.y - b.y) <= tgtMateRange_) {
                        sc -= tgtMateBonus_;
                        break;
                    }
                }
            }
            if (sc < best) {
                best = sc;
                opp = b;
            }
        }
        if (!opp.ok) block = "opponent could not be read";
        if (opp.ok && opp.obj != tgtObj_) {
            if (tgtObj_ != 0) ++tgtSwitches_;
            if (tgtObj_ != 0 && now - tgtSinceMs_ < 500.0) ++tgtQuickSwitches_;
            tgtObj_ = opp.obj;
            tgtSinceMs_ = now;
        }
    }
    if (!block.empty()) {
        lastOk_ = false;
        if (active_) {
            brain_.logSummary(block.c_str());
            brain_.logKarne(block.c_str());
            rec_.close();
            logDefense(block.c_str());
        }
        if (active_ || block != blockWhy_) LOGI("[%s] waiting: %s", on_ ? "bot" : "assist", block.c_str());
        active_ = false;
        blockWhy_ = block;
        legitTauntTick(now);
        pad_.tick(now, false);
        watchVis(now, ent, match, "bot waiting: " + block);
        return;
    }
    if (!active_) {
        LOGI(on_ ? "[bot] playing" : "[assist] auto attack running (you play, it hits at the right moment)");
        // Clock check: the dodge start / stun end should be close to the game clock (hareket.md).
        LOGI("  [bot] game clock %u | me: dodge start %u (%.0f ms ago) | opponent: dodge start %u, stun end %u "
             "(%.0f ms)%s",
             me.gameNow, me.dodgeStart, me.dodgeStart ? clockDiff(me.gameNow, me.dodgeStart) : -1.0, opp.dodgeStart,
             opp.stunEnd, opp.stunEnd ? clockDiff(opp.stunEnd, opp.gameNow) : 0.0,
             me.gameNow == 0 ? " [game clock could not be read: dodge end / stun window off]" : "");
        brain_.reset();
        rec_.begin(now);
        // v8.49b legit: hello at match start
        legitTauntResultSent_ = false;
        legitTauntStartSent_ = false;
        legitTauntLastOppDead_ = false;
        if (on_ && legitTauntStartVk_) {
            const double delay = 1000.0 + tauntRnd(500, 2500);
            legitTauntSchedule(now + delay, legitTauntStartVk_);
            legitTauntStartSent_ = true;
            LOGI("[bot] legit: hello scheduled (+%.0f ms)", delay);
        }
    }
    active_ = true;
    blockWhy_.clear();

    // Clock verification: our own dodge start (+0x19C) is written to the game clock at the dodge start. The difference should be ~0 on the edge.
    if (me.dodgeStart != clockPrevMyStart_) {
        if (me.dodgeStart != 0 && clockPrevMyStart_ == 0 && me.gameNow != 0) {
            const double err = clockDiff(me.gameNow, me.dodgeStart);
            ++clockChecks_;
            if (err > -40.0 && err < 80.0) ++clockOk_;
            clockErrMax_ = std::max(clockErrMax_, std::fabs(err));
            if (clockChecks_ <= 12 || !(err > -40.0 && err < 80.0)) {
                LOGI("  [clock] verification #%d: dodge start %u, game clock %u, difference %+.0f ms (%s, source %s)", clockChecks_,
                     me.dodgeStart, me.gameNow, err, err > -40.0 && err < 80.0 ? "CONSISTENT" : "MISMATCH",
                     clockSrc_ < 0 ? "primary" : "backup");
            }
        }
        clockPrevMyStart_ = me.dodgeStart;
    }

    if (me.heroId != loggedHero_ || me.weapon != loggedWeapon_) {
        loggedHero_ = me.heroId;
        loggedWeapon_ = me.weapon;
        const auto list = moves_.movesFor(me.weapon, moves_.heroName(me.heroId));
        LOGI("  [bot] legend %u (%s), weapon %s: %zu moves", me.heroId, moves_.heroName(me.heroId).c_str(),
             me.weapon.empty() ? "?" : me.weapon.c_str(), list.size());
    }
    if (const auto f = match.read(me.obj); f.ok) me.damage = f.damage;
    if (const auto f = match.read(opp.obj); f.ok) opp.damage = f.damage;
    readItems(now, me.game);

    const auto sdv = ent->selfDodge();
    const SelfDodge sd{sdv.ok, sdv.active, sdv.cooldown, sdv.ownAttack};
    const auto& tv = ent->threatView();
    Threat th;
    th.pending = tv.pending;  // FFA: the threat from one other than the nearest opponent counts too
    th.inGate = tv.inGate;
    th.awaiting = tv.awaiting;
    th.power = tv.power;
    th.sinceMs = tv.sinceMs;
    th.distance = tv.distance;
    th.vetoed = tv.vetoed;
    th.held = tv.held;
    lastMe_ = me;
    lastOpp_ = opp;
    lastOk_ = true;
    // The opponent's attack phase (dodge decision: was the charge released, which phase of the miss chain).
    if (opp.obj != phObj_ || opp.attackInst != phInst_ || opp.attack != phPower_) {
        if (phaseLog_ && opp.obj == phObj_ && opp.attackInst == phInst_ && opp.attackInst != 0 && phPower_ != 0 &&
            opp.attack != 0) {
            const PowerInfo* np = moves_.power(opp.attack);
            LOGI("  [phase] attack %u: power %u -> %u (previous phase lasted %.0f ms, attack +%.0f ms) | new phase first damage "
                 "frame %d, last %d, charge %d",
                 opp.attackInst, phPower_, opp.attack, now - phSinceMs_, now - atkMs_, np != nullptr ? np->first : -9,
                 np != nullptr ? np->last : -9, np != nullptr && np->charge ? 1 : 0);
        }
        phObj_ = opp.obj;
        phInst_ = opp.attackInst;
        phPower_ = opp.attack;
        phSinceMs_ = now;
    }
    // The opponent's phase at the moment I was hit (measurement: which phase the hit came from, at which ms of the phase).
    if (phaseLog_ && me.hitBy && (!lastHitBySeen_ || *lastHitBySeen_ != *me.hitBy)) {
        if (lastHitBySeen_ && *me.hitBy != 0) {
            LOGI("  [phase] I was hit (attack %u): opponent attack %u power %u, phase +%.0f ms, attack +%.0f ms", *me.hitBy,
                 opp.attackInst, opp.attack, now - phSinceMs_, now - atkMs_);
        }
        lastHitBySeen_ = me.hitBy;
    }
    // Position / direction / forward speed at the attack start (the effective range is measured relative to the attack's start point).
    if (opp.attackInst != 0 && opp.attackInst != atkInst_) {
        atkInst_ = opp.attackInst;
        atkX_ = opp.x;
        atkY_ = opp.y;
        const int toMe = sgn(me.x - opp.x) != 0 ? sgn(me.x - opp.x) : 1;
        atkFace_ = opp.facingKnown ? opp.facing : toMe;
        atkFwdV_ = (opp.velKnown ? opp.vx : 0.0) * atkFace_;
        atkVy_ = opp.velKnown ? opp.vy : 0.0;
        atkMs_ = now;
    }
    // If the opponent is a CPU, capture the hit time it planned for this attack: D5O is filled at the decision tick where the attack was pressed,
    // cleared 48 ms later -> valid only within ~40 ms after the attack is seen.
    if (opp.attackInst != seenInst_) {
        if (!seenDone_ && seenInst_ != 0) ++planStats_[1];
        seenInst_ = opp.attackInst;
        seenRoot_ = opp.attack;
        seenInstMs_ = now;
        seenDone_ = opp.attackInst == 0 || !opp.cpu || !usePlan_;
    }
    if (!seenDone_) {
        if (now - seenInstMs_ > 40.0) {
            seenDone_ = true;
            ++planStats_[1];
        } else if (opp.planHit != 0x7FFFFFFF && opp.gameNow != 0) {
            const bool same = opp.planPower == seenRoot_ || opp.planSub == seenRoot_ || opp.planPower == opp.attack ||
                               opp.planSub == opp.attack;
            if (same) {
                seenDone_ = true;
                cpuInst_ = seenInst_;
                cpuHitGame_ = static_cast<std::uint32_t>(opp.planHit);
                cpuPower_ = opp.planPower;
                cpuSub_ = opp.planSub;
                ++planStats_[0];
                if (cpuLogged_ < 12) {
                    ++cpuLogged_;
                    LOGI("  [bot] CPU plan captured: power %u (sub %u) will hit at +%.0f ms, attack power %u | "
                         "captured %d, no plan %d, mismatched %d",
                         cpuPower_, cpuSub_, clockDiff(cpuHitGame_, opp.gameNow), seenRoot_, planStats_[0],
                         planStats_[1], planStats_[2]);
                }
            } else if (now - seenInstMs_ > 30.0) {
                seenDone_ = true;
                ++planStats_[2];
                if (cpuLogged_ < 12) {
                    ++cpuLogged_;
                    LOGI("  [bot] CPU plan did not match the attack: plan power %u/%u, attack %u", opp.planPower, opp.planSub,
                         seenRoot_);
                }
            }
        }
    }
    brain_.visTrack(now, me, opp, &world_);
    if (on_) {
        brain_.step(now, me, opp, world_, items_, moves_, sd, th, pad_);
    } else {
        // v8.55 auto attack: the user's physical direction keys (in assist the bot does not press direction keys). If the user is holding the
        // attack key themselves (while the bot has not pressed it), this round does not interfere.
        brain_.assistRelease(now, pad_);
        // v8.58: all of the user's slots (WASD / arrows / mouse); a key we pressed with SendInput does not count.
        auto held = [&](Act a) {
            for (const std::uint16_t vk : assistVks_[static_cast<int>(a)]) {
                if (!pad_.sentDown(vk) && (::GetAsyncKeyState(vk) & 0x8000) != 0) return true;
            }
            return false;
        };
        const bool userAtk = held(Act::Light) || held(Act::Heavy);
        if (!userAtk) {
            const int hx = (held(Act::Right) ? 1 : 0) - (held(Act::Left) ? 1 : 0);
            const int hy = (held(Act::Up) ? 1 : 0) - (held(Act::Down) ? 1 : 0);
            std::string an;
            if (brain_.assistStep(now, me, opp, world_, moves_, sd, pad_, hx, hy, an)) {
                LOGI("  [assist] %s", an.c_str());
            }
        }
    }
    // v8.49b legit: taunt after a kill
    {
        const bool oppDead = opp.state == 3 || opp.state == 4;
        if (on_ && oppDead && !legitTauntLastOppDead_ && legitTauntKillVk_ && !dry_) {
            if (tauntRnd(0, 999) < static_cast<int>(legitTauntKillRate_ * 1000)) {
                const double delay = 200.0 + tauntRnd(100, 800);
                legitTauntSchedule(now + delay, legitTauntKillVk_);
                LOGI("[bot] legit: kill taunt scheduled (+%.0f ms)", delay);
            }
        }
        legitTauntLastOppDead_ = oppDead;
    }
    // v8.49b legit: taunt tick (runs both while playing and while waiting)
    legitTauntTick(now);
    pad_.tick(now, !dry_);
    if (rec_.on()) recordRow(now, me, opp, static_cast<int>(ent->opponents().size()));
    publishVis(now, me, opp, sd, th, true, "");
}

void Controller::recordRow(double now, const Body& me, const Body& opp, int nOpp) {
    RecRow r;
    r.t = now;
    r.level = world_.level;
    if (world_.ok) {
        r.stageL = world_.stageL;
        r.stageR = world_.stageR;
        r.mainY = world_.mainY;
        r.panic = world_.aiOk ? world_.panicLine : 0.0;
        r.dL = world_.dangerL();
        r.dR = world_.dangerR();
        r.dT = world_.dangerT();
        r.dB = world_.dangerB();
    }
    r.nOpp = nOpp;
    r.state = brain_.stateName();
    r.open = brain_.visOpenName().c_str();
    auto side = [](const Body& b, RecSide& s) {
        s.x = b.x;
        s.y = b.y;
        s.vx = b.velKnown ? b.vx : 0.0;
        s.vy = b.velKnown ? b.vy : 0.0;
        s.grounded = b.grounded ? 1 : 0;
        s.state = b.state;
        s.hitstun = b.hitstun ? 1 : 0;
        s.dodging = b.dodgeKnown && b.dodging ? 1 : 0;
        s.dodgeCd = b.dodgeKnown && b.dodgeCd ? 1 : 0;
        s.jumps = b.airJumpsUsed;
        s.rec = b.recoveryUsed;
        s.cpu = b.cpu ? 1 : 0;
        s.attack = b.attack;
        s.damage = b.damage;
        s.weapon = b.weapon.c_str();
        s.facing = b.facingKnown ? b.facing : 0;
        s.hero = b.heroId;
    };
    side(me, r.me);
    side(opp, r.opp);
    {
        // v8.60: the user's physical direction keys (except the ones we pressed with SendInput).
        auto held = [&](Act a) {
            for (const std::uint16_t vk : assistVks_[static_cast<int>(a)]) {
                if (!pad_.sentDown(vk) && (::GetAsyncKeyState(vk) & 0x8000) != 0) return true;
            }
            return false;
        };
        r.hx = (held(Act::Right) ? 1 : 0) - (held(Act::Left) ? 1 : 0);
        r.hy = (held(Act::Up) ? 1 : 0) - (held(Act::Down) ? 1 : 0);
    }
    if (world_.ok && rec_.needSegs(world_.level)) {
        std::vector<std::array<double, 6>> sg;
        sg.reserve(world_.segs.size());
        for (const Segment& g : world_.segs) {
            sg.push_back({g.x1, g.y1, g.x2, g.y2, static_cast<double>(g.type), g.ny});
        }
        rec_.segs(world_.level, sg);
    }
    rec_.row(r);
}

// ---- v8.26 visual layer ----
bool Controller::visWanted() const {
    return (view_ != nullptr && view_->visible()) || (esp_ != nullptr && esp_->visible());
}

// v8.31: the game's live camera view. Source: 2026-12-06 training (Small Brawlhaven), the game+0x660 object
// (+0x90/+0xA0 = 1920/1080 screen), +0x40 Rectangle (105, 1058.5, 2511.1, 1412.5): the screen positions of the two characters
// are within 0..4 px of this rectangle. +0x68 is a second rectangle of the same type (~10 units different during movement).
bool Controller::readGameCam(std::uintptr_t game, vis::Frame& f) const {
    if (!offGameCam_ || !offCamView_ || game == 0) return false;
    const auto cam = ptr((game & ~std::uintptr_t{7}) + *offGameCam_);
    if (!cam) return false;
    const auto rect = ptr(*cam + *offCamView_);
    if (!rect) return false;
    const auto x = proc_.read<double>(*rect + 0x20), y = proc_.read<double>(*rect + 0x28),
               w = proc_.read<double>(*rect + 0x30), h = proc_.read<double>(*rect + 0x38);
    if (!x || !y || !w || !h || !std::isfinite(*x) || !std::isfinite(*y) || !std::isfinite(*w) || !std::isfinite(*h))
        return false;
    // Verification: positive, a reasonable size and an aspect ratio near 16:9 (measured 2511.1 / 1412.5 = 1.778).
    if (*w < 100.0 || *h < 50.0 || *w > 1.0e5 || std::fabs(*x) > 1.0e6 || std::fabs(*y) > 1.0e6) return false;
    const double ar = *w / *h;
    if (ar < 1.3 || ar > 2.6) return false;
    f.gcamOk = true;
    f.gcx = *x;
    f.gcy = *y;
    f.gcw = *w;
    f.gch = *h;
    return true;
}

void Controller::visFighterExtra(const Body& b, vis::Fighter& o) const {
    o.state = b.state;
    o.cpu = b.cpu;
    o.airJumpsUsed = b.airJumpsUsed;
    o.recoveryUsed = b.recoveryUsed;
    o.stunLeftMs = 0.0;
    if (b.hitstun && b.stunEnd != 0 && b.gameNow != 0) {
        const double left = static_cast<double>(static_cast<std::int64_t>(b.stunEnd) - static_cast<std::int64_t>(b.gameNow));
        if (left > 0.0 && left < 5000.0) o.stunLeftMs = left;
    }
    o.dodgeLeftMs = 0.0;
    if (b.dodgeKnown && b.dodging && b.dodgeLen != 0 && b.dodgeEl >= 0.0) {
        o.dodgeLeftMs = std::max(0.0, static_cast<double>(b.dodgeLen) - b.dodgeEl);
    }
}

void Controller::legitTauntSchedule(double atMs, std::uint16_t vk) {
    if (vk == 0) return;
    legitTauntPendMs_ = atMs;
    legitTauntPendVk_ = vk;
    legitTauntHeldUntil_ = -1.0;
}

void Controller::legitTauntTick(double now) {
    // If the key release is pending
    if (legitTauntHeldUntil_ > 0.0 && now >= legitTauntHeldUntil_) {
        input::sendKey(legitTauntPendVk_, false);
        legitTauntHeldUntil_ = -1.0;
        legitTauntPendVk_ = 0;
        return;
    }
    // Scheduled taunt fire
    if (legitTauntPendMs_ > 0.0 && now >= legitTauntPendMs_) {
        input::sendKey(legitTauntPendVk_, true);
        const double holdMs = 50.0 + static_cast<double>(tauntRnd(0, 80));
        legitTauntHeldUntil_ = now + holdMs;
        legitTauntPendMs_ = -1.0;
        ++legitTaunts_;
        LOGI("[bot] legit taunt: vk=0x%02X pressed (total %d)", legitTauntPendVk_, legitTaunts_);
    }
}

void Controller::publishIdle(double now, const std::string& why) {
    if (!visWanted() || now - visMs_ < 200.0) return;
    visMs_ = now;
    vis::Frame f;
    f.idle = why;
    f.now = now;
    if (esp_ != nullptr && esp_->visible()) esp_->publish(f);
    if (view_ != nullptr && view_->visible()) view_->publish(std::move(f));
}

void Controller::watchVis(double now, EntityAttackDetector* ent, const MatchTracker& match, const std::string& note) {
    if (!visWanted() || now - visWatchMs_ < 8.0) return;
    visWatchMs_ = now;
    if (ent == nullptr || ent->localEntity() == 0 || ent->opponents().empty()) {
        publishIdle(now, note.empty() ? "no match" : note);
        return;
    }
    Body me, opp;
    if (!readBody(ent, ent->localEntity(), me)) {
        publishIdle(now, "my own character could not be read");
        return;
    }
    if (!worldReader_.read(me.game, world_, worldWhy_)) {
        publishIdle(now, "map: " + worldWhy_);
        return;
    }
    double best = 1.0e18;
    visFoes_.clear();
    for (const auto o : ent->opponents()) {
        Body b;
        if (!readBody(ent, o, b)) continue;
        if (esp_ != nullptr) {
            Body vb = b;
            if (const auto mf = match.read(vb.obj); mf.ok) vb.damage = mf.damage;
            visFoes_.push_back(vb);
        }
        const double d = std::hypot(b.x - me.x, b.y - me.y);
        if (d < best) {
            best = d;
            opp = b;
        }
    }
    if (esp_ != nullptr && esp_->visible()) readItems(now, me.game);
    if (!opp.ok) {
        publishIdle(now, "opponent could not be read");
        return;
    }
    if (const auto f = match.read(me.obj); f.ok) me.damage = f.damage;
    if (const auto f = match.read(opp.obj); f.ok) opp.damage = f.damage;
    brain_.visTrack(now, me, opp, &world_);
    const auto sdv = ent->selfDodge();
    const SelfDodge sd{sdv.ok, sdv.active, sdv.cooldown, sdv.ownAttack};
    const auto& tv = ent->threatView();
    Threat th;
    th.pending = tv.pending;
    th.inGate = tv.inGate;
    th.awaiting = tv.awaiting;
    th.power = tv.power;
    th.sinceMs = tv.sinceMs;
    th.distance = tv.distance;
    th.vetoed = tv.vetoed;
    th.held = tv.held;
    publishVis(now, me, opp, sd, th, false, note);
}

void Controller::publishVis(double now, const Body& me, const Body& opp, const SelfDodge& sd, const Threat& th,
                            bool botOn, const std::string& note) {
    if (!visWanted() || now - visMs_ < 16.0) return;
    visMs_ = now;
    vis::Frame f;
    f.live = true;
    f.botOn = botOn;
    f.now = now;
    f.worldOk = world_.ok;
    if (world_.ok) {
        f.segs.reserve(world_.segs.size());
        for (const Segment& s : world_.segs) {
            if (!s.walkable() && (s.type & 1u) == 0) continue;  // only floor / wall (triggers are not drawn)
            f.segs.push_back({s.x1, s.y1, s.x2, s.y2, s.soft()});
        }
        f.camL = world_.camL;
        f.camT = world_.camT;
        f.camR = world_.camR;
        f.camB = world_.camB;
        f.dL = world_.dangerL();
        f.dR = world_.dangerR();
        f.dT = world_.dangerT();
        f.dB = world_.dangerB();
    }
    f.thPending = th.pending;
    f.thGate = th.inGate;
    f.thVeto = th.vetoed;
    f.thHeld = th.held;
    f.thAwait = th.awaiting;
    f.thPower = th.pending ? th.power : opp.attack;
    f.sdOk = sd.ok;
    f.sdActive = sd.active;
    f.sdCd = sd.cooldown;
    f.sdOwnAtk = sd.ownAttack;
    if (opp.attackInst != 0) {
        std::vector<vis::Cap> caps;
        if (botOn) {
            const std::uint32_t pw = th.pending && th.power != 0 ? th.power : opp.attack;
            const double since = th.pending ? th.sinceMs : atkMs_;
            brain_.setVisCap(&caps);
            const Brain::ThreatSim ts = brain_.threatSim(now, me, opp, pw, since, pad_.dirX(), pad_.dirY() < 0,
                                                         dodgeSimMargin_, dodgeSimProjExtra_);
            brain_.setVisCap(nullptr);
            if (ts.known && ts.any) {
                f.simKnown = true;
                f.tFirst = ts.tFirst;
                f.tLast = ts.tLast;
                f.tEnd = ts.tEnd;
                f.gap = ts.gap;
                f.raw = ts.raw;
            }
        }
        if (caps.empty()) brain_.visOppHits(now, opp, caps);
        f.caps.insert(f.caps.end(), caps.begin(), caps.end());
    }
    brain_.visFill(now, me, opp, moves_, botOn, f);
    if (!botOn) f.why = note;
    if (esp_ != nullptr && esp_->visible()) {
        readGameCam(me.game, f);
        visFighterExtra(me, f.me);
        visFighterExtra(opp, f.opp);
        f.foes.clear();
        for (const Body& b : visFoes_) {
            vis::Fighter g;
            g.ok = b.ok;
            g.x = b.x;
            g.y = b.y;
            g.facing = b.facing != 0 ? b.facing : 1;
            g.grounded = b.grounded;
            g.hitstun = b.hitstun;
            g.dodging = b.dodgeKnown && b.dodging;
            g.dodgeCd = b.dodgeKnown && b.dodgeCd;
            g.damage = b.damage;
            g.attack = b.attack;
            g.weapon = b.weapon;
            visFighterExtra(b, g);
            f.foes.push_back(g);
        }
        f.items.clear();
        for (const Item& it : items_) f.items.push_back({it.x, it.y, it.crate, it.name});
        esp_->publish(f);
    }
    if (view_ != nullptr && view_->visible()) view_->publish(std::move(f));
}

}  // namespace bot
