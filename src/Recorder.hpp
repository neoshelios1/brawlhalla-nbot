#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// v8.33 frame recorder: while the bot plays, writes one CSV row every ~16 ms (me + opponent + stage + bot decision).
// Purpose: (1) a match report card and comparison across versions (tools/report_card.py), (2) measuring the opponent's offstage / return paths
// (edge-defense thresholds from data instead of assumptions). The logs write the status line at most once per second,
// which is not enough for these two jobs.
// A new file each time the bot starts playing (kayit/kayit-YYYYMMDD-HHMMSS.csv). Writes are buffered: 64 KB or 1 s.
namespace bot {

struct RecSide {
    double x = 0, y = 0, vx = 0, vy = 0;
    int grounded = 0, state = 0, hitstun = 0, dodging = 0, dodgeCd = 0, jumps = -1, rec = -1, cpu = 0;
    std::uint32_t attack = 0;
    double damage = -1;
    const char* weapon = "";
    int facing = 0;            // v8.60: -1 / +1, 0 = unknown
    std::uint32_t hero = 0;    // v8.60: heroId
};

struct RecRow {
    double t = 0;  // bot clock (ms)
    std::uint64_t level = 0;
    double stageL = 0, stageR = 0, mainY = 0, panic = 0;
    double dL = 0, dR = 0, dT = 0, dB = 0;  // KO lines
    RecSide me, opp;
    int nOpp = 0;
    const char* state = "";  // bot state (stateName)
    const char* open = "";   // last opening
    int hx = 0, hy = 0;      // v8.60: the user's physical direction keys (for the assist test bench)
};

class Recorder {
public:
    ~Recorder() { close(); }
    void configure(bool on, std::string dir, double intervalMs) {
        on_ = on;
        dir_ = std::move(dir);
        intervalMs_ = intervalMs;
    }
    bool on() const { return on_; }
    // New session file (closes the previous one). If it fails, recording is off for this session.
    void begin(double now);
    void row(const RecRow& r);
    // v8.60: map segments (#seg rows, once when the level changes). {x1, y1, x2, y2, type, ny}
    bool needSegs(std::uint64_t level) const { return f_ != nullptr && level != 0 && level != segLevel_; }
    void segs(std::uint64_t level, const std::vector<std::array<double, 6>>& s);
    void close();
    const std::string& path() const { return path_; }

private:
    void flush();
    bool on_ = false;
    std::string dir_ = "recordings";
    double intervalMs_ = 16.0;
    std::FILE* f_ = nullptr;
    std::string path_;
    std::string buf_;
    double lastRowMs_ = -1.0e12, lastFlushMs_ = 0.0;
    long long rows_ = 0;
    std::uint64_t segLevel_ = 0;
};

}  // namespace bot
