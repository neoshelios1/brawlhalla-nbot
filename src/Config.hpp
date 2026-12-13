#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// All build-dependent values live in one place: the config file.
// "Unset" can be told apart from a real 0: a missing key, empty value, or
// literal UNSET / ? / TODO -> std::nullopt. If the file says 0, it is a real zero.
class Config {
public:
    bool load(const std::string& path, std::string& error);
    // v8.54: overlays a second file on top (GUI user settings: nbot.user.cfg). Returns true if the file does not exist.
    bool merge(const std::string& path, std::string& error);
    // v8.54: changes a single key in memory (GUI).
    void set(const std::string& key, const std::string& value);
    void erase(const std::string& key);
    // Raw value (including the unset marker); nullopt if absent.
    std::optional<std::string> rawValue(std::string_view key) const;

    bool has(std::string_view key) const;
    // v8.54: all key / value pairs (for the GUI user file).
    const std::unordered_map<std::string, std::string>& entries() const { return kv_; }

    std::optional<std::string>                str(std::string_view key) const;
    std::optional<std::uint64_t>              u64(std::string_view key) const;  // accepts 0x..
    std::optional<std::int64_t>               i64(std::string_view key) const;
    std::optional<double>                     f64(std::string_view key) const;
    std::optional<bool>                       boolean(std::string_view key) const;
    std::optional<std::vector<std::uint64_t>> u64List(std::string_view key) const;
    std::optional<std::vector<std::int64_t>>  i64List(std::string_view key) const;

    // Defaults are only for game-independent settings. Offset/address/state
    // values never get a default: they stay unset and the feature turns off.
    double       f64Or(std::string_view key, double fallback) const;
    std::int64_t i64Or(std::string_view key, std::int64_t fallback) const;
    bool         boolOr(std::string_view key, bool fallback) const;

    // Which of the given keys are still unset?
    std::vector<std::string> missing(const std::vector<std::string>& keys) const;

private:
    bool parse(const std::string& path, std::string& error, bool clear);
    std::optional<std::string> raw(std::string_view key) const;
    std::unordered_map<std::string, std::string> kv_;
};
