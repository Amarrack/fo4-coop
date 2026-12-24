#pragma once
// Who owns what. Every replicated object has exactly one owner; only the owner's
// snapshots are accepted. The host's registry is the authority; guests mirror it.
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

#include "wp/types.h"

namespace wp {

enum class EntityKind : std::uint8_t {
    PlayerAvatar = 1,   // owned by its player, forever
    Npc,                // host by default, can be handed to a guest
    WorldRef,           // doors, containers, items: host only
};

struct EntityInfo {
    NetId         id = kInvalidNetId;
    EntityKind    kind = EntityKind::Npc;
    PlayerId      owner = kHostPlayer;
    std::uint32_t formId = 0;   // the game's reference FormID, 0 if spawned at runtime
    std::uint32_t baseForm = 0; // NPCs: the record the reference is placed from (for checking, 0 = unknown)
};

class EntityRegistry {
public:
    // Host only: creates an entity with a fresh NetId.
    NetId create(EntityKind kind, PlayerId owner, std::uint32_t formId = 0, std::uint32_t baseForm = 0);
    // Guests: mirror an entity the host announced.
    void insert(const EntityInfo& info);
    void remove(NetId id);

    const EntityInfo* find(NetId id) const;
    std::optional<NetId> findByForm(std::uint32_t formId) const;

    bool isOwner(NetId id, PlayerId player) const;

    // Returns false if the transfer is not allowed (avatars and world refs never move).
    bool setOwner(NetId id, PlayerId newOwner);

    // When a player leaves: everything they owned goes back to the host.
    // Returns the NetIds that changed hands; their avatar is removed.
    std::vector<NetId> releasePlayer(PlayerId player, PlayerId host = kHostPlayer);

    // Forgets everything (a guest whose connection to the host is gone).
    void clear() { entities_.clear(); }

    std::size_t size() const { return entities_.size(); }
    // Every entity of `kind`, in no particular order.
    std::vector<EntityInfo> list(EntityKind kind) const;

private:
    std::unordered_map<NetId, EntityInfo> entities_;
    NetId next_ = 1;
};

}  // namespace wp
