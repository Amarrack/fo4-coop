#pragma once
// Stand-in characters for other players. Game thread only: call these from
// F4SE tasks, never from the network thread.
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "settings.h"
#include "wp/types.h"

namespace wp::plugin {

struct RemoteView {
    ActorState  state;
    std::string name;   // shown on the crosshair instead of the base NPC's name
};

class Puppets {
public:
    static Puppets& get();

    // Base NPC form placed for each remote player (INI: puppet_base).
    void setBaseForm(std::uint32_t formId) { baseForm_ = formId; }
    // Animation names and toggles from the INI (anim_sync, anim_floats, anim_bools, puppet_ai).
    void configure(const Settings& s);

    // Spawns missing puppets, moves existing ones, removes puppets of players who left.
    void sync(const std::vector<RemoteView>& remotes);
    void clear();

    // Called from the Papyrus callback once PlaceAtMe returns.
    void onSpawned(NetId id, RE::TESObjectREFR* ref);

private:
    struct Puppet {
        RE::ObjectRefHandle handle;
        bool pending = false;
        int  cooldown = 0;   // ticks to wait before retrying a failed spawn
        int  attempts = 0;   // give up after a few, so a bug can't fill the world with NPCs
        std::string name;
        std::string appliedName;
        std::uint8_t appliedFlags = 0;  // sneak / weapon state last sent to Papyrus
    };

    void prepare(RE::Actor* actor, Puppet& p);
    void animate(RE::Actor* actor, Puppet& p, const ActorState& s);

    void spawn(NetId id);
    void remove(Puppet& p);

    std::uint32_t baseForm_ = 0x00020593;  // generic settler
    std::unordered_map<NetId, Puppet> puppets_;
    bool animSync_ = true;
    bool puppetAi_ = true;
    std::vector<RE::BSFixedString> animFloats_;
    std::vector<RE::BSFixedString> animBools_;
};

}  // namespace wp::plugin
