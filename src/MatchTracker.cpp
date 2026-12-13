#include "MatchTracker.hpp"

#include <share.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <thread>

#include "EntityScan.hpp"
#include "Log.hpp"

namespace {

const std::vector<std::string> kRequired = {"memory.off_damage", "memory.off_lives"};

std::string nowStamp() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char b[32];
    std::strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tm);
    return b;
}

}  // namespace

MatchTracker::MatchTracker(const Process& proc, const Config& cfg) : proc_(proc) {
    missing_ = cfg.missing(kRequired);
    if (const auto v = cfg.u64("memory.off_damage")) offDamage_ = *v;
    if (const auto v = cfg.u64("memory.off_lives")) offLives_ = *v;
    offBotBrain_ = cfg.u64("memory.off_bot_brain");
    offBotLevel_ = cfg.u64("memory.off_bot_level");
    offFlags_ = cfg.u64("memory.off_entity_flags");
    bitBot_ = cfg.u64("match.flag_bot");
    bitRemote_ = cfg.u64("match.flag_remote");
    bitLocal_ = cfg.u64("match.flag_local");
    resultsFile_ = cfg.str("match.results_file").value_or("match_results.csv");
    configured_ = missing_.empty();
}

MatchTracker::Fighter MatchTracker::read(std::uintptr_t obj) const {
    Fighter f;
    f.obj = obj;
    if (!configured_ || obj == 0) {
        f.bad = "not configured";
        return f;
    }
    const auto dmg = proc_.read<double>(obj + offDamage_);
    const auto lives = proc_.read<std::int32_t>(obj + offLives_);
    if (!dmg || !lives) {
        f.bad = "unreadable";
        return f;
    }
    f.damage = *dmg;
    f.lives = *lives;
    if (offBotBrain_ && offBotLevel_) {
        if (const auto p = proc_.read<std::uint64_t>(obj + *offBotBrain_)) {
            const auto brain = static_cast<std::uintptr_t>(*p & ~std::uint64_t{7});
            f.botKnown = true;
            f.isBot = brain != 0;
            if (f.isBot) f.botLevel = proc_.read<std::uint32_t>(brain + *offBotLevel_).value_or(0);
        }
    }
    if (offFlags_ && bitBot_ && bitRemote_ && bitLocal_) {
        if (const auto v = proc_.read<std::uint32_t>(obj + *offFlags_)) {
            f.flagsKnown = true;
            f.flags = *v;
            f.flagBot = (f.flags & *bitBot_) != 0;
            f.flagRemote = (f.flags & *bitRemote_) != 0;
            f.flagLocal = (f.flags & *bitLocal_) != 0;
        }
    }
    // Plausible range: damage 0..700 (the game caps at 700), lives -1..99.
    if (!std::isfinite(f.damage) || f.damage < 0.0 || f.damage > 701.0) {
        f.bad = "damage out of range";
        return f;
    }
    // In non-stock mode (training / timed) the counter goes negative on every KO (live: -23 / -12 seen).
    if (f.lives < -9999 || f.lives > 99) {
        f.bad = "lives out of range";
        return f;
    }
    if (f.isBot && (f.botLevel == 0 || f.botLevel > 99)) {
        f.bad = "bot difficulty out of range";
        return f;
    }
    f.ok = true;
    return f;
}

std::string MatchTracker::levelName(const Fighter& f) {
    if (!f.botKnown) return "unknown";
    if (!f.isBot) {
        if (!f.flagsKnown) return "human";
        // No brain but the BOT bit is set: this case has not been seen yet, give it a separate label so it gets noticed.
        if (f.flagBot) return "bot (brain unreadable)";
        if (f.flagLocal) return "local human";
        if (f.flagRemote) return "online oyuncu";
        return "human";
    }
    switch (f.botLevel) {
        case 1: return "bot Dummy(1)";
        case 3: return "bot Weak(3)";
        case 4: return "bot Easy(4)";
        case 5: return "bot Medium(5)";
        case 6: return "bot Hard(6)";
        case 7: return "bot Extreme(7)";
        case 8: return "bot Chosen(8)";
        default: return "bot(" + std::to_string(f.botLevel) + ")";
    }
}

void MatchTracker::startMatch(double nowMs, std::uintptr_t local, const std::vector<std::uintptr_t>& opps) {
    const Fighter m = read(local);
    if (!m.ok) {
        if (!warnedBad_) {
            warnedBad_ = true;
            LOGW("[match] own fields could not be verified (%s): damage=%.3f lives=%d -> the offsets may not belong to this build",
                 m.bad.c_str(), m.damage, m.lives);
        }
        return;
    }
    std::vector<Side> sides;
    std::string list;
    for (const auto o : opps) {
        const Fighter f = read(o);
        if (!f.ok) {
            if (!warnedBad_) {
                warnedBad_ = true;
                LOGW("[match] opponent fields could not be verified (%s): damage=%.3f lives=%d", f.bad.c_str(), f.damage, f.lives);
            }
            return;
        }
        Side s;
        s.obj = o;
        s.who = levelName(f);
        s.startLives = s.lives = f.lives;
        s.damage = s.peakDamage = f.damage;
        sides.push_back(s);
        char b[96];
        std::snprintf(b, sizeof(b), "%s%s lives=%d damage=%.0f", list.empty() ? "" : "; ", s.who.c_str(), f.lives,
                      f.damage);
        list += b;
    }
    // Stock match: everyone's lives > 0. If one is > 0 and one is <= 0, the stock match is already over
    // (result screen): do not start. If all are <= 0, non-stock mode: by KO counts.
    bool anyPos = m.lives > 0, anyNonPos = m.lives <= 0;
    for (const auto& sd : sides) {
        anyPos = anyPos || sd.lives > 0;
        anyNonPos = anyNonPos || sd.lives <= 0;
    }
    if (anyPos && anyNonPos) return;
    stock_ = anyPos;
    me_ = Side{};
    me_.obj = local;
    me_.who = "me";
    me_.startLives = me_.lives = m.lives;
    me_.damage = me_.peakDamage = m.damage;
    opps_ = std::move(sides);
    inMatch_ = true;
    resultHold_ = false;
    startMs_ = nowMs;
    startStamp_ = nowStamp();
    LOGI("[match] STARTED (%s): you lives=%d damage=%.0f | opponent: %s",
         stock_ ? "stock" : "non-stock: result by KO difference", m.lives, m.damage, list.c_str());
}

void MatchTracker::appendCsv(double nowMs, const char* result) {
    std::FILE* f = ::_fsopen(resultsFile_.c_str(), "a+", _SH_DENYNO);
    if (f == nullptr) {
        LOGW("[match] could not write %s", resultsFile_.c_str());
        return;
    }
    std::fseek(f, 0, SEEK_END);
    if (std::ftell(f) == 0) {
        std::fprintf(f, "start;duration_s;result;opponent;start_stocks;my_stocks;opp_stocks;stocks_lost;stocks_taken\n");
    }
    std::string who;
    int oppLives = 0, oppKos = 0;
    for (const auto& s : opps_) {
        if (!who.empty()) who += "+";
        who += s.who;
        oppLives += s.lives;
        oppKos += s.kos;
    }
    std::fprintf(f, "%s;%.0f;%s;%s;%d;%d;%d;%d;%d\n", startStamp_.c_str(), (nowMs - startMs_) / 1000.0, result,
                 who.c_str(), me_.startLives, me_.lives, oppLives, me_.kos, oppKos);
    std::fclose(f);
}

void MatchTracker::endMatch(double nowMs, const char* result, const char* why) {
    if (!inMatch_) return;
    inMatch_ = false;
    resultHold_ = stock_ && (std::string(result) == "WON" || std::string(result) == "LOST");
    if (!stock_) {
        // When a stock match ends, on the result screen both sides show lives=0 and it disappears after a few seconds
        // (live 2026-12-03: a 3 s "BERABERE" (draw) was recorded). A short non-stock recording with no KOs carries no information.
        int oppKos = 0;
        for (const auto& sd : opps_) oppKos += sd.kos;
        const double sec = (nowMs - startMs_) / 1000.0;
        if (me_.kos == 0 && oppKos == 0 && sec < 20.0) {
            LOGI("[match] %.0f s non-stock recording with no KOs (%s) not saved: may be a result screen", sec, why);
            return;
        }
    }
    std::string who;
    int oppLives = 0;
    for (const auto& s : opps_) {
        if (!who.empty()) who += "+";
        who += s.who;
        oppLives += s.lives;
    }
    LOGI("[match] ENDED: %s (%s) | %.0f s | you lives=%d, opponent lives=%d | opponent: %s", result, why,
         (nowMs - startMs_) / 1000.0, me_.lives, oppLives, who.c_str());
    appendCsv(nowMs, result);
    auto& st = session_[who];
    if (std::string(result) == "WON") ++st.first;
    if (std::string(result) == "LOST") ++st.second;
    if (!stock_) {
        int oppKos = 0;
        for (const auto& sd : opps_) oppKos += sd.kos;
        LOGI("[match] non-stock mode: you fell %d times, you knocked the opponent down %d times", me_.kos, oppKos);
    }
    LOGI("[match] this session, against %s: %d wins / %d losses (%s)", who.c_str(), st.first, st.second,
         resultsFile_.c_str());
}

void MatchTracker::update(double nowMs, std::uintptr_t local, const std::vector<std::uintptr_t>& opps) {
    if (!configured_) return;
    if (nowMs - lastMs_ < 20.0) return;
    lastMs_ = nowMs;

    if (local == 0 || opps.empty()) {
        // The scanner may lose them briefly; if they are not seen for 3 s, count the match as over.
        if (inMatch_) {
            if (missingSince_ < 0.0) missingSince_ = nowMs;
            if (nowMs - missingSince_ > 3000.0) {
                if (stock_) {
                    endMatch(nowMs, "UNKNOWN", "characters disappeared (quit?)");
                } else {
                    int oppKos = 0;
                    for (const auto& sd : opps_) oppKos += sd.kos;
                    const char* r = oppKos > me_.kos ? "WON" : oppKos < me_.kos ? "LOST" : "DRAW";
                    endMatch(nowMs, r, "non-stock mode, by KO difference");
                }
            }
        }
        return;
    }
    missingSince_ = -1.0;
    bool same = inMatch_ && local == me_.obj && opps.size() == opps_.size();
    if (same) {
        for (std::size_t i = 0; i < opps.size(); ++i) same = same && opps[i] == opps_[i].obj;
    }
    if (!same && inMatch_ && opps.size() == opps_.size()) {
        // The same match may have been found again: if the lives are the same, rebind the objects.
        const Fighter m = read(local);
        bool rebind = m.ok && m.lives == me_.lives;
        std::vector<Fighter> fs;
        for (std::size_t i = 0; rebind && i < opps.size(); ++i) {
            fs.push_back(read(opps[i]));
            rebind = fs.back().ok && fs.back().lives == opps_[i].lives;
        }
        if (rebind) {
            me_.obj = local;
            for (std::size_t i = 0; i < opps.size(); ++i) opps_[i].obj = opps[i];
            LOGI("[match] characters found again, the same match continues");
            same = true;
        }
    }
    if (!same) {
        if (inMatch_) endMatch(nowMs, "UNKNOWN", "characters changed");
        startMatch(nowMs, local, opps);
        return;
    }

    auto step = [&](Side& s) -> bool {
        const Fighter f = read(s.obj);
        if (!f.ok) return false;
        if (f.lives < s.lives) {
            s.kos += s.lives - f.lives;
            LOGI("[match] KO: %s lives %d -> %d (peak damage when it fell %.0f)", s.who.c_str(), s.lives, f.lives,
                 s.peakDamage);
            s.peakDamage = f.damage;
        }
        s.lives = f.lives;
        s.damage = f.damage;
        if (f.damage > s.peakDamage) s.peakDamage = f.damage;
        return true;
    };
    if (!step(me_)) return;
    bool allOppsOut = true;
    for (auto& s : opps_) {
        if (!step(s)) return;
        if (s.lives > 0) allOppsOut = false;
    }
    if (!stock_) return;
    if (me_.lives <= 0) {
        endMatch(nowMs, "LOST", "you ran out of lives");
    } else if (allOppsOut) {
        endMatch(nowMs, "WON", "the opponent ran out of lives");
    }
}

void MatchTracker::finish(double nowMs) { endMatch(nowMs, "UNKNOWN", "program closed"); }

int runMatchStateProbe(const Process& proc, const Config& cfg, const std::wstring& airModule, double seconds) {
    MatchTracker mt(proc, cfg);
    if (!mt.configured()) {
        std::string m;
        for (const auto& k : mt.missing()) m += k + " ";
        LOGE("missing config: %s", m.c_str());
        return 1;
    }
    std::uintptr_t local = 0;
    std::vector<std::uintptr_t> opps;
    std::string why;
    if (!entscan::findMatchEntities(proc, airModule, local, opps, why)) {
        LOGE("%s", why.c_str());
        return 1;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        std::string line;
        auto add = [&](const char* tag, std::uintptr_t o) {
            const auto f = mt.read(o);
            char b[240];
            char fl[24] = "";
            if (f.flagsKnown) std::snprintf(fl, sizeof(fl), " flags=0x%X", f.flags);
            std::snprintf(b, sizeof(b), "%s[0x%llX] damage=%.2f lives=%d %s%s%s%s | ", tag, static_cast<unsigned long long>(o),
                          f.damage, f.lives, MatchTracker::levelName(f).c_str(), fl, f.ok ? "" : " INVALID:",
                          f.ok ? "" : f.bad.c_str());
            line += b;
        };
        add("me", local);
        for (const auto o : opps) add("opp", o);
        LOGI("%s", line.c_str());
        const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (el >= seconds) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return 0;
}
