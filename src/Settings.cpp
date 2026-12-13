#include "Settings.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>

namespace {

const std::vector<SettingDef> kCatalog = {
#include "SettingsCatalog.inc"
};

std::string lowerKey(std::string_view k) {
    std::string s(k);
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

double nowMs() { return static_cast<double>(::GetTickCount64()); }

}  // namespace

const std::vector<SettingDef>& settingCatalog() { return kCatalog; }

const SettingDef* findSetting(std::string_view key) {
    for (const auto& d : kCatalog) {
        if (key == d.key) return &d;
    }
    return nullptr;
}

SettingApply settingApply(std::string_view key) {
    if (const auto* d = findSetting(key)) return d->apply;
    if (key.rfind("bot.", 0) == 0) return SettingApply::Bot;
    if (key.rfind("esp.", 0) == 0) return SettingApply::Esp;
    return SettingApply::Restart;
}

SettingsStore::SettingsStore(const Config& base, std::string userPath) : base_(base), path_(std::move(userPath)) {
    Config u;
    std::string e;
    if (u.merge(path_, e)) {
        for (const auto& [k, v] : u.entries()) over_[k] = v;
    } else {
        err_ = e;
    }
}

std::string SettingsStore::baseValue(std::string_view key) const {
    if (const auto v = base_.rawValue(key)) return *v;
    if (const auto* d = findSetting(lowerKey(key))) return d->def;
    return {};
}

std::string SettingsStore::get(std::string_view key) const {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = over_.find(lowerKey(key));
    if (it != over_.end()) return it->second;
    return baseValue(key);
}

bool SettingsStore::getBool(std::string_view key, bool fallback) const {
    const std::string v = lowerKey(get(key));
    if (v == "true" || v == "1" || v == "yes" || v == "on") return true;
    if (v == "false" || v == "0" || v == "no" || v == "off") return false;
    return fallback;
}

double SettingsStore::getNum(std::string_view key, double fallback) const {
    const std::string v = get(key);
    if (v.empty()) return fallback;
    try {
        std::size_t n = 0;
        if (v.size() > 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
            return static_cast<double>(std::stoull(v.substr(2), &n, 16));
        }
        return std::stod(v, &n);
    } catch (...) {
        return fallback;
    }
}

bool SettingsStore::overridden(std::string_view key) const {
    std::lock_guard<std::mutex> lk(mu_);
    return over_.count(lowerKey(key)) != 0;
}

std::size_t SettingsStore::overrideCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return over_.size();
}

std::string SettingsStore::formatNum(double v) {
    if (std::fabs(v - std::round(v)) < 1e-9) {
        char b[32];
        std::snprintf(b, sizeof(b), "%.0f", v);
        return b;
    }
    char b[32];
    std::snprintf(b, sizeof(b), "%.3f", v);
    std::string s = b;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

void SettingsStore::markLocked(SettingApply apply) {
    switch (apply) {
        case SettingApply::Bot: mask_ |= applymask::kBot; break;
        case SettingApply::Esp: mask_ |= applymask::kEsp; break;
        case SettingApply::Restart:
            mask_ |= applymask::kRestart;
            restart_ = true;
            break;
        case SettingApply::Live: break;
    }
    lastChangeMs_ = nowMs();
    ++version_;
}

void SettingsStore::set(std::string_view key, const std::string& value, SettingApply apply) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string k = lowerKey(key);
    const std::string b = baseValue(k);
    bool same = (b == value);
    if (!same && !b.empty()) {
        // Numeric equality (0x77 == 119, 80 == 80.0) also counts as the base.
        char* e1 = nullptr;
        char* e2 = nullptr;
        const double x = std::strtod(b.c_str(), &e1);
        const double y = std::strtod(value.c_str(), &e2);
        const bool hexB = b.size() > 2 && b[0] == '0' && (b[1] == 'x' || b[1] == 'X');
        const bool hexV = value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X');
        if (hexB || hexV) {
            try {
                same = std::stoull(b, nullptr, 0) == std::stoull(value, nullptr, 0);
            } catch (...) {
            }
        } else if (e1 && *e1 == '\0' && e2 && *e2 == '\0') {
            same = std::fabs(x - y) < 1e-9;
        }
    }
    const auto it = over_.find(k);
    if (same) {
        if (it == over_.end()) return;
        over_.erase(it);
    } else {
        if (it != over_.end() && it->second == value) return;
        over_[k] = value;
    }
    markLocked(apply);
    saveLocked();
}

void SettingsStore::setNum(std::string_view key, double v, SettingApply apply) { set(key, formatNum(v), apply); }

void SettingsStore::setVk(std::string_view key, int vk, SettingApply apply) {
    char b[16];
    std::snprintf(b, sizeof(b), "0x%02X", vk & 0xFF);
    set(key, b, apply);
}

void SettingsStore::reset(std::string_view key, SettingApply apply) {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = over_.find(lowerKey(key));
    if (it == over_.end()) return;
    over_.erase(it);
    markLocked(apply);
    saveLocked();
}

void SettingsStore::resetAll() {
    std::lock_guard<std::mutex> lk(mu_);
    if (over_.empty()) return;
    for (const auto& [k, v] : over_) {
        (void)v;
        switch (settingApply(k)) {
            case SettingApply::Bot: mask_ |= applymask::kBot; break;
            case SettingApply::Esp: mask_ |= applymask::kEsp; break;
            case SettingApply::Restart:
                mask_ |= applymask::kRestart;
                restart_ = true;
                break;
            case SettingApply::Live: break;
        }
    }
    over_.clear();
    lastChangeMs_ = nowMs();
    ++version_;
    saveLocked();
}

Config SettingsStore::effective() const {
    std::lock_guard<std::mutex> lk(mu_);
    Config c = base_;
    for (const auto& [k, v] : over_) c.set(k, v);
    return c;
}

unsigned SettingsStore::takeChanges(double quietMs) {
    std::lock_guard<std::mutex> lk(mu_);
    if (mask_ == 0 || nowMs() - lastChangeMs_ < quietMs) return 0;
    const unsigned m = mask_;
    mask_ = 0;
    return m;
}

bool SettingsStore::restartPending() const {
    std::lock_guard<std::mutex> lk(mu_);
    return restart_;
}

void SettingsStore::clearRestart() {
    std::lock_guard<std::mutex> lk(mu_);
    restart_ = false;
    mask_ &= ~applymask::kRestart;
    ++version_;
}

std::uint64_t SettingsStore::version() const {
    std::lock_guard<std::mutex> lk(mu_);
    return version_;
}

std::string SettingsStore::lastError() const {
    std::lock_guard<std::mutex> lk(mu_);
    return err_;
}

void SettingsStore::saveLocked() {
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            err_ = "write failed: " + tmp;
            return;
        }
        f << "# nbot.user.cfg - GUI settings (v8.54). Overrides nbot.cfg.\r\n"
             "# Can be edited by hand; deleting it = back to nbot.cfg values.\r\n";
        for (const auto& [k, v] : over_) f << k << " = " << v << "\r\n";
        if (!f) {
            err_ = "write failed: " + tmp;
            return;
        }
    }
    if (!::MoveFileExA(tmp.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err_ = "move failed: " + path_;
        return;
    }
    err_.clear();
}
