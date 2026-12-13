#include "Recorder.hpp"

#include <windows.h>

#include <cstring>

#include "Log.hpp"

namespace bot {

namespace {

void csvSafe(std::string& out, const char* s) {
    for (const char* p = s; p != nullptr && *p != '\0'; ++p) {
        const char c = *p;
        out.push_back(c == ',' || c == '\n' || c == '\r' || c == '"' ? ' ' : c);
    }
}

void side(std::string& b, const RecSide& s) {
    char t[256];
    std::snprintf(t, sizeof(t), ",%.1f,%.1f,%.0f,%.0f,%d,%d,%d,%d,%d,%d,%d,%d,%u,%.0f,", s.x, s.y, s.vx, s.vy,
                  s.grounded, s.state, s.hitstun, s.dodging, s.dodgeCd, s.jumps, s.rec, s.cpu, s.attack, s.damage);
    b += t;
    csvSafe(b, s.weapon);
}

}  // namespace

void Recorder::begin(double now) {
    close();
    if (!on_) return;
    ::CreateDirectoryA(dir_.c_str(), nullptr);
    SYSTEMTIME st;
    ::GetLocalTime(&st);
    char name[64];
    std::snprintf(name, sizeof(name), "rec-%04u%02u%02u-%02u%02u%02u.csv", st.wYear, st.wMonth, st.wDay, st.wHour,
                  st.wMinute, st.wSecond);
    path_ = dir_ + "\\" + name;
    f_ = std::fopen(path_.c_str(), "wb");
    if (f_ == nullptr) {
        LOGW("[rec] could not open: %s (this session is not being recorded)", path_.c_str());
        return;
    }
    buf_ =
        "t,level,stageL,stageR,mainY,panic,dL,dR,dT,dB,n_opp,bot_state,open,"
        "me_x,me_y,me_vx,me_vy,me_gr,me_st,me_hs,me_dodge,me_dcd,me_jumps,me_rec,me_cpu,me_atk,me_dmg,me_wep,"
        "op_x,op_y,op_vx,op_vy,op_gr,op_st,op_hs,op_dodge,op_dcd,op_jumps,op_rec,op_cpu,op_atk,op_dmg,op_wep,"
        "me_face,me_hero,op_face,op_hero,hx,hy\n";
    segLevel_ = 0;
    lastRowMs_ = -1.0e12;
    lastFlushMs_ = now;
    rows_ = 0;
    LOGI("[rec] started: %s (every %.0f ms)", path_.c_str(), intervalMs_);
}

void Recorder::row(const RecRow& r) {
    if (f_ == nullptr || r.t - lastRowMs_ < intervalMs_ - 0.5) return;
    lastRowMs_ = r.t;
    char t[320];
    std::snprintf(t, sizeof(t), "%.1f,%llx,%.1f,%.1f,%.1f,%.1f,%.0f,%.0f,%.0f,%.0f,%d,", r.t,
                  static_cast<unsigned long long>(r.level), r.stageL, r.stageR, r.mainY, r.panic, r.dL, r.dR, r.dT,
                  r.dB, r.nOpp);
    buf_ += t;
    csvSafe(buf_, r.state);
    buf_.push_back(',');
    csvSafe(buf_, r.open);
    side(buf_, r.me);
    side(buf_, r.opp);
    std::snprintf(t, sizeof(t), ",%d,%u,%d,%u,%d,%d\n", r.me.facing, r.me.hero, r.opp.facing, r.opp.hero, r.hx, r.hy);
    buf_ += t;
    ++rows_;
    if (buf_.size() > 64 * 1024 || r.t - lastFlushMs_ > 1000.0) {
        flush();
        lastFlushMs_ = r.t;
    }
}

void Recorder::segs(std::uint64_t level, const std::vector<std::array<double, 6>>& s) {
    if (f_ == nullptr) return;
    segLevel_ = level;
    char t[200];
    for (const auto& g : s) {
        std::snprintf(t, sizeof(t), "#seg,%llx,%.1f,%.1f,%.1f,%.1f,%.0f,%.3f\n", static_cast<unsigned long long>(level),
                      g[0], g[1], g[2], g[3], g[4], g[5]);
        buf_ += t;
    }
}

void Recorder::flush() {
    if (f_ == nullptr || buf_.empty()) return;
    std::fwrite(buf_.data(), 1, buf_.size(), f_);
    std::fflush(f_);
    buf_.clear();
}

void Recorder::close() {
    if (f_ == nullptr) return;
    flush();
    std::fclose(f_);
    f_ = nullptr;
    LOGI("[rec] closed: %s (%lld rows)", path_.c_str(), rows_);
}

}  // namespace bot
