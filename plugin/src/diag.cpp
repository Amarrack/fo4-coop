#include "diag.h"
#include "hazards.h"
#include "shot_sync.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <functional>
#include <thread>
#include <mutex>
#include <sstream>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include "frame_pace.h"
#include "npcs.h"
#include "party_life.h"
#include "settings.h"
#include "wp/messages.h"
#include "wp/zip_writer.h"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#undef ERROR

#ifndef WP_GIT_SHA
#    define WP_GIT_SHA "local"
#endif

namespace fs = std::filesystem;

namespace wp::plugin::diag {

namespace detail {
// Info until the INI is read (static storage, so set before any other code runs).
std::array<std::atomic<std::uint8_t>, kCatCount> g_levels{
    std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2},
    std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2},
    std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2},
    std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2}, std::atomic<std::uint8_t>{2}};
static_assert(kCatCount == 12, "one initializer per category");
}  // namespace detail

namespace {

std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> g_ring;
fs::path g_folder, g_sessionLog, g_mainLog;
std::uint64_t g_loadOrderHash = 0;
std::vector<std::string> g_loadOrder;
std::string g_versions;  // one line, for summaries
Counters g_counters;
std::mutex g_netMtx;
NetView g_net;

spdlog::level::level_enum toSpd(LogLevel l) {
    switch (l) {
        case LogLevel::Trace: return spdlog::level::trace;
        case LogLevel::Debug: return spdlog::level::debug;
        case LogLevel::Info: return spdlog::level::info;
        case LogLevel::Warn: return spdlog::level::warn;
        case LogLevel::Error: return spdlog::level::err;
        case LogLevel::Off: return spdlog::level::off;
    }
    return spdlog::level::info;
}

// Header lines are written whatever the levels say.
void head(const std::string& text) {
    if (auto* lg = spdlog::default_logger_raw()) lg->log(spdlog::level::info, "[{:<7}] {}", "header", text);
}

fs::path documents() {
    PWSTR p = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

std::string localStamp(const char* fmt) {
    const auto t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[64];
    std::strftime(buf, sizeof buf, fmt, &tm);
    return buf;
}

std::string fileTime(const fs::path& p) {
    std::error_code ec;
    const auto ft = fs::last_write_time(p, ec);
    if (ec) return "?";
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(ft);
    const auto t = std::chrono::system_clock::to_time_t(sys);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[64];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tm);
    return buf;
}

std::string fileVersion(const fs::path& p) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(p.c_str(), &handle);
    if (!size) return "";
    std::vector<std::uint8_t> buf(size);
    if (!GetFileVersionInfoW(p.c_str(), 0, size, buf.data())) return "";
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return "";
    return std::format("{}.{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                       HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
}

// Keeps the newest `keep` files in `dir` whose names start with `prefix` and end with `ext`.
void prune(const fs::path& dir, std::string_view prefix, std::string_view ext, std::size_t keep) {
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const auto n = e.path().filename().string();
        if (n.starts_with(prefix) && n.ends_with(ext)) files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());  // names hold the time, so this is oldest first
    while (files.size() > keep) {
        fs::remove(files.front(), ec);
        files.erase(files.begin());
    }
}

std::vector<fs::path> newest(const fs::path& dir, std::string_view prefix, std::string_view ext, std::size_t n) {
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const auto name = e.path().filename().string();
        if (name.starts_with(prefix) && name.ends_with(ext)) files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    if (files.size() > n) files.erase(files.begin(), files.end() - static_cast<std::ptrdiff_t>(n));
    return files;
}

std::vector<std::string> iniLines(const fs::path& p) {
    std::vector<std::string> out;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == ';' || line[first] == '#') continue;
        out.push_back(line);
    }
    return out;
}

fs::path pluginsTxt() {
    PWSTR p = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p)) && p) out = fs::path(p) / "Fallout4" / "plugins.txt";
    if (p) CoTaskMemFree(p);
    return out;
}

fs::path gameIniFolder() { return documents() / "My Games" / "Fallout4"; }

void writeSystemInfo() {
    // Windows version: RtlGetVersion tells the truth where GetVersionEx doesn't.
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW os{};
    os.dwOSVersionInfoSize = sizeof(os);
    if (auto fn = reinterpret_cast<RtlGetVersionFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))))
        fn(&os);
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    GlobalMemoryStatusEx(&mem);
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    head(std::format("Windows {}.{} build {}, {} CPU threads, {:.1f} GB RAM ({:.1f} GB free, {}% in use)",
                     os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber, si.dwNumberOfProcessors,
                     static_cast<double>(mem.ullTotalPhys) / (1ull << 30),
                     static_cast<double>(mem.ullAvailPhys) / (1ull << 30), mem.dwMemoryLoad));
    std::error_code ec;
    head(std::format("game folder: {}", fs::current_path(ec).string()));
    head(std::format("command line: {}", GetCommandLineA()));
    const fs::path exe = "Fallout4.exe";
    head(std::format("Fallout4.exe: {} bytes, file version {}, modified {}", fs::file_size(exe, ec),
                     fileVersion(exe), fileTime(exe)));
}

void writeFiles() {
    std::error_code ec;
    const fs::path plugins = "Data/F4SE/Plugins";
    int addrLib = 0;
    for (const auto& e : fs::directory_iterator(plugins, ec)) {
        const auto n = e.path().filename().string();
        if (n.starts_with("version-") && n.ends_with(".bin")) {
            head(std::format("Address Library: {} ({} bytes, {})", n, e.file_size(ec), fileTime(e.path())));
            ++addrLib;
        }
    }
    if (!addrLib) head("Address Library: NO version-*.bin FOUND in Data\\F4SE\\Plugins (the plugin cannot work)");
    for (const auto& e : fs::directory_iterator(plugins, ec)) {
        if (e.path().extension() != ".dll") continue;
        const auto v = fileVersion(e.path());
        head(std::format("F4SE plugin: {} ({} bytes{}{}, {})", e.path().filename().string(), e.file_size(ec),
                         v.empty() ? "" : ", version ", v, fileTime(e.path())));
    }
    for (const auto& e : fs::directory_iterator(".", ec)) {
        const auto n = e.path().filename().string();
        if (n.starts_with("f4se_") && (n.ends_with(".dll") || n.ends_with(".exe")))
            head(std::format("F4SE file: {} ({} bytes, version {}, {})", n, e.file_size(ec), fileVersion(e.path()),
                             fileTime(e.path())));
    }
    head(std::format("WastelandParty.esl: {}",
                     fs::exists("Data/WastelandParty.esl", ec)
                         ? std::format("{} bytes, {}", fs::file_size("Data/WastelandParty.esl", ec),
                                       fileTime("Data/WastelandParty.esl"))
                         : std::string("MISSING from Data")));

    for (const auto& line : iniLines("Data/F4SE/Plugins/WastelandParty.ini")) head("WastelandParty.ini: " + line);
    for (const auto& line : iniLines(g_folder / "user.ini")) head("user.ini (choices made in game): " + line);
    for (const auto& line : iniLines(gameIniFolder() / "Fallout4Custom.ini")) head("Fallout4Custom.ini: " + line);
    const auto txt = pluginsTxt();
    std::size_t enabled = 0, listed = 0;
    for (const auto& line : iniLines(txt)) {
        ++listed;
        if (!line.empty() && line[0] == '*') ++enabled;
    }
    head(std::format("plugins.txt: {} ({} listed, {} enabled)", txt.string(), listed, enabled));
}

}  // namespace

const char* name(Cat c) {
    static constexpr const char* names[] = {"core", "net", "steam", "spawn", "gear",  "looks",
                                            "move", "anim", "sync",  "papyrus", "ui", "crash"};
    const auto i = static_cast<std::size_t>(c);
    return i < std::size(names) ? names[i] : "?";
}

void setLevel(Cat c, LogLevel l) {
    detail::g_levels[static_cast<std::size_t>(c)].store(static_cast<std::uint8_t>(l));
}

void write(Cat c, LogLevel l, std::string_view text) {
    if (l == LogLevel::Warn) ++g_counters.warnings;
    if (l == LogLevel::Error) ++g_counters.errors;
    if (auto* lg = spdlog::default_logger_raw()) lg->log(toSpd(l), "[{:<7}] {}", name(c), text);
}

void applyLevels(const Settings& s) {
    const auto base = parseLogLevel(s.logLevel, LogLevel::Debug);
    for (std::size_t i = 0; i < kCatCount; ++i) setLevel(static_cast<Cat>(i), base);
    for (const auto& [cat, lvl] : s.logCategories)
        for (std::size_t i = 0; i < kCatCount; ++i)
            if (cat == name(static_cast<Cat>(i))) setLevel(static_cast<Cat>(i), parseLogLevel(lvl, base));
    std::string text;
    for (std::size_t i = 0; i < kCatCount; ++i)
        text += std::format("{}{}={}", i ? " " : "", name(static_cast<Cat>(i)), toString(level(static_cast<Cat>(i))));
    head("log levels: " + text);
}

namespace {
std::mutex                                          g_liveMtx;
std::function<std::vector<std::string>()>           g_liveExtra;
std::jthread                                        g_liveThread;
}  // namespace

void init(const Settings& s, const REL::Version& runtime, const REL::Version& f4se) {
    auto logger = spdlog::default_logger();
    const auto f4seFolder = documents() / "My Games" / std::string(F4SE::GetSaveFolderName()) / "F4SE";
    g_mainLog = f4seFolder / "WastelandParty.log";
    g_folder = f4seFolder / "WastelandParty";
    std::error_code ec;
    fs::create_directories(g_folder, ec);
    g_sessionLog = g_folder / ("session-" + localStamp("%Y%m%d-%H%M%S") + ".log");

    if (logger) {
        g_ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(600);
        logger->sinks().push_back(g_ring);
        try {
            logger->sinks().push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(g_sessionLog.string(), true));
        } catch (...) {
            g_sessionLog.clear();
        }
        logger->set_level(spdlog::level::trace);  // the categories decide
        logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%5t] [%L] %v");
        logger->flush_on(spdlog::level::info);
        spdlog::flush_every(std::chrono::seconds(1));
    }
    prune(g_folder, "session-", ".log", static_cast<std::size_t>(std::max(1, s.logKeep)));
    prune(g_folder, "crash-", ".dmp", 5);
    prune(g_folder, "report-", ".zip", 5);

    g_versions = std::format("WastelandParty {} build {} ({} {}), protocol {}, game {}, F4SE {}",
                             F4SE::GetPluginVersion(), WP_GIT_SHA, __DATE__, __TIME__, kProtocolVersion, runtime, f4se);
    head("===== " + g_versions + " =====");
    head(std::format("logs: {} and {}", g_mainLog.string(), g_sessionLog.empty() ? "(no session log)" : g_sessionLog.string()));
    writeSystemInfo();
    writeFiles();
    applyLevels(s);
    // The live debug file: first write now (replacing last run's), then every 5 s.
    g_liveThread = std::jthread([](std::stop_token st) {
        while (!st.stop_requested()) {
            writeLiveFile();
            for (int k = 0; k < 50 && !st.stop_requested(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
}

void writeLoadOrder() {
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) return;
    g_loadOrder.clear();
    std::uint64_t h = 1469598103934665603ull;  // FNV-1a over lower-case names, in order
    auto add = [&](std::string label, std::string_view file) {
        std::string lower(file);
        for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        for (unsigned char ch : lower) h = (h ^ ch) * 1099511628211ull;
        h = (h ^ '|') * 1099511628211ull;
        g_loadOrder.push_back(label + " " + std::string(file));
    };
    for (auto* f : dh->compiledFileCollection.files)
        if (f) add(std::format("[{:02X}]", f->GetCompileIndex()), f->GetFilename());
    for (auto* f : dh->compiledFileCollection.smallFiles)
        if (f) add(std::format("[FE:{:03X}]", f->GetSmallFileCompileIndex()), f->GetFilename());
    g_loadOrderHash = h;
    head(std::format("load order: {} full, {} light plugins, hash {:016X}", dh->compiledFileCollection.files.size(),
                     dh->compiledFileCollection.smallFiles.size(), h));
    for (const auto& line : g_loadOrder) head("load order " + line);
}

void flush() {
    if (auto* lg = spdlog::default_logger_raw()) lg->flush();
}

std::vector<std::string> recentLines(std::size_t max) {
    if (!g_ring) return {};
    auto lines = g_ring->last_formatted(max);
    for (auto& l : lines)
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
    return lines;
}

fs::path logFolder() { return g_folder; }
fs::path sessionLogPath() { return g_sessionLog; }
fs::path mainLogPath() { return g_mainLog; }
std::uint64_t loadOrderHash() { return g_loadOrderHash; }
const std::vector<std::string>& loadOrder() { return g_loadOrder; }
Counters& counters() { return g_counters; }

void publishNet(NetView v) {
    std::scoped_lock lock(g_netMtx);
    g_net = std::move(v);
}

NetView netView() {
    std::scoped_lock lock(g_netMtx);
    return g_net;
}

std::string summaryText() {
    std::ostringstream o;
    o << g_versions << "\n";
    o << "time: " << localStamp("%Y-%m-%d %H:%M:%S") << "\n";
    o << std::format("load order: {} plugins, hash {:016X}\n", g_loadOrder.size(), g_loadOrderHash);
    o << "frame pace: " << frame_pace::describe() << "\n";
    if (const auto why = frame_pace::sessionBlocker(); !why.empty()) o << "CO-OP BLOCKED: " << why << "\n";
    for (const auto& line : npcs::debugLines()) o << line << "\n";
    for (const auto& line : party_life::debugLines()) o << "dying: " << line << "\n";
    for (const auto& line : shot_sync::debugLines()) o << line << "\n";
    for (const auto& line : hazards::debugLines()) o << line << "\n";
    const auto n = netView();
    o << std::format("session: {} ({}), tick {}\n", n.role.empty() ? "off" : n.role, n.state, n.tick);
    for (const auto& p : n.players) o << "  player " << p << "\n";
    for (const auto& l : n.links)
        o << std::format("  link to player {}: rtt {:.0f} ms (avg {:.0f}, min {:.0f}, max {:.0f}, jitter {:.0f}), "
                         "loss {:.0f}%, {} / {} packets, {} / {} KB in/out\n",
                         static_cast<int>(l.player), l.rttMs, l.rttAvgMs, l.rttMinMs, l.rttMaxMs, l.jitterMs,
                         l.lossPercent, l.packetsIn, l.packetsOut, l.bytesIn / 1024, l.bytesOut / 1024);
    auto& c = g_counters;
    o << std::format("counters: {} warnings, {} errors, {} spawns, {} despawns, {} gear items, {} snaps, "
                     "{} drift warnings, {} Papyrus calls\n",
                     c.warnings.load(), c.errors.load(), c.spawns.load(), c.despawns.load(), c.gearApplied.load(),
                     c.snaps.load(), c.driftWarnings.load(), c.papyrusCalls.load());
    o << "log levels:";
    for (std::size_t i = 0; i < kCatCount; ++i)
        o << " " << name(static_cast<Cat>(i)) << "=" << toString(level(static_cast<Cat>(i)));
    o << "\nlogs: " << g_folder.string() << "\n";
    return o.str();
}

void setLiveExtra(std::function<std::vector<std::string>()> extra) {
    std::scoped_lock lock(g_liveMtx);
    g_liveExtra = std::move(extra);
}

void writeLiveFile() {
    if (g_folder.empty()) return;
    std::function<std::vector<std::string>()> extra;
    {
        std::scoped_lock lock(g_liveMtx);
        extra = g_liveExtra;
    }
    std::ostringstream o;
    o << "WastelandParty debug snapshot, rewritten every 5 s while the game runs (replaced at each launch).\n"
         "Full logs: WastelandParty.log next to this folder, and session-*.log in it.\n\n";
    o << summaryText();
    o << "\n--- stand-ins ---\n";
    if (extra) {
        const auto lines = extra();
        if (lines.empty()) o << "(none)\n";
        for (const auto& l : lines) o << l << "\n";
    }
    o << "\n--- load order ---\n";
    for (const auto& l : g_loadOrder) o << l << "\n";
    o << "\n--- newest log lines ---\n";
    for (const auto& l : recentLines(600)) o << l << "\n";
    const auto text = o.str();
    const auto target = g_folder / "debug-latest.txt";
    const auto tmp = g_folder / "debug-latest.tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING);
}

fs::path saveReportBundle(std::string& error) {
    flush();
    std::vector<ZipEntry> entries;
    std::size_t total = 0;
    constexpr std::size_t kMaxFile = 64ull << 20;
    auto addFile = [&](const fs::path& p, const std::string& as) {
        std::error_code ec;
        if (p.empty() || !fs::exists(p, ec)) return;
        const auto size = fs::file_size(p, ec);
        if (ec || size > kMaxFile) return;
        std::ifstream in(p, std::ios::binary);
        std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
        if (size) in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size));
        data.resize(static_cast<std::size_t>(in.gcount()));
        total += data.size();
        entries.push_back({as, std::move(data)});
    };
    const auto f4seFolder = g_mainLog.parent_path();
    addFile(g_mainLog, "logs/WastelandParty.log");
    for (int i = 1; i <= 3; ++i)
        addFile(f4seFolder / std::format("WastelandParty.{}.log", i), std::format("logs/WastelandParty.{}.log", i));
    for (const auto& p : newest(g_folder, "session-", ".log", 5)) addFile(p, "logs/" + p.filename().string());
    for (const auto& p : newest(g_folder, "crash-", ".dmp", 2)) addFile(p, "crash/" + p.filename().string());
    addFile(f4seFolder / "f4se.log", "logs/f4se.log");
    addFile(f4seFolder / "f4se_loader.log", "logs/f4se_loader.log");
    // The game's own script log says why it refuses a Papyrus call (bEnableLogging=1).
    for (int i = 0; i < 3; ++i)
        addFile(gameIniFolder() / "Logs" / "Script" / std::format("Papyrus.{}.log", i),
                std::format("logs/Papyrus.{}.log", i));
    addFile("Data/F4SE/Plugins/WastelandParty.ini", "ini/WastelandParty.ini");
    addFile(g_folder / "user.ini", "ini/user.ini");
    addFile(gameIniFolder() / "Fallout4Custom.ini", "ini/Fallout4Custom.ini");
    addFile(gameIniFolder() / "Fallout4Prefs.ini", "ini/Fallout4Prefs.ini");
    addFile(pluginsTxt(), "ini/plugins.txt");

    std::string lo;
    for (const auto& l : g_loadOrder) lo += l + "\r\n";
    entries.push_back({"load_order.txt", {lo.begin(), lo.end()}});
    auto summary = summaryText();
    entries.push_back({"summary.txt", {summary.begin(), summary.end()}});

    const auto t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    const auto dosDate = static_cast<std::uint16_t>(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
    const auto dosTime = static_cast<std::uint16_t>((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
    const auto zip = buildZip(entries, dosDate, dosTime);

    const auto out = g_folder / ("report-" + localStamp("%Y%m%d-%H%M%S") + ".zip");
    std::ofstream f(out, std::ios::binary);
    f.write(reinterpret_cast<const char*>(zip.data()), static_cast<std::streamsize>(zip.size()));
    if (!f) {
        error = "could not write " + out.string();
        LOG_E(Core, "report bundle: {}", error);
        return {};
    }
    LOG_I(Core, "report bundle: {} ({} files, {} KB)", out.string(), entries.size(), zip.size() / 1024);
    prune(g_folder, "report-", ".zip", 5);
    return out;
}

}  // namespace wp::plugin::diag
