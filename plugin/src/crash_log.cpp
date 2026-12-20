#include "crash_log.h"

#include "diag.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#undef ERROR

namespace wp::plugin::crash_log {
namespace {

LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;
std::atomic_flag g_inCrash = ATOMIC_FLAG_INIT;
bool g_symbols = false;
std::string g_dumpMode = "small";
// When the player began closing the game (GetTickCount64), 0 = not closing; and why.
std::atomic<std::uint64_t> g_closingAt{0};
std::atomic<const char*>   g_closingWhy{""};
constexpr std::uint64_t    kClosingWindowMs = 30000;

// Fallout4.exe offsets sorted, with their Address Library ids, built at install time so
// the crash handler only has to search it.
std::vector<REL::IDDB::MAPPING> g_ids;

void loadIds() {
    if (!g_ids.empty()) return;
    try {
        auto* o2i = REL::Offset2ID::GetSingleton();
        if (o2i->size() == 0) {
            o2i->load_v5();
            o2i->load_v2();
        }
        g_ids.assign(o2i->begin(), o2i->end());
        std::ranges::sort(g_ids, {}, &REL::IDDB::MAPPING::offset);
        LOG_I(Crash, "crash log ready ({} Address Library ids)", g_ids.size());
    } catch (...) {
        LOG_W(Crash, "crash log could not read the Address Library; offsets only");
    }
}

HMODULE ownModule() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ownModule), &self);
    return self;
}

bool isCode(std::uintptr_t addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    constexpr DWORD exec = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & exec) != 0;
}

// "Fallout4.exe+1A2B3C (id 123456+0x1C)", "WastelandParty.dll+1234 Puppets::move line 410", ...
std::string describe(std::uintptr_t addr) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(addr), &mod) || !mod)
        return std::format("{:016X}", addr);
    char path[MAX_PATH]{};
    GetModuleFileNameA(mod, path, MAX_PATH);
    std::string name = path;
    if (const auto slash = name.find_last_of("\\/"); slash != std::string::npos) name.erase(0, slash + 1);
    const auto rva = addr - reinterpret_cast<std::uintptr_t>(mod);
    std::string out = std::format("{}+{:X}", name, rva);

    if (mod == GetModuleHandleW(nullptr) && !g_ids.empty()) {
        // The id whose address is the closest at or below this one: the function it is in, usually.
        auto it = std::upper_bound(g_ids.begin(), g_ids.end(), rva,
                                   [](std::uintptr_t v, const REL::IDDB::MAPPING& m) { return v < m.offset; });
        if (it != g_ids.begin()) {
            --it;
            out += std::format(" (id {}+0x{:X})", it->id, rva - it->offset);
        }
    } else if (mod == ownModule() && g_symbols) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256]{};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (SymFromAddr(GetCurrentProcess(), addr, &disp, sym)) out += std::format(" {}+0x{:X}", sym->Name, disp);
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisp = 0;
        if (SymGetLineFromAddr64(GetCurrentProcess(), addr, &lineDisp, &line)) {
            std::string file = line.FileName ? line.FileName : "";
            if (const auto slash = file.find_last_of("\\/"); slash != std::string::npos) file.erase(0, slash + 1);
            out += std::format(" ({}:{})", file, line.LineNumber);
        }
    }
    return out;
}

const char* codeName(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "divide by zero";
        case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
        case 0xE06D7363: return "C++ exception";
        default: return "exception";
    }
}

// Crash lines are written whatever the log levels say.
#define CRASH_LINE(...) ::wp::plugin::diag::write(::wp::plugin::diag::Cat::Crash, ::wp::LogLevel::Error, std::format(__VA_ARGS__))
#define EXIT_LINE(...) ::wp::plugin::diag::write(::wp::plugin::diag::Cat::Crash, ::wp::LogLevel::Info, std::format(__VA_ARGS__))

// A minidump next to the logs, for opening in Visual Studio or WinDbg with the .pdb.
void writeDump(EXCEPTION_POINTERS* info) {
    if (g_dumpMode == "off") return;
    const auto folder = diag::logFolder();
    if (folder.empty()) return;
    SYSTEMTIME t{};
    GetLocalTime(&t);
    const auto path = folder / std::format("crash-{:04}{:02}{:02}-{:02}{:02}{:02}.dmp", t.wYear, t.wMonth, t.wDay,
                                           t.wHour, t.wMinute, t.wSecond);
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        CRASH_LINE("CRASH could not create {}", path.string());
        return;
    }
    MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), info, FALSE};
    const auto type = g_dumpMode == "full"
                          ? static_cast<MINIDUMP_TYPE>(MiniDumpWithFullMemory | MiniDumpWithHandleData |
                                                       MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules)
                          : static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory |
                                                       MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
    const BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type, &mei, nullptr, nullptr);
    CloseHandle(file);
    CRASH_LINE("CRASH dump {}: {}", ok ? "written" : "FAILED", path.string());
}

}  // namespace

bool writeHangDump(const char* why) {
    if (g_dumpMode == "off") return false;
    const auto folder = diag::logFolder();
    if (folder.empty()) return false;
    SYSTEMTIME t{};
    GetLocalTime(&t);
    const auto path = folder / std::format("hang-{:04}{:02}{:02}-{:02}{:02}{:02}.dmp", t.wYear, t.wMonth, t.wDay,
                                           t.wHour, t.wMinute, t.wSecond);
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        CRASH_LINE("HANG could not create {}", path.string());
        return false;
    }
    // No exception: every thread's stack is in the dump, which is what shows where the game waits.
    const auto type = g_dumpMode == "full"
                          ? static_cast<MINIDUMP_TYPE>(MiniDumpWithFullMemory | MiniDumpWithHandleData |
                                                       MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules)
                          : static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory |
                                                       MiniDumpWithHandleData | MiniDumpWithThreadInfo |
                                                       MiniDumpWithUnloadedModules);
    const BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type, nullptr, nullptr, nullptr);
    CloseHandle(file);
    CRASH_LINE("HANG dump ({}) {}: {}", why ? why : "", ok ? "written" : "FAILED", path.string());
    return ok != FALSE;
}

namespace {

LONG WINAPI onCrash(EXCEPTION_POINTERS* info) {
    // The player is closing the game: the game's own error on the way out is no crash.
    // One short note, no report and no dump file.
    if (const auto closing = g_closingAt.load(); closing != 0 && GetTickCount64() - closing < kClosingWindowMs) {
        if (!g_inCrash.test_and_set()) {
            const auto* rec = info->ExceptionRecord;
            EXIT_LINE("EXIT: the game was being closed ({}, {:.1f} s earlier) and threw its usual error on the way out: {} "
                      "({:08X}) at {}. Not a crash: no report and no dump file",
                      g_closingWhy.load(), static_cast<double>(GetTickCount64() - closing) / 1000.0,
                      codeName(rec->ExceptionCode), rec->ExceptionCode,
                      describe(reinterpret_cast<std::uintptr_t>(rec->ExceptionAddress)));
            diag::flush();
        }
        return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
    }
    if (!g_inCrash.test_and_set()) {
        const auto* rec = info->ExceptionRecord;
        const auto* ctx = info->ContextRecord;
        CRASH_LINE("CRASH ===== {} ({:08X}) at {}", codeName(rec->ExceptionCode), rec->ExceptionCode,
                  describe(reinterpret_cast<std::uintptr_t>(rec->ExceptionAddress)));
        if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
            CRASH_LINE("CRASH {} address {:016X}",
                      rec->ExceptionInformation[0] == 0 ? "reading" : rec->ExceptionInformation[0] == 1 ? "writing" : "executing",
                      rec->ExceptionInformation[1]);
        const std::pair<const char*, DWORD64> regs[] = {
            {"RAX", ctx->Rax}, {"RBX", ctx->Rbx}, {"RCX", ctx->Rcx}, {"RDX", ctx->Rdx}, {"RSI", ctx->Rsi},
            {"RDI", ctx->Rdi}, {"RBP", ctx->Rbp}, {"RSP", ctx->Rsp}, {"R8", ctx->R8},   {"R9", ctx->R9},
            {"R10", ctx->R10}, {"R11", ctx->R11}, {"R12", ctx->R12}, {"R13", ctx->R13}, {"R14", ctx->R14},
            {"R15", ctx->R15}};
        for (const auto& [name, value] : regs)
            CRASH_LINE("CRASH {:>3} {:016X} {}", name, value, isCode(value) ? describe(value) : "");
        // Probable call stack: return addresses found on the stack.
        int found = 0;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<void*>(ctx->Rsp), &mbi, sizeof(mbi))) {
            const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            for (auto p = static_cast<std::uintptr_t>(ctx->Rsp); p + 8 <= end && p < ctx->Rsp + 0x4000 && found < 40; p += 8) {
                const auto value = *reinterpret_cast<const std::uintptr_t*>(p);
                if (!isCode(value)) continue;
                CRASH_LINE("CRASH stack [RSP+{:X}] {}", p - ctx->Rsp, describe(value));
                ++found;
            }
        }
        const auto& c = diag::counters();
        CRASH_LINE("CRASH counters: {} spawns, {} despawns, {} gear items, {} snaps, {} drift warnings, {} Papyrus calls, "
                   "{} warnings, {} errors",
                   c.spawns.load(), c.despawns.load(), c.gearApplied.load(), c.snaps.load(), c.driftWarnings.load(),
                   c.papyrusCalls.load(), c.warnings.load(), c.errors.load());
        CRASH_LINE("CRASH thread {}", GetCurrentThreadId());
        diag::flush();
        writeDump(info);
        CRASH_LINE("CRASH ===== end of report");
        diag::flush();
    }
    return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

bool knowsId(std::uint64_t id) {
    loadIds();
    for (const auto& m : g_ids)
        if (m.id == id) return m.offset != 0;
    return false;
}

void setDumpMode(const std::string& mode) { g_dumpMode = mode; }

void noteClosing(const char* why) {
    g_closingWhy = why;
    g_closingAt = GetTickCount64();
    LOG_I(Crash, "the game is being closed ({}); an error it throws on its way out in the next {} s is not a crash", why,
          kClosingWindowMs / 1000);
}

void install() {
    loadIds();
    if (!g_symbols) {
        // Our .pdb, if it is next to the DLL, names our own functions in the report.
        wchar_t dir[MAX_PATH]{};
        GetModuleFileNameW(ownModule(), dir, MAX_PATH);
        std::wstring path = dir;
        if (const auto slash = path.find_last_of(L"\\/"); slash != std::wstring::npos) path.erase(slash);
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS);
        g_symbols = SymInitializeW(GetCurrentProcess(), path.c_str(), TRUE) != FALSE;
    }
    const auto previous = SetUnhandledExceptionFilter(onCrash);
    if (previous != onCrash) g_previous = previous;
    LOG_I(Crash, "crash log installed (symbols {}, dump {})", g_symbols ? "on" : "off", g_dumpMode);
}

}  // namespace wp::plugin::crash_log
