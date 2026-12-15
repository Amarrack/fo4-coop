#include "rtti_peek.h"

#include <windows.h>

namespace wp::plugin::rtti {
namespace {

struct Range {
    std::uintptr_t base = 0, end = 0;
};

Range findRange() {
    Range r;
    r.base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(r.base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(r.base + static_cast<std::uintptr_t>(dos->e_lfanew));
    r.end = r.base + nt->OptionalHeader.SizeOfImage;
    return r;
}

const Range& range() {
    static const Range r = findRange();
    return r;
}

// The MSVC x64 layout: the slot before a vtable points at a locator made of 32-bit
// fields (signature 1, offset, constructor offset, then image-relative addresses of the
// type descriptor and class hierarchy); the type descriptor's name starts at +0x10.
bool readName(std::uintptr_t vtable, std::uintptr_t base, std::uintptr_t end, char* out, std::size_t size,
              std::uint32_t* offset) {
    __try {
        const auto locator = reinterpret_cast<const std::uintptr_t*>(vtable)[-1];
        if (locator < base || locator + 0x18 > end) return false;
        const auto* fields = reinterpret_cast<const std::uint32_t*>(locator);
        if (fields[0] != 1) return false;
        const auto type = base + fields[3];
        if (type < base || type + 0x20 > end) return false;
        const char* name = reinterpret_cast<const char*>(type + 0x10);
        std::size_t i = 0;
        for (; i + 1 < size && name[i]; ++i) out[i] = name[i];
        out[i] = 0;
        if (offset) *offset = fields[1];
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

bool copyGuarded(const void* from, void* to, std::size_t size) {
    __try {
        const auto* src = static_cast<const unsigned char*>(from);
        auto* dst = static_cast<unsigned char*>(to);
        for (std::size_t i = 0; i < size; ++i) dst[i] = src[i];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool copyBytes(const void* from, void* to, std::size_t size) {
    return from && to && reinterpret_cast<std::uintptr_t>(from) > 0x10000 && copyGuarded(from, to, size);
}

std::uintptr_t imageBase() { return range().base; }

bool inGameImage(std::uintptr_t address) {
    const auto& r = range();
    return address >= r.base && address < r.end;
}

bool className(std::uintptr_t vtable, char* out, std::size_t size, std::uint32_t* offset) {
    if (!out || size == 0) return false;
    out[0] = 0;
    const auto& r = range();
    if ((vtable & 7) != 0 || vtable < r.base + 8 || vtable >= r.end) return false;
    return readName(vtable, r.base, r.end, out, size, offset);
}

}  // namespace wp::plugin::rtti
