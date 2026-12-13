#pragma once
// Reads Data/F4SE/Plugins/WastelandParty.ini. Phase 0 only: the in-game Co-op
// menu and Steam invites replace these settings in Phase 1.
#include <cstdint>
#include <string>
#include <vector>

namespace wp::plugin {

struct Settings {
    std::string   mode = "off";        // off | host | join
    std::string   address = "127.0.0.1:27015";
    std::uint16_t port = 27015;
    std::string   name = "Vault Dweller";
    std::uint32_t puppetBase = 0x00020593;  // NPC base form placed for other players

    // Animation sync. The same names must be listed on every PC (it is the same INI file).
    bool                     animSync = true;
    std::vector<std::string> animFloats = {"Speed", "Direction"};  // at most 6 sent
    std::vector<std::string> animBools;                            // at most 16 sent
    bool                     puppetAi = true;  // false: EnableAI(false) on stand-ins (teleport mode only)
    std::string              moveMode = "path";   // path | teleport
    std::string              spawnMethod = "papyrus";  // papyrus (PlaceActorAtMe) | engine
    bool                     puppetCustomBase = true;  // each stand-in gets its own NPC-free base
    bool                     syncLooks = true;    // face, hair and body from character creation
    bool                     syncGear = true;     // equipped armor, clothes and weapons

    // In-game UI (drawn with Dear ImGui over the game).
    bool          overlay = true;       // Co-op window and party frames
    int           menuKey = 0x75;       // virtual-key code; 0x75 = F6
    bool          partyFrames = true;
};

Settings loadSettings(const std::string& path);

}  // namespace wp::plugin
