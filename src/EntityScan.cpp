#include "As3Input.hpp"
#include "EntityScan.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <share.h>
#include <thread>

#include "GamepadInput.hpp"
#include "Input.hpp"
#include "Log.hpp"
#include "Strings.hpp"

namespace entscan {

namespace {

// Like printf, but writes to both the console and nbot.log (lg::writeOut).
// The GUI has no console; this is so the position scan output lands in the log.
void outf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    lg::writeOut(buf);
}

std::string hexPtr(std::uintptr_t p) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(p));
    return buf;
}

bool canonical(std::uintptr_t p) {
    return p >= 0x10000 && p <= 0x00007FFFFFFFFFFFull && (p & 0x7) == 0;
}

} // namespace

EntityReader::EntityReader(const Process& proc, const ModuleInfo& air, AirLayout air_layout,
                           EntityOffsets offs, VectorOffsets vec)
    : proc_(proc), air_(air), layout_(air_layout), offs_(offs), vec_(vec) {
    if (air_.base == 0 || air_.size == 0) {
        error_ = "AIR module not found";
        return;
    }
    scriptVptr_ = air_.base + static_cast<std::uintptr_t>(layout_.rvaScriptObjectVptr);
    numberVectorVptr_ = air_.base + static_cast<std::uintptr_t>(layout_.rvaNumberVectorVptr);

    const auto secret = proc_.read<std::uint32_t>(
        air_.base + static_cast<std::uintptr_t>(layout_.rvaSmashSecret));
    if (!secret) {
        error_ = "could not read smash secret (RVA may be outside the module)";
        return;
    }
    smashSecret_ = *secret;
    ready_ = true;
}

void ScanDiag::add(const ScanDiag& o) {
    vptrHits += o.vptrHits;
    idOk += o.idOk;
    storeOk += o.storeOk;
    vecOk += o.vecOk;
    onlineVec += o.onlineVec;
    shiftOk += o.shiftOk;
    lenOk += o.lenOk;
    cookieOk += o.cookieOk;
    regOk += o.regOk;
    pass += o.pass;
    numVec += o.numVec;
    if (o.expectLen != 0) expectLen = o.expectLen;
    for (const auto& [len, n] : o.lenHist) lenHist[len] += n;
    for (const auto& [len, n] : o.numVecHist) numVecHist[len] += n;
}

std::string ScanDiag::line() const {
    char b[320];
    std::snprintf(b, sizeof(b),
                  "cand=%zu id=%zu store=%zu vector=%zu (online=%zu K=%zu) length=%zu "
                  "cookie=%zu register=%zu pass=%zu",
                  vptrHits, idOk, storeOk, vecOk, onlineVec, shiftOk, lenOk, cookieOk, regOk,
                  pass);
    std::string s = b;
    const auto top = [&](const std::map<std::uint32_t, std::size_t>& h, const char* etiket) {
        if (h.empty()) return;
        std::vector<std::pair<std::uint32_t, std::size_t>> v(h.begin(), h.end());
        std::sort(v.begin(), v.end(),
                  [](const auto& a, const auto& c) { return a.second > c.second; });
        s += etiket;
        for (std::size_t i = 0; i < v.size() && i < 5; ++i) {
            std::snprintf(b, sizeof(b), " %ux%zu", v[i].first, v[i].second);
            s += b;
        }
    };
    // Lengths coming from the Entity chain (32 expected).
    top(lenHist, " | chain length:");
    // ALL Number vectors on the heap: these are visible even if the chain is broken. If numvec=0,
    // the Entity's position register file does not exist at all in this mode; if >0, the fault is in the Entity->store path.
    std::snprintf(b, sizeof(b), " | numvec=%zu", numVec);
    s += b;
    if (expectLen != 0) {
        // The expected length may not make it into the histogram's top five: always write it separately.
        const auto it = numVecHist.find(expectLen);
        std::snprintf(b, sizeof(b), " (%u-long=%zu)", expectLen,
                      it == numVecHist.end() ? std::size_t{0} : it->second);
        s += b;
    }
    top(numVecHist, " length:");
    return s;
}

bool EntityReader::numberVectorLen(std::uintptr_t object, std::uint32_t& len) const {
    if (!ready_ || !canonical(object)) return false;
    const auto vptr = proc_.read<std::uint64_t>(object);
    if (!vptr || static_cast<std::uintptr_t>(*vptr) != numberVectorVptr_) return false;
    const auto n = proc_.read<std::uint32_t>(object + vec_.length);
    if (!n) return false;
    const auto backing = proc_.read<std::uint64_t>(object + vec_.backing);
    if (!backing || !canonical(static_cast<std::uintptr_t>(*backing))) return false;
    const auto cookie =
        proc_.read<std::uint32_t>(static_cast<std::uintptr_t>(*backing) + vec_.backingCookie);
    if (!cookie || *cookie != (smashSecret_ ^ *n)) return false;
    len = *n;
    return true;
}

bool EntityReader::read(std::uintptr_t object, EntitySnapshot& out, ScanDiag* diag) const {
    if (!ready_ || !canonical(object)) return false;

    // 1) ScriptObject identity
    const auto vptr = proc_.read<std::uint64_t>(object);
    if (!vptr || static_cast<std::uintptr_t>(*vptr) != scriptVptr_) return false;

    // 2) entity_id cannot be zero
    const auto entityId = proc_.read<std::int32_t>(object + offs_.entityId);
    if (!entityId || *entityId == 0) return false;
    if (diag) ++diag->idOk;

    // 3) position store must be a ScriptObject
    const auto store = proc_.read<std::uint64_t>(object + offs_.positionStore);
    if (!store || !canonical(static_cast<std::uintptr_t>(*store))) return false;
    const auto storeVptr = proc_.read<std::uint64_t>(static_cast<std::uintptr_t>(*store));
    if (!storeVptr || static_cast<std::uintptr_t>(*storeVptr) != scriptVptr_) return false;
    if (diag) ++diag->storeOk;

    // 4-6) register file: recognizes both store classes (offline _-C0 / online _-85P).
    // readRegisterFile does the verification (Number vector vptr, smash cookie, the index
    // table being a permutation); it also increments the funnel counters.
    RegisterFile rf;
    if (!readRegisterFile(object, rf, diag)) return false;
    const std::uint32_t regCount = rf.count;
    if (regCount < 8) return false;

    // 7) register indices
    const auto xi = proc_.read<std::uint32_t>(object + offs_.posXRegister);
    const auto yi = proc_.read<std::uint32_t>(object + offs_.posYRegister);
    if (!xi || !yi) return false;
    if (*xi >= regCount || *yi >= regCount) return false;
    if (*xi == *yi) return false;
    if (diag) ++diag->regOk;

    // Body copy: does not go through the store, also readable online.
    double bodyX = 0.0, bodyY = 0.0;
    const bool hasBody = readBodyPos(object, bodyX, bodyY);

    double px = 0.0, py = 0.0;
    bool fromBody = false;
    if (rf.get(*xi, px) && rf.get(*yi, py) && std::isfinite(px) && std::isfinite(py)) {
        // physics registers solved (always offline, online if K was found)
    } else if (hasBody && bodyX != 0.0 && bodyY != 0.0) {
        // v8.40: body exactly (0,0) = unwritten copy (measured on an online opponent); position does not count.
        // v8.44: a body with just one axis exactly 0 is also considered unwritten (2026-12-07 online match: opponent x stayed 0.0 for 104 s,
        // y real; the bot always thought the opponent was at x=0).
        px = bodyX;
        py = bodyY;
        fromBody = true;
    } else {
        return false;
    }
    if (diag) ++diag->pass;

    out = EntitySnapshot{};
    out.object = object;
    out.entityId = *entityId;
    out.registerCount = regCount;
    out.x = px;
    out.y = py;
    out.onlineStore = rf.online;
    out.registersKnown = rf.shiftKnown;
    out.storeShift = rf.shift;
    out.posFromBody = fromBody;
    out.bodyX = bodyX;
    out.bodyY = bodyY;
    if (const auto v = proc_.read<std::int32_t>(object + offs_.teamId)) out.teamId = *v;
    if (const auto v = proc_.read<std::int32_t>(object + offs_.stateId)) out.stateId = *v;
    if (const auto v = proc_.read<std::int32_t>(object + offs_.dodgeActive)) out.dodgeActive = *v;
    if (const auto v = proc_.read<std::int32_t>(object + offs_.dodgeType)) out.dodgeType = *v;
    if (const auto v = proc_.read<std::int32_t>(object + offs_.dodgeDirection)) {
        out.dodgeDirection = *v;
    }
    if (const auto v = proc_.read<std::int32_t>(object + offs_.stunStart)) out.stunStart = *v;
    if (const auto v = proc_.read<std::int32_t>(object + offs_.stunDuration)) {
        out.stunDuration = *v;
    }
    if (const auto v = proc_.read<std::uint64_t>(object + offs_.gameBackref)) {
        out.game = static_cast<std::uintptr_t>(*v);
    }
    return true;
}


bool EntityReader::readBodyPos(std::uintptr_t object, double& x, double& y) const {
    if (!ready_ || !canonical(object)) return false;
    const auto body = proc_.read<std::uint64_t>(object + offs_.bodyRef);
    if (!body || !canonical(static_cast<std::uintptr_t>(*body))) return false;
    const auto bvptr = proc_.read<std::uint64_t>(static_cast<std::uintptr_t>(*body));
    if (!bvptr || static_cast<std::uintptr_t>(*bvptr) != scriptVptr_) return false;
    const auto bx = proc_.read<double>(static_cast<std::uintptr_t>(*body) + offs_.bodyX);
    const auto by = proc_.read<double>(static_cast<std::uintptr_t>(*body) + offs_.bodyY);
    if (!bx || !by || !std::isfinite(*bx) || !std::isfinite(*by)) return false;
    x = *bx;
    y = *by;
    return true;
}

// Recognizes the store class from its shape and solves the register file.
//   offline (_-C0):  store+0x20 = Vector.<Number>(32)          -> value[i] = vec[i]
//   online  (_-85P): store+0x20 = Vector.<uint>(32)  = T5N
//                    store+0x28 = Vector.<Number>(128) = f5Q   -> value[i] = f5Q[(T5N[i]+K)%128]
// K is a constant chosen by the game according to ELO and does not sit in a single place in memory
// (in some variants it is the sum of a class static + an object field). It is NOT SEARCHED for here: the body's
// plain x/y copy (does not go through the store) is matched against 128 candidates, found in a single pass.
// Solves once per frame. The register file does not change within the same sim frame, so
// calls arriving with the same stamp return from the cache. The scan (diag != nullptr)
// always does the real solve so that its counters stay correct.
bool EntityReader::readRegisterFile(std::uintptr_t object, RegisterFile& rf,
                                    ScanDiag* diag) const {
    rf = RegisterFile{};
    if (!ready_ || !canonical(object)) return false;

    std::uint32_t stamp = 0;
    bool haveStamp = false;
    if (const auto g = proc_.read<std::uint64_t>(object + offs_.gameBackref)) {
        const std::uintptr_t game = static_cast<std::uintptr_t>(*g);
        if (canonical(game)) {
            if (const auto ms = proc_.read<std::uint32_t>(game + offs_.gameClockMs)) {
                stamp = *ms;
                haveStamp = true;
            }
        }
    }
    if (haveStamp && diag == nullptr) {
        std::lock_guard<std::mutex> lk(rfMu_);
        const auto it = rfCache_.find(object);
        // v8.27: the stamp may be 0 or frozen (2026-12-06 offline: +0x16C stayed 0 for the whole match -> position was never
        // refreshed). The cache is used only if the stamp is nonzero and the entry is younger than 10 ms.
        if (it != rfCache_.end() && it->second.first == stamp && stamp != 0 &&
            std::chrono::steady_clock::now() - rfCacheAt_[object] < std::chrono::milliseconds(10)) {
            rf = it->second.second;
            return true;
        }
    }

    const bool ok = readRegisterFileRaw(object, rf, diag);
    if (ok && rf.online && !rf.shiftKnown) {
        // Online store found but K could not be solved: position is read from the body, but speed and
        // impulse are NOT read. Report it (every 5 s) so we do not go silently blind.
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(rfMu_);
        if (now - lastUnsolvedWarn_ > std::chrono::seconds(5)) {
            lastUnsolvedWarn_ = now;
            LOGW("online store could not be solved (no K): position from body, SPEED/IMPULSE not being read");
        }
    }
    if (ok && haveStamp) {
        std::lock_guard<std::mutex> lk(rfMu_);
        if (rfCache_.size() > 64) {   // do not accumulate across matches
            rfCache_.clear();
            rfCacheAt_.clear();
        }
        rfCache_[object] = {stamp, rf};
        rfCacheAt_[object] = std::chrono::steady_clock::now();
    }
    return ok;
}

bool EntityReader::readRegisterFileRaw(std::uintptr_t object, RegisterFile& rf,
                                       ScanDiag* diag) const {
    rf = RegisterFile{};
    if (!ready_ || !canonical(object)) return false;
    const auto store = proc_.read<std::uint64_t>(object + offs_.positionStore);
    if (!store || !canonical(static_cast<std::uintptr_t>(*store))) return false;
    const std::uintptr_t s = static_cast<std::uintptr_t>(*store);

    // --- offline shape -----------------------------------------------------
    std::uintptr_t values = 0;
    std::uint32_t len = 0;
    if (const auto v = proc_.read<std::uint64_t>(s + offs_.storeVector)) {
        if (canonical(static_cast<std::uintptr_t>(*v)) &&
            vectorValues(static_cast<std::uintptr_t>(*v), values, len) && len >= 8 &&
            len <= 128) {
            if (diag) ++diag->vecOk;
            if (diag) ++diag->lenHist[len];
            if (diag) ++diag->lenOk;
            if (diag) ++diag->cookieOk;
            std::vector<double> buf(len);
            if (!proc_.readRaw(values, buf.data(), sizeof(double) * len)) return false;
            for (std::uint32_t i = 0; i < len; ++i) {
                if (!std::isfinite(buf[i])) return false;
                rf.value[i] = buf[i];
            }
            rf.count = len;
            rf.shiftKnown = true;
            return true;
        }
    }

    // --- online shape ------------------------------------------------------
    // f5Q: value file (verified with vptr + smash cookie).
    std::uintptr_t valAddr = 0;
    std::uint32_t valLen = 0;
    const auto fv = proc_.read<std::uint64_t>(s + offs_.storeValueVector);
    if (!fv || !canonical(static_cast<std::uintptr_t>(*fv))) return false;
    if (!vectorValues(static_cast<std::uintptr_t>(*fv), valAddr, valLen)) return false;
    if (valLen < 8 || valLen > 128) return false;
    if (diag) ++diag->onlineVec;
    if (diag) ++diag->vecOk;
    if (diag) ++diag->lenHist[valLen];
    if (diag) ++diag->lenOk;
    if (diag) ++diag->cookieOk;

    // T5N: index table. Since it is a Vector.<uint>, the Number vptr does not match; the shape is
    // the same (length 0x48, backing 0x38, value 0x08). Verification is done from the content:
    // length plausible, every entry < valLen and all DISTINCT (a permutation in the source).
    const auto iv = proc_.read<std::uint64_t>(s + offs_.storeIndexVector);
    if (!iv || !canonical(static_cast<std::uintptr_t>(*iv))) return false;
    const auto iLen = proc_.read<std::uint32_t>(static_cast<std::uintptr_t>(*iv) + vec_.length);
    if (!iLen || *iLen < 8 || *iLen > 64 || *iLen > valLen) return false;
    const auto iBack = proc_.read<std::uint64_t>(static_cast<std::uintptr_t>(*iv) + vec_.backing);
    if (!iBack || !canonical(static_cast<std::uintptr_t>(*iBack))) return false;
    const std::uint32_t idxCount = *iLen;
    // WHERE the u32 data starts in the Vector.<uint> buffer is NOT ASSUMED: the +0x08 measured on the Number
    // vector may not hold here. Plausible candidates are tried and the one that is
    // both a permutation and solves a SINGLE K is accepted. Verification is very
    // strict (32 distinct values + exact match of two independent doubles),
    // a wrong offset passing by chance is practically impossible.
    static constexpr std::uint64_t kIdxOffsets[] = {0x00, 0x04, 0x08, 0x0C, 0x10};
    std::vector<std::uint8_t> raw(0x20 + 4ull * idxCount);
    if (!proc_.readRaw(static_cast<std::uintptr_t>(*iBack), raw.data(), raw.size())) return false;

    std::vector<double> vals(valLen);
    if (!proc_.readRaw(valAddr, vals.data(), sizeof(double) * valLen)) return false;

    rf.online = true;
    rf.count = idxCount;

    std::vector<std::uint32_t> idx(idxCount);
    // Solve the whole register file with the given (offset, K). The permutation check
    // is optional: for a stored K it was already done once.
    const auto decodeWith = [&](std::uint64_t off, std::uint32_t k, bool needPerm) -> bool {
        if (off + 4ull * idxCount > raw.size()) return false;
        std::memcpy(idx.data(), raw.data() + off, sizeof(std::uint32_t) * idxCount);
        if (needPerm) {
            std::vector<bool> seen(valLen, false);
            for (std::uint32_t i = 0; i < idxCount; ++i) {
                if (idx[i] >= valLen || seen[idx[i]]) return false;
                seen[idx[i]] = true;
            }
        } else {
            for (std::uint32_t i = 0; i < idxCount; ++i) {
                if (idx[i] >= valLen) return false;
            }
        }
        for (std::uint32_t i = 0; i < idxCount; ++i) {
            const double d = vals[(idx[i] + k) % valLen];
            if (!std::isfinite(d)) return false;
            rf.value[i] = d;
        }
        return true;
    };

    // The body's plain copy: to solve K and to verify the stored K.
    const auto axi = proc_.read<std::uint32_t>(object + offs_.appearXRegister);
    const auto ayi = proc_.read<std::uint32_t>(object + offs_.appearYRegister);
    const auto axiP = axi;
    const auto ayiP = ayi;
    const auto appearOkFn = [&]() { return axi && ayi && *axi < idxCount && *ayi < idxCount; };
    double bx = 0.0, by = 0.0;
    const bool hasBody = readBodyPos(object, bx, by);
    // In the on-hit frame the body is the (-10000, 0) placeholder; verification is not possible.
    // v8.40: exactly (0,0) also counts as a placeholder (the body is never written on an online opponent).
    // v8.44: it is also not used if the body's x or y is exactly 0.0: in the 2026-12-07 online match the opponent body read (0, y),
    // K was "solved" with this body (a wrong K whose appearance x register is also 0), physics x stayed 0.0 for 104 s.
    const bool bodyUsable = hasBody && !(bx <= -9999.0 && by == 0.0) && bx != 0.0 && by != 0.0;
    const auto pxi = proc_.read<std::uint32_t>(object + offs_.posXRegister);
    const auto pyi = proc_.read<std::uint32_t>(object + offs_.posYRegister);
    const bool physOk = pxi && pyi && *pxi < idxCount && *pyi < idxCount && *pxi != *pyi;
    // Bodyless consistency: physics and appearance positions close, finite, plausible, not (0,0).
    const auto bodylessOk = [&]() -> bool {
        if (!physOk || !appearOkFn()) return false;
        const double px = rf.value[*pxi], py = rf.value[*pyi];
        const double ax = rf.value[*axiP], ay = rf.value[*ayiP];
        if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(ax) || !std::isfinite(ay)) return false;
        // v8.40b: the on-hit placeholder (+-10000) and positions beyond it do not count (measured: on hit, with physics (0,-10000) a wrong
        // K 34 was accepted, our own x read 0 for the whole match -> the bot always thought it was "offstage" and jumped).
        if (std::fabs(px) > kPosAbsMax || std::fabs(py) > kPosAbsMax) return false;
        if (std::fabs(ax) > kPosAbsMax || std::fabs(ay) > kPosAbsMax) return false;
        if ((px == 0.0 && py == 0.0) || (ax == 0.0 && ay == 0.0)) return false;
        // v8.44: x exactly 0.0 = empty register (wrong K): a real position with physics x exactly 0.0 practically does not occur; if it does,
        // the stored K is tolerated for at most kMaxKFails frames.
        if (px == 0.0 || ax == 0.0) return false;
        return std::fabs(px - ax) <= kAppearTol && std::fabs(py - ay) <= kAppearTol;
    };
    const bool appearOk = axi && ayi && *axi < idxCount && *ayi < idxCount;

    // --- 1) Previously solved K: CONSTANT per store object, not re-solved.
    //     An exact match against the body is NOT SEARCHED for every frame (the body is one frame behind).
    KSolved hit{};
    bool haveHit = false;
    {
        std::lock_guard<std::mutex> lk(kMu_);
        const auto it = kCache_.find(s);
        if (it != kCache_.end() && it->second.idxCount == idxCount &&
            it->second.valLen == valLen) {
            hit = it->second;
            haveHit = true;
        } else if (it != kCache_.end()) {
            kCache_.erase(it);                       // new match / reused address
        }
    }
    if (haveHit && decodeWith(hit.off, hit.k, false)) {
        bool plausible = true;
        if (bodyUsable && appearOk) {
            plausible = std::fabs(rf.value[*axi] - bx) <= kBodyTight &&
                        std::fabs(rf.value[*ayi] - by) <= kBodyTight;
        } else if (hasBody && bx <= -9999.0) {
            plausible = true;   // on-hit frame: cannot be verified, counter unchanged
        } else if (physOk && appearOk) {
            plausible = bodylessOk();   // v8.40: if there is no body, physics~appearance consistency
        }
        std::lock_guard<std::mutex> lk(kMu_);
        const auto it = kCache_.find(s);
        if (it != kCache_.end()) {
            if (plausible) it->second.fails = 0;
            else ++it->second.fails;
        }
        if (plausible || (it != kCache_.end() && it->second.fails < kMaxKFails)) {
            rf.shift = hit.k;
            rf.shiftKnown = true;
            if (diag) ++diag->shiftOk;
            return true;
        }
        if (it != kCache_.end()) {   // failed several times in a row: re-solve
            LOGI("online store: stored K %u failed %u frames in a row, will be re-solved | body (%.0f,%.0f) physics (%.0f,%.0f)",
                 hit.k, kMaxKFails, bx, by, physOk ? rf.value[*pxi] : 0.0, physOk ? rf.value[*pyi] : 0.0);
            kCache_.erase(it);
        }
    }

    // --- 2) Solve K: match the body's plain copy against the appear registers.
    if (!appearOk) return true;
    if (bodyUsable) for (const std::uint64_t off : kIdxOffsets) {
        if (off + 4ull * idxCount > raw.size()) continue;
        std::memcpy(idx.data(), raw.data() + off, sizeof(std::uint32_t) * idxCount);
        std::vector<bool> seen(valLen, false);
        bool perm = true;
        for (std::uint32_t i = 0; i < idxCount && perm; ++i) {
            if (idx[i] >= valLen || seen[idx[i]]) perm = false;
            else seen[idx[i]] = true;
        }
        if (!perm) continue;
        std::vector<std::uint32_t> cands;
        for (std::uint32_t cand = 0; cand < valLen && cands.size() < 8; ++cand) {
            if (vals[(idx[*axi] + cand) % valLen] == bx &&
                vals[(idx[*ayi] + cand) % valLen] == by) {
                cands.push_back(cand);
            }
        }
        if (cands.empty()) continue;
        std::uint32_t k = cands.front();
        if (cands.size() > 1) {
            // Ambiguous (on-hit frame): if the K previously solved for this store is still
            // among the candidates, use it; otherwise count it as unsolved.
            std::lock_guard<std::mutex> lk(kMu_);
            const auto it = kCache_.find(s);
            if (it == kCache_.end() || it->second.off != static_cast<std::uint32_t>(off) ||
                std::find(cands.begin(), cands.end(), it->second.k) == cands.end()) {
                continue;
            }
            k = it->second.k;
        }
        if (!decodeWith(off, k, false)) continue;
        rf.shift = k;
        rf.shiftKnown = true;
        {
            std::lock_guard<std::mutex> lk(kMu_);
            if (kCache_.size() > 64) kCache_.clear();   // do not accumulate across matches
            KSolved rec{};
            rec.off = static_cast<std::uint32_t>(off);
            rec.k = k;
            rec.idxCount = idxCount;
            rec.valLen = valLen;
            kCache_[s] = rec;
        }
        LOGI("online store: K solved from body (off 0x%X, K %u, %zu candidates) | body (%.0f,%.0f) physics (%.0f,%.0f)",
             static_cast<unsigned>(off), k, cands.size(), bx, by, physOk ? rf.value[*pxi] : 0.0,
             physOk ? rf.value[*pyi] : 0.0);
        if (diag) ++diag->shiftOk;
        return true;
    }
    // --- 3) v8.40 bodyless solve (body (0,0) / no match): physics~appearance consistency,
    //     stored if the single candidate comes out the same for kGovdesizOy consecutive calls.
    const bool spawnBody = hasBody && bx <= -9999.0;   // v8.40b: no bodyless solve in the on-hit frame
    if (physOk && !spawnBody) {
        std::uint32_t nCand = 0, cOff = 0, cK = 0;
        for (const std::uint64_t off : kIdxOffsets) {
            if (!decodeWith(off, 0, true)) continue;   // permutation check
            for (std::uint32_t cand = 0; cand < valLen && nCand < 4; ++cand) {
                if (!decodeWith(off, cand, false)) continue;
                // if the body is readable (our own character), the candidate must also be close to the body
                const bool nearBody = !bodyUsable || (std::fabs(rf.value[*axiP] - bx) <= kBodyTight &&
                                                      std::fabs(rf.value[*ayiP] - by) <= kBodyTight &&
                                                      std::fabs(rf.value[*pxi] - bx) <= kBodyTight &&
                                                      std::fabs(rf.value[*pyi] - by) <= kBodyTight);
                if (bodylessOk() && nearBody) { ++nCand; cOff = static_cast<std::uint32_t>(off); cK = cand; }
            }
        }
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lk(kMu_);
            auto& v = kVote_[s];
            if (nCand == 1) {
                if (v.n > 0 && v.off == cOff && v.k == cK) ++v.n;
                else { v.off = cOff; v.k = cK; v.n = 1; }
                if (v.n >= kGovdesizOy) {
                    if (kCache_.size() > 64) kCache_.clear();
                    KSolved rec{};
                    rec.off = cOff; rec.k = cK; rec.idxCount = idxCount; rec.valLen = valLen;
                    kCache_[s] = rec;
                    kVote_.erase(s);
                    accepted = true;
                }
            }
            if (kVote_.size() > 64) kVote_.clear();
        }
        if (accepted && decodeWith(cOff, cK, false)) {
            rf.shift = cK;
            rf.shiftKnown = true;
            if (diag) ++diag->shiftOk;
            LOGI("online store: K solved bodyless (off 0x%X, K %u, %u frames single candidate) | body (%.0f,%.0f) physics (%.0f,%.0f)",
                 cOff, cK, kGovdesizOy, bx, by, rf.value[*pxi], rf.value[*pyi]);
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(kMu_);
        if (now - lastBodylessLog_ > std::chrono::seconds(5)) {
            lastBodylessLog_ = now;
            LOGI("online store bodyless: candidates %u (should be 1), body (%.0f,%.0f) body_used=%d",
                 nCand, bx, by, bodyUsable ? 1 : 0);
        }
        rf = RegisterFile{};
        rf.online = true;
        rf.count = idxCount;
    }
    // None held (we may be moving, since the body is one frame behind):
    // register file counts as unsolved, position is still read from the body.
    return true;
}

bool EntityReader::resolveRegisters(std::uintptr_t object, std::uintptr_t& valuesAddr,
                                    std::uint32_t& count) const {
    if (!ready_ || !canonical(object)) return false;
    const auto store = proc_.read<std::uint64_t>(object + offs_.positionStore);
    if (!store || !canonical(static_cast<std::uintptr_t>(*store))) return false;
    const auto vecPtr =
        proc_.read<std::uint64_t>(static_cast<std::uintptr_t>(*store) + offs_.storeVector);
    if (!vecPtr || !canonical(static_cast<std::uintptr_t>(*vecPtr))) return false;
    const auto len = proc_.read<std::uint32_t>(static_cast<std::uintptr_t>(*vecPtr) + vec_.length);
    if (!len || *len < 8 || *len > 4096) return false;
    const auto backing =
        proc_.read<std::uint64_t>(static_cast<std::uintptr_t>(*vecPtr) + vec_.backing);
    if (!backing || !canonical(static_cast<std::uintptr_t>(*backing))) return false;
    valuesAddr = static_cast<std::uintptr_t>(*backing) + vec_.backingValues;
    count = *len;
    return true;
}

bool EntityReader::vectorValues(std::uintptr_t object, std::uintptr_t& valuesAddr,
                                std::uint32_t& len) const {
    if (!ready_ || !canonical(object)) return false;
    const auto vptr = proc_.read<std::uint64_t>(object);
    if (!vptr || static_cast<std::uintptr_t>(*vptr) != numberVectorVptr_) return false;
    const auto n = proc_.read<std::uint32_t>(object + vec_.length);
    if (!n) return false;
    const auto backing = proc_.read<std::uint64_t>(object + vec_.backing);
    if (!backing || !canonical(static_cast<std::uintptr_t>(*backing))) return false;
    const auto cookie =
        proc_.read<std::uint32_t>(static_cast<std::uintptr_t>(*backing) + vec_.backingCookie);
    if (!cookie || *cookie != (smashSecret_ ^ *n)) return false;
    valuesAddr = static_cast<std::uintptr_t>(*backing) + vec_.backingValues;
    len = *n;
    return true;
}

namespace {

// Treats 8-aligned addresses carrying the ScriptObject vptr on the heap as candidates.
std::vector<std::uintptr_t> findEntities(const Process& proc, const EntityReader& reader,
                                         std::vector<EntitySnapshot>& snaps, std::size_t maxHits,
                                         std::size_t& scannedMB, ScanDiag* diag = nullptr) {
    std::vector<std::uintptr_t> found;
    std::vector<MemRegion> regions;
    if (!proc.enumRegions(regions)) return found;

    const std::uint64_t wantVptr = static_cast<std::uint64_t>(reader.scriptObjectVptr());
    const std::uint64_t wantNumVec = static_cast<std::uint64_t>(reader.numberVectorVptr());
    if (diag) diag->expectLen = reader.expectedRegisters();
    std::vector<unsigned char> buf;
    std::size_t bytes = 0;

    for (const auto& r : regions) {
        // AVM2 objects live on the writable heap.
        const bool writable =
            (r.protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0;
        if (!writable) continue;
        if (r.size < 0x40 || r.size > (256u << 20)) continue;

        buf.resize(r.size);
        if (!proc.readRaw(r.base, buf.data(), buf.size())) continue;
        bytes += r.size;

        for (std::size_t o = 0; o + 8 <= buf.size(); o += 8) {
            std::uint64_t q = 0;
            std::memcpy(&q, buf.data() + o, 8);
            if (q == wantNumVec && diag) {
                ++diag->numVec;
                std::uint32_t nlen = 0;
                if (reader.numberVectorLen(r.base + o, nlen)) ++diag->numVecHist[nlen];
            }
            if (q != wantVptr) continue;
            if (diag) ++diag->vptrHits;

            EntitySnapshot snap{};
            if (!reader.read(r.base + o, snap, diag)) continue;
            found.push_back(snap.object);
            snaps.push_back(snap);
            if (found.size() >= maxHits) {
                scannedMB = bytes / (1024 * 1024);
                return found;
            }
        }
    }
    scannedMB = bytes / (1024 * 1024);
    return found;
}

bool resolveAir(const Process& proc, const std::wstring& airModule, ModuleInfo& out) {
    if (proc.findModule(airModule, out)) return true;
    LOGE("AIR module not found: %s", strs::narrow(airModule).c_str());
    return false;
}

} // namespace

namespace {

constexpr std::size_t kMaxRegionBytes = std::size_t{256} * 1024 * 1024;

// Walks all writable heap regions, calls fn(address, value) for every 8-aligned qword.
template <class F>
std::size_t forEachQword(const Process& proc, F&& fn) {
    std::vector<MemRegion> regions;
    if (!proc.enumRegions(regions)) return 0;
    std::vector<unsigned char> buf;
    std::size_t bytes = 0;
    for (const auto& r : regions) {
        const bool writable =
            (r.protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0;
        if (!writable) continue;
        if (r.size < 0x40 || r.size > kMaxRegionBytes) continue;
        buf.resize(r.size);
        if (!proc.readRaw(r.base, buf.data(), buf.size())) continue;
        bytes += r.size;
        for (std::size_t o = 0; o + 8 <= buf.size(); o += 8) {
            std::uint64_t q = 0;
            std::memcpy(&q, buf.data() + o, 8);
            fn(r.base + o, q);
        }
    }
    return bytes / (1024 * 1024);
}

struct Holder {
    std::uintptr_t obj = 0;
    std::size_t off = 0;
};

// Finds holders that point to the given targets and are themselves ScriptObjects.
std::vector<Holder> findHolders(const Process& proc, const std::set<std::uintptr_t>& targets,
                                std::uintptr_t scriptVptr, const char* what) {
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> raw;  // (holder address, target)
    const std::size_t mb = forEachQword(proc, [&](std::uintptr_t addr, std::uint64_t q) {
        if (targets.count(static_cast<std::uintptr_t>(q))) {
            raw.emplace_back(addr, static_cast<std::uintptr_t>(q));
        }
    });
    std::printf("  %s: %zu MB scanned, %zu pointers found\n", what, mb, raw.size());
    // The holder's start: we find the object start by searching backwards from the address for a vptr.
    std::vector<Holder> out;
    for (const auto& [addr, tgt] : raw) {
        (void)tgt;
        for (std::size_t back = 0; back <= 0x800; back += 8) {
            if (back > addr) break;
            const std::uintptr_t cand = addr - back;
            const auto vptr = proc.read<std::uint64_t>(cand);
            if (!vptr) continue;
            if (static_cast<std::uintptr_t>(*vptr) == scriptVptr) {
                out.push_back(Holder{cand, back});
                break;
            }
        }
    }
    return out;
}

// Returns the most frequently seen value.
template <class T>
std::pair<T, std::size_t> consensus(const std::vector<T>& v) {
    std::map<T, std::size_t> c;
    for (const auto& x : v) ++c[x];
    T best{};
    std::size_t n = 0;
    for (const auto& [k, cnt] : c) {
        if (cnt > n) {
            n = cnt;
            best = k;
        }
    }
    return {best, n};
}

} // namespace

int runFindOffsets(const Process& proc, const std::wstring& airModule, double sampleSec) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout L{};
    const VectorOffsets V{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(L.rvaScriptObjectVptr);
    const std::uintptr_t numVecVptr = air.base + static_cast<std::uintptr_t>(L.rvaNumberVectorVptr);
    const auto secret = proc.read<std::uint32_t>(
        air.base + static_cast<std::uintptr_t>(L.rvaSmashSecret));
    if (!secret) {
        std::printf("could not read smash secret\n");
        return 1;
    }
    std::printf("\nAIR module: %s base=%s size=%zu\n", strs::narrow(air.name).c_str(),
                hexPtr(air.base).c_str(), air.size);
    std::printf("ScriptObject vptr = %s | Vector.<Number> vptr = %s | secret = 0x%X\n",
                hexPtr(scriptVptr).c_str(), hexPtr(numVecVptr).c_str(), *secret);
    std::printf("These three values come from the AIR runtime, they DO NOT CHANGE with game patches.\n");
    std::printf("Anchor: register file = a Vector.<Number> that CHANGES WITH MOVEMENT and carries\n");
    std::printf("plausible coordinates. NO ASSUMPTION is made about its length.\n\n");

    // 1) All verified Vector.<Number> objects (length free).
    std::printf("[1/5] searching for Vector.<Number> objects (smash cookie verified)\n");
    struct VecInfo {
        std::uintptr_t vec = 0;
        std::uint32_t len = 0;
        std::uintptr_t values = 0;
        std::vector<double> s1, s2;
        int finite = 0, inRange = 0, changed = 0;
    };
    std::vector<VecInfo> vecs;
    const std::size_t mb1 = forEachQword(proc, [&](std::uintptr_t addr, std::uint64_t q) {
        if (static_cast<std::uintptr_t>(q) != numVecVptr) return;
        const auto len = proc.read<std::uint32_t>(addr + V.length);
        if (!len || *len < 4 || *len > 256) return;
        const auto backing = proc.read<std::uint64_t>(addr + V.backing);
        if (!backing || !canonical(static_cast<std::uintptr_t>(*backing))) return;
        const auto cookie =
            proc.read<std::uint32_t>(static_cast<std::uintptr_t>(*backing) + V.backingCookie);
        if (!cookie || *cookie != (*secret ^ *len)) return;
        VecInfo vi;
        vi.vec = addr;
        vi.len = *len;
        vi.values = static_cast<std::uintptr_t>(*backing) + V.backingValues;
        vecs.push_back(vi);
    });
    std::printf("  %zu MB scanned, %zu verified vectors (length 4..256)\n", mb1, vecs.size());
    if (vecs.empty()) {
        std::printf("\nNo vectors at all.\n");
        return 1;
    }

    auto sample = [&](bool second) {
        for (auto& vi : vecs) {
            std::vector<double>& dst = second ? vi.s2 : vi.s1;
            dst.assign(vi.len, 0.0);
            std::vector<unsigned char> raw(static_cast<std::size_t>(vi.len) * 8, 0);
            if (!proc.readRaw(vi.values, raw.data(), raw.size())) continue;
            std::memcpy(dst.data(), raw.data(), raw.size());
        }
    };
    sample(false);
    std::printf("\n[2/5] waiting %.1f s -- SWITCH TO THE GAME NOW AND MOVE YOUR CHARACTER\n",
                sampleSec);
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(sampleSec * 1000.0)));
    sample(true);

    // 3) Scoring: finite, in a plausible range, and the number of CHANGED values.
    std::printf("\n[3/5] scoring: finite + plausible coordinate (|v| <= 20000) + changed\n");
    int anyChanged = 0;
    for (auto& vi : vecs) {
        for (std::uint32_t k = 0; k < vi.len; ++k) {
            const double a = vi.s1[k], b = vi.s2[k];
            if (!std::isfinite(a)) continue;
            ++vi.finite;
            if (std::fabs(a) <= 20000.0) ++vi.inRange;
            if (std::isfinite(b) && a != b && std::fabs(a) <= 20000.0 &&
                std::fabs(b) <= 20000.0) {
                ++vi.changed;
            }
        }
        if (vi.changed > 0) ++anyChanged;
    }
    std::printf("  vectors with changed values: %d / %zu\n", anyChanged, vecs.size());
    std::vector<const VecInfo*> rank;
    for (const auto& vi : vecs) {
        // Loose criterion: at least 2 finite values in the plausible range must have CHANGED.
        // The register file may also contain large values like speed/counters, so
        // the "all values plausible" condition is not required.
        if (vi.len >= 4 && vi.changed >= 2) rank.push_back(&vi);
    }
    if (rank.empty()) {
        // Diagnosis: show the most-changed vectors without looking at the range condition.
        std::vector<const VecInfo*> diag;
        for (const auto& vi : vecs) diag.push_back(&vi);
        std::sort(diag.begin(), diag.end(), [](const VecInfo* a, const VecInfo* b) {
            return a->changed > b->changed;
        });
        std::printf("  diagnosis -- top 5 most-changed vectors:\n");
        for (std::size_t i = 0; i < diag.size() && i < 5; ++i) {
            std::printf("    %s len=%-3u changed=%d finite=%d plausible=%d\n",
                        hexPtr(diag[i]->vec).c_str(), diag[i]->len, diag[i]->changed,
                        diag[i]->finite, diag[i]->inRange);
        }
    }
    std::sort(rank.begin(), rank.end(), [](const VecInfo* a, const VecInfo* b) {
        if (a->changed != b->changed) return a->changed > b->changed;
        return a->len > b->len;
    });
    std::printf("  candidate register files: %zu\n", rank.size());
    if (rank.empty()) {
        std::printf("\nNO vector that changes with movement and carries plausible coordinates.\n");
        std::printf("Either you are not in a match, or the character did not move at all during the wait.\n");
        std::printf("In a match, try again by walking and jumping with your character.\n");
        return 1;
    }
    const std::size_t show = rank.size() < 8 ? rank.size() : 8;
    for (std::size_t i = 0; i < show; ++i) {
        const VecInfo* vi = rank[i];
        std::printf("  %s len=%-3u changed=%-3d  first values:", hexPtr(vi->vec).c_str(), vi->len,
                    vi->changed);
        for (std::uint32_t k = 0; k < vi->len && k < 6; ++k) {
            std::printf(" [%u]=%.1f", k, vi->s1[k]);
        }
        std::printf("\n");
    }

    // 4) Backwards: the object holding the vector, then the object holding that.
    std::printf("\n[4/5] backward chain: vector -> holder -> Entity\n");
    std::set<std::uintptr_t> vecSet;
    for (std::size_t i = 0; i < show; ++i) vecSet.insert(rank[i]->vec);
    const auto lvl1 = findHolders(proc, vecSet, scriptVptr, "holder");
    if (lvl1.empty()) {
        std::printf("  no ScriptObject holding the vector found\n");
        return 1;
    }
    std::vector<std::size_t> l1off;
    std::set<std::uintptr_t> l1set;
    for (const auto& h : lvl1) {
        l1off.push_back(h.off);
        l1set.insert(h.obj);
    }
    const auto l1c = consensus(l1off);
    std::printf("  level 1: %zu objects, most common offset +0x%zX (%zu/%zu)  [old: storeVector 0x20]\n",
                l1set.size(), l1c.first, l1c.second, l1off.size());

    const auto lvl2 = findHolders(proc, l1set, scriptVptr, "Entity");
    std::vector<std::size_t> l2off;
    std::set<std::uintptr_t> l2set;
    for (const auto& h : lvl2) {
        l2off.push_back(h.off);
        l2set.insert(h.obj);
    }
    if (!lvl2.empty()) {
        const auto l2c = consensus(l2off);
        std::printf(
            "  level 2: %zu objects, most common offset +0x%zX (%zu/%zu)  [old: positionStore 0x2E0]\n",
            l2set.size(), l2c.first, l2c.second, l2off.size());
    } else {
        std::printf("  no level 2: the vector may be directly in the Entity\n");
    }

    // 5) Verification: can coordinates be read from each chain candidate.
    std::printf("\n[5/5] chain verification (are the coordinates read plausible)\n");
    for (const auto& h2 : lvl2) {
        const auto store = proc.read<std::uint64_t>(h2.obj + h2.off);
        if (!store) continue;
        bool printed = false;
        for (const auto& h1 : lvl1) {
            if (h1.obj != static_cast<std::uintptr_t>(*store)) continue;
            const auto vp = proc.read<std::uint64_t>(h1.obj + h1.off);
            if (!vp) continue;
            for (std::size_t i = 0; i < show; ++i) {
                if (rank[i]->vec != static_cast<std::uintptr_t>(*vp)) continue;
                std::printf("  Entity %s  +0x%zX -> store %s  +0x%zX -> vec len=%u\n",
                            hexPtr(h2.obj).c_str(), h2.off, hexPtr(h1.obj).c_str(), h1.off,
                            rank[i]->len);
                std::printf("    changed registers:");
                for (std::uint32_t k = 0; k < rank[i]->len; ++k) {
                    if (rank[i]->s1[k] != rank[i]->s2[k]) {
                        std::printf(" [%u] %.1f->%.1f", k, rank[i]->s1[k], rank[i]->s2[k]);
                    }
                }
                std::printf("\n");
                printed = true;
                break;
            }
            if (printed) break;
        }
    }

    // 6) game backref + off_local_entity: the real Game object is the one whose body has an offset
    // pointing to one of our Entities. It determines both together.
    std::set<std::uintptr_t> entSet;
    for (const auto& h2 : lvl2) {
        if (h2.off == consensus(l2off).first) entSet.insert(h2.obj);
    }
    if (entSet.size() >= 2) {
        std::printf("\n[6/6] game backref + off_local_entity\n");
        constexpr std::size_t kBody = 0x800;
        // Pointer fields that are the same in all Entities = Game candidates.
        std::vector<unsigned char> b0(kBody, 0);
        const std::uintptr_t first = *entSet.begin();
        if (proc.readRaw(first, b0.data(), b0.size())) {
            for (std::size_t o = 8; o + 8 <= kBody; o += 8) {
                std::uint64_t v = 0;
                std::memcpy(&v, b0.data() + o, 8);
                if (!canonical(static_cast<std::uintptr_t>(v))) continue;
                bool shared = true;
                for (const auto e : entSet) {
                    const auto q = proc.read<std::uint64_t>(e + o);
                    if (!q || *q != v) {
                        shared = false;
                        break;
                    }
                }
                if (!shared) continue;
                const auto vptr = proc.read<std::uint64_t>(static_cast<std::uintptr_t>(v));
                if (!vptr || static_cast<std::uintptr_t>(*vptr) != scriptVptr) continue;
                // Does this Game candidate's body have an offset pointing to our Entities?
                const std::uintptr_t game = static_cast<std::uintptr_t>(v);
                std::vector<unsigned char> gb(kBody, 0);
                if (!proc.readRaw(game, gb.data(), gb.size())) continue;
                for (std::size_t go = 8; go + 8 <= kBody; go += 8) {
                    std::uint64_t gv = 0;
                    std::memcpy(&gv, gb.data() + go, 8);
                    if (!entSet.count(static_cast<std::uintptr_t>(gv))) continue;
                    std::printf("  gameBackref +0x%-4zX -> %s | off_local_entity +0x%-4zX -> %s\n",
                                o, hexPtr(game).c_str(), go, hexPtr(static_cast<std::uintptr_t>(gv)).c_str());
                    std::printf("     [old build: gameBackref 0x518, off_local_entity in config]\n");
                }
            }
        }
    }

    std::printf("\n=== result ===\n");
    std::printf("The changing register indices are position (x/y) candidates: in the old build the\n");
    std::printf("posXRegister/posYRegister fields inside Entity held these indices.\n");
    std::printf("The remaining fields (state, dodge, stun, power, damage/health/bot) require event correlation:\n");
    std::printf("they are measured with probe entdiff / dodgewatch.\n");
    return 0;
}

// Position scanner for online matches. It ASSUMES NOTHING about the Entity chain (positionStore -> Vector.<Number>(32)):
// that structure does not form in an online match (measured: the number of 32-long register files
// stays the same as in the menu). Instead it does a classic "unknown value" scan: all 8-aligned doubles
// on the heap are scanned once, then the user first walks RIGHT then STOPS;
// the double that goes 1->2 and settles 2->3 is the X position the user controls. By searching backwards from the found
// address for a ScriptObject vptr, it works out which object's which slot it is in, and that object's body is dumped
// (so Y and other fields can be read by hand).
int runPosScan(const Process& proc, const std::wstring& airModule, double moveSec,
               double stillSec, double lo, double hi) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout AL{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(AL.rvaScriptObjectVptr);

    outf("\n=== POSITION SCAN (independent of the Entity chain) ===\n");
    outf("ALL 8-aligned doubles on the heap are scanned value-based.\n");
    outf("Range: %.1f <= |value| <= %.1f | move %.0f s, stand still %.0f s\n\n", lo, hi,
                moveSec, stillSec);

    std::vector<std::uintptr_t> addr;
    std::vector<double> v1;
    const std::size_t CAP = 24u * 1000u * 1000u;  // ~384 MB cap
    bool capped = false;
    outf("[1/4] full heap scan -- collecting double candidates in the range...\n");
    std::fflush(stdout);
    const std::size_t mb = forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        if (addr.size() >= CAP) {
            capped = true;
            return;
        }
        double d;
        std::memcpy(&d, &q, 8);
        if (!std::isfinite(d)) return;
        const double m = std::fabs(d);
        if (m < lo || m > hi) return;
        addr.push_back(a);
        v1.push_back(d);
    });
    outf("  %zu MB scanned, %zu candidate doubles%s\n", mb, addr.size(),
                capped ? " (HIT THE CAP: narrow the range)" : "");
    if (addr.empty()) {
        outf("No doubles in the range (outside a match or wrong range).\n");
        return 1;
    }

    auto resample = [&](std::vector<double>& out) {
        out.assign(addr.size(), 0.0);
        for (std::size_t i = 0; i < addr.size(); ++i) {
            const auto d = proc.read<double>(addr[i]);
            out[i] = d ? *d : std::nan("");
        }
    };

    // The user cannot see the screen; announce phase transitions by SOUND.
    // 1 beep = WALK RIGHT NOW | 2 beeps = STOP | 1 long low beep = DONE.
    outf("\n[2/4] (1 beep) for %.0f s  >>> WALK RIGHT ONLY <<<\n", moveSec);
    std::fflush(stdout);
    ::Beep(1100, 180);
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(moveSec * 1000.0)));
    std::vector<double> v2;
    resample(v2);

    outf("[3/4] (2 beeps) for %.0f s  >>> DO NOT MOVE AT ALL (STAND STILL) <<<\n", stillSec);
    std::fflush(stdout);
    ::Beep(1100, 160);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    ::Beep(1100, 160);
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(stillSec * 1000.0)));
    std::vector<double> v3;
    resample(v3);
    ::Beep(600, 450);  // done

    struct Cand {
        std::uintptr_t a;
        double a1, a2, a3, moved;
    };
    std::vector<Cand> cands;
    for (std::size_t i = 0; i < addr.size(); ++i) {
        const double d1 = v1[i], d2 = v2[i], d3 = v3[i];
        if (!std::isfinite(d1) || !std::isfinite(d2) || !std::isfinite(d3)) continue;
        // The end must also stay in the LIVE coordinate range: buffers freed in the menu
        // go value -> 0 -> 0 and produce false positives; eliminate those.
        if (std::fabs(d1) < lo || std::fabs(d1) > hi) continue;
        if (std::fabs(d2) < lo || std::fabs(d2) > hi) continue;
        if (std::fabs(d3) < lo || std::fabs(d3) > hi) continue;
        const double movedAbs = std::fabs(d2 - d1);
        const double stillAbs = std::fabs(d3 - d2);
        if (movedAbs < 20.0) continue;                      // moved at least 20 units with movement
        if (stillAbs > movedAbs * 0.15 + 2.0) continue;     // nearly settled when stopped
        cands.push_back({addr[i], d1, d2, d3, movedAbs});
    }
    std::sort(cands.begin(), cands.end(),
              [](const Cand& a, const Cand& b) { return a.moved > b.moved; });
    outf("\n[4/4] user-controlled double candidates: %zu\n", cands.size());
    if (cands.empty()) {
        outf("NO double that changes with movement and settles on stopping.\n");
        outf("Make sure you are in a match and walked RIGHT ONLY in phase 2.\n");
        return 1;
    }
    // Classify each candidate by its CONTAINER: in a ScriptObject body (a real AS3 slot,
    // stable) or in a ByteArray/rollback buffer (address changes every match).
    // AS3 slot candidates are far more valuable: report those first, with a full body dump.
    auto containObj = [&](std::uintptr_t caddr, std::size_t& offOut) -> std::uintptr_t {
        for (std::size_t back = 0; back <= 0x2000; back += 8) {
            if (back > caddr) break;
            const std::uintptr_t obj = caddr - back;
            const auto vp = proc.read<std::uint64_t>(obj);
            if (vp && static_cast<std::uintptr_t>(*vp) == scriptVptr) {
                offOut = back;
                return obj;
            }
        }
        return 0;
    };

    const std::size_t traceN = cands.size() < 150 ? cands.size() : 150;
    struct ObjHit {
        std::uintptr_t caddr, obj;
        std::size_t off;
        double v1, v2, v3;
    };
    std::vector<ObjHit> objHits;
    std::size_t bufCount = 0;
    for (std::size_t i = 0; i < traceN; ++i) {
        std::size_t off = 0;
        const std::uintptr_t obj = containObj(cands[i].a, off);
        if (obj) {
            objHits.push_back({cands[i].a, obj, off, cands[i].a1, cands[i].a2, cands[i].a3});
        } else {
            ++bufCount;
        }
    }

    outf("\n[4/4] %zu user-controlled doubles | first %zu tracked: %zu AS3-slot, %zu buffer\n",
         cands.size(), traceN, objHits.size(), bufCount);

    // --- v3 (stop value) clusters: a real coordinate shows up in many rollback buffers
    //     with the same stop value. The most populated stop values are the real position candidates.
    std::map<long long, std::size_t> restClusters;
    for (const auto& c : cands) restClusters[static_cast<long long>(c.a3 + (c.a3 < 0 ? -0.5 : 0.5))]++;
    std::vector<std::pair<long long, std::size_t>> rc(restClusters.begin(), restClusters.end());
    std::sort(rc.begin(), rc.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    outf("  stop-value clusters (value x how many addresses): ");
    for (std::size_t i = 0; i < rc.size() && i < 10; ++i) outf("%lldx%zu ", rc[i].first, rc[i].second);
    outf("\n");

    // --- AS3-slot candidates (most valuable): with a body dump ---
    if (!objHits.empty()) {
        outf("\n[AS3-SLOT candidates] (stable: object + offset, X may be here)\n");
        const std::size_t showObj = objHits.size() < 16 ? objHits.size() : 16;
        for (std::size_t i = 0; i < showObj; ++i) {
            const auto& h = objHits[i];
            const auto cvp = proc.read<std::uint64_t>(h.obj);
            outf("  object %s (vptr %s) +0x%zX = %.1f->%.1f->%.1f\n", hexPtr(h.obj).c_str(),
                 hexPtr(cvp ? static_cast<std::uintptr_t>(*cvp) : 0).c_str(), h.off, h.v1, h.v2, h.v3);
            const std::size_t from = h.off >= 0x30 ? h.off - 0x30 : 0;
            for (std::size_t o = from; o <= h.off + 0x30; o += 8) {
                const auto dd = proc.read<double>(h.obj + o);
                if (!dd || !std::isfinite(*dd) || std::fabs(*dd) > hi) continue;
                outf("      +0x%-4zX = %.2f%s\n", o, *dd, o == h.off ? "  <- X" : "");
            }
        }
    } else {
        outf("\n[AS3-SLOT candidates] NONE: online position is only in rollback buffers.\n");
    }

    // --- Cleanest 'walked right, stopped' candidates (even if buffer): v2~v3 and large movement.
    outf("\n[CLEANEST walk-right candidates] (stable stop: |v3-v2|<5)\n");
    std::size_t shown = 0;
    for (const auto& c : cands) {
        if (std::fabs(c.a3 - c.a2) >= 5.0) continue;
        std::size_t off = 0;
        const std::uintptr_t obj = containObj(c.a, off);
        outf("  %s  %.1f->%.1f->%.1f  %s\n", hexPtr(c.a).c_str(), c.a1, c.a2, c.a3,
             obj ? "[AS3 slot]" : "[buffer]");
        if (++shown >= 24) break;
    }

    outf("\nNext: the most populated stop-value = X. If there is an AS3-slot candidate, use it;\n");
    outf("otherwise the buffer's owner (rollback state manager) has to be found.\n");
    return 0;
}

// Scan that does NOT REQUIRE sync/stopping: just move around while watching.
// Every double in the range is tracked; one that always stays in range and moves a lot = position candidate.
// In an online match there is no need to go AFK and die, sync to beeps, or stand still.
int runPosWatch(const Process& proc, const std::wstring& airModule, double watchSec,
                double lo, double hi) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout AL{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(AL.rvaScriptObjectVptr);

    outf("\n=== CHAOS POSITION SCAN (needs no sync/stopping) ===\n");
    outf("Doubles in the range are watched for %.1f s; one that moves a lot and always stays in range = position.\n", watchSec);
    outf("Just MOVE AROUND (walk left-right, jump). No need to stop/sync.\n");
    outf("Range: %.1f <= |value| <= %.1f\n\n", lo, hi);

    std::vector<std::uintptr_t> addr;
    const std::size_t CAP = 24u * 1000u * 1000u;
    bool capped = false;
    outf("[1/3] full heap scan -- collecting candidates...\n");
    std::fflush(stdout);
    const std::size_t mb = forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        if (addr.size() >= CAP) {
            capped = true;
            return;
        }
        double d;
        std::memcpy(&d, &q, 8);
        if (!std::isfinite(d)) return;
        const double m = std::fabs(d);
        if (m < lo || m > hi) return;
        addr.push_back(a);
    });
    outf("  %zu MB scanned, %zu candidate doubles%s\n", mb, addr.size(), capped ? " (CAP)" : "");
    if (addr.empty()) {
        outf("No doubles in the range (outside a match?).\n");
        return 1;
    }

    struct Stat {
        double prev, mn, mx, totalVar;
        int valid;
        bool prevValid;
    };
    std::vector<Stat> st(addr.size());
    for (std::size_t i = 0; i < addr.size(); ++i) {
        const auto d = proc.read<double>(addr[i]);
        const double v = d ? *d : 0.0;
        const bool ok = d && std::isfinite(v) && std::fabs(v) >= lo && std::fabs(v) <= hi;
        st[i].prev = v;
        st[i].totalVar = 0.0;
        st[i].prevValid = ok;
        st[i].valid = ok ? 1 : 0;
        st[i].mn = ok ? v : 1e300;
        st[i].mx = ok ? v : -1e300;
    }

    const int hz = 5;
    const int N = static_cast<int>(watchSec * hz);
    outf("\n[2/3] (1 beep) %.1f s watching -- MOVE AROUND NOW!\n", watchSec);
    std::fflush(stdout);
    ::Beep(1200, 150);
    for (int s = 0; s < N; ++s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000 / hz));
        for (std::size_t i = 0; i < addr.size(); ++i) {
            const auto d = proc.read<double>(addr[i]);
            const bool ok = d && std::isfinite(*d) && std::fabs(*d) >= lo && std::fabs(*d) <= hi;
            if (!ok) {
                st[i].prevValid = false;  // this sample is invalid, but we do not eliminate the candidate
                continue;
            }
            const double v = *d;
            if (st[i].prevValid) st[i].totalVar += std::fabs(v - st[i].prev);
            st[i].prev = v;
            st[i].prevValid = true;
            if (v < st[i].mn) st[i].mn = v;
            if (v > st[i].mx) st[i].mx = v;
            ++st[i].valid;
        }
    }
    ::Beep(600, 400);
    outf("[3/3] watching finished (%d samples), analyzing...\n", N);

    auto containObj = [&](std::uintptr_t caddr, std::size_t& offOut) -> std::uintptr_t {
        for (std::size_t back = 0; back <= 0x2000; back += 8) {
            if (back > caddr) break;
            const std::uintptr_t obj = caddr - back;
            const auto vp = proc.read<std::uint64_t>(obj);
            if (vp && static_cast<std::uintptr_t>(*vp) == scriptVptr) {
                offOut = back;
                return obj;
            }
        }
        return 0;
    };

    struct Cand {
        std::uintptr_t a;
        double tv, mn, mx;
    };
    std::vector<Cand> cands;
    const int minValid = N / 2 > 1 ? N / 2 : 1;  // catch it even on death/end mid-match
    for (std::size_t i = 0; i < addr.size(); ++i) {
        if (st[i].valid < minValid) continue;        // read live for most of the watch
        if (st[i].totalVar < 60.0) continue;         // significant movement
        if (st[i].mx - st[i].mn < 30.0) continue;    // real displacement
        cands.push_back({addr[i], st[i].totalVar, st[i].mn, st[i].mx});
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.tv > b.tv; });
    outf("\n%zu moving position candidates (always in range + changing a lot).\n", cands.size());
    if (cands.empty()) {
        outf("No double both stayed in range and moved a lot.\n");
        outf("Make sure you are in a match and moved during the watch.\n");
        return 1;
    }

    const std::size_t traceN = cands.size() < 200 ? cands.size() : 200;
    struct ObjHit {
        std::uintptr_t a, obj;
        std::size_t off;
        double tv, mn, mx;
    };
    std::vector<ObjHit> objHits;
    std::size_t bufCount = 0;
    for (std::size_t i = 0; i < traceN; ++i) {
        std::size_t off = 0;
        const std::uintptr_t obj = containObj(cands[i].a, off);
        if (obj)
            objHits.push_back({cands[i].a, obj, off, cands[i].tv, cands[i].mn, cands[i].mx});
        else
            ++bufCount;
    }
    outf("first %zu tracked: %zu AS3-slot, %zu buffer\n", traceN, objHits.size(), bufCount);

    if (!objHits.empty()) {
        outf("\n[AS3-SLOT position candidates] (STABLE: object vptr + offset, can go into the read path)\n");
        const std::size_t show = objHits.size() < 24 ? objHits.size() : 24;
        for (std::size_t i = 0; i < show; ++i) {
            const auto& h = objHits[i];
            const auto cvp = proc.read<std::uint64_t>(h.obj);
            outf("  object %s (vptr %s) +0x%zX | movement=%.0f range=[%.0f..%.0f]\n",
                 hexPtr(h.obj).c_str(),
                 hexPtr(cvp ? static_cast<std::uintptr_t>(*cvp) : 0).c_str(), h.off, h.tv, h.mn,
                 h.mx);
        }
        outf("\n-> Online position is in an AS3 slot. The most repeated (vptr,offset) = read path.\n");
    } else {
        outf("\n[AS3-SLOT candidates] NONE: online position is only in rollback buffers.\n");
        outf("Most-moving buffer candidates:\n");
        const std::size_t show = cands.size() < 24 ? cands.size() : 24;
        for (std::size_t i = 0; i < show; ++i)
            outf("  %s | movement=%.0f range=[%.0f..%.0f]\n", hexPtr(cands[i].a).c_str(),
                 cands[i].tv, cands[i].mn, cands[i].mx);
        outf("\n-> The buffer's owner (rollback state manager) has to be found.\n");
    }

    // ---- DEEP INSPECTION: most-moving candidate = read path hint ----
    const std::uintptr_t top = cands[0].a;
    outf("\n[DEEP] top=%s movement=%.0f range=[%.0f..%.0f]\n", hexPtr(top).c_str(), cands[0].tv,
         cands[0].mn, cands[0].mx);

    // (a) search backwards from top for an Entity-like object (vptr + plausible id/team)
    outf("[DEEP-a] Entity-like object backwards from top (vptr+id+team):\n");
    {
        bool found = false;
        for (std::size_t back = 0; back <= 0x3000 && back <= top; back += 8) {
            const std::uintptr_t o = top - back;
            const auto vp = proc.read<std::uint64_t>(o);
            if (!vp || static_cast<std::uintptr_t>(*vp) != scriptVptr) continue;
            const auto id = proc.read<std::int32_t>(o + 0x25C);
            const auto team = proc.read<std::int32_t>(o + 0x1A4);
            const auto state = proc.read<std::int32_t>(o + 0x258);
            const bool entityLike =
                id && *id != 0 && std::abs(*id) < 100000 && team && *team >= 0 && *team <= 8;
            if (entityLike) {
                outf("   Entity? object=%s +0x%zX | id=%d team=%d state=%d\n", hexPtr(o).c_str(), back,
                     *id, *team, state ? *state : 0);
                found = true;
            }
        }
        if (!found) outf("   (no Entity-like object within 0x3000 behind -> top is in a raw rollback buffer)\n");
    }

    // (b) position-range doubles around top: frame structure / stride becomes visible
    outf("[DEEP-b] position-range doubles around top (offset relative to top):\n");
    {
        std::size_t shown = 0;
        for (long long off = -0x1800; off <= 0x1800 && shown < 140; off += 8) {
            const long long aa = static_cast<long long>(top) + off;
            if (aa < 0) continue;
            const auto d = proc.read<double>(static_cast<std::uintptr_t>(aa));
            if (!d || !std::isfinite(*d)) continue;
            const double m = std::fabs(*d);
            if (m < lo || m > hi) continue;
            outf("   top%+6lld = %.1f\n", off, *d);
            ++shown;
        }
    }

    // (c) qwords pointing to the top buffer; which of them are inside an Entity object?
    //     an Entity -> buffer -> position chain means a stable read path.
    const std::uintptr_t loP = top > 0x8000 ? top - 0x8000 : 0;
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> refs;  // (pointer location R, target P)
    forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        const std::uintptr_t p = static_cast<std::uintptr_t>(q);
        if (p >= loP && p <= top + 0x100 && refs.size() < 600) refs.push_back({a, p});
    });
    outf("[DEEP-c] %zu pointers to the top buffer. Entity-owned ones:\n", refs.size());
    std::size_t entShown = 0;
    for (const auto& r : refs) {
        for (std::size_t back = 0; back <= 0x800 && back <= r.first; back += 8) {
            const std::uintptr_t o = r.first - back;
            const auto vp = proc.read<std::uint64_t>(o);
            if (!vp || static_cast<std::uintptr_t>(*vp) != scriptVptr) continue;
            const auto id = proc.read<std::int32_t>(o + 0x25C);
            const auto team = proc.read<std::int32_t>(o + 0x1A4);
            if (id && *id != 0 && std::abs(*id) < 100000 && team && *team >= 0 && *team <= 8) {
                outf("   Entity(id=%d team=%d) object=%s +0x%zX -> target %s ; position=target+%lld\n",
                     *id, *team, hexPtr(o).c_str(), r.first - o, hexPtr(r.second).c_str(),
                     static_cast<long long>(top) - static_cast<long long>(r.second));
                ++entShown;
                break;
            }
        }
        if (entShown >= 24) break;
    }
    if (entShown == 0) {
        outf("   (NONE of the pointers to top are inside an Entity -> a manager range is needed)\n");
        std::size_t shown = 0;
        for (const auto& r : refs) {
            if (shown >= 12) break;
            outf("   raw pointer @ %s -> %s (top-%lld)\n", hexPtr(r.first).c_str(),
                 hexPtr(r.second).c_str(),
                 static_cast<long long>(top) - static_cast<long long>(r.second));
            ++shown;
        }
    }

    return 0;
}

// LIVE-verifies the online position read path: loose Entity finder (vptr+id+team, the offline
// position vector is NOT REQUIRED) + Entity+entOff -> state buffer -> buffer+posOff = position.
// DEEP-c finding: entOff=0x780, posOff=0x1568. On each sample it prints the pointer and the doubles around it;
// you can see which one follows the movement (x/y separation). entOff/posOff are flags.
int runPosOnline(const Process& proc, const std::wstring& airModule, double watchSec,
                 std::size_t entOff, std::size_t posOff) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout AL{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(AL.rvaScriptObjectVptr);

    outf("\n=== ONLINE POSITION PATH LIVE VERIFICATION ===\n");
    outf("Entity+0x%zX -> buffer ; position = buffer+0x%zX. Watched for %.1f s.\n", entOff, posOff, watchSec);
    outf("MOVE THE CHARACTER NOW (left-right, jump).\n\n");

    struct Ent {
        std::uintptr_t obj;
        std::int32_t id, team, state;
        std::uintptr_t ptr;  // Entity+entOff pointer (first read)
    };
    std::vector<Ent> ents;
    outf("[1/2] loose Entity scan (vptr+id+team)...\n");
    std::fflush(stdout);
    forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        if (static_cast<std::uintptr_t>(q) != scriptVptr) return;
        if (ents.size() >= 64) return;
        const auto id = proc.read<std::int32_t>(a + 0x25C);
        const auto team = proc.read<std::int32_t>(a + 0x1A4);
        if (!id || *id == 0 || std::abs(*id) >= 100000) return;
        if (!team || *team < 0 || *team > 8) return;
        const auto state = proc.read<std::int32_t>(a + 0x258);
        const auto ptr = proc.read<std::uint64_t>(a + entOff);
        const std::uintptr_t p = ptr ? static_cast<std::uintptr_t>(*ptr) : 0;
        ents.push_back({a, *id, *team, state ? *state : 0,
                        (p >= 0x10000 && p < 0x7FFFFFFFFFFF) ? p : 0});
    });
    outf("  %zu loose Entities found.\n", ents.size());
    if (ents.empty()) {
        outf("  (no Entity -> outside a match? or the id/team offsets changed)\n");
        return 1;
    }
    // Put those with a valid entOff pointer first; track at most 6 of them.
    std::vector<Ent> watch;
    for (const auto& e : ents)
        if (e.ptr) watch.push_back(e);
    outf("  entOff pointer valid: %zu Entities.\n", watch.size());
    for (const auto& e : watch)
        outf("   Entity id=%d team=%d state=%d object=%s ptr=%s\n", e.id, e.team, e.state,
             hexPtr(e.obj).c_str(), hexPtr(e.ptr).c_str());
    if (watch.empty()) {
        outf("  (no Entity+0x%zX is a valid pointer -> entOff may be wrong)\n", entOff);
        return 1;
    }
    if (watch.size() > 6) watch.resize(6);

    outf("\n[2/2] LIVE watch started -- MOVE AROUND!\n");
    ::Beep(1200, 150);
    const int hz = 8;
    const int N = static_cast<int>(watchSec * hz);
    // try a few offsets around posOff (x and y may be neighbors)
    const long long rel[] = {-16, -8, 0, 8, 16, 24};
    for (int s = 0; s < N; ++s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000 / hz));
        for (std::size_t k = 0; k < watch.size(); ++k) {
            // re-read the pointer on EVERY sample: catches rollback buffer swaps
            const auto pv = proc.read<std::uint64_t>(watch[k].obj + entOff);
            const std::uintptr_t p = pv ? static_cast<std::uintptr_t>(*pv) : 0;
            if (!p) {
                outf("  [t%02d] id=%d ptr=NULL\n", s, watch[k].id);
                continue;
            }
            char line[256];
            int n = std::snprintf(line, sizeof(line), "  [t%02d] id=%d ptr=%s", s, watch[k].id,
                                  hexPtr(p).c_str());
            for (long long r : rel) {
                const auto d = proc.read<double>(p + posOff + r);
                if (d && std::isfinite(*d))
                    n += std::snprintf(line + n, sizeof(line) - n, " @%+lld=%.1f", r, *d);
                else
                    n += std::snprintf(line + n, sizeof(line) - n, " @%+lld=--", r);
            }
            outf("%s\n", line);
        }
        std::fflush(stdout);
    }
    outf("\n-> The column that follows my movement properly = x or y. That is the (entOff,posOff+r) read path.\n");
    return 0;
}

// Online position may be in the register vectors (32-long
// Number vector) even if the Entity->store->vector chain is broken. This probe finds ALL verified Number vectors on the heap (with cookie,
// no false matches), watches the register values LIVE; the index that follows movement =
// posX/posY. This pins down which vector and which index holds the online position.
int runVecWatch(const Process& proc, const std::wstring& airModule, double watchSec,
                std::uint32_t wantLen) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        outf("reader not ready: %s\n", reader.error().c_str());
        return 1;
    }
    const std::uint64_t wantVptr = static_cast<std::uint64_t>(reader.numberVectorVptr());

    outf("\n=== REGISTER VECTOR LIVE WATCH (online position) ===\n");
    outf("Verified %u-long Number vectors are watched; the moving index = position. %.1f s.\n",
         wantLen, watchSec);
    outf("MOVE AROUND NOW (left-right, jump).\n\n");

    struct Vec {
        std::uintptr_t obj, values;
        std::uint32_t len;
    };
    std::vector<Vec> vecs;
    outf("[1/2] Number vector scan (vptr+cookie)...\n");
    std::fflush(stdout);
    forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        if (q != wantVptr || vecs.size() >= 512) return;
        std::uintptr_t values = 0;
        std::uint32_t len = 0;
        if (!reader.vectorValues(a, values, len)) return;
        if (wantLen && len != wantLen) return;
        if (len < 4 || len > 4096) return;
        vecs.push_back({a, values, len});
    });
    outf("  %zu verified %u-long vectors.\n", vecs.size(), wantLen);
    if (vecs.empty()) {
        outf("  (none -> outside a match or no register file of this length)\n");
        return 1;
    }

    const int nreg = static_cast<int>(wantLen ? wantLen : 32);
    const int regCap = nreg > 48 ? 48 : nreg;
    struct RStat {
        double prev, mn, mx, tv;
        bool prevOk;
    };
    std::vector<std::vector<RStat>> st(vecs.size(), std::vector<RStat>(regCap));
    auto sample = [&](bool first) {
        for (std::size_t v = 0; v < vecs.size(); ++v) {
            for (int i = 0; i < regCap; ++i) {
                const auto d = proc.read<double>(vecs[v].values + static_cast<std::uintptr_t>(i) * 8);
                const bool ok = d && std::isfinite(*d);
                auto& s = st[v][i];
                if (first) {
                    s.prev = ok ? *d : 0.0;
                    s.mn = ok ? *d : 1e300;
                    s.mx = ok ? *d : -1e300;
                    s.tv = 0.0;
                    s.prevOk = ok;
                    continue;
                }
                if (!ok) {
                    s.prevOk = false;
                    continue;
                }
                if (s.prevOk) s.tv += std::fabs(*d - s.prev);
                s.prev = *d;
                if (*d < s.mn) s.mn = *d;
                if (*d > s.mx) s.mx = *d;
                s.prevOk = true;
            }
        }
    };
    sample(true);
    outf("\n[2/2] LIVE watch started -- MOVE AROUND!\n");
    std::fflush(stdout);
    ::Beep(1200, 150);
    const int hz = 8;
    const int N = static_cast<int>(watchSec * hz);
    for (int s = 0; s < N; ++s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000 / hz));
        sample(false);
    }

    // Report vectors that have moving (high tv) indices.
    struct Hit {
        std::uintptr_t obj;
        int idx;
        double tv, mn, mx;
    };
    std::vector<Hit> hits;
    for (std::size_t v = 0; v < vecs.size(); ++v) {
        for (int i = 0; i < regCap; ++i) {
            const auto& s = st[v][i];
            if (s.tv < 50.0) continue;  // significant movement
            if (s.mx - s.mn < 20.0) continue;
            hits.push_back({vecs[v].obj, i, s.tv, s.mn, s.mx});
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.tv > b.tv; });
    outf("\n%zu moving registers found (tv>50). Most-moving ones:\n", hits.size());
    const std::size_t show = hits.size() < 40 ? hits.size() : 40;
    for (std::size_t i = 0; i < show; ++i)
        outf("  vector=%s reg[%d] movement=%.0f range=[%.1f..%.1f]\n", hexPtr(hits[i].obj).c_str(),
             hits[i].idx, hits[i].tv, hits[i].mn, hits[i].mx);

    // More than two moving indices in the same vector = position/speed register file. Summarize such vectors:
    // which vector has how many moving indices, which ones (4/5 were posX/posY offline).
    std::map<std::uintptr_t, std::vector<int>> byVec;
    for (const auto& h : hits) byVec[h.obj].push_back(h.idx);
    outf("\nMoving indices per vector (>=2 = candidate register file):\n");
    for (const auto& [obj, idxs] : byVec) {
        if (idxs.size() < 2) continue;
        char line[256];
        int n = std::snprintf(line, sizeof(line), "  %s: ", hexPtr(obj).c_str());
        for (int ix : idxs) n += std::snprintf(line + n, sizeof(line) - n, "reg[%d] ", ix);
        outf("%s\n", line);
    }
    outf("\n-> The index that follows movement = posX/posY. Find the Entity holding the vector and the read path is built.\n");
    return 0;
}

// INPUT-CORRELATED POSITION ACQUISITION: there is no stable pointer path online, but addresses are constant WITHIN
// a match. The bot knows its own SendInput movement -> push right (X should increase) then push left
// (X should decrease) to narrow moving double candidates down to its own X position. Fast thanks to region-based bulk
// reading (one shared buffer). The game must be IN THE FOREGROUND. Core logic to be moved into the bot.
int runPosCorr(const Process& proc, const std::wstring& airModule, double lo, double hi,
               int vkLeft, int vkRight, int vkUp, double moveMs, int liveSec) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;

    outf("\n=== INPUT-CORRELATED POSITION ACQUISITION (poscorr) ===\n");
    outf("The game must be IN THE FOREGROUND (SendInput). The probe sends its own movement; DO NOT TOUCH.\n");
    outf("vkLeft=0x%02X vkRight=0x%02X vkUp=0x%02X moveMs=%.0f range=[%.0f..%.0f]\n\n", vkLeft,
         vkRight, vkUp, moveMs, lo, hi);
    if (!vkLeft || !vkRight) {
        outf("ERROR: movement keys (vkLeft/vkRight) are 0 -> could not read bhKeybinds.sol.\n");
        return 1;
    }

    struct Reg {
        std::uintptr_t base;
        std::size_t size;
        std::vector<std::uint32_t> offs;
        std::vector<double> val;
    };
    std::vector<Reg> regs;
    std::vector<MemRegion> mrs;
    if (!proc.enumRegions(mrs)) {
        outf("no regions\n");
        return 1;
    }
    std::vector<unsigned char> tmp;  // one shared buffer for all regions
    std::size_t total = 0;
    outf("[1] candidate collection (full heap)...\n");
    std::fflush(stdout);
    for (const auto& r : mrs) {
        const bool writable =
            (r.protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0;
        if (!writable || r.size < 0x40 || r.size > (256u << 20)) continue;
        tmp.resize(r.size);
        if (!proc.readRaw(r.base, tmp.data(), tmp.size())) continue;
        Reg rg;
        rg.base = r.base;
        rg.size = r.size;
        for (std::size_t o = 0; o + 8 <= tmp.size(); o += 8) {
            double d;
            std::memcpy(&d, tmp.data() + o, 8);
            if (!std::isfinite(d)) continue;
            const double m = std::fabs(d);
            if (m < lo || m > hi) continue;
            rg.offs.push_back(static_cast<std::uint32_t>(o));
            rg.val.push_back(d);
        }
        if (!rg.offs.empty()) {
            total += rg.offs.size();
            regs.push_back(std::move(rg));
        }
    }
    outf("  %zu candidate doubles (%zu regions).\n", total, regs.size());
    if (total == 0) return 1;

    auto hold = [&](int vk, double ms) {
        input::sendKey(static_cast<std::uint16_t>(vk), true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(ms)));
        input::sendKey(static_cast<std::uint16_t>(vk), false);
    };
    // Reads the current values of a region into tmp and pulls from the candidate offsets.
    auto refresh = [&](Reg& rg) {
        tmp.resize(rg.size);
        if (!proc.readRaw(rg.base, tmp.data(), tmp.size())) return false;
        for (std::size_t i = 0; i < rg.offs.size(); ++i)
            std::memcpy(&rg.val[i], tmp.data() + rg.offs[i], 8);
        return true;
    };

    const double MINMOVE = 15.0;
    // This is the key trick that separates SPEED from position: release the movement, then wait BEFORE reading. Speed
    // returns to ~0 (the delta disappears), position is persistent (the delta stays). This eliminates speed candidates.
    const int settleMs = 220;
    // Coarse cut: keep candidates that increase in one RIGHT pass (after release+wait) (fast, region-based).
    auto coarseRight = [&]() {
        for (auto& rg : regs)
            if (!rg.offs.empty()) refresh(rg);
        hold(vkRight, moveMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(settleMs));
        std::size_t kept = 0;
        for (auto& rg : regs) {
            if (rg.offs.empty()) continue;
            tmp.resize(rg.size);
            if (!proc.readRaw(rg.base, tmp.data(), tmp.size())) {
                rg.offs.clear();
                rg.val.clear();
                continue;
            }
            std::vector<std::uint32_t> no;
            std::vector<double> nv;
            for (std::size_t i = 0; i < rg.offs.size(); ++i) {
                double c;
                std::memcpy(&c, tmp.data() + rg.offs[i], 8);
                if (!std::isfinite(c) || std::fabs(c) < lo || std::fabs(c) > hi) continue;
                if (c - rg.val[i] >= MINMOVE) {
                    no.push_back(rg.offs[i]);
                    nv.push_back(c);
                }
            }
            rg.offs.swap(no);
            rg.val.swap(nv);
            kept += rg.offs.size();
        }
        return kept;
    };
    outf("[2] correlation: coarse cut (right)...\n");
    std::fflush(stdout);
    const std::size_t coarse = coarseRight();
    outf("  coarse right -> %zu candidates\n", coarse);

    struct Cand {
        std::uintptr_t addr;
        double val, score;
        int rp, lp;
    };
    std::vector<Cand> cs;
    for (auto& rg : regs)
        for (std::size_t i = 0; i < rg.offs.size(); ++i)
            cs.push_back({rg.base + rg.offs[i], rg.val[i], 0.0, 0, 0});
    if (cs.empty()) {
        outf("  (coarse cut 0 -> I was not on the ground / game not in the foreground / move too short)\n");
        return 1;
    }

    // Scoring: several L/R passes; moving in the correct direction accumulates score (tolerates a single bad pass).
    // for my X: +delta on right, -delta on left -> sign*delta always +; uncorrelated (opponent/noise) ~0.
    auto scorePass = [&](int vk, int sign, const char* ad) {
        std::vector<double> prev(cs.size());
        for (std::size_t i = 0; i < cs.size(); ++i) {
            const auto d = proc.read<double>(cs[i].addr);
            prev[i] = d ? *d : cs[i].val;
        }
        hold(vk, moveMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(settleMs));
        for (std::size_t i = 0; i < cs.size(); ++i) {
            const auto d = proc.read<double>(cs[i].addr);
            if (!d || !std::isfinite(*d)) continue;
            const double delta = *d - prev[i];
            cs[i].val = *d;
            cs[i].score += sign * delta;
            if (sign > 0 && delta >= MINMOVE) cs[i].rp++;
            if (sign < 0 && delta <= -MINMOVE) cs[i].lp++;
        }
        outf("  score pass %s finished\n", ad);
        std::fflush(stdout);
    };
    scorePass(vkLeft, -1, "left");
    scorePass(vkRight, +1, "right");
    scorePass(vkLeft, -1, "left");
    scorePass(vkRight, +1, "right");

    std::sort(cs.begin(), cs.end(), [](const Cand& a, const Cand& b) { return a.score > b.score; });
    outf("[3] scored candidates (high score = own X; rp/lp = number of correct-direction passes):\n");
    std::size_t shown = 0;
    std::vector<Cand> good;
    for (auto& c : cs) {
        if (c.rp >= 1 && c.lp >= 1) {
            good.push_back(c);
            if (shown < 25) {
                outf("  %s = %.1f score=%.0f rp=%d lp=%d\n", hexPtr(c.addr).c_str(), c.val, c.score,
                     c.rp, c.lp);
                ++shown;
            }
        }
    }
    if (good.empty()) {
        outf("  (no candidate consistent in the correct direction -> adjust move/range)\n");
        return 1;
    }

    // [4] Watch the best candidates LIVE: each loop RIGHT then LEFT. Real X: R>L consistent, stays in range,
    // moves plausibly (a speed value jumps out of range/inconsistent). This separates position from speed.
    const std::size_t topN = good.size() < 10 ? good.size() : 10;
    outf("\n[4] best %zu candidates live (%d loops): R>L consistent + staying in range = X.\n", topN, liveSec);
    std::vector<int> okCount(topN, 0), rangeBad(topN, 0);
    for (int s = 0; s < liveSec; ++s) {
        hold(vkRight, 240);
        std::this_thread::sleep_for(std::chrono::milliseconds(settleMs));
        std::vector<double> rv(topN);
        for (std::size_t i = 0; i < topN; ++i) {
            const auto d = proc.read<double>(good[i].addr);
            rv[i] = d ? *d : std::nan("");
        }
        hold(vkLeft, 240);
        std::this_thread::sleep_for(std::chrono::milliseconds(settleMs));
        std::vector<double> lv(topN);
        for (std::size_t i = 0; i < topN; ++i) {
            const auto d = proc.read<double>(good[i].addr);
            lv[i] = d ? *d : std::nan("");
        }
        for (std::size_t i = 0; i < topN; ++i) {
            const bool inR = std::isfinite(rv[i]) && std::isfinite(lv[i]) &&
                             std::fabs(rv[i]) <= hi && std::fabs(lv[i]) <= hi;
            if (!inR) rangeBad[i]++;
            if (inR && rv[i] - lv[i] >= MINMOVE) okCount[i]++;
            outf("  [t%02d] %s R=%.0f L=%.0f d=%.0f%s\n", s, hexPtr(good[i].addr).c_str(), rv[i],
                 lv[i], rv[i] - lv[i], inR ? "" : " (OUT OF RANGE)");
        }
        outf("  ---\n");
        std::fflush(stdout);
    }
    // Summary: the candidate with the most "R>L & in range" loops that never jumped out of range = best X.
    outf("\n[summary] candidate | R>L_loops/%d | out_of_range\n", liveSec);
    int bestI = -1, bestOk = -1;
    for (std::size_t i = 0; i < topN; ++i) {
        outf("  %s | %d | %d\n", hexPtr(good[i].addr).c_str(), okCount[i], rangeBad[i]);
        if (rangeBad[i] == 0 && okCount[i] > bestOk) {
            bestOk = okCount[i];
            bestI = static_cast<int>(i);
        }
    }
    if (bestI >= 0)
        outf("\n-> BEST X CANDIDATE: %s (R>L %d/%d loops, never out of range).\n",
             hexPtr(good[bestI].addr).c_str(), bestOk, liveSec);
    outf("-> This address is read throughout the match; when it becomes invalid it is re-acquired. That is the bot logic.\n");
    return 0;
}

// === SIGNATURE SCAN (possig) ===
// posmap showed in a live measurement that online X sits at a CONSTANT address and increases
// smoothly while walking; its neighbors are CONSTANT for the whole match (physics
// constants like X-8 = 0.99, X+8 = 2048.0). This is a SIGNATURE: it lets us find the player
// record in a single scan, without pressing any key. Input correlation takes ~15 s, this takes ~2.5 s and gives both players at once.
int runPosSig(const Process& proc, const std::wstring& airModule, double pre, double post,
              double lo, double hi, int vkLeft, int vkRight, int liveSec) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    outf("\n=== SIGNATURE SCAN (possig) ===\n");
    outf("rule: [A-8]=%.4f  [A+8]=%.4f  A = non-integer, %.0f<=|A|<=%.0f\n", pre, post, lo,
         hi);

    std::vector<std::uintptr_t> hits;
    std::vector<MemRegion> mrs;
    if (!proc.enumRegions(mrs)) return 1;
    std::vector<unsigned char> buf;
    for (const auto& r : mrs) {
        const bool writable =
            (r.protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0;
        if (!writable || r.size < 0x40 || r.size > kMaxRegionBytes) continue;
        buf.resize(r.size);
        if (!proc.readRaw(r.base, buf.data(), buf.size())) continue;
        for (std::size_t o = 8; o + 16 <= buf.size(); o += 8) {
            double p, d, q;
            std::memcpy(&p, buf.data() + o - 8, 8);
            if (std::fabs(p - pre) > 1e-6) continue;
            std::memcpy(&q, buf.data() + o + 8, 8);
            if (std::fabs(q - post) > 1e-6) continue;
            std::memcpy(&d, buf.data() + o, 8);
            if (!std::isfinite(d)) continue;
            const double m = std::fabs(d);
            if (m < lo || m > hi) continue;
            if (std::fabs(d - std::round(d)) < 1e-6) continue;
            hits.push_back(r.base + o);
            if (hits.size() >= 64) break;
        }
    }
    outf("[1] %zu addresses holding the signature:\n", hits.size());
    for (std::size_t i = 0; i < hits.size(); ++i) {
        const auto d = proc.read<double>(hits[i]);
        outf("  %zu) %s = %.3f\n", i, hexPtr(hits[i]).c_str(), d ? *d : 0.0);
    }
    if (hits.empty()) {
        outf("  (signature did not hold -> the constants are different in this match; re-measure with posmap)\n");
        return 1;
    }

    // [2] The record's body: dump the surroundings of each hit as doubles (to find Y by eye).
    for (std::size_t i = 0; i < hits.size() && i < 4; ++i) {
        outf("\n[2] record body #%zu @ %s\n", i, hexPtr(hits[i]).c_str());
        for (int k = -8; k <= 10; ++k) {
            const auto d = proc.read<double>(hits[i] + static_cast<std::intptr_t>(k) * 8);
            if (!d || !std::isfinite(*d)) continue;
            outf("   %+4d (%+5d b): %14.4f\n", k, k * 8, *d);
        }
    }

    // [3] Live: which one reacts to my input.
    outf("\n[3] live watch (%d loops): RIGHT then LEFT\n", liveSec);
    const std::size_t topN = hits.size() < 10 ? hits.size() : 10;
    auto hold = [&](int vk, double ms) {
        if (!vk) return;
        input::sendKey(static_cast<std::uint16_t>(vk), true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(ms)));
        input::sendKey(static_cast<std::uint16_t>(vk), false);
    };
    auto dump = [&](const char* tag) {
        char line[512];
        int n = std::snprintf(line, sizeof(line), "  %-4s", tag);
        for (std::size_t i = 0; i < topN; ++i) {
            const auto x = proc.read<double>(hits[i]);
            n += std::snprintf(line + n, sizeof(line) - n, " %8.1f", x ? *x : 0.0);
        }
        outf("%s\n", line);
        std::fflush(stdout);
    };
    for (int s = 0; s < liveSec; ++s) {
        hold(vkRight, 330);
        std::this_thread::sleep_for(std::chrono::milliseconds(360));
        dump("RIGHT");
        hold(vkLeft, 330);
        std::this_thread::sleep_for(std::chrono::milliseconds(360));
        dump("LEFT");
    }
    outf("\n-> Increasing on RIGHT/decreasing on LEFT = ME; changing on its own = OPPONENT.\n");
    return 0;
}

// === READ PATH VERIFICATION (pospath) ===
// poshunt found X online and the anchor hunt gave this pattern: AS3 object +objOff -> buffer,
// buffer+0x40 = X, buffer+0x38 = Y. The same pattern appeared in TWO separate objects (two players).
// This probe applies the pattern as a RULE: it walks all ScriptObjects on the heap, lists
// those holding the pattern and watches them live. If it holds, this is the STABLE read path for online:
// we re-scan every match and find the two players, no address hunting needed.
int runPosPath(const Process& proc, const std::wstring& airModule, std::size_t objOff,
               std::size_t xOff, std::size_t yOff, int vkLeft, int vkRight, double lo, double hi,
               int liveSec) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout AL{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(AL.rvaScriptObjectVptr);
    outf("\n=== READ PATH VERIFICATION (pospath) ===\n");
    outf("rule: object(vptr) +0x%zX -> buffer ; buffer+0x%zX = X ; buffer+0x%zX = Y\n", objOff,
         xOff, yOff);

    // [1] Collect objects holding the pattern (both reads come from the same region buffer).
    struct Hit {
        std::uintptr_t obj, buf;
        double x, y;
    };
    std::vector<Hit> hits;
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> pairs;  // (object, buffer)
    std::vector<MemRegion> mrs;
    if (!proc.enumRegions(mrs)) return 1;
    std::vector<unsigned char> buf;
    for (const auto& r : mrs) {
        const bool writable =
            (r.protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0;
        if (!writable || r.size < 0x40 || r.size > kMaxRegionBytes) continue;
        buf.resize(r.size);
        if (!proc.readRaw(r.base, buf.data(), buf.size())) continue;
        for (std::size_t o = 0; o + 8 <= buf.size(); o += 8) {
            std::uint64_t q;
            std::memcpy(&q, buf.data() + o, 8);
            if (static_cast<std::uintptr_t>(q) != scriptVptr) continue;
            if (o + objOff + 8 > buf.size()) continue;
            std::uint64_t b;
            std::memcpy(&b, buf.data() + o + objOff, 8);
            const std::uintptr_t bp = static_cast<std::uintptr_t>(b);
            if (!bp || (bp & 7) || bp < 0x10000 || bp > 0x7FFFFFFFFFFFull) continue;
            pairs.emplace_back(r.base + o, bp);
        }
    }
    outf("[1] %zu candidates (vptr + pointer at %0zXh)\n", pairs.size(), objOff);
    const std::size_t need = (xOff > yOff ? xOff : yOff) + 8;
    std::vector<unsigned char> rec(need);
    for (const auto& [o, b] : pairs) {
        if (!proc.readRaw(b, rec.data(), rec.size())) continue;
        double x, y;
        std::memcpy(&x, rec.data() + xOff, 8);
        std::memcpy(&y, rec.data() + yOff, 8);
        if (!std::isfinite(x) || !std::isfinite(y)) continue;
        if (std::fabs(x) < lo || std::fabs(x) > hi) continue;
        if (std::fabs(y) > hi * 2) continue;
        if (std::fabs(x - std::round(x)) < 1e-6) continue;  // integer = geometry, not a player
        hits.push_back({o, b, x, y});
    }
    outf("[2] %zu objects holding the pattern:\n", hits.size());
    for (std::size_t i = 0; i < hits.size() && i < 24; ++i)
        outf("  object=%s buffer=%s  x=%9.3f y=%9.3f\n", hexPtr(hits[i].obj).c_str(),
             hexPtr(hits[i].buf).c_str(), hits[i].x, hits[i].y);
    if (hits.empty()) {
        outf("  (pattern did not hold -> objOff/xOff/yOff wrong or we are outside a match)\n");
        return 1;
    }

    // [3] Live watch: which one moves with my input (me) and which does not (opponent).
    outf("\n[3] live watch (%d loops): pushed RIGHT then LEFT\n", liveSec);
    const std::size_t topN = hits.size() < 8 ? hits.size() : 8;
    auto hold = [&](int vk, double ms) {
        if (!vk) return;
        input::sendKey(static_cast<std::uint16_t>(vk), true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(ms)));
        input::sendKey(static_cast<std::uint16_t>(vk), false);
    };
    auto dump = [&](const char* tag) {
        char line[512];
        int n = std::snprintf(line, sizeof(line), "  %-4s", tag);
        for (std::size_t i = 0; i < topN; ++i) {
            const auto x = proc.read<double>(hits[i].buf + xOff);
            n += std::snprintf(line + n, sizeof(line) - n, " %8.1f", x ? *x : 0.0);
        }
        outf("%s\n", line);
        std::fflush(stdout);
    };
    char hdr[512];
    int hn = std::snprintf(hdr, sizeof(hdr), "  %-4s", "");
    for (std::size_t i = 0; i < topN; ++i)
        hn += std::snprintf(hdr + hn, sizeof(hdr) - hn, " %8zu", i);
    outf("%s\n", hdr);
    for (int s = 0; s < liveSec; ++s) {
        hold(vkRight, 330);
        std::this_thread::sleep_for(std::chrono::milliseconds(380));
        dump("RIGHT");
        hold(vkLeft, 330);
        std::this_thread::sleep_for(std::chrono::milliseconds(380));
        dump("LEFT");
    }
    outf("\n-> The column that increases on RIGHT and decreases on LEFT = ME. One that does not react to input = OPPONENT.\n");
    return 0;
}

// === RECORD MAPPING (posmap) ===
// poshunt found X online in the 0x2EF3... region in consecutive 8-byte cells (frame history).
// This probe extracts the STRUCTURE of that address: where in which region, whether the cells shift (i.e.
// whether the "current frame" address is CONSTANT), what else changes around it while walking/jumping (Y,
// speed, opponent) and who points to the buffer (stable anchor).
int runPosMap(const Process& proc, const std::wstring& airModule, std::uintptr_t addr,
              int vkLeft, int vkRight, int vkUp, double moveMs, int liveSec) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout AL{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(AL.rvaScriptObjectVptr);
    if (!addr) {
        outf("ERROR: give --addr=0x... (the X address poshunt found).\n");
        return 1;
    }
    outf("\n=== RECORD MAPPING (posmap) @ %s ===\n", hexPtr(addr).c_str());

    // [1] Region info.
    std::vector<MemRegion> mrs;
    proc.enumRegions(mrs);
    std::uintptr_t rbase = 0;
    std::size_t rsize = 0;
    for (const auto& r : mrs)
        if (addr >= r.base && addr < r.base + r.size) {
            rbase = r.base;
            rsize = r.size;
            break;
        }
    outf("[1] region: base=%s size=0x%zX  -> address is +0x%zX from the region start\n", hexPtr(rbase).c_str(),
         rsize, rbase ? static_cast<std::size_t>(addr - rbase) : 0);

    auto hold = [&](int vk, double ms) {
        if (!vk) return;
        input::sendKey(static_cast<std::uint16_t>(vk), true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(ms)));
        input::sendKey(static_cast<std::uint16_t>(vk), false);
    };

    // [2] Do the cells shift? Watch 6 neighboring cells at high rate while walking.
    outf("[2] neighbor cells while walking (shift test) -- is the 'current frame' at a constant address?\n");
    input::sendKey(static_cast<std::uint16_t>(vkRight), true);
    for (int s = 0; s < 14; ++s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        char line[256];
        int n = std::snprintf(line, sizeof(line), "   ");
        for (int k = -1; k <= 4; ++k) {
            const auto d = proc.read<double>(addr + static_cast<std::intptr_t>(k) * 8);
            n += std::snprintf(line + n, sizeof(line) - n, " %9.2f", d ? *d : 0.0);
        }
        outf("%s\n", line);
    }
    input::sendKey(static_cast<std::uint16_t>(vkRight), false);
    outf("   -> if columns increase steadily the cell is CONSTANT; if values shift from right to left it is a RING/TRAIL.\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    std::fflush(stdout);

    // [3] Wide window: every double that changes while walking (record layout).
    const long long WIN = 0x4000;
    std::vector<unsigned char> w1(static_cast<std::size_t>(2 * WIN)), w2(w1.size());
    const std::uintptr_t wbase = addr > static_cast<std::uintptr_t>(WIN)
                                     ? addr - static_cast<std::uintptr_t>(WIN)
                                     : 0;
    auto windowDiff = [&](const char* what, int vk, double ms, int waitMs) {
        if (!proc.readRaw(wbase, w1.data(), w1.size())) return;
        hold(vk, ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
        if (!proc.readRaw(wbase, w2.data(), w2.size())) return;
        outf("\n[%s] doubles changing around %s:\n", what, hexPtr(addr).c_str());
        std::size_t shown = 0;
        for (long long o = 0; o + 8 <= static_cast<long long>(w1.size()) && shown < 28; o += 8) {
            double a, b;
            std::memcpy(&a, w1.data() + o, 8);
            std::memcpy(&b, w2.data() + o, 8);
            if (!std::isfinite(a) || !std::isfinite(b)) continue;
            if (std::fabs(b - a) < 8.0) continue;
            if (std::fabs(a) > 1e6 || std::fabs(b) > 1e6) continue;
            outf("  X%+6lld : %10.2f -> %10.2f  (%+.2f)\n", o - WIN, a, b, b - a);
            ++shown;
        }
        if (!shown) outf("  (nothing changed)\n");
        std::fflush(stdout);
    };
    windowDiff("3 WALK-RIGHT", vkRight, moveMs, 420);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    windowDiff("4 JUMP", vkUp, 110, 250);
    std::this_thread::sleep_for(std::chrono::milliseconds(900));

    // [5] Anchor pointing to the buffer / region start.
    outf("\n[5] searching for anchors pointing to the buffer...\n");
    std::fflush(stdout);
    std::size_t n = 0;
    forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        if (n >= 20) return;
        const std::uintptr_t p = static_cast<std::uintptr_t>(q);
        const bool nearBase = rbase && p >= rbase && p <= rbase + 0x40;
        const bool nearAddr = p + 0x1000 >= addr && p <= addr + 0x1000;
        if (!nearBase && !nearAddr) return;
        if (a >= wbase && a < wbase + w1.size()) return;  // the buffer's own interior
        std::string owner = "-";
        for (std::size_t back = 0; back <= 0x400 && back <= a; back += 8) {
            const auto vp = proc.read<std::uint64_t>(a - back);
            if (vp && static_cast<std::uintptr_t>(*vp) == scriptVptr) {
                char b[96];
                std::snprintf(b, sizeof(b), "AS3 %s +0x%zX", hexPtr(a - back).c_str(), back);
                owner = b;
                break;
            }
        }
        const bool inAir = a >= air.base && a < air.base + air.size;
        outf("  @%s = %s %s%s | %s\n", hexPtr(a).c_str(), hexPtr(p).c_str(),
             nearBase ? "[REGION START]" : "[near address]", inAir ? " [AIR STATIC]" : "",
             owner.c_str());
        ++n;
    });
    if (!n) outf("  (no pointers at all -> buffer is inside another buffer, higher level needed)\n");
    (void)liveSec;
    return 0;
}

// === ITERATIVE NARROWING HUNT (poshunt) ===
// posbridge showed in local training that there is NO rollback copy OFFLINE (19 copies -> 1,
// it is also the Entity's own register). So we cannot learn the online layout from offline; we
// have to do the measurement ONLINE. The only problem was that it was happening: the solution is a SINGLE-PLAYER PRIVATE ROOM:
// a real online/rollback session but no opponent, no deaths, unlimited time. There the classic
// iterative narrowing works for sure:
//   STILL -> keep the unchanged   (counter/animation/timer candidates)
//   RIGHT -> keep the increasing  (position + right-facing speeds remain)
//   STILL -> keep the unchanged   (SPEED is here: it resets when stopped, position stays)
//   LEFT  -> keep the decreasing
// Each pass's elimination is multiplicative; in a few passes 2M candidates shrink to a handful and what remains
// is not coincidence. Then Y via a jump correlation around X, then the pointer array
// pointing at the record + anchor are searched for.
int runPosHunt(const Process& proc, const std::wstring& airModule, double lo, double hi,
               int vkLeft, int vkRight, int vkUp, double moveMs, int passes) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout AL{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(AL.rvaScriptObjectVptr);
    if (!vkLeft || !vkRight) {
        outf("ERROR: movement keys are 0 -> could not read bhKeybinds.sol.\n");
        return 1;
    }
    outf("\n=== ITERATIVE NARROWING HUNT (poshunt) ===\n");
    outf("Run it in a SINGLE-PLAYER PRIVATE ROOM: no opponent, no deaths, clean measurement.\n");
    outf("The game must be IN THE FOREGROUND; the probe sends the movement itself.\n");
    outf("range %.0f..%.0f  passes=%d  move=%.0fms\n\n", lo, hi, passes, moveMs);
    std::fflush(stdout);

    struct Reg {
        std::uintptr_t base;
        std::size_t size;
        std::vector<std::uint32_t> offs;
        std::vector<double> val;
    };
    std::vector<Reg> regs;
    std::vector<MemRegion> mrs;
    if (!proc.enumRegions(mrs)) return 1;
    std::vector<unsigned char> tmp;
    std::size_t total = 0;
    for (const auto& r : mrs) {
        const bool writable =
            (r.protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0;
        if (!writable || r.size < 0x40 || r.size > kMaxRegionBytes) continue;
        tmp.resize(r.size);
        if (!proc.readRaw(r.base, tmp.data(), tmp.size())) continue;
        Reg rg;
        rg.base = r.base;
        rg.size = r.size;
        for (std::size_t o = 0; o + 8 <= tmp.size(); o += 8) {
            double d;
            std::memcpy(&d, tmp.data() + o, 8);
            if (!std::isfinite(d)) continue;
            const double m = std::fabs(d);
            if (m < lo || m > hi) continue;
            rg.offs.push_back(static_cast<std::uint32_t>(o));
            rg.val.push_back(d);
        }
        if (!rg.offs.empty()) {
            total += rg.offs.size();
            regs.push_back(std::move(rg));
        }
    }
    outf("[1] %zu candidate doubles (%zu regions)\n", total, regs.size());
    if (!total) return 1;

    auto hold = [&](int vk, double ms) {
        if (!vk) return;
        input::sendKey(static_cast<std::uint16_t>(vk), true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(ms)));
        input::sendKey(static_cast<std::uint16_t>(vk), false);
    };
    auto refreshAll = [&]() {
        for (auto& rg : regs) {
            if (rg.offs.empty()) continue;
            tmp.resize(rg.size);
            if (!proc.readRaw(rg.base, tmp.data(), tmp.size())) continue;
            for (std::size_t i = 0; i < rg.offs.size(); ++i)
                std::memcpy(&rg.val[i], tmp.data() + rg.offs[i], 8);
        }
    };
    const double MINMOVE = 12.0;
    enum class Cut { Same, Inc, Dec };
    auto apply = [&](Cut c) {
        std::size_t kept = 0;
        for (auto& rg : regs) {
            if (rg.offs.empty()) continue;
            tmp.resize(rg.size);
            if (!proc.readRaw(rg.base, tmp.data(), tmp.size())) {
                rg.offs.clear();
                rg.val.clear();
                continue;
            }
            std::vector<std::uint32_t> no;
            std::vector<double> nv;
            for (std::size_t i = 0; i < rg.offs.size(); ++i) {
                double cur;
                std::memcpy(&cur, tmp.data() + rg.offs[i], 8);
                if (!std::isfinite(cur) || std::fabs(cur) < lo || std::fabs(cur) > hi) continue;
                // DISTINGUISHING: physics position accumulates from speed, practically NEVER an integer.
                // Stage geometry / camera grid / parallax data, on the other hand, is always an integer
                // (100, 200, -800...). This one check wipes out that huge class of noise.
                if (std::fabs(cur - std::round(cur)) < 1e-6) continue;
                const double d = cur - rg.val[i];
                bool ok = false;
                if (c == Cut::Same) ok = std::fabs(d) < 0.5;
                else if (c == Cut::Inc) ok = d >= MINMOVE;
                else ok = d <= -MINMOVE;
                if (!ok) continue;
                no.push_back(rg.offs[i]);
                nv.push_back(cur);
            }
            rg.offs.swap(no);
            rg.val.swap(nv);
            kept += rg.offs.size();
        }
        return kept;
    };
    // Snapshot so we can go back to the previous (good) set if a cut wipes everything out.
    std::vector<Reg> backup;
    auto snap = [&]() {
        std::size_t n = 0;
        for (const auto& rg : regs) n += rg.offs.size();
        if (n && n <= 20000) backup = regs;
    };
    auto stillPass = [&](int p) {
        // The character slides after the key is released: FIRST stop, THEN take the baseline.
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        refreshAll();
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        const std::size_t n = apply(Cut::Same);
        outf("  pass %d STILL -> %zu\n", p, n);
        std::fflush(stdout);
        return n;
    };
    auto movePass = [&](int p, int vk, bool inc, const char* ad) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        refreshAll();
        hold(vk, moveMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(450));  // let speed die out, position stay
        const std::size_t n = apply(inc ? Cut::Inc : Cut::Dec);
        outf("  pass %d %-5s -> %zu\n", p, ad, n);
        std::fflush(stdout);
        return n;
    };

    outf("[2] narrowing (RIGHT -> STILL -> LEFT -> STILL)...\n");
    std::size_t left = total;
    bool restored = false;
    for (int p = 1; p <= passes && !restored; ++p) {
        const int order[4] = {0, 1, 2, 3};
        for (int k : order) {
            snap();
            if (k == 0) left = movePass(p, vkRight, true, "RIGHT");
            else if (k == 1) left = stillPass(p);
            else if (k == 2) left = movePass(p, vkLeft, false, "LEFT");
            else left = stillPass(p);
            if (!left) {
                if (!backup.empty()) {
                    regs = backup;
                    left = 0;
                    for (const auto& rg : regs) left += rg.offs.size();
                    outf("  (this cut wiped out everything -> went back to the previous %zu candidates)\n", left);
                    restored = true;
                }
                break;
            }
        }
        if (!restored && left <= 3 && p >= 2) break;
    }
    if (!left) {
        outf("  (0 left: game not in the foreground / I was not on the ground / I hit a wall. Try again.)\n");
        return 1;
    }

    std::vector<std::pair<std::uintptr_t, double>> survivors;
    for (auto& rg : regs)
        for (std::size_t i = 0; i < rg.offs.size(); ++i)
            survivors.emplace_back(rg.base + rg.offs[i], rg.val[i]);
    std::sort(survivors.begin(), survivors.end());
    outf("\n[3] SURVIVING X CANDIDATES (%zu):\n", survivors.size());
    for (std::size_t i = 0; i < survivors.size() && i < 40; ++i)
        outf("  %s = %.3f\n", hexPtr(survivors[i].first).c_str(), survivors[i].second);

    // [4] Y hunt: the double that changes when jumping around the X address = Y.
    const std::uintptr_t X = survivors[0].first;
    const long long WIN = 0x400;
    std::vector<unsigned char> w1(static_cast<std::size_t>(2 * WIN)), w2(w1.size());
    if (vkUp && X > static_cast<std::uintptr_t>(WIN) &&
        proc.readRaw(X - WIN, w1.data(), w1.size())) {
        hold(vkUp, 110);
        std::this_thread::sleep_for(std::chrono::milliseconds(260));  // while airborne
        if (proc.readRaw(X - WIN, w2.data(), w2.size())) {
            outf("\n[4] JUMP: changes around %s (Y candidate):\n", hexPtr(X).c_str());
            std::size_t shown = 0;
            for (long long o = 0; o + 8 <= static_cast<long long>(w1.size()) && shown < 16; o += 8) {
                double a, b;
                std::memcpy(&a, w1.data() + o, 8);
                std::memcpy(&b, w2.data() + o, 8);
                if (!std::isfinite(a) || !std::isfinite(b)) continue;
                if (std::fabs(b - a) < 10.0) continue;
                outf("  X%+lld : %.2f -> %.2f\n", o - WIN, a, b);
                ++shown;
            }
            if (!shown) outf("  (nothing changed: jump key or window is wrong)\n");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
    }

    // [5] Anchor hunt.
    std::vector<std::uintptr_t> targets;
    for (std::size_t i = 0; i < survivors.size() && i < 40; ++i) targets.push_back(survivors[i].first);
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> lvl1;
    outf("\n[5] pointers pointing at the candidates...\n");
    std::fflush(stdout);
    forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        if (lvl1.size() >= 200) return;
        const std::uintptr_t p = static_cast<std::uintptr_t>(q);
        for (const auto t : targets) {
            if (p + 0x80 >= t && p <= t + 0x80) {
                lvl1.emplace_back(a, p);
                return;
            }
        }
    });
    outf("  %zu pointers.\n", lvl1.size());
    std::size_t shown = 0;
    for (const auto& [loc, pv] : lvl1) {
        if (shown++ >= 16) break;
        const bool inAir = loc >= air.base && loc < air.base + air.size;
        std::string owner = "-";
        for (std::size_t back = 0; back <= 0x800 && back <= loc; back += 8) {
            const auto vp = proc.read<std::uint64_t>(loc - back);
            if (vp && static_cast<std::uintptr_t>(*vp) == scriptVptr) {
                char b[96];
                std::snprintf(b, sizeof(b), "AS3 %s +0x%zX", hexPtr(loc - back).c_str(), back);
                owner = b;
                break;
            }
        }
        outf("  @%s = %s%s | %s\n", hexPtr(loc).c_str(), hexPtr(pv).c_str(),
             inAir ? " [AIR STATIC]" : "", owner.c_str());
    }
    outf("\n-> A pointer with an AS3 owner = stable read path (object+offset -> buffer -> X).\n");
    return 0;
}

// === GROUND-TRUTH BRIDGE (posbridge) ===
// TACTIC: instead of ESTIMATING the position statistically online, the Entity chain WORKS
// in a LOCAL match -> we know our own x/y/id/team/state values EXACTLY. After searching for that exact value verbatim
// on the heap and tracking it for a few rounds (x differs each round), only the addresses
// holding my X remain: no room for coincidence. Then, with the same ground truth, it matches the
// y / id / team / state / OPPONENT fields around those addresses to extract the rollback record layout,
// then searches for the pointer array pointing at the record (manager) and the static / AS3
// anchor pointing at that. Since the record layout is the same online, this gives a stable read path
// and in the same move brings the state/dodge fields too (also needed for online auto-dodge).
int runPosBridge(const Process& proc, const std::wstring& airModule, int rounds, double moveMs,
                 int vkLeft, int vkRight, double eps) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout AL{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(AL.rvaScriptObjectVptr);
    EntityReader reader(proc, air, AL, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        outf("reader not ready: %s\n", reader.error().c_str());
        return 1;
    }

    std::uintptr_t selfObj = 0;
    std::vector<std::uintptr_t> opps;
    std::string why;
    if (!findMatchEntities(proc, airModule, selfObj, opps, why)) {
        outf("ERROR: %s\n", why.c_str());
        outf("  -> This probe is called inside a LOCAL match/training: the ground truth comes from the Entity chain\n");
        outf("     and that works only offline. The resulting layout is then used online.\n");
        return 1;
    }
    EntitySnapshot me{}, opp{};
    if (!reader.read(selfObj, me)) {
        outf("could not read own Entity\n");
        return 1;
    }
    const bool haveOpp = !opps.empty() && reader.read(opps[0], opp);

    outf("\n=== GROUND-TRUTH BRIDGE (posbridge) ===\n");
    outf("me   : object=%s id=%d team=%d state=%d x=%.4f y=%.4f\n", hexPtr(me.object).c_str(),
         me.entityId, me.teamId, me.stateId, me.x, me.y);
    if (haveOpp)
        outf("opp  : object=%s id=%d team=%d state=%d x=%.4f y=%.4f\n", hexPtr(opp.object).c_str(),
             opp.entityId, opp.teamId, opp.stateId, opp.x, opp.y);
    else
        outf("opp  : none (the opponent field inside the record cannot be found this round)\n");
    outf("eps=%.4f rounds=%d move=%.0fms\n\n", eps, rounds, moveMs);
    std::fflush(stdout);

    // [1] ALL copies of the exact value on the heap.
    std::vector<std::uintptr_t> hits;
    double want = me.x;
    outf("[1] searching for copies of x=%.4f on the heap...\n", want);
    std::fflush(stdout);
    const std::size_t mb = forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        double d;
        std::memcpy(&d, &q, 8);
        if (!std::isfinite(d)) return;
        if (std::fabs(d - want) <= eps) hits.push_back(a);
    });
    outf("  %zu MB scanned -> %zu copies\n", mb, hits.size());
    if (hits.empty()) {
        outf("  (0 copies: eps may be too small, or x changed right at that moment. Try again.)\n");
        return 1;
    }

    // [2] Tracking rounds: move each round, read the NEW ground truth, discard the non-matching.
    auto hold = [&](int vk, double ms) {
        if (!vk) return;
        input::sendKey(static_cast<std::uint16_t>(vk), true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(ms)));
        input::sendKey(static_cast<std::uint16_t>(vk), false);
    };
    for (int r = 0; r < rounds; ++r) {
        hold((r % 2) ? vkLeft : vkRight, moveMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(220));  // let speed die out, position stay
        EntitySnapshot now{};
        if (!reader.read(selfObj, now)) {
            outf("  round %d: could not read Entity (I died / match ended?) -> round skipped\n", r + 1);
            continue;
        }
        if (std::fabs(now.x - want) <= eps) {
            outf("  round %d: x did not change (%.4f) -> not distinguishing, skipped (did I not move?)\n",
                 r + 1, now.x);
            continue;
        }
        want = now.x;
        std::vector<std::uintptr_t> keep;
        for (const auto a : hits) {
            const auto d = proc.read<double>(a);
            if (d && std::isfinite(*d) && std::fabs(*d - want) <= eps) keep.push_back(a);
        }
        hits.swap(keep);
        outf("  round %d: new x=%.4f -> %zu survive\n", r + 1, want, hits.size());
        std::fflush(stdout);
        if (hits.empty()) {
            outf("  (all died: the copies may be one frame behind, increase eps: --eps=1.0)\n");
            return 1;
        }
    }

    // [3] Group / step analysis: consecutive copies give the stride of the record array.
    std::sort(hits.begin(), hits.end());
    outf("\n[3] EXACT X addresses (%zu) and their groups:\n", hits.size());
    std::size_t gi = 0;
    for (std::size_t i = 0; i < hits.size();) {
        std::size_t j = i;
        while (j + 1 < hits.size() && hits[j + 1] - hits[j] <= 0x20000) ++j;
        outf("  group %zu: %s .. %s  (%zu copies)", gi++, hexPtr(hits[i]).c_str(),
             hexPtr(hits[j]).c_str(), j - i + 1);
        if (j > i) {
            std::map<std::uintptr_t, std::size_t> st;
            for (std::size_t k = i; k < j; ++k) ++st[hits[k + 1] - hits[k]];
            outf("  steps:");
            std::size_t shown = 0;
            for (auto it = st.rbegin(); it != st.rend() && shown < 4; ++it, ++shown)
                outf(" 0x%zX x%zu", static_cast<std::size_t>(it->first), it->second);
        }
        outf("\n");
        i = j + 1;
    }

    // [4] Record field map: match neighboring offsets with the same ground truth.
    const long long WIN = 0x400;
    std::map<long long, std::size_t> yOff, idOff, teamOff, stateOff, oppXOff, oppYOff;
    std::vector<unsigned char> win(static_cast<std::size_t>(2 * WIN) + 0x10);
    std::size_t probed = 0;
    for (const auto a : hits) {
        if (probed >= 64) break;
        if (a < static_cast<std::uintptr_t>(WIN)) continue;
        if (!proc.readRaw(a - WIN, win.data(), win.size())) continue;
        ++probed;
        for (long long o = 0; o + 8 <= static_cast<long long>(win.size()); o += 8) {
            double d;
            std::memcpy(&d, win.data() + o, 8);
            if (!std::isfinite(d)) continue;
            const long long rel = o - WIN;
            if (std::fabs(d - me.y) <= eps) ++yOff[rel];
            if (haveOpp && std::fabs(d - opp.x) <= eps) ++oppXOff[rel];
            if (haveOpp && std::fabs(d - opp.y) <= eps) ++oppYOff[rel];
        }
        for (long long o = 0; o + 4 <= static_cast<long long>(win.size()); o += 4) {
            std::int32_t v;
            std::memcpy(&v, win.data() + o, 4);
            const long long rel = o - WIN;
            if (me.entityId && v == me.entityId) ++idOff[rel];
            if (v == me.teamId) ++teamOff[rel];
            if (v == me.stateId) ++stateOff[rel];
        }
    }
    auto topOffs = [&](const char* name, const std::map<long long, std::size_t>& m) {
        if (m.empty()) {
            outf("  %-8s: none\n", name);
            return;
        }
        std::vector<std::pair<long long, std::size_t>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        outf("  %-8s:", name);
        for (std::size_t i = 0; i < v.size() && i < 6; ++i)
            outf(" x%+lld(%zu/%zu)", v[i].first, v[i].second, probed);
        outf("\n");
    };
    outf("\n[4] RECORD FIELD MAP (relative to the X address, agreement over %zu addresses):\n", probed);
    topOffs("y", yOff);
    topOffs("id", idOff);
    topOffs("team", teamOff);
    topOffs("state", stateOff);
    topOffs("oppX", oppXOff);
    topOffs("oppY", oppYOff);
    outf("  -> The offset with high votes is the record layout; the oppX offset gives the per-player stride.\n");
    std::fflush(stdout);

    // [5] Anchor hunt: pointers pointing at the record, then those pointing at them.
    std::vector<std::uintptr_t> targets(hits.begin(),
                                        hits.begin() + (hits.size() > 40 ? 40 : hits.size()));
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> lvl1;  // (pointer location, target)
    outf("\n[5] searching for pointers pointing at the record...\n");
    std::fflush(stdout);
    forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
        if (lvl1.size() >= 400) return;
        const std::uintptr_t p = static_cast<std::uintptr_t>(q);
        for (const auto t : targets) {
            if (p + 0x40 >= t && p <= t + 0x40) {
                lvl1.emplace_back(a, t);
                return;
            }
        }
    });
    outf("  %zu pointers found.\n", lvl1.size());
    std::size_t shown = 0;
    for (const auto& [loc, tgt] : lvl1) {
        if (shown++ >= 12) break;
        const bool inAir = loc >= air.base && loc < air.base + air.size;
        std::string owner = "-";
        for (std::size_t back = 0; back <= 0x800 && back <= loc; back += 8) {
            const auto vp = proc.read<std::uint64_t>(loc - back);
            if (vp && static_cast<std::uintptr_t>(*vp) == scriptVptr) {
                owner = "AS3 object " + hexPtr(loc - back) + " +0x" + std::to_string(back);
                break;
            }
        }
        outf("  @%s -> %s%s | owner: %s\n", hexPtr(loc).c_str(), hexPtr(tgt).c_str(),
             inAir ? " [AIR STATIC!]" : "", owner.c_str());
    }
    if (!lvl1.empty()) {
        std::vector<std::uintptr_t> t2;
        for (const auto& [loc, tgt] : lvl1) {
            (void)tgt;
            t2.push_back(loc);
            if (t2.size() >= 40) break;
        }
        std::size_t n2 = 0;
        outf("  those pointing at the pointer array (manager / anchor):\n");
        std::fflush(stdout);
        forEachQword(proc, [&](std::uintptr_t a, std::uint64_t q) {
            if (n2 >= 10) return;
            const std::uintptr_t p = static_cast<std::uintptr_t>(q);
            for (const auto t : t2) {
                if (p + 0x200 >= t && p <= t + 8) {
                    const bool inAir = a >= air.base && a < air.base + air.size;
                    outf("    @%s -> %s (array-%lld)%s\n", hexPtr(a).c_str(), hexPtr(p).c_str(),
                         static_cast<long long>(t) - static_cast<long long>(p),
                         inAir ? " [AIR STATIC -> STABLE ANCHOR]" : "");
                    ++n2;
                    return;
                }
            }
        });
        if (n2 == 0) outf("    (none -> the record array comes from a higher-level buffer)\n");
    }
    outf("\n-> Next step: verify the same record online with the offsets of the high-vote fields.\n");
    return 0;
}

bool collectEntities(const Process& proc, const EntityReader& reader,
                     std::vector<EntitySnapshot>& out, std::size_t maxHits, ScanDiag* diag) {
    out.clear();
    std::size_t scannedMB = 0;
    const auto found = findEntities(proc, reader, out, maxHits, scannedMB, diag);
    return !found.empty();
}

int runScan(const Process& proc, const std::wstring& airModule, std::size_t maxHits) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    std::printf("\nAIR module: %s base=%s size=%zu\n", strs::narrow(air.name).c_str(),
                hexPtr(air.base).c_str(), air.size);

    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::printf("ScriptObject vptr = %s (RVA 0xD43BE0)\n",
                hexPtr(reader.scriptObjectVptr()).c_str());
    // NOTE: the build identity is NOT VERIFIED here (the game's ABC is not read). It used to
    // print "matched the ABC SHA-256", which gave false confidence: it printed the same line
    // after the 2026-12-03 patch too. Which build the offsets were
    // measured for is written in the PROVENANCE block of EntityScan.hpp.
    std::printf("Offsets: EntityScan.hpp (measured for build cf3f40cb), every step is verified\n");
    std::printf("If the game was updated these values are invalid: re-measure with probe entfind.\n\n");
    std::fflush(stdout);

    std::vector<EntitySnapshot> snaps;
    std::size_t scannedMB = 0;
    ScanDiag diag{};
    const auto found = findEntities(proc, reader, snaps, maxHits, scannedMB, &diag);

    std::printf("%zu MB scanned, %zu verified Entities\n", scannedMB, found.size());
    std::printf("funnel: %s\n\n", diag.line().c_str());
    if (snaps.empty()) {
        std::printf("No Entity could be verified. Possible causes: you are outside a match,\n");
        std::printf("the build differs, or the AIR module name is wrong.\n");
        return 0;
    }

    std::printf("%-18s %-6s %-5s %-6s %-10s %-10s %-10s %-10s %-6s %-6s %-18s\n", "object", "id",
                "team", "state", "x", "y", "body_x", "body_y", "store", "K", "game");
    for (const auto& s : snaps) {
        char depo[16];
        if (!s.onlineStore) {
            std::snprintf(depo, sizeof(depo), "offline");
        } else {
            std::snprintf(depo, sizeof(depo), "ONLINE%s", s.registersKnown ? "" : "?");
        }
        char kk[16];
        if (s.registersKnown && s.onlineStore) {
            std::snprintf(kk, sizeof(kk), "%u", s.storeShift);
        } else {
            std::snprintf(kk, sizeof(kk), "-");
        }
        std::printf("%-18s %-6d %-5d %-6d %-10.1f %-10.1f %-10.1f %-10.1f %-6s %-6s %-18s\n",
                    hexPtr(s.object).c_str(), s.entityId, s.teamId, s.stateId, s.x, s.y, s.bodyX,
                    s.bodyY, depo, kk, hexPtr(s.game).c_str());
    }
    std::printf("\nEntities sharing the same 'game' value are players of the same match.\n");
    std::printf("store: offline = _-C0 (plain) · ONLINE = _-85P family (shuffled), K solved\n");
    std::printf("      ONLINE? = shuffled but K could not be solved; x/y read from the body copy\n");
    std::fflush(stdout);
    return 0;
}

int runDiff(const Process& proc, const std::wstring& airModule, double seconds, double hz,
            std::size_t bodyBytes, std::int32_t wantEntityId,
            const std::vector<std::size_t>& logOffsets) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }

    std::vector<EntitySnapshot> snaps;
    std::size_t scannedMB = 0;
    const auto objects = findEntities(proc, reader, snaps, 16, scannedMB);
    if (objects.empty()) {
        LOGE("Entity not found");
        return 1;
    }

    std::uintptr_t target = 0;
    std::int32_t targetId = 0;
    for (const auto& s : snaps) {
        if (wantEntityId == 0 || s.entityId == wantEntityId) {
            target = s.object;
            targetId = s.entityId;
            break;
        }
    }
    if (target == 0) {
        LOGE("requested entity_id not found: %d", wantEntityId);
        return 1;
    }

    if (bodyBytes < 0x100) bodyBytes = 0x100;
    if (bodyBytes > 0x4000) bodyBytes = 0x4000;
    bodyBytes &= ~static_cast<std::size_t>(3);

    std::printf("\nentity id=%d object=%s, body %zu bytes, %.0f Hz, %.0f s" "\n",
                targetId, hexPtr(target).c_str(), bodyBytes, hz, seconds);
    std::printf("Combat only: let the opponent attack, you do not move. F9 = finish." "\n" "\n");
    std::fflush(stdout);

    if (hz <= 0.0) hz = 200.0;
    const double periodMs = 1000.0 / hz;

    std::vector<unsigned char> cur(bodyBytes), prev(bodyBytes);
    if (!proc.readRaw(target, prev.data(), prev.size())) {
        LOGE("could not read entity body");
        return 1;
    }

    struct FieldStat {
        std::uint64_t changes = 0;
        std::int32_t firstOld = 0;
        std::int32_t lastNew = 0;
        double firstMs = 0.0;
        double lastMs = 0.0;
    };
    std::map<std::size_t, FieldStat> stats;

    input::KeyEdge quitKey(VK_F9);
    const double t0 = lg::elapsed_ms();
    std::uint64_t ticks = 0;

    while (true) {
        const double t = lg::elapsed_ms() - t0;
        if (t >= seconds * 1000.0) break;
        if (quitKey.pressed()) break;
        if (!proc.alive()) break;
        if (!input::isForeground(proc.pid())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        if (proc.readRaw(target, cur.data(), cur.size())) {
            ++ticks;
            for (std::size_t o = 0; o + 4 <= cur.size(); o += 4) {
                if (std::memcmp(cur.data() + o, prev.data() + o, 4) == 0) continue;
                std::int32_t oldv = 0, newv = 0;
                std::memcpy(&oldv, prev.data() + o, 4);
                std::memcpy(&newv, cur.data() + o, 4);
                auto& st = stats[o];
                if (st.changes == 0) {
                    st.firstOld = oldv;
                    st.firstMs = t;
                }
                st.lastNew = newv;
                st.lastMs = t;
                ++st.changes;
                const bool logAll = (logOffsets.size() == 1 && logOffsets[0] == SIZE_MAX);
                if (logAll || (!logOffsets.empty() &&
                    std::find(logOffsets.begin(), logOffsets.end(), o) != logOffsets.end())) {
                    std::printf("[%9.1f] +0x%04zX : %d -> %d" "\n", t, o, oldv, newv);
                    std::fflush(stdout);
                }
            }
            prev = cur;
        }

        std::this_thread::sleep_for(
            std::chrono::microseconds(static_cast<long long>(periodMs * 1000.0)));
    }

    std::printf("\n" "--- %llu samples, %zu fields changed ---" "\n",
                static_cast<unsigned long long>(ticks), stats.size());
    std::printf("%-8s %-8s %-12s %-12s %-10s %-10s" "\n", "offset", "changes", "first-old",
                "last-new", "first-ms", "last-ms");

    std::vector<std::pair<std::size_t, FieldStat>> rows(stats.begin(), stats.end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.second.changes < b.second.changes;
    });
    for (const auto& [off, st] : rows) {
        // All fields are listed; the most-changing ones end up at the bottom anyway.
        std::printf("+0x%04zX %-8llu %-12d %-12d %-10.1f %-10.1f" "\n", off,
                    static_cast<unsigned long long>(st.changes), st.firstOld, st.lastNew,
                    st.firstMs, st.lastMs);
    }
    std::printf("\n" "Offsets that change rarely and in clusters are attack/action candidates." "\n");
    std::fflush(stdout);
    return 0;
}

int runRegs(const Process& proc, const std::wstring& airModule, double seconds, double hz,
            std::int32_t wantEntityId) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }

    std::vector<EntitySnapshot> snaps;
    std::size_t scannedMB = 0;
    const auto objects = findEntities(proc, reader, snaps, 16, scannedMB);
    if (objects.empty()) {
        LOGE("Entity not found");
        return 1;
    }

    std::uintptr_t target = 0;
    std::int32_t targetId = 0;
    std::uint32_t xi = 0, yi = 0;
    for (const auto& s2 : snaps) {
        if (wantEntityId == 0 || s2.entityId == wantEntityId) {
            target = s2.object;
            targetId = s2.entityId;
            break;
        }
    }
    if (target == 0) {
        LOGE("requested entity_id not found: %d", wantEntityId);
        return 1;
    }
    if (const auto v = proc.read<std::uint32_t>(target + EntityOffsets{}.posXRegister)) xi = *v;
    if (const auto v = proc.read<std::uint32_t>(target + EntityOffsets{}.posYRegister)) yi = *v;

    std::uintptr_t values = 0;
    std::uint32_t count = 0;
    if (!reader.resolveRegisters(target, values, count)) {
        LOGE("could not solve register file");
        return 1;
    }

    std::printf("\n" "entity id=%d, %u registers @ %s   (x=slot %u, y=slot %u)" "\n",
                targetId, count, hexPtr(values).c_str(), xi, yi);
    std::printf("%.0f Hz, %.0f s. F9 = finish." "\n" "\n", hz, seconds);
    std::fflush(stdout);

    if (hz <= 0.0) hz = 200.0;
    const double periodMs = 1000.0 / hz;

    std::vector<double> cur(count), prev(count);
    if (!proc.readRaw(values, prev.data(), prev.size() * sizeof(double))) {
        LOGE("could not read registers");
        return 1;
    }

    struct Slot {
        std::uint64_t changes = 0;
        double minv = 0.0, maxv = 0.0;
        bool seen = false;
    };
    std::vector<Slot> slots(count);
    input::KeyEdge quitKey(VK_F9);
    bool warnedFocus = false;
    const double t0 = lg::elapsed_ms();
    std::uint64_t ticks = 0;

    while (true) {
        const double t = lg::elapsed_ms() - t0;
        if (t >= seconds * 1000.0) break;
        if (quitKey.pressed()) break;
        if (!proc.alive()) break;
        if (!input::isForeground(proc.pid())) {
            if (!warnedFocus) {
                std::printf("[%9.1f] game not in the foreground - switch to the Brawlhalla window, "
                            "recording starts there" "\n", t);
                std::fflush(stdout);
                warnedFocus = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        if (proc.readRaw(values, cur.data(), cur.size() * sizeof(double))) {
            ++ticks;
            for (std::uint32_t i = 0; i < count; ++i) {
                if (cur[i] == prev[i]) continue;
                auto& sl = slots[i];
                if (!sl.seen) {
                    sl.minv = sl.maxv = cur[i];
                    sl.seen = true;
                }
                sl.minv = (cur[i] < sl.minv) ? cur[i] : sl.minv;
                sl.maxv = (cur[i] > sl.maxv) ? cur[i] : sl.maxv;
                ++sl.changes;
                if (i != xi && i != yi && sl.changes < 400) {
                    std::printf("[%9.1f] slot %-2u : %.3f -> %.3f" "\n", t, i, prev[i], cur[i]);
                }
            }
            prev = cur;
        }
        std::this_thread::sleep_for(
            std::chrono::microseconds(static_cast<long long>(periodMs * 1000.0)));
    }

    std::printf("\n" "--- %llu samples ---" "\n",
                static_cast<unsigned long long>(ticks));
    std::printf("%-6s %-10s %-14s %-14s %s" "\n", "slot", "changes", "min", "max", "note");
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& sl = slots[i];
        const char* note = (i == xi) ? "x" : (i == yi) ? "y" : "";
        std::printf("%-6u %-10llu %-14.3f %-14.3f %s" "\n", i,
                    static_cast<unsigned long long>(sl.changes), sl.minv, sl.maxv, note);
    }
    std::fflush(stdout);
    return 0;
}

int runPadSweep(const std::wstring& exeName, const std::wstring& airModule,
                std::int32_t wantEntityId, double holdMs, double gapMs, double waitSec) {
    GamepadInput pad;
    std::string perr;
    if (!pad.connect(perr)) {
        LOGE("could not open virtual pad: %s", perr.c_str());
        return 1;
    }
    if (waitSec > 0.0) {
        std::printf("\n" "Virtual pad plugged in. Now CLOSE Brawlhalla and REOPEN it." "\n");
        std::printf("Waiting %.0f seconds, the pad will stay plugged in for this duration." "\n", waitSec);
        std::fflush(stdout);
        const double tw = lg::elapsed_ms();
        while (lg::elapsed_ms() - tw < waitSec * 1000.0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }

    Process proc;
    std::string aerr;
    for (int i = 0; i < 60; ++i) {
        if (proc.attachByName(exeName, aerr)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
    if (!proc.attached()) {
        LOGE("could not attach to process: %s", aerr.c_str());
        return 1;
    }
    LOGI("attached: pid %lu", proc.pid());

    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }

    std::printf("\n" "Waiting for Brawlhalla to come to the foreground (at most 180 s)..." "\n");
    std::fflush(stdout);
    bool focused = false;
    for (int i = 0; i < 1800; ++i) {
        if (input::isForeground(proc.pid())) { focused = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!focused) {
        LOGE("game did not come to the foreground");
        return 1;
    }
    std::printf("game in the foreground, starting in 3 s" "\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));

    // Wait until the match starts: there is no Entity in the menu.
    std::vector<EntitySnapshot> snaps;
    std::uintptr_t target = 0;
    for (int attempt = 0; attempt < 40 && target == 0; ++attempt) {
        std::size_t scannedMB = 0;
        snaps.clear();
        findEntities(proc, reader, snaps, 16, scannedMB);
        for (const auto& s2 : snaps) {
            if (wantEntityId != 0 && s2.entityId != wantEntityId) continue;
            target = s2.object;
            break;
        }
        if (target == 0 && !snaps.empty()) target = snaps.front().object;
        if (target == 0) {
            if (attempt == 0) {
                std::printf("no entity (are you in the menu?) - waiting for the match to start..."
                            "\n");
                std::fflush(stdout);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        }
    }
    if (target == 0) {
        LOGE("entity not found (match did not start)");
        return 1;
    }
    std::printf("watching entity %llX" "\n" "\n", static_cast<unsigned long long>(target));
    std::fflush(stdout);

    const char* names[] = {"lt", "rt", "a", "b", "x", "y", "lb", "rb"};
    const std::size_t bodyBytes = 0x400;
    const std::vector<std::size_t> noisy = {0x20, 0x4C, 0x124, 0x128, 0x21C};
    std::vector<unsigned char> base(bodyBytes), cur(bodyBytes);

    // Each input is tried 2 times. Dodge pointers (+0x58 / +0x268) are also
    // counted separately so they do not get lost in the noise.
    std::map<std::string, int> dodgeHits;
    std::vector<std::string> order;
    for (int pass = 0; pass < 2; ++pass) {
    for (const char* name : names) {
        const bool isTrigger = (std::string(name) == "lt" || std::string(name) == "rt");
        const std::uint16_t mask = isTrigger ? 0 : GamepadInput::buttonFromName(name);
        if (!isTrigger && mask == 0) continue;
        if (pass == 0) order.push_back(name);
        if (!input::isForeground(proc.pid())) {
            LOGW("no focus, waiting...");
            for (int w = 0; w < 1200 && !input::isForeground(proc.pid()); ++w) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        }
        if (!proc.readRaw(target, base.data(), base.size())) continue;

        const double tPress = lg::elapsed_ms();
        if (isTrigger) {
            pad.setTrigger(std::string(name) == "rt", 255);
        } else {
            pad.setButton(mask, true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(holdMs)));
        if (isTrigger) {
            pad.setTrigger(std::string(name) == "rt", 0);
        } else {
            pad.setButton(mask, false);
        }

        int changed = 0;
        bool dodgeSeen = false;
        double dodgeAt = 0.0;
        const double until = tPress + 700.0;
        while (lg::elapsed_ms() < until) {
            if (proc.readRaw(target, cur.data(), cur.size())) {
                for (std::size_t o = 0; o + 4 <= cur.size(); o += 4) {
                    if (std::memcmp(cur.data() + o, base.data() + o, 4) == 0) continue;
                    std::memcpy(base.data() + o, cur.data() + o, 4);
                    if (std::find(noisy.begin(), noisy.end(), o) != noisy.end()) continue;
                    ++changed;
                    if ((o == 0x58 || o == 0x268) && !dodgeSeen) {
                        dodgeSeen = true;
                        dodgeAt = lg::elapsed_ms() - tPress;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (dodgeSeen) ++dodgeHits[name];
        std::printf("round %d  %-4s : %3d fields changed  %s" "\n", pass + 1, name, changed,
                    dodgeSeen ? "<<< DODGE" : "");
        if (dodgeSeen) std::printf("              dodge pointer at +%.1f ms" "\n", dodgeAt);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(gapMs)));
    }
    }

    std::printf("\n" "--- result: how many rounds each input produced a dodge ---" "\n");
    for (const auto& n : order) {
        std::printf("  %-4s : %d / 2" "\n", n.c_str(), dodgeHits[n]);
    }
    std::fflush(stdout);
    return 0;
}

namespace {

bool findLocalEntity(const Process& proc, const EntityReader& reader, std::uintptr_t& local) {
    std::vector<EntitySnapshot> roster;
    if (!collectEntities(proc, reader, roster, 16) || roster.empty()) return false;
    std::vector<EntitySnapshot> locals;
    for (const auto& e : roster) {
        if (e.game == 0) continue;
        const auto p = proc.read<std::uint64_t>(e.game + 0x620);
        if (p && static_cast<std::uintptr_t>(*p) == e.object) locals.push_back(e);
    }
    if (locals.empty()) return false;
    local = locals.front().object;
    if (locals.size() > 1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        for (const auto& l : locals) {
            EntitySnapshot now{};
            if (reader.read(l.object, now) &&
                (std::fabs(now.x - l.x) > 0.5 || std::fabs(now.y - l.y) > 0.5)) {
                local = l.object;
                break;
            }
        }
    }
    return true;
}

}  // namespace

int runInputWatch(const Process& proc, const std::wstring& airModule, double seconds,
                  std::size_t inputOff) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::uintptr_t local = 0;
    if (!findLocalEntity(proc, reader, local)) {
        LOGE("own character not found (are you in a match?)");
        return 1;
    }
    struct Region {
        std::string name;
        std::uintptr_t base = 0;
        std::vector<unsigned char> prev, cur;
    };
    std::vector<Region> regions;
    auto addRegion = [&](const std::string& name, std::uintptr_t base, std::size_t len) {
        Region r;
        r.name = name;
        r.base = base;
        r.prev.resize(len);
        r.cur.resize(len);
        if (!proc.readRaw(base, r.prev.data(), len)) return false;
        regions.push_back(std::move(r));
        return true;
    };
    addRegion("ent", local, 0x600);
    const auto icRaw = proc.read<std::uint64_t>(local + inputOff);
    const std::uintptr_t ic = icRaw ? static_cast<std::uintptr_t>(*icRaw & ~std::uint64_t{7}) : 0;
    if (ic == 0 || !proc.plausiblePointer(ic) || !addRegion("ic", ic, 0x300)) {
        LOGE("input object could not be read (+0x%zX = 0x%llX)", inputOff,
             static_cast<unsigned long long>(icRaw.value_or(0)));
        return 1;
    }
    // One level down: pointer fields inside ic.
    const std::size_t icRegion = regions.size() - 1;
    for (std::size_t o = 0x10; o + 8 <= 0x300 && regions.size() < 40; o += 8) {
        std::uint64_t q = 0;
        std::memcpy(&q, regions[icRegion].prev.data() + o, 8);
        const std::uintptr_t p = static_cast<std::uintptr_t>(q & ~std::uint64_t{7});
        if (p == 0 || p == ic || p == local || !proc.plausiblePointer(p)) continue;
        char nm[32];
        std::snprintf(nm, sizeof(nm), "ic+%03zX>", o);
        addRegion(nm, p, 0x200);
    }
    LOGI("own=0x%llX ic=0x%llX, watching %zu regions, %.0f s (read-only)",
         static_cast<unsigned long long>(local), static_cast<unsigned long long>(ic),
         regions.size(), seconds);

    const int keyVks[] = {VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, VK_SPACE, 'C', 'X', 'V', 'K'};
    const char* keyNames[] = {"LEFT", "RIGHT", "UP", "DOWN", "SPACE", "C", "X", "V", "K"};
    constexpr int kKeys = 9;
    bool keyDown[kKeys] = {};
    double keyEdge[kKeys];
    int keyEdges[kKeys] = {};
    for (double& e : keyEdge) e = -1e9;

    struct Stat {
        int changes = 0;
        int aligned[kKeys] = {};
        std::vector<std::int32_t> values;
    };
    std::map<std::pair<std::size_t, std::size_t>, Stat> stats;

    const double t0 = lg::elapsed_ms();
    while (lg::elapsed_ms() - t0 < seconds * 1000.0) {
        const double now = lg::elapsed_ms();
        for (int k = 0; k < kKeys; ++k) {
            const bool d = (::GetAsyncKeyState(keyVks[k]) & 0x8000) != 0;
            if (d != keyDown[k]) {
                keyDown[k] = d;
                keyEdge[k] = now;
                ++keyEdges[k];
            }
        }
        for (std::size_t r = 0; r < regions.size(); ++r) {
            auto& R = regions[r];
            if (!proc.readRaw(R.base, R.cur.data(), R.cur.size())) continue;
            for (std::size_t o = 0; o + 4 <= R.cur.size(); o += 4) {
                if (std::memcmp(R.cur.data() + o, R.prev.data() + o, 4) == 0) continue;
                std::int32_t v = 0;
                std::memcpy(&v, R.cur.data() + o, 4);
                auto& st = stats[{r, o}];
                ++st.changes;
                if (st.values.size() < 12 &&
                    std::find(st.values.begin(), st.values.end(), v) == st.values.end()) {
                    st.values.push_back(v);
                }
                for (int k = 0; k < kKeys; ++k) {
                    if (now - keyEdge[k] <= 60.0) ++st.aligned[k];
                }
            }
            R.prev.swap(R.cur);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::printf("\n" "key transitions:");
    for (int k = 0; k < kKeys; ++k) std::printf(" %s=%d", keyNames[k], keyEdges[k]);
    std::printf("\n" "\n" "fields changing together with a key (at least half of the changes within 60 ms):" "\n");
    for (const auto& [key, st] : stats) {
        if (st.changes < 2 || st.changes > static_cast<int>(seconds * 25.0)) continue;
        int best = -1;
        double bestRatio = 0.0;
        for (int k = 0; k < kKeys; ++k) {
            if (keyEdges[k] < 2) continue;
            const double ratio = static_cast<double>(st.aligned[k]) / st.changes;
            if (ratio > bestRatio) {
                bestRatio = ratio;
                best = k;
            }
        }
        if (best < 0 || bestRatio < 0.5) continue;
        std::printf("  %-10s +0x%03zX  changes=%-4d  best key=%-5s (%.0f percent, key transitions %d)  values:",
                    regions[key.first].name.c_str(), key.second, st.changes, keyNames[best],
                    bestRatio * 100.0, keyEdges[best]);
        for (const auto v : st.values) std::printf(" %d", v);
        std::printf("\n");
    }
    std::fflush(stdout);
    return 0;
}

int runInjTest(const Process& proc, const std::wstring& airModule, std::uint16_t vk,
               double holdMs, int count, double gapMs, std::size_t watchOff, bool useScancode) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::vector<EntitySnapshot> roster;
    if (!collectEntities(proc, reader, roster, 16) || roster.empty()) {
        LOGE("entity not found (are you in a match?)");
        return 1;
    }
    // Own character: *(game + 0x620); if there are several match leftovers, the moving one.
    std::uintptr_t local = 0;
    std::vector<EntitySnapshot> locals;
    for (const auto& e : roster) {
        if (e.game == 0) continue;
        const auto p = proc.read<std::uint64_t>(e.game + 0x620);
        if (p && static_cast<std::uintptr_t>(*p) == e.object) locals.push_back(e);
    }
    if (locals.empty()) {
        LOGE("own character not found");
        return 1;
    }
    local = locals.front().object;
    if (locals.size() > 1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        for (const auto& l : locals) {
            EntitySnapshot now{};
            if (reader.read(l.object, now) &&
                (std::fabs(now.x - l.x) > 0.5 || std::fabs(now.y - l.y) > 0.5)) {
                local = l.object;
                break;
            }
        }
    }
    std::printf("\n" "injection test: vk=0x%02X mode=%s hold=%.0f ms, %d rounds, watched +0x%zX "
                "(+0x138 move id too)" "\n",
                vk, useScancode ? "scancode" : "vk", holdMs, count, watchOff);
    std::fflush(stdout);

    int hits = 0, done = 0;
    for (int i = 0; i < count; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(gapMs)));
        if (!input::isForeground(proc.pid())) {
            std::printf("round %d: game not in the foreground, skipped" "\n", i + 1);
            std::fflush(stdout);
            continue;
        }
        // Start once the field has returned to 0 and the user is not pressing the same key (at most 2 s).
        std::int32_t v0 = -1;
        for (int w = 0; w < 400; ++w) {
            const auto v = proc.read<std::int32_t>(local + watchOff);
            if (v && *v == 0 && (::GetAsyncKeyState(vk) & 0x8000) == 0) {
                v0 = 0;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (v0 != 0) {
            std::printf("round %d: field did not return to 0, skipped" "\n", i + 1);
            std::fflush(stdout);
            continue;
        }
        const std::int32_t mv0 = proc.read<std::int32_t>(local + 0x138).value_or(-1);
        const double t0 = lg::elapsed_ms();
        input::sendKeyEx(vk, true, useScancode);
        double firstChange = -1.0, firstMove = -1.0;
        std::int32_t newV = 0, newMv = 0;
        bool released = false;
        while (lg::elapsed_ms() - t0 < 500.0) {
            const double dt = lg::elapsed_ms() - t0;
            if (!released && dt >= holdMs) {
                input::sendKeyEx(vk, false, useScancode);
                released = true;
            }
            if (firstChange < 0.0) {
                const auto v = proc.read<std::int32_t>(local + watchOff);
                if (v && *v != 0) {
                    firstChange = dt;
                    newV = *v;
                }
            }
            if (firstMove < 0.0) {
                const auto m = proc.read<std::int32_t>(local + 0x138);
                if (m && *m != mv0) {
                    firstMove = dt;
                    newMv = *m;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!released) input::sendKeyEx(vk, false, useScancode);
        ++done;
        if (firstChange >= 0.0) ++hits;
        std::printf("round %d: +0x%zX %s  | move id %d -> %s" "\n", i + 1, watchOff,
                    firstChange >= 0.0
                        ? (std::string("CHANGED (+") + std::to_string(static_cast<int>(firstChange)) +
                           " ms -> " + std::to_string(newV) + ")").c_str()
                        : "unchanged",
                    mv0,
                    firstMove >= 0.0 ? (std::to_string(newMv) + " (+" +
                                        std::to_string(static_cast<int>(firstMove)) + " ms)")
                                           .c_str()
                                     : "same");
        std::fflush(stdout);
    }
    std::printf("\n" "RESULT: the field reacted in %d/%d rounds" "\n", hits, done);
    std::fflush(stdout);
    return 0;
}

int runDodgeTest(const Process& proc, const std::wstring& airModule, std::int32_t wantEntityId,
                 std::uint16_t vk, double holdMs, int rounds, double gapMs) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }

    std::printf("\n" "Waiting for the Brawlhalla window to come to the foreground (at most 180 s)..." "\n");
    std::fflush(stdout);
    bool focused = false;
    for (int i = 0; i < 1800; ++i) {
        if (input::isForeground(proc.pid())) {
            focused = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!focused) {
        LOGE("game did not come to the foreground");
        return 1;
    }
    std::printf("game in the foreground, starting in 3 s" "\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));

    std::vector<EntitySnapshot> snaps;
    std::size_t scannedMB = 0;
    findEntities(proc, reader, snaps, 16, scannedMB);

    struct Watched {
        std::uintptr_t object = 0;
        std::int32_t id = 0;
        std::vector<unsigned char> base;
    };
    std::vector<Watched> watched;
    for (const auto& s2 : snaps) {
        if (wantEntityId != 0 && s2.entityId != wantEntityId) continue;
        Watched w{};
        w.object = s2.object;
        w.id = s2.entityId;
        watched.push_back(std::move(w));
    }
    if (watched.empty()) {
        LOGE("entity not found (id=%d)", wantEntityId);
        return 1;
    }

    std::printf("watched entity:");
    for (const auto& w : watched) std::printf(" id=%d", w.id);
    std::printf("  | key 0x%02X, %d rounds, held %.0f ms" "\n" "\n", vk, rounds, holdMs);
    std::fflush(stdout);

    // Noise fields that change every frame (from the previous measurement) are eliminated.
    const std::vector<std::size_t> noisy = {0x20, 0x4C, 0x124, 0x128, 0x21C};

    const std::size_t bodyBytes = 0x400;
    std::vector<unsigned char> cur(bodyBytes);
    std::map<std::string, int> hitCounts;
    for (auto& w : watched) w.base.resize(bodyBytes);

    for (int round = 1; round <= rounds; ++round) {
        // If there is no focus, do not skip the round, wait for it to come back (at most 120 s).
        if (!input::isForeground(proc.pid())) {
            LOGW("no focus, waiting for round %d...", round);
            bool back = false;
            for (int w = 0; w < 1200; ++w) {
                if (input::isForeground(proc.pid())) {
                    back = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (!back) {
                LOGE("focus did not come back, test aborted");
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        }
        bool ok = true;
        for (auto& w : watched) {
            if (!proc.readRaw(w.object, w.base.data(), w.base.size())) ok = false;
        }
        if (!ok) {
            LOGE("could not read body");
            return 1;
        }

        const double tPress = lg::elapsed_ms();
        input::sendKeyEx(vk, true, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(holdMs)));
        input::sendKeyEx(vk, false, true);

        std::printf("--- round %d: pressed ---" "\n", round);
        std::fflush(stdout);

        int changed = 0;
        const double until = tPress + 800.0;
        while (lg::elapsed_ms() < until) {
            for (auto& w : watched) {
                if (!proc.readRaw(w.object, cur.data(), cur.size())) continue;
                for (std::size_t o = 0; o + 4 <= cur.size(); o += 4) {
                    if (std::memcmp(cur.data() + o, w.base.data() + o, 4) == 0) continue;
                    std::memcpy(w.base.data() + o, cur.data() + o, 4);
                    if (std::find(noisy.begin(), noisy.end(), o) != noisy.end()) continue;
                    std::int32_t newv = 0;
                    std::memcpy(&newv, cur.data() + o, 4);
                    std::printf("   +%7.1f ms  id=%d  +0x%04zX -> %d" "\n",
                                lg::elapsed_ms() - tPress, w.id, o, newv);
                    char key[40];
                    std::snprintf(key, sizeof(key), "id=%d +0x%04zX", w.id, o);
                    ++hitCounts[key];
                    ++changed;
                }
            }
            std::fflush(stdout);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (changed == 0) {
            std::printf("   (no field changed)" "\n");
            std::fflush(stdout);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    }

    std::printf("\n" "--- summary: how many rounds each field changed in ---" "\n");
    for (const auto& [key, n] : hitCounts) {
        std::printf("%-22s : %d" "\n", key.c_str(), n);
    }
    std::printf("\n" "A field that changes in every round is related to dodge." "\n");
    std::fflush(stdout);
    return 0;
}

int runWatch(const Process& proc, const std::wstring& airModule, double seconds, double hz) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;

    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }

    std::vector<EntitySnapshot> snaps;
    std::size_t scannedMB = 0;
    auto objects = findEntities(proc, reader, snaps, 16, scannedMB);
    if (objects.empty()) {
        LOGE("Entity not found (are you in a match?)");
        return 1;
    }
    std::printf("\nwatching %zu Entities (%.0f Hz, %.0f s). F7 = MARK, F9 = finish\n",
                objects.size(), hz, seconds);
    for (const auto& s : snaps) {
        std::printf("  id=%-5d team=%-3d object=%s\n", s.entityId, s.teamId,
                    hexPtr(s.object).c_str());
    }
    std::printf("\n");
    std::fflush(stdout);

    if (hz <= 0.0) hz = 250.0;
    const double periodMs = 1000.0 / hz;

    std::map<std::uintptr_t, EntitySnapshot> last;
    for (const auto& s : snaps) last[s.object] = s;
    std::map<std::int32_t, std::uint64_t> stateCounts;

    input::KeyEdge markKey(VK_F7);
    input::KeyEdge quitKey(VK_F9);
    const double t0 = lg::elapsed_ms();

    while (true) {
        const double t = lg::elapsed_ms() - t0;
        if (t >= seconds * 1000.0) break;
        if (quitKey.pressed()) break;
        if (markKey.pressed()) {
            std::printf("[%9.1f] ========== MARK ==========\n", t);
            std::fflush(stdout);
        }
        if (!proc.alive()) {
            LOGE("process closed");
            break;
        }

        for (const auto obj : objects) {
            EntitySnapshot cur{};
            if (!reader.read(obj, cur)) continue;
            auto& prev = last[obj];
            if (cur.stateId != prev.stateId || cur.dodgeActive != prev.dodgeActive) {
                std::printf("[%9.1f] id=%-4d team=%-2d state %-4d -> %-4d  dodge=%d  x=%.1f\n", t,
                            cur.entityId, cur.teamId, prev.stateId, cur.stateId, cur.dodgeActive,
                            cur.x);
                std::fflush(stdout);
                ++stateCounts[cur.stateId];
            }
            prev = cur;
        }

        std::this_thread::sleep_for(
            std::chrono::microseconds(static_cast<long long>(periodMs * 1000.0)));
    }

    std::printf("\n--- observed state values ---\n");
    for (const auto& [state, count] : stateCounts) {
        std::printf("state %-5d  %llu times\n", state, static_cast<unsigned long long>(count));
    }
    std::fflush(stdout);
    return 0;
}

} // namespace entscan

namespace entscan {

int runAs3Map(const Process& proc, const std::wstring& airModule, double seconds, int vk,
              std::uint32_t mask, const std::string& writePath, int testCount,
              std::size_t markerOff, double holdMs) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::uintptr_t local = 0;
    if (!findLocalEntity(proc, reader, local)) {
        LOGE("own character not found (are you in a match?)");
        return 1;
    }
    As3Calibrator cal(proc, mask, vk);
    std::string err;
    if (!cal.discover(local, err)) {
        LOGE("as3map: %s", err.c_str());
        return 1;
    }
    LOGI("own=0x%llX, %zu candidate controllers. Press the dodge key (vk 0x%02X) 4-5 times, releasing in between. "
         "At most %.0f s.",
         static_cast<unsigned long long>(local), cal.candidates(), vk, seconds);
    const double t0 = lg::elapsed_ms();
    int lastEdges = 0;
    while (!cal.finished() && lg::elapsed_ms() - t0 < seconds * 1000.0) {
        cal.sample(lg::elapsed_ms());
        if (cal.edges() != lastEdges) {
            lastEdges = cal.edges();
            LOGI("  press %d/%d", lastEdges, cal.minEdges());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::printf("%s", cal.dump().c_str());
    if (!cal.finished() || !cal.ok()) {
        LOGE("as3map inconclusive: %s", cal.finished() ? cal.report().c_str() : "time ran out");
        return 2;
    }
    const As3Offsets& o = cal.result();
    std::string downs;
    for (auto d : o.ctrlDown) {
        char b[24];
        std::snprintf(b, sizeof(b), "%s0x%llX", downs.empty() ? "" : ", ",
                      static_cast<unsigned long long>(d));
        downs += b;
    }
    char pressedStr[24] = "UNSET";
    if (o.ctrlPressed) {
        std::snprintf(pressedStr, sizeof(pressedStr), "0x%llX",
                      static_cast<unsigned long long>(*o.ctrlPressed));
    }
    LOGI("RESULT: Entity+0x%llX -> input(+0x%llX back) -> +0x%llX controller(+0x%llX back); "
         "l11=%s T6f=%s | %s",
         static_cast<unsigned long long>(o.entityInput), static_cast<unsigned long long>(o.inputEntity),
         static_cast<unsigned long long>(o.inputCtrl), static_cast<unsigned long long>(o.ctrlInput),
         downs.c_str(),
         pressedStr, cal.report().c_str());

    if (!writePath.empty()) {
        const std::string tag = as3BuildTag(proc.pid());
        char prov[160];
        std::snprintf(prov, sizeof(prov), "probe as3map, %d presses, %s", cal.edges(),
                      cal.report().c_str());
        if (As3Input::saveCalibration(writePath, tag, o, prov, err)) {
            LOGI("written: %s (build %s)", writePath.c_str(), tag.c_str());
        } else {
            LOGE("%s", err.c_str());
        }
    }

    if (testCount > 0) {
        As3Input in;
        if (!in.attach(proc.pid(), err)) {
            LOGE("%s", err.c_str());
            return 1;
        }
        in.setOffsets(o);
        in.setDodgeVk(static_cast<std::uint32_t>(vk));
        in.setLocalEntity(local);
        LOGI("write test: dodge will be written to memory %d times (do not press the key). Pointer +0x%zX", testCount,
             markerOff);
        int okCount = 0;
        for (int i = 0; i < testCount; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1200));
            const auto before = proc.read<std::int32_t>(local + markerOff);
            const double ts = lg::elapsed_ms();
            if (!in.press()) {
                LOGW("  round %d: could not write (%s)", i + 1, in.lastError().c_str());
                continue;
            }
            bool changed = false;
            double at = -1.0;
            while (lg::elapsed_ms() - ts < 700.0) {
                if (lg::elapsed_ms() - ts >= holdMs && in.holding()) in.release();
                const auto now = proc.read<std::int32_t>(local + markerOff);
                if (before && now && *now != *before) {
                    changed = true;
                    at = lg::elapsed_ms() - ts;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (in.holding()) {
                while (lg::elapsed_ms() - ts < holdMs) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                in.release();
            }
            if (changed) ++okCount;
            LOGI("  round %d: %s", i + 1,
                 changed ? ("dodge PROCESSED +" + std::to_string(static_cast<int>(at)) + " ms").c_str()
                         : "pointer unchanged");
        }
        LOGI("WRITE RESULT: %d/%d", okCount, testCount);
    }
    return 0;
}

}  // namespace entscan

namespace entscan {

// Writes the dodge bit with the saved AS3 calibration and watches what follows:
// every change in the controller (C) and input object (P) fields + the dodge pointer.
int runAs3Poke(const Process& proc, const std::wstring& airModule, const std::string& calibPath,
               int count, double holdMs, double watchMs, bool writePressed) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::uintptr_t local = 0;
    if (!findLocalEntity(proc, reader, local)) {
        LOGE("own character not found (are you in a match?)");
        return 1;
    }
    As3Offsets o;
    std::string why;
    if (!As3Input::loadCalibration(calibPath, as3BuildTag(proc.pid()), o, why)) {
        LOGE("calibration: %s", why.c_str());
        return 1;
    }
    if (!writePressed) o.ctrlPressed.reset();
    As3Input in;
    std::string err;
    if (!in.attach(proc.pid(), err)) {
        LOGE("%s", err.c_str());
        return 1;
    }
    in.setOffsets(o);
    in.setLocalEntity(local);
    std::uintptr_t ctrl = 0;
    if (!in.resolve(ctrl)) {
        LOGE("chain: %s", in.lastError().c_str());
        return 1;
    }
    const auto pq = proc.read<std::uint64_t>(local + o.entityInput);
    const std::uintptr_t input = pq ? static_cast<std::uintptr_t>(*pq & ~std::uint64_t{7}) : 0;
    LOGI("own=0x%llX input=0x%llX controller=0x%llX l11=+0x%llX T6f=%s",
         static_cast<unsigned long long>(local), static_cast<unsigned long long>(input),
         static_cast<unsigned long long>(ctrl), static_cast<unsigned long long>(o.ctrlDown.front()),
         o.ctrlPressed ? "will be written" : "will not be written");

    struct Reg {
        const char* name;
        std::uintptr_t base;
        std::size_t len;
        std::vector<unsigned char> prev, cur;
    };
    std::vector<Reg> regs = {{"C", ctrl, 0x100, {}, {}}, {"P", input, 0x200, {}, {}},
                             {"E", local, 0x400, {}, {}}};
    for (auto& r : regs) {
        r.prev.resize(r.len);
        r.cur.resize(r.len);
    }
    int ok = 0;
    for (int t = 0; t < count; ++t) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        for (auto& r : regs) proc.readRaw(r.base, r.prev.data(), r.len);
        const double t0 = lg::elapsed_ms();
        if (!in.press()) {
            LOGW("round %d: could not write (%s)", t + 1, in.lastError().c_str());
            continue;
        }
        std::printf("--- round %d (written t=0)\n", t + 1);
        bool released = false, dodged = false;
        int lines = 0;
        while (lg::elapsed_ms() - t0 < watchMs) {
            const double now = lg::elapsed_ms() - t0;
            if (!released && now >= holdMs) {
                in.release();
                released = true;
                std::printf("  %6.1f ms  [released]\n", now);
            }
            for (auto& r : regs) {
                if (!proc.readRaw(r.base, r.cur.data(), r.len)) continue;
                for (std::size_t off = 0; off + 4 <= r.len; off += 4) {
                    if (std::memcmp(r.cur.data() + off, r.prev.data() + off, 4) == 0) continue;
                    std::uint32_t a = 0, b = 0;
                    std::memcpy(&a, r.prev.data() + off, 4);
                    std::memcpy(&b, r.cur.data() + off, 4);
                    const bool interesting = r.name[0] != 'E' || off == 0x58 || off == 0x268 ||
                                             ((a ^ b) & 0x100) != 0;
                    if (r.name[0] == 'E' && (off == 0x58 || off == 0x268)) dodged = true;
                    if (interesting && lines < 60) {
                        std::printf("  %6.1f ms  %s+0x%03zX  0x%X -> 0x%X\n", now, r.name, off, a, b);
                        ++lines;
                    }
                }
                std::memcpy(r.prev.data(), r.cur.data(), r.len);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (!released) in.release();
        if (dodged) ++ok;
        std::printf("  result: %s\n", dodged ? "DODGE POINTER CHANGED" : "pointer unchanged");
        std::fflush(stdout);
    }
    LOGI("POKE RESULT: %d/%d", ok, count);
    return 0;
}

}  // namespace entscan

namespace entscan {

// At which stage does the keyboard dodge disappear? READ-ONLY (does not write to the game).
//   1) did the key reach the game's AS3 keyboard mask : _-x3N._-l11 & 0x100
//   2) did the game's input accumulator receive it    : _-02v._-v3J & 0x100
//   3) did the character dodge                        : Entity+marker / +0x268
// First the user's physical presses (reference), then SendInput presses.
int runKbTrace(const Process& proc, const std::wstring& airModule, const std::string& calibPath,
               int vk, std::uint32_t mask, double passiveSec, int count, double holdMs,
               double gapMs, bool useScancode, std::size_t v3jOff, std::size_t markerOff) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::uintptr_t local = 0;
    if (!findLocalEntity(proc, reader, local)) {
        LOGE("own character not found (are you in a match / training?)");
        return 1;
    }
    As3Offsets o;
    std::string why;
    const bool haveCalib = As3Input::loadCalibration(calibPath, as3BuildTag(proc.pid()), o, why);
    auto untag = [](std::uint64_t v) { return static_cast<std::uintptr_t>(v & ~std::uint64_t{7}); };
    std::uintptr_t P = 0, C = 0;
    if (haveCalib) {
        if (const auto q = proc.read<std::uint64_t>(local + o.entityInput)) P = untag(*q);
        const auto back = P ? proc.read<std::uint64_t>(P + o.inputEntity) : std::nullopt;
        if (!back || untag(*back) != local) P = 0;
        if (P) {
            if (const auto q = proc.read<std::uint64_t>(P + o.inputCtrl)) C = untag(*q);
            const auto b2 = C ? proc.read<std::uint64_t>(C + o.ctrlInput) : std::nullopt;
            if (!b2 || untag(*b2) != P) C = 0;
        }
    }
    if (C == 0) {
        // No saved measurement / it does not hold: re-measure from the user's presses (read).
        LOGI("calibration unusable (%s). Press the dodge key (vk 0x%02X) 4-5 times...",
             haveCalib ? "chain did not hold" : why.c_str(), vk);
        As3Calibrator cal(proc, mask, vk);
        std::string err;
        if (!cal.discover(local, err)) {
            LOGE("%s", err.c_str());
            return 1;
        }
        const double t0 = lg::elapsed_ms();
        while (!cal.finished() && lg::elapsed_ms() - t0 < 90000.0) {
            cal.sample(lg::elapsed_ms());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!cal.ok()) {
            LOGE("no measurement: %s", cal.report().c_str());
            return 2;
        }
        o = cal.result();
        P = untag(proc.read<std::uint64_t>(local + o.entityInput).value_or(0));
        C = untag(proc.read<std::uint64_t>(P + o.inputCtrl).value_or(0));
    }
    const std::uintptr_t l11Addr = C + o.ctrlDown.front();
    const std::uintptr_t v3jAddr = P + v3jOff;
    LOGI("own=0x%llX input=0x%llX controller=0x%llX | l11=+0x%llX v3J=+0x%zX pointer=+0x%zX/+0x268",
         static_cast<unsigned long long>(local), static_cast<unsigned long long>(P),
         static_cast<unsigned long long>(C), static_cast<unsigned long long>(o.ctrlDown.front()), v3jOff,
         markerOff);

    struct Snap {
        std::uint32_t l11 = 0, v3j = 0;
        std::int32_t mk = 0, ty = 0;
    };
    auto snap = [&] {
        Snap s;
        s.l11 = proc.read<std::uint32_t>(l11Addr).value_or(0);
        s.v3j = proc.read<std::uint32_t>(v3jAddr).value_or(0);
        s.mk = proc.read<std::int32_t>(local + markerOff).value_or(0);
        s.ty = proc.read<std::int32_t>(local + 0x268).value_or(0);
        return s;
    };
    struct Res {
        double l11 = -1, v3j = -1, dodge = -1;
    };
    // 600 ms from t0: the first moment each stage is seen. If releaseAt > 0, releases at that moment.
    auto measure = [&](double t0, const Snap& before, double releaseAt) {
        Res r;
        bool released = releaseAt <= 0.0;
        while (true) {
            const double dt = lg::elapsed_ms() - t0;
            if (dt > 600.0) break;
            if (!released && dt >= releaseAt) {
                input::sendKeyEx(static_cast<std::uint16_t>(vk), false, useScancode);
                released = true;
            }
            const Snap s = snap();
            if (r.l11 < 0 && (s.l11 & mask)) r.l11 = dt;
            if (r.v3j < 0 && (s.v3j & mask)) r.v3j = dt;
            if (r.dodge < 0 && (s.mk != before.mk || s.ty != before.ty)) r.dodge = dt;
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (!released) input::sendKeyEx(static_cast<std::uint16_t>(vk), false, useScancode);
        return r;
    };
    auto fmt = [](double v) {
        char b[24];
        if (v < 0) return std::string("   NONE ");
        std::snprintf(b, sizeof(b), "%5.1f ms", v);
        return std::string(b);
    };
    auto state = [&] {
        char b[96];
        std::snprintf(b, sizeof(b), "s2B4=%d stun=%d/%d",
                      proc.read<std::int32_t>(local + 0x2B4).value_or(-1),
                      proc.read<std::int32_t>(local + 0x1A0).value_or(-1),
                      proc.read<std::int32_t>(local + 0x1A4).value_or(-1));
        return std::string(b);
    };
    int n[2] = {0, 0}, a[2] = {0, 0}, b2[2] = {0, 0}, c[2] = {0, 0};
    auto tally = [&](int k, const Res& r) {
        ++n[k];
        if (r.l11 >= 0) ++a[k];
        if (r.v3j >= 0) ++b2[k];
        if (r.dodge >= 0) ++c[k];
    };

    // 1) Physical presses (reference)
    if (passiveSec > 0.0) {
        LOGI("1/2 REFERENCE: press the dodge key (vk 0x%02X) yourself 8 times, wait 1-2 s in between "
             "(at most %.0f s).",
             vk, passiveSec);
        Snap last = snap();
        bool prev = (::GetAsyncKeyState(vk) & 0x8000) != 0;
        const double tEnd = lg::elapsed_ms() + passiveSec * 1000.0;
        while (lg::elapsed_ms() < tEnd && n[0] < 8) {
            const bool d = (::GetAsyncKeyState(vk) & 0x8000) != 0;
            if (d && !prev) {
                const double t0 = lg::elapsed_ms();
                const std::string st = state();
                const Res r = measure(t0, last, 0.0);
                tally(0, r);
                std::printf("  physical %2d: l11 %s  v3J %s  dodge %s  | %s\n", n[0], fmt(r.l11).c_str(),
                            fmt(r.v3j).c_str(), fmt(r.dodge).c_str(), st.c_str());
                std::fflush(stdout);
            }
            prev = d;
            last = snap();
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    // 2) SendInput presses
    if (count > 0) {
        if (passiveSec > 0.0) {
            // A short pause so the user lifts their hand; the last physical press should have been released.
            std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        }
        LOGI("2/2 INJECTED: %d SendInput presses (%s), held %.0f ms. Do not touch the keys, keep the game window in the foreground.",
             count, useScancode ? "scancode" : "vk", holdMs);
        for (int i = 0; i < count; ++i) {
            double waited = 0.0;
            while (!input::isForeground(proc.pid()) || (::GetAsyncKeyState(vk) & 0x8000) != 0) {
                if (waited == 0.0 || waited >= 5000.0) {
                    LOGI("  game window not in the foreground, waiting...");
                    waited = 0.0;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                waited += 100.0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(gapMs)));
            const Snap before = snap();
            const std::string st = state();
            const double t0 = lg::elapsed_ms();
            input::sendKeyEx(static_cast<std::uint16_t>(vk), true, useScancode);
            const Res r = measure(t0, before, holdMs);
            tally(1, r);
            std::printf("  injected %2d: l11 %s  v3J %s  dodge %s  | %s\n", n[1], fmt(r.l11).c_str(),
                        fmt(r.v3j).c_str(), fmt(r.dodge).c_str(), st.c_str());
            std::fflush(stdout);
        }
    }
    LOGI("SUMMARY physical: l11 %d/%d, v3J %d/%d, dodge %d/%d", a[0], n[0], b2[0], n[0], c[0], n[0]);
    LOGI("SUMMARY injected: l11 %d/%d, v3J %d/%d, dodge %d/%d", a[1], n[1], b2[1], n[1], c[1], n[1]);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// dodgewatch: watches live that dodge was accepted and its lock fields (does NOT WRITE to game memory).
// Offsets derived from the BrawlhallaAir.swf DoABC #11 Entity slot order (layout.py):
//   _-a1k +0x190 : when Entity.Dodge accepts = game time (m3116 @1086)
//   _-N1J +0x058 : X59(true) inside Dodge (m3116 @1078), read via _-a10() (hidden bool)
//   game time    : _-63d._-36y(+0x16C) &~15 + _-71w(+0x1FC)  (c3O m3329 @422..@610)
// ---------------------------------------------------------------------------------------------
int runDodgeWatch(const Process& proc, const std::wstring& airModule, int vk, double passiveSec,
                  int physCount, bool inject, const std::string& tracePath) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::uintptr_t local = 0;
    if (!findLocalEntity(proc, reader, local)) {
        LOGE("own character not found (are you in a match / training?)");
        return 1;
    }
    std::uintptr_t game = 0;
    {
        std::vector<EntitySnapshot> roster;
        collectEntities(proc, reader, roster, 16);
        for (const auto& e : roster)
            if (e.object == local) game = e.game;
    }
    if (game == 0) {
        LOGE("game object (_-63d) not found");
        return 1;
    }

    struct WF {
        std::size_t off;
        const char* name;
        char kind;  // u: raw, b: hidden bool, t: time (relative to game time), x: hex
    };
    static const WF kWF[] = {
        {0x058, "a10", 'b'}, {0x150, "b5j", 'b'}, {0x068, "33r", 'u'}, {0x080, "43Z", 'u'},
        {0x08C, "G4s", 'u'}, {0x0B8, "L1D", 'u'}, {0x0D0, "j1f", 'u'}, {0x108, "Um", 'u'},
        {0x138, "3x", 'u'},  {0x148, "Z6L", 'u'}, {0x170, "C3I", 't'}, {0x17C, "u3v", 't'},
        {0x184, "j41", 't'}, {0x18C, "r5B", 't'}, {0x190, "a1k", 't'}, {0x1A0, "46g", 'u'},
        {0x1A4, "D3z", 'u'}, {0x208, "9", 't'},   {0x20C, "o3H", 't'}, {0x214, "h66", 't'},
        {0x228, "I4u", 'u'}, {0x254, "13d", 'u'}, {0x268, "c54", 'u'}, {0x26C, "xB", 'u'},
        {0x270, "i1w", 'u'}, {0x274, "U2w", 'u'}, {0x278, "Y4b", 'u'}, {0x284, "O4s", 'u'},
        {0x2B4, "HU", 'u'},  {0x2B8, "f1A", 'u'}, {0x2C0, "r5w", 'x'},
    };
    constexpr std::size_t kN = sizeof(kWF) / sizeof(kWF[0]);
    constexpr std::size_t kBase = 0x20, kLen = 0x2C0;  // 32-bit slot region 0x20..0x2DC

    auto obool = [](std::uint32_t x) { return (x & (1u << ((x >> 24) & 31))) != 0; };
    struct St {
        std::uint32_t v[kN] = {};
        std::uint32_t g = 0;
        bool ok = false;
    };
    std::vector<std::uint8_t> buf(kLen);
    auto readSt = [&](St& s) {
        s.ok = proc.readRaw(local + kBase, buf.data(), kLen);
        if (!s.ok) return;
        for (std::size_t i = 0; i < kN; ++i) {
            std::uint32_t x;
            std::memcpy(&x, &buf[kWF[i].off - kBase], 4);
            s.v[i] = kWF[i].kind == 'b' ? (obool(x) ? 1u : 0u) : x;
        }
        const auto a = proc.read<std::uint32_t>(game + 0x16C);
        const auto b = proc.read<std::uint32_t>(game + 0x1FC);
        s.g = (a && b) ? ((*a & ~15u) + *b) : 0;
    };
    auto idx = [&](const char* n) {
        for (std::size_t i = 0; i < kN; ++i)
            if (std::strcmp(kWF[i].name, n) == 0) return i;
        return kN;
    };
    const std::size_t iA1k = idx("a1k");
    auto fmtField = [&](std::size_t i, std::uint32_t v, std::uint32_t g) {
        char b[48];
        if (kWF[i].kind == 't')
            std::snprintf(b, sizeof(b), v == 0 ? "0" : "%+d", v == 0 ? 0 : static_cast<int>(v - g));
        else if (kWF[i].kind == 'x')
            std::snprintf(b, sizeof(b), "0x%X", v);
        else
            std::snprintf(b, sizeof(b), "%u", v);
        return std::string(b);
    };
    auto stateLine = [&](const St& s) {
        static const char* show[] = {"a10", "b5j", "Z6L", "O4s", "I4u", "13d", "43Z", "33r", "j1f",
                                     "3x",  "a1k", "9",   "o3H", "u3v", "r5w", "46g", "D3z"};
        std::string out;
        for (const char* n : show) {
            const std::size_t i = idx(n);
            out += ' ';
            out += n;
            out += '=';
            out += fmtField(i, s.v[i], s.g);
        }
        return out;
    };

    std::FILE* tf = ::_fsopen(tracePath.c_str(), "w", _SH_DENYNO);
    if (!tf) LOGW("could not open trace file: %s", tracePath.c_str());
    St cur, prev;
    readSt(prev);
    if (!prev.ok) {
        LOGE("could not read entity");
        return 1;
    }
    {
        const auto r = [&](std::size_t o) { return proc.read<std::uint32_t>(game + o).value_or(0); };
        LOGI("own=0x%llX game=0x%llX | 36y=%u i62=%u 356=%u X43=%u 71w=%u -> g=%u a1k=%u",
             static_cast<unsigned long long>(local), static_cast<unsigned long long>(game), r(0x16C),
             r(0x128), r(0x178), r(0x138), r(0x1FC), prev.g, prev.v[iA1k]);
    }
    int changes[kN] = {};
    auto poll = [&] {
        readSt(cur);
        if (!cur.ok) return;
        if (tf) {
            const bool k = (::GetAsyncKeyState(vk) & 0x8000) != 0;
            for (std::size_t i = 0; i < kN; ++i) {
                if (cur.v[i] == prev.v[i] || changes[i] > 400) continue;
                ++changes[i];
                std::fprintf(tf, "%10.1f g=%u K=%d  %-4s %s -> %s%s\n", lg::elapsed_ms(), cur.g, k ? 1 : 0,
                             kWF[i].name, fmtField(i, prev.v[i], cur.g).c_str(),
                             fmtField(i, cur.v[i], cur.g).c_str(),
                             changes[i] == 400 ? "  (changes very often, silenced)" : "");
            }
            std::fflush(tf);
        }
        prev = cur;
    };

    struct Res {
        double acc = -1;  // acceptance delay ms
        int a1kRel = 0;   // new a1k - game time
    };
    // If a1k changes, dodge was accepted. holdMs >= 0: releases at that moment via SendInput;
    // < 0: physical, watches until the key is released + 400 ms.
    auto watch = [&](double t0, std::uint32_t a1k0, double holdMs) {
        Res r;
        bool released = holdMs < 0;
        double relAt = holdMs >= 0 ? holdMs : -1;
        while (true) {
            const double dt = lg::elapsed_ms() - t0;
            if (!released && dt >= holdMs) {
                input::sendKeyEx(static_cast<std::uint16_t>(vk), false, true);
                released = true;
            }
            if (holdMs < 0 && relAt < 0 && (::GetAsyncKeyState(vk) & 0x8000) == 0) relAt = dt;
            poll();
            if (r.acc < 0 && cur.ok && cur.v[iA1k] != a1k0) {
                r.acc = dt;
                r.a1kRel = static_cast<int>(cur.v[iA1k] - cur.g);
            }
            if (relAt >= 0 && dt > relAt + (holdMs < 0 ? 400.0 : 120.0)) break;
            if (dt > 2500.0) break;
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (!released) input::sendKeyEx(static_cast<std::uint16_t>(vk), false, true);
        return r;
    };
    int n[2] = {0, 0}, acc[2] = {0, 0};
    auto report = [&](int k, int no, const St& s0, double gapMs, double holdMs, const Res& r) {
        ++n[k];
        if (r.acc >= 0) ++acc[k];
        char head[96];
        if (r.acc >= 0)
            std::snprintf(head, sizeof(head), "ACCEPT %6.1f ms (a1k-g=%+d)", r.acc, r.a1kRel);
        else
            std::snprintf(head, sizeof(head), "REJECT                  ");
        char extra[48] = "";
        if (gapMs >= 0) std::snprintf(extra, sizeof(extra), " gap=%4.0f held=%3.0f", gapMs, holdMs);
        std::printf("  %s %2d:%s %s |%s\n", k == 0 ? "physical" : "injected", no, extra, head,
                    stateLine(s0).c_str());
        std::fflush(stdout);
        if (tf) {
            std::fprintf(tf, "---- %s %d %s\n", k == 0 ? "physical" : "injected", no, head);
            std::fflush(tf);
        }
    };

    // 1) Physical presses
    if (passiveSec > 0.0 && physCount > 0) {
        LOGI("1/2 REFERENCE: press the dodge key (vk 0x%02X) %d times. Mix it up: on the ground, in the air (jump+dodge), "
             "twice quickly in a row. (at most %.0f s)",
             vk, physCount, passiveSec);
        bool prevK = (::GetAsyncKeyState(vk) & 0x8000) != 0;
        const double tEnd = lg::elapsed_ms() + passiveSec * 1000.0;
        while (lg::elapsed_ms() < tEnd && n[0] < physCount) {
            const bool d = (::GetAsyncKeyState(vk) & 0x8000) != 0;
            if (d && !prevK) {
                const St s0 = prev;
                const Res r = watch(lg::elapsed_ms(), s0.v[iA1k], -1.0);
                report(0, n[0] + 1, s0, -1, -1, r);
                prevK = (::GetAsyncKeyState(vk) & 0x8000) != 0;
                continue;
            }
            prevK = d;
            poll();
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    // 2) SendInput presses: first decreasing intervals to find the cooldown, then a long hold
    if (inject) {
        struct Step {
            double gap, hold;
        };
        static const Step kSteps[] = {
            {2500, 60}, {2000, 60}, {1500, 60}, {1200, 60}, {1000, 60}, {2000, 60}, {800, 60},
            {2000, 60}, {600, 60},  {2000, 60}, {450, 60},  {2000, 60}, {300, 60},  {2000, 60},
            {200, 60},  {2000, 60}, {400, 900}, {2000, 60}, {600, 900}, {2000, 60},
        };
        if (passiveSec > 0.0) std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        LOGI("2/2 INJECTED: %zu presses (SendInput scancode). Do not touch the keys, keep the game window in the foreground.",
             sizeof(kSteps) / sizeof(kSteps[0]));
        double lastStart = lg::elapsed_ms();
        int no = 0;
        for (const Step& st : kSteps) {
            double waited = 0.0;
            while (!input::isForeground(proc.pid()) || (::GetAsyncKeyState(vk) & 0x8000) != 0) {
                if (waited == 0.0 || waited >= 5000.0) {
                    LOGI("  game window not in the foreground / key held, waiting...");
                    waited = 0.0;
                }
                poll();
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                waited += 100.0;
            }
            while (lg::elapsed_ms() - lastStart < st.gap) {
                poll();
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
            poll();
            const St s0 = prev;
            const double t0 = lg::elapsed_ms();
            const double gap = t0 - lastStart;
            lastStart = t0;
            input::sendKeyEx(static_cast<std::uint16_t>(vk), true, true);
            const Res r = watch(t0, s0.v[iA1k], st.hold);
            report(1, ++no, s0, gap, st.hold, r);
        }
    }
    if (tf) std::fclose(tf);
    LOGI("SUMMARY physical: accepted %d/%d", acc[0], n[0]);
    LOGI("SUMMARY injected: accepted %d/%d", acc[1], n[1]);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// attackwatch: measures the time between the moment the opponent's attack starts and the moment we are hit
// (does NOT WRITE to game memory). Offsets from the BrawlhallaAir.swf DoABC #11 slot order:
//   Entity._-t4d   +0x4C8 : _-t2E (power/move state)
//   _-t2E._-W4y    +0x0E8 : _-O4h (currently running power instance, otherwise null; IsDodgeLocked reads it)
//   _-O4h._-d6R    +0x084 : attack instance id
//   _-O4h._-D6J    +0x0E8 : PowerType ; PowerType._-x5Y +0x02C : power id
//   On the victim side (_-72h._-I2a, hit application m1660):
//   Entity._-m1D   +0x13C : the attack instance that hit me (= the attacker's d6R)
//   Entity._-3x    +0x138 : the power id that hit me (= x5Y)
//   Entity._-f1A   +0x2B8 : how many different attacks I took in a combo (old "attack flag")
// ---------------------------------------------------------------------------------------------
int runAttackWatch(const Process& proc, const std::wstring& airModule, double seconds,
                   const std::string& tracePath) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        LOGE("reader not ready: %s", reader.error().c_str());
        return 1;
    }
    std::uintptr_t local = 0;
    if (!findLocalEntity(proc, reader, local)) {
        LOGE("own character not found (are you in a match / training?)");
        return 1;
    }
    std::uintptr_t game = 0;
    std::vector<std::uintptr_t> opps;
    {
        std::vector<EntitySnapshot> roster;
        collectEntities(proc, reader, roster, 16);
        for (const auto& e : roster)
            if (e.object == local) game = e.game;
        for (const auto& e : roster)
            if (e.object != local && e.game == game && game != 0) opps.push_back(e.object);
    }
    if (game == 0 || opps.empty()) {
        LOGE("game object / opponent not found");
        return 1;
    }
    auto ptr = [&](std::uintptr_t a) -> std::uintptr_t {
        const auto v = proc.read<std::uint64_t>(a);
        return v ? static_cast<std::uintptr_t>(*v & ~std::uint64_t{7}) : 0;
    };
    auto u32 = [&](std::uintptr_t a) { return proc.read<std::uint32_t>(a).value_or(0); };
    auto gnow = [&] { return (u32(game + 0x16C) & ~15u) + u32(game + 0x1FC); };

    std::FILE* tf = ::_fsopen(tracePath.c_str(), "w", _SH_DENYNO);
    LOGI("own=0x%llX, %zu opponents. Watching for %0.f s. Have the bot/opponent hit you, and hit them too in between.",
         static_cast<unsigned long long>(local), opps.size(), seconds);

    constexpr std::size_t kLo = 0x20, kLen = 0xA8;  // _-O4h 32-bit slots 0x20..0xC4
    struct Atk {
        std::uintptr_t o4h = 0;
        std::uint32_t d6r = 0, pid = 0, startG = 0;
        double startMs = 0, startDist = -1;
        std::vector<std::uint8_t> blk;
        bool hit = false;
    };
    struct Done {
        std::uintptr_t opp;
        std::uint32_t d6r, pid, startG, endG;
        double startDist;
        bool hit;
    };
    std::map<std::uintptr_t, Atk> cur;
    std::vector<Done> recent;
    struct Stat {
        int starts = 0, hits = 0;
        std::vector<int> delays;
    };
    std::map<std::uint32_t, Stat> stats;

    auto entX = [&](std::uintptr_t o, double& x, double& y) {
        EntitySnapshot s{};
        if (!reader.read(o, s)) return false;
        x = s.x;
        y = s.y;
        return true;
    };
    auto distTo = [&](std::uintptr_t o) {
        double ax, ay, bx, by;
        if (!entX(local, ax, ay) || !entX(o, bx, by)) return -1.0;
        return std::sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by));
    };

    std::uint32_t lastM1D = u32(local + 0x13C);
    const double tEnd = lg::elapsed_ms() + seconds * 1000.0;
    int hitsTotal = 0, hitsMatched = 0;
    while (lg::elapsed_ms() < tEnd) {
        const std::uint32_t g = gnow();
        for (const auto o : opps) {
            const std::uintptr_t t2e = ptr(o + 0x4C8);
            const std::uintptr_t o4h = t2e ? ptr(t2e + 0xE8) : 0;
            std::uint32_t d6r = 0, pid = 0;
            std::vector<std::uint8_t> blk;
            if (o4h) {
                d6r = u32(o4h + 0x84);
                const std::uintptr_t pt = ptr(o4h + 0xE8);
                pid = pt ? u32(pt + 0x2C) : 0;
                blk.resize(kLen);
                if (!proc.readRaw(o4h + kLo, blk.data(), kLen)) blk.clear();
            }
            Atk& a = cur[o];
            const bool same = o4h != 0 && o4h == a.o4h && d6r == a.d6r;
            if (!same && a.o4h != 0) {
                recent.push_back({o, a.d6r, a.pid, a.startG, g, a.startDist, a.hit});
                if (tf) std::fprintf(tf, "%10.1f g=%u ENDED opp=%llX power=%u d6R=%u dur=%u ms hit=%d\n",
                                     lg::elapsed_ms(), g, static_cast<unsigned long long>(o), a.pid, a.d6r,
                                     g - a.startG, a.hit ? 1 : 0);
                a = Atk{};
            }
            if (!same && o4h != 0) {
                a.o4h = o4h;
                a.d6r = d6r;
                a.pid = pid;
                a.startG = g;
                a.startMs = lg::elapsed_ms();
                a.startDist = distTo(o);
                a.blk = blk;
                ++stats[pid].starts;
                if (tf) std::fprintf(tf, "%10.1f g=%u STARTED opp=%llX power=%u d6R=%u distance=%.0f\n",
                                     lg::elapsed_ms(), g, static_cast<unsigned long long>(o), pid, d6r,
                                     a.startDist);
            } else if (same && tf && blk.size() == kLen && a.blk.size() == kLen) {
                for (std::size_t off = 0; off < kLen; off += 4) {
                    std::uint32_t p0, p1;
                    std::memcpy(&p0, &a.blk[off], 4);
                    std::memcpy(&p1, &blk[off], 4);
                    if (p0 != p1)
                        std::fprintf(tf, "%10.1f g=%u   +%u ms  O4h+0x%02zX %u -> %u\n", lg::elapsed_ms(), g,
                                     g - a.startG, kLo + off, p0, p1);
                }
                a.blk = blk;
            }
        }
        // Were we hit?
        const std::uint32_t m1d = u32(local + 0x13C);
        if (m1d != lastM1D && m1d != 0) {
            ++hitsTotal;
            const std::uint32_t byPid = u32(local + 0x138);
            const char* src = "no match";
            int delay = -1;
            double sd = -1;
            for (auto& kv : cur) {
                if (kv.second.o4h && kv.second.d6r == m1d) {
                    kv.second.hit = true;
                    delay = static_cast<int>(g - kv.second.startG);
                    sd = kv.second.startDist;
                    src = "ongoing attack";
                }
            }
            if (delay < 0) {
                for (auto it = recent.rbegin(); it != recent.rend(); ++it) {
                    if (it->d6r == m1d) {
                        delay = static_cast<int>(g - it->startG);
                        sd = it->startDist;
                        src = "finished attack";
                        break;
                    }
                }
            }
            if (delay >= 0) {
                ++hitsMatched;
                ++stats[byPid].hits;
                stats[byPid].delays.push_back(delay);
            }
            std::printf("  YOU WERE HIT: power=%u instance=%u combo=%u | %d ms after the attack started (%s), "
                        "start distance %.0f, now %.0f\n",
                        byPid, m1d, u32(local + 0x2B8), delay, src, sd, opps.empty() ? -1.0 : distTo(opps[0]));
            std::fflush(stdout);
            if (tf) std::fprintf(tf, "%10.1f g=%u HIT power=%u instance=%u delay=%d\n", lg::elapsed_ms(), g,
                                 byPid, m1d, delay);
        }
        lastM1D = m1d;
        if (tf) std::fflush(tf);
        if (recent.size() > 64) recent.erase(recent.begin(), recent.begin() + 32);
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    if (tf) std::fclose(tf);
    std::printf("\nPOWER SUMMARY (power id: starts / hits on me / delay ms)\n");
    for (auto& kv : stats) {
        auto& d = kv.second.delays;
        std::sort(d.begin(), d.end());
        std::string ds;
        for (const int v : d) ds += std::to_string(v) + " ";
        std::printf("  power %5u: %3d starts, %3d hits  delay: %s\n", kv.first, kv.second.starts,
                    kv.second.hits, ds.c_str());
    }
    LOGI("SUMMARY: you were hit %d times, %d of them matched an opponent attack start", hitsTotal, hitsMatched);
    return 0;
}

}  // namespace entscan

namespace entscan {

// Finds the dodge fields via event correlation. As the user presses dodge, the Entity
// body is sampled in its entirety at high rate, then the time series of every 4-byte
// field is analyzed. Dodge signature (durations measured in the old build):
//   - dodge active  : 0 -> 1 -> 0, ~288 ms (ground) / ~352 ms (air)
//   - dodge cooldown: 0 -> 1 -> 0, ~1248 ms / ~1552 ms
//   - dodge start  : 0 -> large clock value -> 0 (resets when the cooldown ends)
// The three START AT THE SAME TIME; this triple signature arising by coincidence is very low probability.
int runDodgeFind(const Process& proc, const std::wstring& airModule, double seconds, double hz) {
    std::uintptr_t local = 0;
    std::vector<std::uintptr_t> opps;
    std::string why;
    if (!findMatchEntities(proc, airModule, local, opps, why)) {
        std::printf("own character not found: %s\n", why.c_str());
        return 1;
    }
    std::printf("\nown character: %s (%zu opponents)\n", hexPtr(local).c_str(), opps.size());

    // Address of the register file: state/timer fields may also be held here
    // as Numbers, so it is sampled together with the body.
    std::uintptr_t regValues = 0;
    {
        const EntityOffsets EO{};
        const VectorOffsets VO{};
        const auto store = proc.read<std::uint64_t>(local + EO.positionStore);
        if (store) {
            const auto vp =
                proc.read<std::uint64_t>(static_cast<std::uintptr_t>(*store) + EO.storeVector);
            if (vp) {
                const auto backing =
                    proc.read<std::uint64_t>(static_cast<std::uintptr_t>(*vp) + VO.backing);
                if (backing) {
                    regValues = static_cast<std::uintptr_t>(*backing) + VO.backingValues;
                }
            }
        }
    }
    std::printf("register file: %s\n", regValues ? hexPtr(regValues).c_str() : "(not found)");

    // Entity carries 282 slots (~0x8D0 bytes), so 0x800 was not enough.
    constexpr std::size_t kBody = 0x1000;
    const double periodMs = (hz > 0.0) ? (1000.0 / hz) : 5.0;
    const std::size_t want = static_cast<std::size_t>(seconds * 1000.0 / periodMs);
    std::printf("%zu samples x %zu bytes, %.1f ms interval (%.0f Hz), %.0f s\n", want, kBody, periodMs,
                hz, seconds);
    std::printf("\n>>> SWITCH TO THE GAME AND PRESS THE DODGE KEY AT INTERVALS (5-6 times,\n");
    std::printf(">>> leave ~2 seconds between presses so the cooldown ends).\n");

    // Movement wait gate: recording starts once the character ACTUALLY starts moving.
    // This way no empty recording is taken in the case of "I did not manage to switch to the game" or "the match was over"
    // (measured: on a frozen character only 8 of 1022 fields, all
    // GC fields, change and no register moves).
    if (regValues != 0) {
        std::printf(">>> Waiting for movement (at most 120 s). Walk your character, the recording\n");
        std::printf(">>> will start by itself then.\n");
        std::fflush(stdout);
        std::vector<double> prev(32, 0.0);
        bool have = proc.readRaw(regValues, prev.data(), prev.size() * 8);
        const auto waitStart = std::chrono::steady_clock::now();
        bool moved = false;
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - waitStart).count() <
               120.0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            std::vector<double> cur(32, 0.0);
            if (!proc.readRaw(regValues, cur.data(), cur.size() * 8)) continue;
            if (!have) {
                prev = cur;
                have = true;
                continue;
            }
            for (std::uint32_t k = 0; k < 32; ++k) {
                if (std::isfinite(cur[k]) && std::isfinite(prev[k]) &&
                    std::fabs(cur[k] - prev[k]) > 5.0) {
                    moved = true;
                    break;
                }
            }
            if (moved) break;
            prev = cur;
        }
        if (!moved) {
            std::printf("\nThe character did not move at all for 120 s: the match is not running\n");
            std::printf("(finished / in the menu / paused). Try again in a live match.\n");
            return 1;
        }
        std::printf(">>> movement detected, recording STARTING\n\n");
        std::fflush(stdout);
    }
    std::fflush(stdout);

    std::vector<std::vector<unsigned char>> samples;
    std::vector<double> ts;
    samples.reserve(want);
    ts.reserve(want);
    std::size_t failedReads = 0;
    std::vector<std::vector<double>> regs;
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < want; ++i) {
        const auto target = t0 + std::chrono::microseconds(
                                     static_cast<long long>(i * periodMs * 1000.0));
        std::this_thread::sleep_until(target);
        std::vector<unsigned char> b(kBody, 0);
        if (!proc.readRaw(local, b.data(), b.size())) {
            ++failedReads;
            if (!samples.empty()) b = samples.back();
        }
        if (regValues != 0) {
            std::vector<double> r(32, 0.0);
            if (proc.readRaw(regValues, r.data(), r.size() * 8)) regs.push_back(std::move(r));
            else if (!regs.empty()) regs.push_back(regs.back());
            else regs.push_back(std::vector<double>(32, 0.0));
        }
        const double now =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        samples.push_back(std::move(b));
        ts.push_back(now);
    }
    std::printf("sampling finished (%zu samples, %.0f ms)\n", samples.size(),
                ts.empty() ? 0.0 : ts.back());
    if (samples.size() < 20) {
        std::printf("not enough samples\n");
        return 1;
    }

    auto u32 = [&](std::size_t i, std::size_t o) {
        std::uint32_t v = 0;
        std::memcpy(&v, samples[i].data() + o, 4);
        return v;
    };

    struct Pulse {
        std::size_t off = 0;
        std::size_t startIdx = 0;
        double durMs = 0.0;
        std::uint32_t peak = 0;
    };
    // Diagnosis: is the body alive? If nothing changes at all, the match may be over / the object freed.
    {
        std::size_t changing = 0;
        std::vector<std::size_t> firstFew;
        for (std::size_t o = 8; o + 4 <= kBody; o += 4) {
            bool ch = false;
            for (std::size_t k = 1; k < samples.size(); ++k) {
                if (u32(k, o) != u32(0, o)) {
                    ch = true;
                    break;
                }
            }
            if (ch) {
                ++changing;
                if (firstFew.size() < 8) firstFew.push_back(o);
            }
        }
        std::printf("diagnosis: failed reads %zu / %zu, changed fields %zu / %zu\n", failedReads,
                    samples.size(), changing, (kBody - 8) / 4);
        if (changing == 0) {
            std::printf("\nThe body did NOT change AT ALL. Possible causes: match ended / character changed\n");
        std::printf("(object freed), or the game is paused. Try again in a match.\n");
            return 1;
        }
        std::printf("diagnosis: first changed fields:");
        for (const auto o : firstFew) std::printf(" +0x%zX", o);
        std::printf("\n");
    }

    // Register file diagnosis: which registers changed, what is the range.
    if (!regs.empty()) {
        std::printf("\n-- register file (32 Number) changes --\n");
        for (std::uint32_t k = 0; k < 32; ++k) {
            double lo = regs[0][k], hi = regs[0][k];
            std::size_t ch = 0;
            for (std::size_t i = 1; i < regs.size(); ++i) {
                if (regs[i][k] != regs[i - 1][k]) ++ch;
                if (std::isfinite(regs[i][k])) {
                    if (regs[i][k] < lo) lo = regs[i][k];
                    if (regs[i][k] > hi) hi = regs[i][k];
                }
            }
            if (ch == 0) continue;
            std::printf("  [%2u] %5zu changes  range %.1f .. %.1f\n", k, ch, lo, hi);
        }
    }

    std::vector<Pulse> pulses;
    for (std::size_t o = 8; o + 4 <= kBody; o += 4) {
        // Only clean pulses clamped to 0: physics fields change continuously and
        // do not form such a pattern, so this filter naturally discards noise.
        std::size_t edges = 0;
        for (std::size_t i = 1; i < samples.size(); ++i) {
            if (u32(i - 1, o) == 0 && u32(i, o) != 0) ++edges;
        }
        if (edges == 0 || edges > 12) continue;
        for (std::size_t i = 1; i < samples.size(); ++i) {
            if (!(u32(i - 1, o) == 0 && u32(i, o) != 0)) continue;
            std::uint32_t peak = 0;
            std::size_t j = i;
            for (; j < samples.size(); ++j) {
                const std::uint32_t v = u32(j, o);
                if (v == 0) break;
                if (v > peak) peak = v;
            }
            if (j >= samples.size()) continue;  // did not close within the sample window
            Pulse p;
            p.off = o;
            p.startIdx = i;
            p.durMs = ts[j] - ts[i];
            p.peak = peak;
            pulses.push_back(p);
            i = j;
        }
    }
    std::printf("clean pulse count: %zu\n", pulses.size());

    // Group pulses that start at the same moment into events.
    std::sort(pulses.begin(), pulses.end(),
              [](const Pulse& a, const Pulse& b) { return a.startIdx < b.startIdx; });
    std::printf("\n-- groups of pulses starting at the same moment (dodge event candidates) --\n");
    std::size_t i = 0;
    int events = 0;
    while (i < pulses.size()) {
        std::size_t j = i;
        while (j < pulses.size() && pulses[j].startIdx <= pulses[i].startIdx + 3) ++j;
        if (j - i >= 2) {
            ++events;
            std::printf("\n  event %d  t=%.0f ms  (%zu fields)\n", events, ts[pulses[i].startIdx],
                        j - i);
            for (std::size_t k = i; k < j; ++k) {
                const char* band = "";
                if (pulses[k].durMs >= 200.0 && pulses[k].durMs <= 500.0) band = " <- ACTIVE band";
                else if (pulses[k].durMs >= 900.0 && pulses[k].durMs <= 2200.0) band = " <- COOLDOWN band";
                const char* kind = (pulses[k].peak > 1000000u) ? " [clock value]" : "";
                std::printf("    +0x%-4zX  duration %7.0f ms  peak %-12u%s%s\n", pulses[k].off,
                            pulses[k].durMs, pulses[k].peak, kind, band);
            }
            // Other fields that change at the event moment (state / dodge type / direction candidates).
            const std::size_t e = pulses[i].startIdx;
            if (e >= 2 && e + 2 < samples.size()) {
                std::printf("    other fields changing at the event moment:");
                int shown = 0;
                for (std::size_t o = 8; o + 4 <= kBody; o += 4) {
                    const std::uint32_t a = u32(e - 2, o), b = u32(e + 2, o);
                    if (a == b) continue;
                    bool isPulse = false;
                    for (std::size_t k = i; k < j; ++k) {
                        if (pulses[k].off == o) isPulse = true;
                    }
                    if (isPulse) continue;
                    if (++shown > 18) {
                        std::printf(" ...");
                        break;
                    }
                    std::printf(" +0x%zX(%d->%d)", o, static_cast<int>(a), static_cast<int>(b));
                }
                std::printf("\n");
            }
        }
        i = j;
    }
    if (events == 0) {
        std::printf("  no groups at all. Did you press dodge? Was the game in the foreground?\n");
        std::printf("  Individual pulses (first 20):\n");
        for (std::size_t k = 0; k < pulses.size() && k < 20; ++k) {
            std::printf("    +0x%-4zX duration %7.0f ms peak %u\n", pulses[k].off, pulses[k].durMs,
                        pulses[k].peak);
        }
    }

    // Full timeline of the candidate fields: to verify the dodge signature one by one.
    // These offsets changed at the dodge moment in the 2026-12-03 measurement; +0x278 = 288/352 (dodge
    // duration), +0x280 = 1248/... (cooldown duration) are the same as the constants measured in the old build.
    {
        const std::size_t cand[] = {0x19C, 0x270, 0x278, 0x280, 0x78, 0xB8, 0x90, 0x3B8, 0x3BC};
        std::printf("\n-- timeline of the candidate fields (every value change) --\n");
        for (const auto o : cand) {
            if (o + 4 > kBody) continue;
            std::size_t changes = 0;
            for (std::size_t k = 1; k < samples.size(); ++k) {
                if (u32(k, o) != u32(k - 1, o)) ++changes;
            }
            std::printf("  +0x%-4zX (%zu changes)", o, changes);
            if (changes == 0) {
                std::printf(" constant %d\n", static_cast<int>(u32(0, o)));
                continue;
            }
            if (changes > 60) {
                std::printf(" too variable, skipped\n");
                continue;
            }
            std::printf("\n    t=0 value %d\n", static_cast<int>(u32(0, o)));
            for (std::size_t k = 1; k < samples.size(); ++k) {
                if (u32(k, o) == u32(k - 1, o)) continue;
                std::printf("    t=%-8.0f %11d -> %-11d\n", ts[k], static_cast<int>(u32(k - 1, o)),
                            static_cast<int>(u32(k, o)));
            }
        }
    }

    // HIDDEN BOOL analysis. The game keeps the dodge flags obfuscated: a bool is encoded
    // by the bit index in the value's upper byte (same decoding as EntityAttackDetector::obfBool).
    // So the field wanders between two different NONZERO values and
    // the zero-clamped pulse analysis cannot see them.
    // +0x19C (off_dodge_start) is used as the reference: its 0 -> game clock transitions
    // are the dodge moments. At each dodge moment, fields whose decoded bool goes false->true are
    // searched for; the correct true duration (ACTIVE 224-352 ms / COOLDOWN 1264-1552 ms) tells them apart.
    {
        auto obf = [](std::uint32_t x) { return (x & (1u << ((x >> 24) & 31u))) != 0; };
        const std::size_t startOff = 0x19C;
        std::vector<std::size_t> events;
        if (startOff + 4 <= kBody) {
            for (std::size_t k = 1; k < samples.size(); ++k) {
                if (u32(k - 1, startOff) == 0 && u32(k, startOff) != 0) events.push_back(k);
            }
        }
        std::printf("\n-- hidden bool (obfBool) analysis | reference +0x%zX, %zu dodge moments --\n",
                    startOff, events.size());
        if (events.empty()) {
            std::printf("  no dodge transition in the reference field, analysis skipped\n");
        } else {
            for (std::size_t o = 8; o + 4 <= kBody; o += 4) {
                if (o == startOff) continue;
                std::size_t fired = 0;
                double sumDur = 0.0;
                double minDur = 1e9, maxDur = 0.0;
                for (const auto e : events) {
                    bool before = false;
                    const std::size_t lo = (e >= 3) ? (e - 3) : 0;
                    for (std::size_t k = lo; k < e; ++k) {
                        if (obf(u32(k, o))) before = true;
                    }
                    if (before) continue;  // if already true before the dodge, this is not the field
                    std::size_t on = 0;
                    const std::size_t hi = (e + 4 < samples.size()) ? (e + 4) : samples.size();
                    for (std::size_t k = e; k < hi; ++k) {
                        if (obf(u32(k, o))) {
                            on = k;
                            break;
                        }
                    }
                    if (on == 0) continue;  // did not become true at the dodge moment
                    std::size_t off = 0;
                    for (std::size_t k = on; k < samples.size(); ++k) {
                        if (!obf(u32(k, o))) {
                            off = k;
                            break;
                        }
                    }
                    if (off == 0) continue;  // did not close within the window
                    const double dur = ts[off] - ts[on];
                    ++fired;
                    sumDur += dur;
                    if (dur < minDur) minDur = dur;
                    if (dur > maxDur) maxDur = dur;
                }
                if (fired * 2 < events.size()) continue;  // in fewer than half of the dodges
                const double avg = sumDur / static_cast<double>(fired);
                const char* band = "";
                if (avg >= 180.0 && avg <= 420.0) band = "  <<< ACTIVE (dodge in progress)";
                else if (avg >= 1150.0 && avg <= 1750.0) band = "  <<< COOLDOWN";
                std::printf("  +0x%-4zX  in %zu/%zu dodges  avg %6.0f ms  (%.0f..%.0f)%s\n", o,
                            fired, events.size(), avg, minDur, maxDur, band);
            }
        }
    }

    std::printf("\n=== how to read ===\n");
    std::printf("From the same group on each dodge press: the field in the ACTIVE band is off_dodge_active,\n");
    std::printf("the field in the COOLDOWN band is off_dodge_cooldown, the field with [clock value]\n");
    std::printf("is off_dodge_start. If the same offsets repeat across several dodge events,\n");
    std::printf("the result is conclusive.\n");
    return 0;
}
// Measures the power (attack) chain. Chain structure (EntityAttackDetector::readPower):
//   Entity + powerState   -> persistent container object (may also be 0 when there is no attack)
//   container + powerCurrent -> current power object (0 = no attack)
//   power + powerInstance   -> uint attack instance (stays the same across phases of the same attack)
// Method: PERSISTENT ScriptObject pointers inside the Entity are container candidates; in each
// candidate's body, the offset that toggles between 0 <-> pointer with the attack
// is powerCurrent. Then the power object's body is sampled during the attack and the nonzero uint
// that stays constant is found: powerInstance.
int runPowerFind(const Process& proc, const std::wstring& airModule, double seconds, double hz) {
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) return 1;
    const AirLayout L{};
    const std::uintptr_t scriptVptr = air.base + static_cast<std::uintptr_t>(L.rvaScriptObjectVptr);

    std::uintptr_t local = 0;
    std::vector<std::uintptr_t> opps;
    std::string why;
    if (!findMatchEntities(proc, airModule, local, opps, why)) {
        std::printf("own character not found: %s\n", why.c_str());
        return 1;
    }
    std::printf("\nown character: %s (%zu opponents)\n", hexPtr(local).c_str(), opps.size());

    constexpr std::size_t kEnt = 0x1000;
    constexpr std::size_t kCont = 0x100;

    // 1) Container candidates: PERSISTENT fields inside the Entity pointing at a ScriptObject.
    std::vector<std::pair<std::size_t, std::uintptr_t>> conts;  // (entity offset, address)
    {
        std::vector<unsigned char> b(kEnt, 0);
        if (!proc.readRaw(local, b.data(), b.size())) {
            std::printf("could not read Entity body\n");
            return 1;
        }
        for (std::size_t o = 8; o + 8 <= kEnt; o += 8) {
            std::uint64_t v = 0;
            std::memcpy(&v, b.data() + o, 8);
            const std::uintptr_t p = static_cast<std::uintptr_t>(v & ~std::uint64_t{7});
            if (!canonical(p)) continue;
            const auto vptr = proc.read<std::uint64_t>(p);
            if (!vptr || static_cast<std::uintptr_t>(*vptr) != scriptVptr) continue;
            conts.emplace_back(o, p);
        }
        // Persistence: does it still hold the same address after 300 ms.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::vector<std::pair<std::size_t, std::uintptr_t>> keep;
        for (const auto& c : conts) {
            const auto v = proc.read<std::uint64_t>(local + c.first);
            if (!v) continue;
            if (static_cast<std::uintptr_t>(*v & ~std::uint64_t{7}) == c.second) keep.push_back(c);
        }
        conts.swap(keep);
        if (conts.size() > 64) conts.resize(64);
        std::printf("persistent container candidates: %zu\n", conts.size());
    }
    if (conts.empty()) {
        std::printf("no containers\n");
        return 1;
    }

    // 2) Movement gate: the recording should start while the character is actually playing.
    std::printf("\n>>> SWITCH TO THE GAME, MOVE and ATTACK (press the light attack repeatedly,\n");
    std::printf(">>> leave 1 second in between). The recording starts when it sees movement.\n");
    std::fflush(stdout);
    // Use the position register vector as the gate: the position is NOT in the Entity body,
    // it is held in the store's Vector.<Number>. In the body ~8 GC fields also move even on a frozen character,
    // so a body diff is not a reliable liveness signal.
    {
        const EntityOffsets EO{};
        const VectorOffsets VO{};
        std::uintptr_t regValues = 0;
        if (const auto store = proc.read<std::uint64_t>(local + EO.positionStore)) {
            if (const auto vp = proc.read<std::uint64_t>(
                    static_cast<std::uintptr_t>(*store) + EO.storeVector)) {
                if (const auto backing = proc.read<std::uint64_t>(
                        static_cast<std::uintptr_t>(*vp) + VO.backing)) {
                    regValues = static_cast<std::uintptr_t>(*backing) + VO.backingValues;
                }
            }
        }
        if (regValues == 0) {
            std::printf("register file not found, movement gate skipped\n");
        } else {
            const auto t0w = std::chrono::steady_clock::now();
            std::vector<double> prev(32, 0.0), cur(32, 0.0);
            bool have = proc.readRaw(regValues, prev.data(), prev.size() * 8);
            bool moved = false;
            while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0w).count() <
                   120.0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                if (!proc.readRaw(regValues, cur.data(), cur.size() * 8)) continue;
                if (!have) {
                    prev = cur;
                    have = true;
                    continue;
                }
                for (std::uint32_t k = 0; k < 32; ++k) {
                    if (std::isfinite(cur[k]) && std::isfinite(prev[k]) &&
                        std::fabs(cur[k] - prev[k]) > 5.0) {
                        moved = true;
                        break;
                    }
                }
                if (moved) break;
                prev = cur;
            }
            if (!moved) {
                std::printf("\nThe character did not move at all for 120 s: the match is not running\n");
                std::printf("(finished / in the menu / paused). Try again in a live match.\n");
                return 1;
            }
        }
        std::printf(">>> movement detected, recording STARTING\n\n");
        std::fflush(stdout);
    }

    // 3) Sampling: the first kCont bytes of each container.
    const double periodMs = (hz > 0.0) ? (1000.0 / hz) : 10.0;
    const std::size_t want = static_cast<std::size_t>(seconds * 1000.0 / periodMs);
    std::vector<std::vector<unsigned char>> snap;  // sample -> conts.size()*kCont
    std::vector<double> ts;
    snap.reserve(want);
    ts.reserve(want);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < want; ++i) {
        std::this_thread::sleep_until(
            t0 + std::chrono::microseconds(static_cast<long long>(i * periodMs * 1000.0)));
        std::vector<unsigned char> row(conts.size() * kCont, 0);
        for (std::size_t c = 0; c < conts.size(); ++c) {
            proc.readRaw(conts[c].second, row.data() + c * kCont, kCont);
        }
        ts.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count());
        snap.push_back(std::move(row));
    }
    std::printf("sampling finished (%zu samples, %.0f ms)\n", snap.size(),
                ts.empty() ? 0.0 : ts.back());
    if (snap.size() < 20) return 1;

    // 4) Analysis: offsets that toggle 0 <-> pointer.
    std::printf("\n-- powerState / powerCurrent candidates --\n");
    struct Best {
        std::size_t entOff = 0, contOff = 0, pulses = 0;
        double minDur = 0.0, maxDur = 0.0;
        std::uintptr_t cont = 0;
    };
    std::vector<Best> found;
    for (std::size_t c = 0; c < conts.size(); ++c) {
        for (std::size_t o = 0; o + 8 <= kCont; o += 8) {
            std::size_t pulses = 0;
            double minDur = 1e9, maxDur = 0.0;
            bool bad = false;
            for (std::size_t i = 1; i < snap.size() && !bad; ++i) {
                std::uint64_t a = 0, b2 = 0;
                std::memcpy(&a, snap[i - 1].data() + c * kCont + o, 8);
                std::memcpy(&b2, snap[i].data() + c * kCont + o, 8);
                if (a != 0 || b2 == 0) continue;
                const std::uintptr_t p = static_cast<std::uintptr_t>(b2 & ~std::uint64_t{7});
                if (!canonical(p)) {
                    bad = true;
                    break;
                }
                // find the close
                for (std::size_t k = i; k < snap.size(); ++k) {
                    std::uint64_t v = 0;
                    std::memcpy(&v, snap[k].data() + c * kCont + o, 8);
                    if (v == 0) {
                        const double d = ts[k] - ts[i];
                        ++pulses;
                        if (d < minDur) minDur = d;
                        if (d > maxDur) maxDur = d;
                        i = k;
                        break;
                    }
                }
            }
            if (bad || pulses < 2) continue;
            Best bst;
            bst.entOff = conts[c].first;
            bst.contOff = o;
            bst.pulses = pulses;
            bst.minDur = minDur;
            bst.maxDur = maxDur;
            bst.cont = conts[c].second;
            found.push_back(bst);
        }
    }
    std::sort(found.begin(), found.end(),
              [](const Best& a, const Best& b) { return a.pulses > b.pulses; });
    if (found.empty()) {
        std::printf("  no candidates at all. Did you attack? Did you press the light attack key?\n");
        return 1;
    }
    for (std::size_t i = 0; i < found.size() && i < 10; ++i) {
        std::printf("  powerState +0x%-4zX  powerCurrent +0x%-3zX  %zu attacks  duration %.0f..%.0f ms\n",
                    found[i].entOff, found[i].contOff, found[i].pulses, found[i].minDur,
                    found[i].maxDur);
    }

    // 5) powerInstance: sample the best candidate's power object during the attack,
    // find the nonzero uint that stays constant.
    constexpr std::size_t kPow = 0x80;
    const std::size_t topN = (found.size() < 3) ? found.size() : 3;
    std::printf("\n-- searching for powerInstance (first %zu candidates, 60 s) --\n", topN);
    std::printf(">>> KEEP ATTACKING\n");
    std::fflush(stdout);
    // For each candidate, the power object's body is collected at the attack moment. Note: this stage's
    // warning goes to stdout; if the caller redirected the output to a file the user
    // cannot see it, so the duration is long and it was designed as "keep going".
    std::vector<std::vector<std::vector<unsigned char>>> pw(topN);
    std::vector<std::uintptr_t> firstPtr(topN, 0);
    const auto t5 = std::chrono::steady_clock::now();
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t5).count() < 60.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        bool allDone = true;
        for (std::size_t i = 0; i < topN; ++i) {
            if (pw[i].size() >= 200) continue;
            allDone = false;
            const auto cv = proc.read<std::uint64_t>(found[i].cont + found[i].contOff);
            if (!cv) continue;
            const std::uintptr_t pobj = static_cast<std::uintptr_t>(*cv & ~std::uint64_t{7});
            if (!canonical(pobj)) continue;
            if (firstPtr[i] == 0) firstPtr[i] = pobj;
            std::vector<unsigned char> b(kPow, 0);
            if (proc.readRaw(pobj, b.data(), b.size())) pw[i].push_back(std::move(b));
        }
        if (allDone) break;
    }

    for (std::size_t i = 0; i < topN; ++i) {
        std::printf("\n  [candidate %zu] powerState +0x%zX  powerCurrent +0x%zX  -> %zu samples\n", i + 1,
                    found[i].entOff, found[i].contOff, pw[i].size());
        if (firstPtr[i] != 0) {
            std::printf("    power object: %s", hexPtr(firstPtr[i]).c_str());
            for (std::size_t j = 0; j < i; ++j) {
                if (firstPtr[j] == firstPtr[i]) {
                    std::printf("  (SAME object as candidate %zu)", j + 1);
                }
            }
            std::printf("\n");
        }
        if (pw[i].size() < 3) {
            std::printf("    attack could not be caught\n");
            continue;
        }
        std::printf("    nonzero uint that stays CONSTANT during the attack (powerInstance candidate):\n");
        int shown = 0;
        for (std::size_t o = 8; o + 4 <= kPow; o += 4) {
            std::uint32_t first = 0;
            std::memcpy(&first, pw[i][0].data() + o, 4);
            if (first == 0) continue;
            bool same = true;
            for (const auto& s : pw[i]) {
                std::uint32_t v = 0;
                std::memcpy(&v, s.data() + o, 4);
                if (v != first) {
                    same = false;
                    break;
                }
            }
            if (!same) continue;
            if (++shown > 14) {
                std::printf("      ...\n");
                break;
            }
            std::printf("      +0x%-3zX = %u\n", o, first);
        }
        std::printf("    ScriptObject pointers in the power object (powerType candidate):\n");
        for (std::size_t o = 8; o + 8 <= kPow; o += 8) {
            std::uint64_t v = 0;
            std::memcpy(&v, pw[i][0].data() + o, 8);
            const std::uintptr_t p = static_cast<std::uintptr_t>(v & ~std::uint64_t{7});
            if (!canonical(p)) continue;
            const auto vptr = proc.read<std::uint64_t>(p);
            if (!vptr || static_cast<std::uintptr_t>(*vptr) != scriptVptr) continue;
            std::printf("      +0x%-3zX -> %s\n", o, hexPtr(p).c_str());
        }
    }
    return 0;
}
bool findMatchEntities(const Process& proc, const std::wstring& airModule, std::uintptr_t& local,
                       std::vector<std::uintptr_t>& opps, std::string& why) {
    local = 0;
    opps.clear();
    ModuleInfo air{};
    if (!resolveAir(proc, airModule, air)) {
        why = "AIR module not found";
        return false;
    }
    EntityReader reader(proc, air, AirLayout{}, EntityOffsets{}, VectorOffsets{});
    if (!reader.ready()) {
        why = "reader not ready: " + reader.error();
        return false;
    }
    if (!findLocalEntity(proc, reader, local)) {
        why = "own character not found (are you in a match / training?)";
        return false;
    }
    std::vector<EntitySnapshot> roster;
    collectEntities(proc, reader, roster, 16);
    std::uintptr_t game = 0;
    for (const auto& e : roster)
        if (e.object == local) game = e.game;
    for (const auto& e : roster)
        if (e.object != local && e.game == game && game != 0) opps.push_back(e.object);
    if (game == 0 || opps.empty()) {
        why = "game object / opponent not found";
        return false;
    }
    return true;
}

}  // namespace entscan
