#include "As3Input.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <cstdio>
#include <cstring>
#include <fstream>

#include "Log.hpp"

namespace {

std::uintptr_t untag(std::uint64_t v) { return static_cast<std::uintptr_t>(v & ~std::uint64_t{7}); }

// All known command masks (Commands._-T4C + the 0x20 in _-u4t) fit in 22 bits.
// A field carrying a value outside these bits cannot be an input mask.
constexpr std::uint32_t kForeignBits = 0xFFC00000u;

std::string hex(std::uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace

std::string as3BuildTag(DWORD pid) {
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return {};
    wchar_t path[MAX_PATH * 2] = {};
    DWORD n = static_cast<DWORD>(std::size(path));
    const BOOL ok = ::QueryFullProcessImageNameW(h, 0, path, &n);
    ::CloseHandle(h);
    if (!ok) return {};
    std::wstring dir(path, n);
    const auto slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash + 1);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    std::string kind = "swf";
    if (!::GetFileAttributesExW((dir + L"BrawlhallaAir.swf").c_str(), GetFileExInfoStandard, &fa)) {
        kind = "exe";
        if (!::GetFileAttributesExW(std::wstring(path, n).c_str(), GetFileExInfoStandard, &fa)) return {};
    }
    const std::uint64_t size = (std::uint64_t{fa.nFileSizeHigh} << 32) | fa.nFileSizeLow;
    const std::uint64_t mt =
        (std::uint64_t{fa.ftLastWriteTime.dwHighDateTime} << 32) | fa.ftLastWriteTime.dwLowDateTime;
    char b[96];
    std::snprintf(b, sizeof(b), "%s:%llu:%llX", kind.c_str(), static_cast<unsigned long long>(size),
                  static_cast<unsigned long long>(mt));
    return b;
}

// ---------------------------------------------------------------- As3Input

As3Input::~As3Input() { detach(); }

bool As3Input::attach(DWORD pid, std::string& error) {
    detach();
    handle_ = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ |
                                PROCESS_VM_WRITE | PROCESS_VM_OPERATION,
                            FALSE, pid);
    if (handle_ == nullptr) {
        error = "OpenProcess with write access failed (error " + std::to_string(::GetLastError()) + ")";
        return false;
    }
    return true;
}

void As3Input::detach() {
    if (handle_ != nullptr) {
        if (heldCtrl_ != 0) release();
        ::CloseHandle(handle_);
    }
    handle_ = nullptr;
    heldCtrl_ = 0;
    local_ = 0;
}

bool As3Input::loadCalibration(const std::string& path, const std::string& buildTag,
                               As3Offsets& out, std::string& why) {
    out = As3Offsets{};
    Config c;
    std::string err;
    if (!c.load(path, err)) {
        why = "calibration file not found";
        return false;
    }
    const auto tag = c.str("as3.build_tag");
    if (!tag || buildTag.empty() || *tag != buildTag) {
        why = "calibration belongs to a different game version (" + tag.value_or("no tag") + " != " +
              buildTag + ")";
        return false;
    }
    const auto ei = c.u64("as3.off_entity_input");
    const auto ie = c.u64("as3.off_input_entity");
    const auto icv = c.u64("as3.off_input_ctrl");
    const auto ci = c.u64("as3.off_ctrl_input");
    const auto down = c.u64List("as3.off_ctrl_down");
    const auto mask = c.u64("as3.dodge_mask");
    if (!ei || !ie || !icv || !ci || !down || !mask || *mask == 0) {
        why = "calibration file incomplete";
        return false;
    }
    out.entityInput = static_cast<std::uintptr_t>(*ei);
    out.inputEntity = static_cast<std::uintptr_t>(*ie);
    out.inputCtrl = static_cast<std::uintptr_t>(*icv);
    out.ctrlInput = static_cast<std::uintptr_t>(*ci);
    for (auto d : *down) out.ctrlDown.push_back(static_cast<std::uintptr_t>(d));
    if (const auto p = c.u64("as3.off_ctrl_pressed")) out.ctrlPressed = static_cast<std::uintptr_t>(*p);
    out.dodgeMask = static_cast<std::uint32_t>(*mask);
    out.set = true;
    return true;
}

bool As3Input::saveCalibration(const std::string& path, const std::string& buildTag,
                               const As3Offsets& o, const std::string& provenance,
                               std::string& error) {
    std::ofstream f(path, std::ios::trunc);
    if (!f) {
        error = "could not write: " + path;
        return false;
    }
    f << "# as3_calib.cfg - Nbot's automatic calibration. No need to edit by hand;\n"
      << "# when the game updates, build_tag no longer matches and the calibration is redone automatically.\n"
      << "# source: " << provenance << "\n"
      << "# chain: Entity+off_entity_input -> _-02v (+off_input_entity == Entity)\n"
      << "#         _-02v+off_input_ctrl -> _-x3N (+off_ctrl_input == _-02v)\n"
      << "#         _-x3N+off_ctrl_down = _-l11, +off_ctrl_pressed = _-T6f\n"
      << "as3.build_tag = " << buildTag << "\n"
      << "as3.off_entity_input = " << hex(o.entityInput) << "\n"
      << "as3.off_input_entity = " << hex(o.inputEntity) << "\n"
      << "as3.off_input_ctrl = " << hex(o.inputCtrl) << "\n"
      << "as3.off_ctrl_input = " << hex(o.ctrlInput) << "\n"
      << "as3.off_ctrl_down = ";
    for (std::size_t i = 0; i < o.ctrlDown.size(); ++i) f << (i ? ", " : "") << hex(o.ctrlDown[i]);
    f << "\n"
      << "as3.off_ctrl_pressed = " << (o.ctrlPressed ? hex(*o.ctrlPressed) : std::string("unset"))
      << "\n"
      << "# Commands._-T4C[7] (Dodge), _-r5n.init #15504\n"
      << "as3.dodge_mask = " << hex(o.dodgeMask) << "\n";
    if (!f) {
        error = "write error: " + path;
        return false;
    }
    return true;
}

bool As3Input::rd(std::uintptr_t a, void* dst, std::size_t n) const {
    if (handle_ == nullptr || a < 0x10000) return false;
    SIZE_T got = 0;
    return ::ReadProcessMemory(handle_, reinterpret_cast<LPCVOID>(a), dst, n, &got) && got == n;
}

bool As3Input::wr(std::uintptr_t a, const void* src, std::size_t n) const {
    if (handle_ == nullptr || a < 0x10000) return false;
    SIZE_T put = 0;
    return ::WriteProcessMemory(handle_, reinterpret_cast<LPVOID>(a), src, n, &put) && put == n;
}

bool As3Input::resolve(std::uintptr_t& ctrl) {
    ctrl = 0;
    if (!off_.set) {
        lastError_ = "offsets not measured";
        return false;
    }
    if (local_ == 0) {
        lastError_ = "own character unknown";
        return false;
    }
    std::uint64_t q = 0;
    if (!rd(local_ + off_.entityInput, &q, 8)) {
        lastError_ = "Entity input field could not be read";
        return false;
    }
    const std::uintptr_t input = untag(q);
    std::uint64_t back = 0;
    if (input == 0 || !rd(input + off_.inputEntity, &back, 8) || untag(back) != local_) {
        lastError_ = "input object could not be verified (_-U55 != Entity)";
        return false;
    }
    if (!rd(input + off_.inputCtrl, &q, 8)) {
        lastError_ = "controller field could not be read";
        return false;
    }
    const std::uintptr_t c = untag(q);
    if (c == 0 || !rd(c + off_.ctrlInput, &back, 8) || untag(back) != input) {
        lastError_ = "controller could not be verified (_-n3I != input)";
        return false;
    }
    for (auto d : off_.ctrlDown) {
        std::uint32_t v = 0;
        if (!rd(c + d, &v, 4) || (v & kForeignBits) != 0) {
            lastError_ = "mask field carries an unexpected value (" + hex(v) + ")";
            return false;
        }
    }
    ctrl = c;
    return true;
}

bool As3Input::orBits(std::uintptr_t a, std::uint32_t mask) const {
    for (int i = 0; i < 4; ++i) {
        const auto m = static_cast<std::uint8_t>(mask >> (8 * i));
        if (m == 0) continue;
        std::uint8_t b = 0;
        if (!rd(a + i, &b, 1)) return false;
        b = static_cast<std::uint8_t>(b | m);
        if (!wr(a + i, &b, 1)) return false;
    }
    return true;
}

bool As3Input::clearBits(std::uintptr_t a, std::uint32_t mask) const {
    for (int i = 0; i < 4; ++i) {
        const auto m = static_cast<std::uint8_t>(mask >> (8 * i));
        if (m == 0) continue;
        std::uint8_t b = 0;
        if (!rd(a + i, &b, 1)) return false;
        b = static_cast<std::uint8_t>(b & ~m);
        if (!wr(a + i, &b, 1)) return false;
    }
    return true;
}

bool As3Input::press() {
    lastError_.clear();
    if (heldCtrl_ != 0) release();
    std::uintptr_t ctrl = 0;
    if (!resolve(ctrl)) return false;
    // Same order as the KEY_DOWN handler (_-k2p): first the held mask, then the this-frame mask.
    for (auto d : off_.ctrlDown) {
        if (!orBits(ctrl + d, off_.dodgeMask)) {
            lastError_ = "WriteProcessMemory failed (error " + std::to_string(::GetLastError()) + ")";
            return false;
        }
    }
    heldCtrl_ = ctrl;
    if (off_.ctrlPressed) orBits(ctrl + *off_.ctrlPressed, off_.dodgeMask);
    return true;
}

bool As3Input::release() {
    if (heldCtrl_ == 0) return true;
    const std::uintptr_t ctrl = heldCtrl_;
    heldCtrl_ = 0;
    // If the user is physically holding the dodge key, leave the bit: the real KEY_UP will clear it.
    if (dodgeVk_ != 0 && (::GetAsyncKeyState(static_cast<int>(dodgeVk_)) & 0x8000) != 0) return true;
    for (auto d : off_.ctrlDown) {
        if (!clearBits(ctrl + d, off_.dodgeMask)) {
            lastError_ = "release write failed";
            return false;
        }
    }
    return true;
}

// ----------------------------------------------------------- As3Calibrator

void As3Calibrator::reset() {
    local_ = 0;
    ctrls_.clear();
    keyPrev_ = false;
    lastEdgeMs_ = -1.0e9;
    downAtMs_ = -1.0e9;
    edges_ = 0;
    finished_ = false;
    ok_ = false;
    result_ = As3Offsets{};
    report_.clear();
}

bool As3Calibrator::discover(std::uintptr_t local, std::string& error) {
    reset();
    constexpr std::size_t kEntBytes = 0x800;
    constexpr std::size_t kObjBytes = 0x200;
    // If the object is at the end of a page, a long read can spill into the next (uncommitted)
    // page: retry with shorter lengths and return the length that could be read.
    auto readUpTo = [&](std::uintptr_t a, std::vector<unsigned char>& buf, std::size_t n) {
        for (std::size_t len = n; len >= 0x40; len /= 2) {
            buf.assign(len, 0);
            if (proc_.readRaw(a, buf.data(), len)) return len;
        }
        buf.clear();
        return std::size_t{0};
    };
    std::vector<unsigned char> ent, pb, cb;
    const std::size_t entLen = readUpTo(local, ent, kEntBytes);
    if (entLen == 0) {
        error = "Entity could not be read";
        return false;
    }
    std::map<std::uintptr_t, bool> seen;
    for (std::size_t eo = 0x10; eo + 8 <= entLen; eo += 8) {
        std::uint64_t q = 0;
        std::memcpy(&q, ent.data() + eo, 8);
        const std::uintptr_t p = untag(q);
        if (p == local || !proc_.plausiblePointer(p) || (p & 7) != 0) continue;
        const std::size_t pLen = readUpTo(p, pb, kObjBytes);
        if (pLen == 0) continue;
        for (std::size_t ib = 0x8; ib + 8 <= pLen; ib += 8) {
            std::memcpy(&q, pb.data() + ib, 8);
            if (untag(q) != local) continue;
            // p points back to Entity: among p's children, those that point back to p.
            for (std::size_t ic = 0x8; ic + 8 <= pLen; ic += 8) {
                std::memcpy(&q, pb.data() + ic, 8);
                const std::uintptr_t c = untag(q);
                if (c == p || c == local || !proc_.plausiblePointer(c) || (c & 7) != 0) continue;
                if (seen.count(c) != 0) continue;
                const std::size_t cLen = readUpTo(c, cb, kCtrlBytes);
                if (cLen == 0) continue;
                for (std::size_t bo = 0x8; bo + 8 <= cLen; bo += 8) {
                    std::memcpy(&q, cb.data() + bo, 8);
                    if (untag(q) != p) continue;
                    Ctrl k;
                    k.addr = c;
                    k.eo = eo;
                    k.ib = ib;
                    k.ic = ic;
                    k.cb = bo;
                    k.buf.assign(cLen, 0);
                    k.f.resize(cLen / 4);
                    ctrls_.push_back(std::move(k));
                    seen[c] = true;
                    break;
                }
                if (ctrls_.size() >= 64) break;
            }
        }
        if (ctrls_.size() >= 64) break;
    }
    if (ctrls_.empty()) {
        error = "Entity -> input -> controller chain not found";
        return false;
    }
    local_ = local;
    keyPrev_ = (::GetAsyncKeyState(vk_) & 0x8000) != 0;
    lastEdgeMs_ = lg::elapsed_ms();
    return true;
}

void As3Calibrator::sample(double now) {
    if (!active()) return;
    // Key state first, then memory: if the game processed it in the same round, the delay counts as 0.
    const bool key = (::GetAsyncKeyState(vk_) & 0x8000) != 0;
    bool downEdge = false;
    if (key != keyPrev_) {
        keyPrev_ = key;
        lastEdgeMs_ = now;
        if (key) {
            downEdge = true;
            downAtMs_ = now;
            ++edges_;
        }
    }
    const bool stableHeld = key && now - lastEdgeMs_ >= 40.0;
    const bool stableFree = !key && now - lastEdgeMs_ >= 40.0;

    for (auto& k : ctrls_) {
        if (k.dead) continue;
        if (!proc_.readRaw(k.addr, k.buf.data(), k.buf.size())) {
            k.dead = true;
            continue;
        }
        for (std::size_t i = 0; i < k.f.size(); ++i) {
            auto& s = k.f[i];
            if (s.implausible) continue;
            std::uint32_t v = 0;
            std::memcpy(&v, k.buf.data() + i * 4, 4);
            if ((v & kForeignBits) != 0) {
                s.implausible = true;
                continue;
            }
            const bool bit = (v & mask_) != 0;
            if (downEdge) {
                s.armed = !s.prevBit;  // must be empty before the edge
                if (s.armed) ++s.armedEdges;
                s.pulseOpen = false;
            }
            if (s.armed && bit) {
                const double d = now - downAtMs_;
                if (d <= 100.0) {
                    ++s.hits;
                    s.rise[edges_] = d;
                    s.riseAt = now;
                    s.pulseOpen = true;
                }
                s.armed = false;
            } else if (s.armed && now - downAtMs_ > 100.0) {
                s.armed = false;
            }
            if (s.pulseOpen && !bit) {
                if (key && now - s.riseAt <= 60.0) ++s.pulses;
                s.pulseOpen = false;
            }
            if (stableHeld) {
                ++s.heldN;
                if (bit) ++s.heldSet;
            } else if (stableFree) {
                ++s.freeN;
                if (bit) ++s.freeSet;
            }
            s.prevBit = bit;
        }
    }

    // Decide after the key is released (decisions are meaningful once the edge is complete).
    if (!key && now - lastEdgeMs_ >= 60.0 && edges_ >= kMinEdges && !finished_) {
        evaluate(edges_ >= kMaxEdges);
    }
}

void As3Calibrator::evaluate(bool final) {
    struct Pick {
        std::size_t ctrl;
        std::size_t off;
    };
    std::vector<Pick> down;
    for (std::size_t c = 0; c < ctrls_.size(); ++c) {
        const auto& k = ctrls_[c];
        if (k.dead) continue;
        for (std::size_t i = 0; i < k.f.size(); ++i) {
            const auto& s = k.f[i];
            if (s.implausible || s.heldN < 15 || s.freeN < 200 || s.armedEdges < kMinEdges) continue;
            const bool heldOk = s.heldSet >= 0.9 * s.heldN;
            const bool freeOk = s.freeSet <= 0.1 * s.freeN;
            const bool riseOk = s.hits >= 0.75 * s.armedEdges;
            if (heldOk && freeOk && riseOk) down.push_back({c, i * 4});
        }
    }
    auto fail = [&](const std::string& why) {
        if (!final) return;
        finished_ = true;
        ok_ = false;
        report_ = why;
    };
    if (down.empty()) {
        fail("no mask field that fills together with the dodge key was found (" + std::to_string(edges_) +
             " presses)");
        return;
    }
    // All must be in the same controller.
    for (const auto& d : down) {
        if (d.ctrl != down.front().ctrl) {
            fail("matching fields exist in more than one object, could not tell them apart");
            return;
        }
    }
    const auto& k = ctrls_[down.front().ctrl];
    // _-l11: the one that never fills after the other on any edge and fills first at least once.
    std::vector<std::uintptr_t> chosen;
    if (down.size() == 1) {
        chosen.push_back(down.front().off);
    } else {
        for (const auto& a : down) {
            bool neverLater = true;
            bool earlierOnce = false;
            for (const auto& b : down) {
                if (a.off == b.off) continue;
                for (const auto& [e, da] : k.f[a.off / 4].rise) {
                    const auto it = k.f[b.off / 4].rise.find(e);
                    if (it == k.f[b.off / 4].rise.end()) continue;
                    if (da > it->second + 0.01) neverLater = false;
                    if (da + 0.01 < it->second) earlierOnce = true;
                }
            }
            if (neverLater && earlierOnce) chosen.push_back(a.off);
        }
        if (chosen.size() != 1) {
            if (!final) return;  // wait for more presses
            // Could not tell apart: both behave like the held mask; write to both
            // (harmless since _-TK is rewritten from _-l11 every frame).
            chosen.clear();
            for (const auto& d : down) chosen.push_back(d.off);
        }
    }
    // _-T6f: the field that fills at the same time as _-l11 and dies out within one frame while the key is still held.
    std::optional<std::uintptr_t> pressed;
    const auto& l11 = k.f[chosen.front() / 4];
    for (std::size_t i = 0; i < k.f.size(); ++i) {
        const std::uintptr_t off = i * 4;
        if (std::find(chosen.begin(), chosen.end(), off) != chosen.end()) continue;
        const auto& s = k.f[i];
        if (s.implausible || s.hits < 3 || s.armedEdges < kMinEdges) continue;
        if (s.hits < 0.6 * s.armedEdges || s.pulses < 0.6 * s.hits) continue;
        if (s.heldN > 0 && s.heldSet > 0.5 * s.heldN) continue;
        if (s.freeN > 0 && s.freeSet > 0.1 * s.freeN) continue;
        int same = 0, cmp = 0;
        for (const auto& [e, d] : s.rise) {
            const auto it = l11.rise.find(e);
            if (it == l11.rise.end()) continue;
            ++cmp;
            if (std::abs(d - it->second) <= 2.5) ++same;
        }
        if (cmp > 0 && same >= 0.6 * cmp) {
            pressed = off;
            break;
        }
    }

    result_ = As3Offsets{};
    result_.entityInput = k.eo;
    result_.inputEntity = k.ib;
    result_.inputCtrl = k.ic;
    result_.ctrlInput = k.cb;
    result_.ctrlDown = chosen;
    result_.ctrlPressed = pressed;
    result_.dodgeMask = mask_;
    result_.set = true;
    finished_ = true;
    ok_ = true;
    char b[256];
    std::snprintf(b, sizeof(b),
                  "%d presses, %zu candidate objects; l11 consistency %d/%d held, %d/%d free, %d/%d edges",
                  edges_, ctrls_.size(), l11.heldSet, l11.heldN, l11.freeSet, l11.freeN, l11.hits,
                  l11.armedEdges);
    report_ = b;
}

std::string As3Calibrator::dump() const {
    std::string out;
    char b[200];
    for (const auto& k : ctrls_) {
        bool header = false;
        for (std::size_t i = 0; i < k.f.size(); ++i) {
            const auto& s = k.f[i];
            if (s.implausible || (s.hits == 0 && s.heldSet == 0)) continue;
            if (!header) {
                std::snprintf(b, sizeof(b), "  object 0x%llX  (Entity+0x%llX -> +0x%llX back, +0x%llX -> +0x%llX back)%s\n",
                              static_cast<unsigned long long>(k.addr),
                              static_cast<unsigned long long>(k.eo),
                              static_cast<unsigned long long>(k.ib),
                              static_cast<unsigned long long>(k.ic),
                              static_cast<unsigned long long>(k.cb), k.dead ? " [unreadable]" : "");
                out += b;
                header = true;
            }
            double avg = 0.0;
            for (const auto& [e, d] : s.rise) avg += d;
            if (!s.rise.empty()) avg /= static_cast<double>(s.rise.size());
            std::snprintf(b, sizeof(b),
                          "    +0x%03zX  held %d/%d  free %d/%d  edge %d/%d  pulse %d  avg.delay %.1f ms\n",
                          i * 4, s.heldSet, s.heldN, s.freeSet, s.freeN, s.hits, s.armedEdges,
                          s.pulses, avg);
            out += b;
        }
    }
    return out;
}
