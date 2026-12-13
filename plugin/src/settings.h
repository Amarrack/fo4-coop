#pragma once
// Reads Data/F4SE/Plugins/WastelandParty.ini. Phase 0 only: the in-game Co-op
// menu and Steam invites replace these settings in Phase 1.
#include <cstdint>
#include <string>

namespace wp::plugin {

struct Settings {
    std::string   mode = "off";        // off | host | join
    std::string   address = "127.0.0.1:27015";
    std::uint16_t port = 27015;
    std::string   name = "Vault Dweller";
    std::uint32_t puppetBase = 0x00020593;  // NPC base form placed for other players
};

Settings loadSettings(const std::string& path);

}  // namespace wp::plugin
