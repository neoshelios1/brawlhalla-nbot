#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "Config.hpp"

// v8.54 GUI settings store.
// Effective value = user file (nbot.user.cfg) > nbot.cfg > default in code (catalog).
// The GUI writes only to the user file; nbot.cfg is never touched. Deleting the file = everything returns to defaults.
enum class SettingKind { Bool, Real, Int, Key };
// Bot: takes effect when bot::Controller is rebuilt (main loop, after ~400 ms of quiet).
// Esp: ESP draw options, applied immediately. Live: GUI <-> main loop atomics (auto-dodge distance / hold time).
// Restart: only after a restart (the GUI's "Restart" rebuilds within the same process).
enum class SettingApply { Bot, Esp, Restart, Live };

struct SettingDef {
    const char* key;
    SettingKind kind;
    const char* def;  // default in code (second argument of cfg.xxxOr)
    SettingApply apply;
    const char* desc;  // from the nbot.cfg comment (raw, ASCII)
};

const std::vector<SettingDef>& settingCatalog();
const SettingDef* findSetting(std::string_view key);
// If not in the catalog, guess from the prefix: bot. -> Bot, esp. -> Esp, others Restart.
SettingApply settingApply(std::string_view key);

namespace applymask {
constexpr unsigned kBot = 1u, kEsp = 2u, kRestart = 4u;
}

class SettingsStore {
public:
    // base: nbot.cfg (user file not merged). userPath: the file the GUI writes.
    SettingsStore(const Config& base, std::string userPath);

    std::string get(std::string_view key) const;       // effective value ("" = none)
    std::string baseValue(std::string_view key) const;  // without the user file
    bool getBool(std::string_view key, bool fallback = false) const;
    double getNum(std::string_view key, double fallback = 0.0) const;
    bool overridden(std::string_view key) const;  // in the user file and different from the base
    std::size_t overrideCount() const;

    // Writes the value and saves the file. If equal to the base, it is removed from the user file.
    void set(std::string_view key, const std::string& value, SettingApply apply);
    void setBool(std::string_view key, bool v, SettingApply apply) { set(key, v ? "true" : "false", apply); }
    void setNum(std::string_view key, double v, SettingApply apply);
    void setVk(std::string_view key, int vk, SettingApply apply);
    void reset(std::string_view key, SettingApply apply);
    void resetAll();

    Config effective() const;  // nbot.cfg + user file

    // Main loop: returns the accumulated mask (applymask) if quietMs has passed since the last change, otherwise 0.
    unsigned takeChanges(double quietMs);
    bool restartPending() const;
    void clearRestart();
    std::uint64_t version() const;  // incremented on every change (for GUI caches)
    const std::string& userPath() const { return path_; }
    std::string lastError() const;

    static std::string formatNum(double v);

private:
    void saveLocked();
    void markLocked(SettingApply apply);

    mutable std::mutex mu_;
    Config base_;
    std::string path_;
    std::map<std::string, std::string> over_;
    unsigned mask_ = 0;
    bool restart_ = false;
    double lastChangeMs_ = 0.0;
    std::uint64_t version_ = 1;
    std::string err_;
};
