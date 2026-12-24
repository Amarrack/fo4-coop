#pragma once
// Saves and co-op sessions: the part that needs no game.
//
// Every player runs their own game with their own save. A session changes that save's
// world (the host's quests, doors, containers and settlements become the guest's too),
// and what a guest earned (gear, XP, quest progress) only lasts if their game is saved.
// So the plugin keeps a small book next to the logs:
//
//  - which save file was written during a session, and as what (host or guest);
//  - which co-op game ("campaign") a save belongs to. A campaign is the host's playthrough;
//    its number is made the first time a save hosts and is handed down to every save that
//    follows from it (load A, play, save B: B belongs where A belonged). A guest's save
//    remembers the campaign it last joined the same way.
//
// With that a guest's game can tell, on joining, whether the loaded save has played with
// this host before, and which save to load to carry on. The names of the saves the plugin
// writes itself and the copies it keeps of the game's rotating saves (quicksave, autosaves,
// exit save) are decided here too. The plugin's side is plugin/src/saves.h.
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wp::saves {

enum class Role : std::uint8_t { Solo = 0, Host = 1, Guest = 2 };

// Where a save belongs: handed from the loaded save to every save made after it.
struct Lineage {
    std::uint64_t own = 0;       // the campaign this playthrough hosts, 0 = never hosted
    std::uint64_t joined = 0;    // the campaign it last joined as a guest, 0 = never
    std::string   hostName;      // who hosts `joined`
    bool          operator==(const Lineage&) const = default;
};

struct SaveNote {
    std::string  name;                 // as the game names it, without folder and ".fos"
    Lineage      lineage;
    Role         during = Role::Solo;  // written while in a session as host or guest
    std::int64_t when = 0;             // seconds since 1970
    bool         operator==(const SaveNote&) const = default;
};

// The save's name as the book keys it: no folder, no ".fos", lower case (Windows file
// names don't tell cases apart).
std::string saveKey(std::string_view fileName);

class SaveBook {
public:
    static constexpr std::size_t kMaxNotes = 400;  // the oldest are forgotten past this

    // Reads what text() wrote. Lines it does not understand are skipped.
    void parse(std::string_view text);
    std::string text() const;

    void note(SaveNote n);                         // replaces the note of the same save
    void erase(std::string_view fileName);
    const SaveNote* find(std::string_view fileName) const;
    // The newest save that joined (or, with `hosted`, hosts) this campaign.
    const SaveNote* newestOf(std::uint64_t campaign, bool hosted = false) const;
    std::size_t size() const { return notes_.size(); }

private:
    std::vector<SaveNote> notes_;  // oldest first
};

// What joining this host means for the save that is loaded.
enum class JoinVerdict {
    Continuing,     // this save has played with this host before
    FirstTime,      // it has never been in a co-op game
    OtherCampaign,  // it last played with another host
    OwnCampaign,    // it hosts a co-op game of its own and never joined anyone
};
JoinVerdict judgeJoin(const Lineage& loaded, std::uint64_t hostCampaign);

// A new campaign number from two unrelated numbers (the clock and a counter): never 0.
std::uint64_t newCampaignId(std::uint64_t a, std::uint64_t b);

// The name of a save the plugin writes during a session. Letters and digits only (the
// name goes through the game's console), two slots written in turn so a crash while one
// is being written leaves the other: "Coop_<host>_<player>_<4 hex>_<1|2>".
std::string coopSaveName(std::string_view host, std::string_view player, std::uint64_t campaign, unsigned slot);
bool isCoopSave(std::string_view fileName);

// The saves the game overwrites by itself: quicksave, autosaves, exit save (and their
// F4SE co-saves). A session's save in such a slot replaces what was there before, so they
// are copied aside when a session starts.
bool isRotatingSave(std::string_view fileName);

struct FileInfo {
    std::string   name;
    std::uint64_t size = 0;
    std::int64_t  modified = 0;
    bool          operator==(const FileInfo&) const = default;
};
// True when a copy set holds exactly these files already (same names, sizes and times):
// no new set is needed.
bool sameFiles(std::vector<FileInfo> a, std::vector<FileInfo> b);
// Which copy sets go when only the newest `keep` stay. Set names sort by age
// ("before-20261223-183400").
std::vector<std::string> setsToRemove(std::vector<std::string> sets, std::size_t keep);

}  // namespace wp::saves
