#include "saves.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "coop_service.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "main_thread.h"
#include "wp/save_book.h"

namespace wp::plugin::saves {
namespace {

namespace fs = std::filesystem;
using clock = std::chrono::steady_clock;
using wp::saves::JoinVerdict;
using wp::saves::Lineage;
using wp::saves::Role;
using wp::saves::SaveBook;
using wp::saves::SaveNote;

constexpr auto kAfterHostSave = std::chrono::seconds(2);   // a guest's save follows the host's by this much
constexpr auto kAfterSession = std::chrono::seconds(4);    // the last save waits for the stand-ins to be gone
constexpr auto kGiveUp = std::chrono::seconds(45);         // a due save that could not be made by then is dropped
constexpr auto kHostSaveGap = std::chrono::seconds(60);    // a guest follows the host's saves at most this often

std::atomic<bool> g_on{true}, g_withHost{true}, g_onLeave{true}, g_backup{true};
std::atomic<int>  g_minutes{10}, g_keep{3};
std::atomic<bool> g_backupRunning{false};

std::mutex g_mtx;  // everything below
SaveBook    g_book;
bool        g_bookRead = false;
std::string g_pendingLoad;       // the save a load was announced for
std::string g_loadedName;        // the save this game came from ("" = a new game or unknown)
Lineage     g_current;           // where the running game belongs; handed to every save made from it
Role        g_role = Role::Solo; // in a session with others right now, as what
std::uint64_t g_campaign = 0;    // the session's co-op game (kept after the session for its last save)
std::string g_hostName, g_ownName;
bool        g_hostSaved = false;
bool        g_asHost = false;        // the session (also the one just over) is one we host
bool        g_told = false;          // guest: the host has named its co-op game this session
unsigned    g_slot = 0;
std::optional<clock::time_point> g_dueAt;   // a co-op save is wanted at this moment
std::string g_dueWhy;
clock::time_point g_dueSince{}, g_nextTimed{};
clock::time_point g_lastOwn{};              // our last co-op save was asked for then
std::string g_lastName;                     // the last co-op save written
clock::time_point g_lastWritten{};
std::string g_join;                         // what joining meant, for the Co-op window
std::uint64_t g_written = 0, g_noted = 0;

fs::path bookPath() { return diag::logFolder() / "saves.txt"; }
// ...\My Games\Fallout4\Saves, next to ...\F4SE\WastelandParty.
fs::path savesFolder() { return diag::logFolder().parent_path().parent_path() / "Saves"; }
fs::path backupFolder() { return diag::logFolder() / "save-backups"; }

std::int64_t unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

const char* roleName(Role r) { return r == Role::Host ? "host" : r == Role::Guest ? "guest" : "nobody (single player)"; }

void readBook() {  // g_mtx held
    if (g_bookRead) return;
    g_bookRead = true;
    std::ifstream in(bookPath(), std::ios::binary);
    if (!in) return;
    std::ostringstream text;
    text << in.rdbuf();
    g_book.parse(text.str());
}

void writeBook() {  // g_mtx held
    // Written beside and renamed over: a crash in between leaves the old book.
    std::error_code ec;
    const auto path = bookPath(), tmp = fs::path(path).concat(".new");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            LOG_W(Core, "saves: could not write {}", tmp.string());
            return;
        }
        out << g_book.text();
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(path, ec);
        fs::rename(tmp, path, ec);
        if (ec) LOG_W(Core, "saves: could not replace {}: {}", path.string(), ec.message());
    }
}

std::string stamp() {
    const auto t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &tm);
    return buf;
}

std::vector<wp::saves::FileInfo> rotatingIn(const fs::path& folder) {
    std::vector<wp::saves::FileInfo> out;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2)) continue;
        const auto name = it->path().filename().string();
        if (!wp::saves::isRotatingSave(name)) continue;
        const auto size = it->file_size(e2);
        const auto time = it->last_write_time(e2);
        out.push_back({name, e2 ? 0 : static_cast<std::uint64_t>(size),
                       e2 ? 0 : static_cast<std::int64_t>(time.time_since_epoch().count())});
    }
    return out;
}

// Off the game thread: the quicksave, autosaves and exit save as they are before the
// session writes into those slots.
void backupRotating() {
    const auto from = savesFolder(), to = backupFolder();
    std::error_code ec;
    if (!fs::is_directory(from, ec)) {
        LOG_W(Core, "saves: no copies made: {} is not there (saves kept somewhere else?)", from.string());
        return;
    }
    const auto files = rotatingIn(from);
    if (files.empty()) {
        LOG_I(Core, "saves: no quicksave, autosave or exit save in {} yet; nothing to copy", from.string());
        return;
    }
    fs::create_directories(to, ec);
    std::vector<std::string> sets;
    for (fs::directory_iterator it(to, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        const auto name = it->path().filename().string();
        if (it->is_directory(e2) && name.starts_with("before-")) sets.push_back(name);
    }
    std::sort(sets.begin(), sets.end());
    if (!sets.empty() && wp::saves::sameFiles(files, rotatingIn(to / sets.back()))) {
        LOG_I(Core, "saves: the quicksave, autosaves and exit save are the same as in the last copy ({}); no new copy",
              (to / sets.back()).string());
        return;
    }
    const auto name = "before-" + stamp();
    const auto set = to / name;
    fs::create_directories(set, ec);
    std::uint64_t bytes = 0;
    int copied = 0, failed = 0;
    for (const auto& f : files) {
        std::error_code e2;
        fs::copy_file(from / f.name, set / f.name, fs::copy_options::overwrite_existing, e2);
        if (e2) {
            ++failed;
            LOG_W(Core, "saves: could not copy {}: {}", f.name, e2.message());
        } else {
            ++copied;
            bytes += f.size;
        }
    }
    sets.push_back(name);
    const auto keep = static_cast<std::size_t>((std::max)(1, g_keep.load()));
    for (const auto& old : wp::saves::setsToRemove(sets, keep)) {
        std::error_code e2;
        fs::remove_all(to / old, e2);
        LOG_D(Core, "saves: older copy {} removed (the newest {} are kept)", old, keep);
    }
    LOG_I(Core, "saves: {} files ({:.1f} MB) of the quicksave, autosaves and exit save as they were before this session "
                "copied to {}{}. To put one back, copy it into {}",
          copied, bytes / 1048576.0, set.string(), failed ? std::format(" ({} could not be copied)", failed) : "", from.string());
}

void tell(const std::string& text, bool onScreen) {
    CoopService::get().addChatLine("* " + text);
    if (onScreen) main_thread::post([text] { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true); });
}

// The game can take a save now: our character is in the world and no loading screen is up.
bool canSave() {
    if (load_watch::loading()) return false;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell || !player->Get3D(false)) return false;
    auto* ui = RE::UI::GetSingleton();
    if (ui && (ui->GetMenuOpen("LoadingMenu") || ui->GetMenuOpen("MainMenu") || ui->GetMenuOpen("LooksMenu"))) return false;
    return true;
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.coopSaves;
    g_minutes = s.coopSaveMinutes;
    g_withHost = s.coopSaveWithHost;
    g_onLeave = s.coopSaveOnLeave;
    g_backup = s.saveBackup;
    g_keep = s.saveBackupKeep;
}

void init() {
    std::scoped_lock lock(g_mtx);
    readBook();
    LOG_I(Core, "saves: {} saves noted in {}; co-op saves {} (every {} min without a save, with the host's saves: {}, when a "
                "session ends: {}); copies of the quicksave/autosaves/exit save before a session: {} (the newest {} kept in {})",
          g_book.size(), bookPath().string(), g_on.load() ? "on" : "off", g_minutes.load(), g_withHost.load() ? "yes" : "no",
          g_onLeave.load() ? "yes" : "no", g_backup.load() ? "on" : "off", g_keep.load(), backupFolder().string());
}

void onPreLoad(const std::string& save) {
    std::scoped_lock lock(g_mtx);
    g_pendingLoad = save;
    g_dueAt.reset();  // a save that was due belonged to the game that is going away
}

void onLoaded(bool newGame) {
    std::scoped_lock lock(g_mtx);
    readBook();
    g_dueAt.reset();
    g_loadedName = newGame ? std::string() : g_pendingLoad;
    g_pendingLoad.clear();
    const auto* note = g_loadedName.empty() ? nullptr : g_book.find(g_loadedName);
    g_current = note ? note->lineage : Lineage{};
    if (newGame) {
        LOG_I(Core, "saves: a new game: it belongs to no co-op game yet");
    } else if (!note) {
        LOG_I(Core, "saves: loaded '{}': not in the book (made in single player, or before this version); it belongs to no "
                    "co-op game yet",
              g_loadedName);
    } else {
        LOG_I(Core, "saves: loaded '{}': written while in a session as {}; hosts co-op game {:016X}, last joined {:016X}{}{}",
              g_loadedName, roleName(note->during), note->lineage.own, note->lineage.joined,
              note->lineage.hostName.empty() ? "" : " of ", note->lineage.hostName);
        if (note->during != Role::Solo)
            LOG_I(Core, "saves: it was made during a session: the other players' stand-ins and the copies of the host's "
                        "actors it holds are removed now (see the 'npcs:' and 'left-over' lines)");
    }
    // A session goes on over a load: the game that was loaded is part of it from here.
    if (g_role == Role::Host) {
        if (!g_current.own) g_current.own = g_campaign;
        else if (g_current.own != g_campaign) {
            LOG_W(Core, "saves: the save loaded while hosting belongs to another co-op game ({:016X}, not {:016X}); the "
                        "guests are told",
                  g_current.own, g_campaign);
            g_campaign = g_current.own;
        }
    }
    if (g_role == Role::Guest && g_campaign) {
        if (g_current.joined && g_current.joined != g_campaign)
            LOG_W(Core, "saves: the save loaded in this session last played in another co-op game ({:016X} of {}); from now "
                        "on it belongs to this one",
                  g_current.joined, g_current.hostName);
        g_current.joined = g_campaign;
        g_current.hostName = g_hostName;
    }
}

void onSaved(const std::string& save) {
    if (save.empty()) return;
    std::scoped_lock lock(g_mtx);
    readBook();
    SaveNote n;
    n.name = save;
    n.lineage = g_current;
    n.during = g_role;
    n.when = unixNow();
    g_book.note(n);
    writeBook();
    ++g_noted;
    const auto now = clock::now();
    if (wp::saves::isCoopSave(save)) {
        g_lastName = save;
        g_lastWritten = now;
        ++g_written;
    }
    if (g_role == Role::Host) g_hostSaved = true;
    // Any save counts for the timer: the game's own autosave a minute ago is as good as ours.
    if (const int m = g_minutes.load(); m > 0) g_nextTimed = now + std::chrono::minutes(m);
    LOG_I(Core, "saves: '{}' written {}; noted as part of co-op game {:016X} (hosted) / {:016X} (joined{}{})", save,
          g_role == Role::Solo ? "outside a session" : std::format("during a session as {}", roleName(g_role)),
          n.lineage.own, n.lineage.joined, n.lineage.hostName.empty() ? "" : ", host ", n.lineage.hostName);
}

void onDeleted(const std::string& save) {
    std::scoped_lock lock(g_mtx);
    readBook();
    if (!g_book.find(save)) return;
    g_book.erase(save);
    writeBook();
}

namespace {
std::uint64_t ensureOwn() {  // g_mtx held
    if (!g_current.own) {
        static std::uint64_t counter = 0;
        g_current.own = wp::saves::newCampaignId(
            static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count()),
            static_cast<std::uint64_t>(clock::now().time_since_epoch().count()) ^ (++counter << 48));
        LOG_I(Core, "saves: this game ('{}') hosts for the first time: it is co-op game {:016X} from now on, and so is every "
                    "save made from it",
              g_loadedName.empty() ? "a new game" : g_loadedName, g_current.own);
    }
    return g_current.own;
}
}  // namespace

std::uint64_t hostCampaign() {
    std::scoped_lock lock(g_mtx);
    return ensureOwn();
}

void sessionStarted(bool host, const std::string& ownName) {
    {
        std::scoped_lock lock(g_mtx);
        g_ownName = ownName;
        g_asHost = host;
        if (host) {
            g_role = Role::Host;
            g_campaign = ensureOwn();
            g_hostName = ownName;
            g_join.clear();
        } else {
            g_role = Role::Guest;  // which co-op game it is comes with the host's CampaignMark
        }
        const auto now = clock::now();
        if (const int m = g_minutes.load(); m > 0) g_nextTimed = now + std::chrono::minutes(m);
        g_dueAt.reset();
        LOG_I(Core, "saves: in a session as {}; saves written from now on are noted as made in one", roleName(g_role));
    }
    if (g_backup.load() && !g_backupRunning.exchange(true))
        std::thread([] {
            try {
                backupRotating();
            } catch (const std::exception& e) {
                LOG_W(Core, "saves: copying the saves failed: {}", e.what());
            }
            g_backupRunning = false;
        }).detach();
}

bool takeHostSaved() {
    std::scoped_lock lock(g_mtx);
    return std::exchange(g_hostSaved, false);
}

void onCampaign(const CampaignMark& mark) {
    std::string text;
    bool warn = false;
    {
        std::scoped_lock lock(g_mtx);
        readBook();
        const bool news = !g_told || g_campaign != mark.campaign;
        g_told = true;
        g_asHost = false;
        g_role = Role::Guest;
        g_hostName = mark.hostName.empty() ? "the host" : mark.hostName;
        if (news) {
            g_campaign = mark.campaign;
            const auto verdict = wp::saves::judgeJoin(g_current, mark.campaign);
            const auto* last = g_book.newestOf(mark.campaign);
            const std::string lastHint =
                last ? std::format(" The save you last used with {} is '{}'.", g_hostName, last->name) : std::string();
            switch (verdict) {
                case JoinVerdict::Continuing:
                    text = std::format("Saves: this save has played with {} before. Carrying on.", g_hostName);
                    break;
                case JoinVerdict::FirstTime:
                    text = std::format("Saves: first session of this save with {}. Its world follows {}'s game from now "
                                       "on; your quicksave and autosaves from before were copied aside.{}",
                                       g_hostName, g_hostName, lastHint);
                    warn = last != nullptr;
                    break;
                case JoinVerdict::OtherCampaign:
                    text = std::format("Saves: this save last played with {}, not with {}. Playing on mixes the two "
                                       "games' worlds in it.{}",
                                       g_current.hostName.empty() ? "another host" : g_current.hostName, g_hostName, lastHint);
                    warn = true;
                    break;
                case JoinVerdict::OwnCampaign:
                    text = std::format("Saves: this save hosts a co-op game of its own. As a guest of {} its world takes "
                                       "on theirs; use another save to keep the two apart.{}",
                                       g_hostName, lastHint);
                    warn = true;
                    break;
            }
            LOG_I(Core, "saves: the host's co-op game is {:016X} ({}); the loaded save '{}' hosts {:016X} and last joined "
                        "{:016X}: {}",
                  mark.campaign, g_hostName, g_loadedName.empty() ? "(a new game or not in the book)" : g_loadedName,
                  g_current.own, g_current.joined, text);
            g_current.joined = mark.campaign;
            g_current.hostName = g_hostName;
            g_join = text;
        }
        if (mark.saved && g_on.load() && g_withHost.load()) {
            const auto now = clock::now();
            if (g_lastOwn.time_since_epoch().count() && now - g_lastOwn < kHostSaveGap) {
                LOG_D(Core, "saves: the host's game saved (its save {} this session); ours saved less than a minute ago, "
                            "not again",
                      mark.serial);
            } else if (!g_dueAt) {
                g_dueAt = now + kAfterHostSave;
                g_dueSince = now;
                g_dueWhy = "the host's game saved";
            }
        }
    }
    if (!text.empty()) tell(text, warn);
}

void sessionEnded() {
    std::scoped_lock lock(g_mtx);
    if (g_role == Role::Solo) return;
    const auto was = g_role;
    g_role = Role::Solo;
    g_hostSaved = false;
    g_told = false;
    g_dueAt.reset();
    if (g_on.load() && g_onLeave.load() && g_campaign && (was == Role::Host || g_current.joined == g_campaign)) {
        const auto now = clock::now();
        g_dueAt = now + kAfterSession;
        g_dueSince = now;
        g_dueWhy = "the session is over";
    }
    LOG_I(Core, "saves: the session (as {}) is over; {} saves were noted and {} co-op saves written in it{}", roleName(was),
          g_noted, g_written, g_dueAt ? "; one more co-op save follows once the stand-ins are gone" : "");
    g_noted = g_written = 0;
}

void saveNow() {
    std::scoped_lock lock(g_mtx);
    if (!g_campaign) return;  // no session yet that could name the save
    const auto now = clock::now();
    g_dueAt = now;
    g_dueSince = now;
    g_dueWhy = "asked for in the Co-op window";
}

void onFrame() {
    std::string name, why;
    {
        std::scoped_lock lock(g_mtx);
        const auto now = clock::now();
        if (!g_dueAt && g_on.load() && g_role != Role::Solo && g_campaign && g_minutes.load() > 0 &&
            g_nextTimed.time_since_epoch().count() && now >= g_nextTimed) {
            g_dueAt = now;
            g_dueSince = now;
            g_dueWhy = std::format("{} minutes without a save", g_minutes.load());
        }
        if (!g_dueAt || now < *g_dueAt) return;
        if (!canSave()) {
            if (now - g_dueSince > kGiveUp) {
                LOG_W(Core, "saves: the co-op save ({}) could not be made for {} s (loading screen, main menu or no "
                            "character in the world); dropped",
                      g_dueWhy, std::chrono::duration_cast<std::chrono::seconds>(kGiveUp).count());
                g_dueAt.reset();
                if (const int m = g_minutes.load(); m > 0) g_nextTimed = now + std::chrono::minutes(m);
            }
            return;
        }
        g_dueAt.reset();
        g_lastOwn = now;
        if (const int m = g_minutes.load(); m > 0) g_nextTimed = now + std::chrono::minutes(m);
        name = wp::saves::coopSaveName(g_hostName, g_asHost ? "Host" : g_ownName, g_campaign, g_slot++);
        why = g_dueWhy;
    }
    LOG_I(Core, "saves: writing co-op save '{}' ({})", name, why);
    intro_skip::runConsole("save " + name);
}

std::string statusLine() {
    std::scoped_lock lock(g_mtx);
    if (!g_on.load()) return "Co-op saves are switched off (coop_saves in the INI).";
    if (g_lastName.empty())
        return g_role == Role::Solo ? std::string()
                                    : std::format("No co-op save yet this session (one is written every {} min).", g_minutes.load());
    const auto ago = std::chrono::duration_cast<std::chrono::seconds>(clock::now() - g_lastWritten).count();
    return ago < 90 ? std::format("Co-op save {} written {} s ago.", g_lastName, ago)
                    : std::format("Co-op save {} written {} min ago.", g_lastName, ago / 60);
}

std::string joinLine() {
    std::scoped_lock lock(g_mtx);
    return g_role == Role::Guest ? g_join : std::string();
}

}  // namespace wp::plugin::saves
