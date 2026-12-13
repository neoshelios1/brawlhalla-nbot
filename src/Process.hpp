#pragma once

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

struct MemRegion {
    std::uintptr_t base = 0;
    std::size_t    size = 0;
    std::uint32_t  protect = 0;
};

struct ModuleInfo {
    std::uintptr_t base = 0;
    std::size_t    size = 0;
    std::wstring   name;
};

// External reader. Built as x64, it can read both 64-bit and WOW64 (32-bit)
// targets; the pointer width is determined by the target.
class Process {
public:
    Process() = default;
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    bool attachByName(const std::wstring& exeName, std::string& error);
    void detach();

    bool  attached() const { return handle_ != nullptr; }
    bool  alive() const;              // did the process close mid-loop?
    DWORD pid() const { return pid_; }
    int   pointerSize() const { return pointerSize_; }  // 4 (WOW64) or 8

    bool findModule(const std::wstring& name, ModuleInfo& out) const;
    bool enumModules(std::vector<ModuleInfo>& out) const;
    // Readable, committed user-space regions (excluding guard/noaccess).
    bool enumRegions(std::vector<MemRegion>& out) const;

    // Partial read = failure. If true is returned, all n bytes were read.
    bool readRaw(std::uintptr_t address, void* dst, std::size_t n) const;

    template <class T>
    std::optional<T> read(std::uintptr_t address) const {
        static_assert(std::is_trivially_copyable_v<T>, "POD expected");
        T value{};
        if (!readRaw(address, &value, sizeof(T))) return std::nullopt;
        return value;
    }

    // Reads according to the target's pointer width and rejects implausible values.
    std::optional<std::uintptr_t> readPtr(std::uintptr_t address) const;

    bool plausiblePointer(std::uintptr_t p) const;
    bool inModule(const ModuleInfo& m, std::uintptr_t address, std::size_t n) const;

    // Cheat Engine convention: cur = base;
    //   for every offset except the last, cur = [cur + offset];
    //   result = cur + last offset.
    // offsets must have at least 1 element. Every intermediate pointer is verified.
    std::optional<std::uintptr_t> resolveChain(std::uintptr_t base,
                                               const std::vector<std::uint64_t>& offsets) const;

private:
    HANDLE handle_ = nullptr;
    DWORD  pid_ = 0;
    int    pointerSize_ = 0;
};
