#include "Config.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace {

std::string trim(std::string s) {
    auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
    return s;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool isUnsetToken(const std::string& v) {
    const std::string l = lower(v);
    return l.empty() || l == "unset" || l == "?" || l == "todo";
}

std::vector<std::string> splitList(const std::string& v) {
    std::vector<std::string> out;
    std::stringstream ss(v);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

} // namespace

bool Config::load(const std::string& path, std::string& error) { return parse(path, error, true); }

bool Config::merge(const std::string& path, std::string& error) {
    if (!std::ifstream(path)) return true;  // the user file does not exist yet
    return parse(path, error, false);
}

void Config::set(const std::string& key, const std::string& value) { kv_[lower(trim(key))] = trim(value); }

void Config::erase(const std::string& key) { kv_.erase(lower(trim(key))); }

std::optional<std::string> Config::rawValue(std::string_view key) const {
    const auto it = kv_.find(lower(std::string(key)));
    if (it == kv_.end()) return std::nullopt;
    return it->second;
}

bool Config::parse(const std::string& path, std::string& error, bool clear) {
    std::ifstream file(path);
    if (!file) {
        error = "could not open config file: " + path;
        return false;
    }

    if (clear) kv_.clear();
    std::string line;
    int lineNo = 0;
    while (std::getline(file, line)) {
        ++lineNo;
        const auto hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        line = trim(line);
        if (line.empty()) continue;

        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            error = "line " + std::to_string(lineNo) + ": missing =";
            return false;
        }
        std::string key = lower(trim(line.substr(0, eq)));
        std::string value = trim(line.substr(eq + 1));
        if (key.empty()) {
            error = "line " + std::to_string(lineNo) + ": empty key";
            return false;
        }
        kv_[key] = value;
    }
    return true;
}

std::optional<std::string> Config::raw(std::string_view key) const {
    const auto it = kv_.find(lower(std::string(key)));
    if (it == kv_.end()) return std::nullopt;
    if (isUnsetToken(it->second)) return std::nullopt;
    return it->second;
}

bool Config::has(std::string_view key) const { return raw(key).has_value(); }

std::optional<std::string> Config::str(std::string_view key) const { return raw(key); }

std::optional<std::uint64_t> Config::u64(std::string_view key) const {
    const auto v = raw(key);
    if (!v) return std::nullopt;
    try {
        std::size_t pos = 0;
        const unsigned long long parsed = std::stoull(*v, &pos, 0);
        if (pos != v->size()) return std::nullopt;
        return static_cast<std::uint64_t>(parsed);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<std::int64_t> Config::i64(std::string_view key) const {
    const auto v = raw(key);
    if (!v) return std::nullopt;
    try {
        std::size_t pos = 0;
        const long long parsed = std::stoll(*v, &pos, 0);
        if (pos != v->size()) return std::nullopt;
        return static_cast<std::int64_t>(parsed);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<double> Config::f64(std::string_view key) const {
    const auto v = raw(key);
    if (!v) return std::nullopt;
    try {
        std::size_t pos = 0;
        const double parsed = std::stod(*v, &pos);
        if (pos != v->size()) return std::nullopt;
        return parsed;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<bool> Config::boolean(std::string_view key) const {
    const auto v = raw(key);
    if (!v) return std::nullopt;
    const std::string l = lower(*v);
    if (l == "1" || l == "true" || l == "yes" || l == "on") return true;
    if (l == "0" || l == "false" || l == "no" || l == "off") return false;
    return std::nullopt;
}

std::optional<std::vector<std::uint64_t>> Config::u64List(std::string_view key) const {
    const auto v = raw(key);
    if (!v) return std::nullopt;
    std::vector<std::uint64_t> out;
    for (const auto& item : splitList(*v)) {
        try {
            std::size_t pos = 0;
            const unsigned long long parsed = std::stoull(item, &pos, 0);
            if (pos != item.size()) return std::nullopt;
            out.push_back(static_cast<std::uint64_t>(parsed));
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    if (out.empty()) return std::nullopt;
    return out;
}

std::optional<std::vector<std::int64_t>> Config::i64List(std::string_view key) const {
    const auto v = raw(key);
    if (!v) return std::nullopt;
    std::vector<std::int64_t> out;
    for (const auto& item : splitList(*v)) {
        try {
            std::size_t pos = 0;
            const long long parsed = std::stoll(item, &pos, 0);
            if (pos != item.size()) return std::nullopt;
            out.push_back(static_cast<std::int64_t>(parsed));
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    if (out.empty()) return std::nullopt;
    return out;
}

double Config::f64Or(std::string_view key, double fallback) const {
    return f64(key).value_or(fallback);
}

std::int64_t Config::i64Or(std::string_view key, std::int64_t fallback) const {
    return i64(key).value_or(fallback);
}

bool Config::boolOr(std::string_view key, bool fallback) const {
    return boolean(key).value_or(fallback);
}

std::vector<std::string> Config::missing(const std::vector<std::string>& keys) const {
    std::vector<std::string> out;
    for (const auto& k : keys) {
        if (!has(k)) out.push_back(k);
    }
    return out;
}
