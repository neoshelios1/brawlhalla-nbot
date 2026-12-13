#include "Process.hpp"

#include <tlhelp32.h>

#include <algorithm>
#include <cwctype>

#include "Log.hpp"

namespace {

std::wstring lowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

} // namespace

Process::~Process() { detach(); }

void Process::detach() {
    if (handle_) {
        ::CloseHandle(handle_);
        handle_ = nullptr;
    }
    pid_ = 0;
    pointerSize_ = 0;
}

bool Process::attachByName(const std::wstring& exeName, std::string& error) {
    detach();

    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        error = "CreateToolhelp32Snapshot(PROCESS) failed";
        return false;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD found = 0;
    int matches = 0;
    if (::Process32FirstW(snap, &entry)) {
        const std::wstring want = lowerW(exeName);
        do {
            if (lowerW(entry.szExeFile) == want) {
                ++matches;
                if (found == 0) found = entry.th32ProcessID;
            }
        } while (::Process32NextW(snap, &entry));
    }
    ::CloseHandle(snap);

    if (found == 0) {
        error = "process not found";
        return false;
    }
    if (matches > 1) {
        // Multiple processes with the same name: so that it is not ambiguous which one we attach to.
        LOGW("%d processes share this name, the first (pid %lu) will be used", matches, found);
    }

    handle_ = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE,
                            FALSE, found);
    if (!handle_) {
        error = "OpenProcess failed (error " + std::to_string(::GetLastError()) +
                "); try running the tool as administrator";
        return false;
    }
    pid_ = found;

    BOOL isWow64 = FALSE;
    if (!::IsWow64Process(handle_, &isWow64)) {
        error = "IsWow64Process failed";
        detach();
        return false;
    }
    pointerSize_ = isWow64 ? 4 : 8;
    return true;
}

bool Process::alive() const {
    if (!handle_) return false;
    return ::WaitForSingleObject(handle_, 0) == WAIT_TIMEOUT;
}

bool Process::findModule(const std::wstring& name, ModuleInfo& out) const {
    if (!pid_) return false;

    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid_);
    if (snap == INVALID_HANDLE_VALUE) return false;

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool ok = false;
    if (::Module32FirstW(snap, &entry)) {
        const std::wstring want = lowerW(name);
        do {
            if (lowerW(entry.szModule) == want) {
                out.base = reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
                out.size = entry.modBaseSize;
                out.name = entry.szModule;
                ok = true;
                break;
            }
        } while (::Module32NextW(snap, &entry));
    }
    ::CloseHandle(snap);
    return ok;
}

bool Process::enumModules(std::vector<ModuleInfo>& out) const {
    out.clear();
    if (!pid_) return false;

    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid_);
    if (snap == INVALID_HANDLE_VALUE) return false;

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (::Module32FirstW(snap, &entry)) {
        do {
            ModuleInfo m{};
            m.base = reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
            m.size = entry.modBaseSize;
            m.name = entry.szModule;
            out.push_back(std::move(m));
        } while (::Module32NextW(snap, &entry));
    }
    ::CloseHandle(snap);
    return !out.empty();
}

bool Process::enumRegions(std::vector<MemRegion>& out) const {
    out.clear();
    if (!handle_) return false;

    const std::uintptr_t maxAddr =
        (pointerSize_ == 4) ? 0x7FFF0000ull : 0x00007FFFFFFF0000ull;

    MEMORY_BASIC_INFORMATION mbi{};
    std::uintptr_t addr = 0x10000;
    while (addr < maxAddr) {
        if (::VirtualQueryEx(handle_, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) !=
            sizeof(mbi)) {
            break;
        }
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const std::size_t size = static_cast<std::size_t>(mbi.RegionSize);
        if (size == 0) break;

        const DWORD prot = mbi.Protect;
        const bool readable =
            (mbi.State == MEM_COMMIT) && (prot & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                                  PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                                  PAGE_EXECUTE_WRITECOPY)) != 0 &&
            (prot & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
        if (readable) {
            MemRegion r{};
            r.base = base;
            r.size = size;
            r.protect = static_cast<std::uint32_t>(prot);
            out.push_back(r);
        }
        addr = base + size;
    }
    return !out.empty();
}

bool Process::readRaw(std::uintptr_t address, void* dst, std::size_t n) const {
    if (!handle_ || n == 0 || address == 0) return false;
    SIZE_T got = 0;
    if (!::ReadProcessMemory(handle_, reinterpret_cast<LPCVOID>(address), dst, n, &got)) return false;
    return got == n;  // a partial read is a failure
}

bool Process::plausiblePointer(std::uintptr_t p) const {
    if (p < 0x10000) return false;                   // null page / small constants
    if ((p & 0x3) != 0) return false;                // we expect at least 4-byte alignment
    if (pointerSize_ == 4) return p <= 0xFFFFFFFFull;
    return p <= 0x00007FFFFFFFFFFFull;               // user-space upper bound
}

std::optional<std::uintptr_t> Process::readPtr(std::uintptr_t address) const {
    if (pointerSize_ == 4) {
        std::uint32_t v = 0;
        if (!readRaw(address, &v, sizeof(v))) return std::nullopt;
        const std::uintptr_t p = v;
        if (!plausiblePointer(p)) return std::nullopt;
        return p;
    }
    if (pointerSize_ == 8) {
        std::uint64_t v = 0;
        if (!readRaw(address, &v, sizeof(v))) return std::nullopt;
        const std::uintptr_t p = static_cast<std::uintptr_t>(v);
        if (!plausiblePointer(p)) return std::nullopt;
        return p;
    }
    return std::nullopt;
}

bool Process::inModule(const ModuleInfo& m, std::uintptr_t address, std::size_t n) const {
    if (m.base == 0 || m.size == 0 || n == 0) return false;
    if (address < m.base) return false;
    const std::uintptr_t end = m.base + m.size;
    if (address > end) return false;
    return (end - address) >= n;
}

std::optional<std::uintptr_t> Process::resolveChain(std::uintptr_t base,
                                                    const std::vector<std::uint64_t>& offsets) const {
    if (offsets.empty() || base == 0) return std::nullopt;

    std::uintptr_t cur = base;
    for (std::size_t i = 0; i + 1 < offsets.size(); ++i) {
        const std::uintptr_t at = cur + static_cast<std::uintptr_t>(offsets[i]);
        const auto next = readPtr(at);
        if (!next) return std::nullopt;
        cur = *next;
    }
    const std::uintptr_t final_ = cur + static_cast<std::uintptr_t>(offsets.back());
    if (final_ < 0x10000) return std::nullopt;
    return final_;
}
