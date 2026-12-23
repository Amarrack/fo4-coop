#pragma once
// Load orders and DLC. A record id (FormID) starts with the number its plugin got in the
// load order of the game that reads it: 00 Fallout4.esm, then the DLC, then everything
// else; light plugins share FE with a number of their own. Two players who own different
// DLC, or different Creation Club content, number the same plugin differently, so the
// same robot part or Nuka-World gun has another id in each game.
//
// The host's numbering is the session's. A guest is sent the host's plugin list with the
// Welcome and builds two FormMaps from the plugin NAMES: every id it receives is turned
// into its own game's, every id it sends into the host's. Ids made while playing (FF...)
// pass untouched. A record of a plugin the other game doesn't have becomes kMissingForm,
// which no game can look up, so it is left alone like any unknown id.
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "wp/messages.h"

namespace wp {

// An id that names no record in any game (plugin slot FD, its last record).
inline constexpr std::uint32_t kMissingForm = 0xFDFFFFFFu;
inline constexpr std::uint32_t kMadeWhilePlaying = 0xFF000000u;

struct LoadOrder {
    std::vector<PluginEntry> plugins;
    // Full plugins by number first, then light ones by number; names as the game has them.
    void add(std::uint16_t index, bool light, std::string_view name) {
        plugins.push_back({index, light, std::string(name)});
    }
};

// ---- the official DLC -------------------------------------------------------------------

enum class Dlc : std::uint8_t {
    Automatron = 0,          // DLCRobot.esm
    WastelandWorkshop,       // DLCworkshop01.esm
    FarHarbor,               // DLCCoast.esm
    ContraptionsWorkshop,    // DLCworkshop02.esm
    VaultTecWorkshop,        // DLCworkshop03.esm
    NukaWorld,               // DLCNukaWorld.esm
    Count,
};
inline constexpr std::size_t kDlcCount = static_cast<std::size_t>(Dlc::Count);
const char* dlcFile(Dlc d);    // "DLCCoast.esm"
const char* dlcName(Dlc d);    // "Far Harbor"
// One bit per Dlc that is in the load order.
std::uint8_t dlcMask(const LoadOrder& lo);
// "Far Harbor, Nuka-World"; "none" for 0.
std::string dlcList(std::uint8_t mask);

// Who may join when the DLC differ (the host's INI, dlc_rule).
enum class DlcRule : std::uint8_t {
    Same = 0,       // host and guest must have the same DLC
    HostsDlc = 1,   // the guest needs every DLC the host has (and may have more)
    Any = 2,        // anyone; what a player's game lacks it cannot show
};
// Empty = may join; otherwise why not, in words for both players' screens.
std::string dlcRefusal(std::uint8_t host, std::uint8_t guest, DlcRule rule);
// What a player who was let in with other DLC than the host should know; empty when the same.
std::string dlcWarning(std::uint8_t host, std::uint8_t guest);

// ---- ids between two load orders ----------------------------------------------------------

class FormMap {
public:
    FormMap();  // changes nothing
    // Ids numbered by `from` turned into ids numbered by `to`.
    static FormMap between(const LoadOrder& from, const LoadOrder& to);

    std::uint32_t operator()(std::uint32_t id) const;
    // Every plugin of `from` has the same number in `to`: nothing to do.
    bool identity() const { return identity_; }
    // Plugins of `from` that `to` lacks, and how many got another number.
    const std::vector<std::string>& missing() const { return missing_; }
    std::size_t renumbered() const { return renumbered_; }

private:
    static constexpr std::uint16_t kNone = 0xFFFF;
    std::array<std::uint16_t, 256>               full_{};   // from's number -> to's, kNone = not there
    std::unordered_map<std::uint16_t, std::uint16_t> light_;   // the same for light plugins (FE)
    std::vector<std::string>                     missing_;
    std::size_t                                  renumbered_ = 0;
    bool                                         identity_ = true;
};

// Every record id a message carries, through the map. Local bookkeeping and numbers that
// are not ids (counts, colours, stage numbers) are left alone. Entries of a list whose
// record the other game lacks are taken out (a Nuka-World gun in a container's contents),
// side details become 0 = "not known". False: the message is about one thing and that
// thing is of a plugin the other game doesn't have; it should not be delivered.
bool mapForms(Message& msg, const FormMap& map);

}  // namespace wp
