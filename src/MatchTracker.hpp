#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "Config.hpp"
#include "Process.hpp"

// Match result tracker. Success metric: win rate of our side vs the game's Chosen bot.
// For each match the start/KO/result are logged and appended to the match.results_file (CSV) file.
//
// Fields (BrawlhallaAir.swf DoABC #11, static read, slot layout layout.py):
//   Entity._-g3l (Number)  damage: += damage inside Entity._-x2c, 0 if <0, 700 if >700
//   Entity._-J3H (int)     remaining lives: -1 inside the KO method Entity._-g5G, eliminated if <=0 in stock mode;
//                          goes negative in non-stock mode (live: -23 / -12 seen)
//   Entity._-P4G (_-S4q)   bot brain (null for a human player); Entity.<init> sets it up with the BOT flag
//   _-S4q._-k4d (uint)     difficulty: Dummy 1, Weak 3, Easy 4, Medium 5, Hard 6, Extreme 7, Chosen 8
//   Entity._-j1b (uint)    player flags; when _-63d._-Is (#3391) sets up a player it sets BOT|remote for a bot,
//                          and for a human the local bit if local, the remote bit otherwise (values in the config)
class MatchTracker {
public:
    MatchTracker(const Process& proc, const Config& cfg);

    bool configured() const { return configured_; }
    const std::vector<std::string>& missing() const { return missing_; }
    // v8.29: a stock match ended with YOU WON / YOU LOST, a new match has not started yet (result screen / tournament bracket).
    bool resultScreen() const { return resultHold_ && !inMatch_; }

    struct Fighter {
        bool ok = false;       // was read and the values are plausible
        std::uintptr_t obj = 0;
        double damage = 0.0;
        std::int32_t lives = 0;
        bool botKnown = false;  // could the bot brain field be read (false if the offset is UNSET)
        bool isBot = false;
        std::uint32_t botLevel = 0;
        bool flagsKnown = false;  // could the flags field be read (false if the offset/bits are UNSET)
        std::uint32_t flags = 0;
        bool flagBot = false;     // BOT bit
        bool flagRemote = false;  // not controlled on this client (online opponent or bot)
        bool flagLocal = false;   // controlled on this client
        std::string bad;        // reason if ok=false
    };
    Fighter read(std::uintptr_t obj) const;
    static std::string levelName(const Fighter& f);

    // Called in the main loop (reads about every ~20 ms internally).
    void update(double nowMs, std::uintptr_t local, const std::vector<std::uintptr_t>& opps);
    void finish(double nowMs);  // save the open match when the program closes

private:
    struct Side {
        std::uintptr_t obj = 0;
        std::string who;
        std::int32_t startLives = 0;
        std::int32_t lives = 0;
        double damage = 0.0;
        double peakDamage = 0.0;  // highest damage since the last KO
        int kos = 0;               // lives lost
    };
    void startMatch(double nowMs, std::uintptr_t local, const std::vector<std::uintptr_t>& opps);
    void endMatch(double nowMs, const char* result, const char* why);
    void appendCsv(double nowMs, const char* result);

    const Process& proc_;
    bool configured_ = false;
    std::vector<std::string> missing_;
    std::uint64_t offDamage_ = 0;
    std::uint64_t offLives_ = 0;
    std::optional<std::uint64_t> offBotBrain_;
    std::optional<std::uint64_t> offBotLevel_;
    std::optional<std::uint64_t> offFlags_;
    std::optional<std::uint64_t> bitBot_;
    std::optional<std::uint64_t> bitRemote_;
    std::optional<std::uint64_t> bitLocal_;
    std::string resultsFile_;

    bool inMatch_ = false;
    bool resultHold_ = false;  // v8.29
    bool stock_ = true;  // is it a stock match (everyone's lives > 0 at the start)
    double missingSince_ = -1.0;  // since when the characters have been missing (short losses do not end the match)
    bool warnedBad_ = false;
    double lastMs_ = -1.0e9;
    double startMs_ = 0.0;
    std::string startStamp_;
    Side me_;
    std::vector<Side> opps_;
    std::map<std::string, std::pair<int, int>> session_;  // opponent -> (wins, losses)
};

// probe matchstate: prints own and opponent damage/lives/bot difficulty for the given number of seconds.
int runMatchStateProbe(const Process& proc, const Config& cfg, const std::wstring& airModule, double seconds);
