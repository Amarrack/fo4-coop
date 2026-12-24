#include "wp/entity_registry.h"

namespace wp {

NetId EntityRegistry::create(EntityKind kind, PlayerId owner, std::uint32_t formId, std::uint32_t baseForm) {
    const NetId id = next_++;
    entities_[id] = EntityInfo{id, kind, owner, formId, baseForm};
    return id;
}

void EntityRegistry::insert(const EntityInfo& info) {
    entities_[info.id] = info;
    if (info.id >= next_) next_ = info.id + 1;
}

void EntityRegistry::remove(NetId id) { entities_.erase(id); }

const EntityInfo* EntityRegistry::find(NetId id) const {
    auto it = entities_.find(id);
    return it == entities_.end() ? nullptr : &it->second;
}

std::optional<NetId> EntityRegistry::findByForm(std::uint32_t formId) const {
    if (formId == 0) return std::nullopt;
    for (const auto& [id, e] : entities_)
        if (e.formId == formId) return id;
    return std::nullopt;
}

bool EntityRegistry::isOwner(NetId id, PlayerId player) const {
    const auto* e = find(id);
    return e && e->owner == player;
}

bool EntityRegistry::setOwner(NetId id, PlayerId newOwner) {
    auto it = entities_.find(id);
    if (it == entities_.end()) return false;
    if (it->second.kind != EntityKind::Npc) return false;
    it->second.owner = newOwner;
    return true;
}

std::vector<NetId> EntityRegistry::releasePlayer(PlayerId player, PlayerId host) {
    std::vector<NetId> changed;
    for (auto it = entities_.begin(); it != entities_.end();) {
        if (it->second.owner != player) {
            ++it;
            continue;
        }
        if (it->second.kind == EntityKind::PlayerAvatar) {
            it = entities_.erase(it);
            continue;
        }
        it->second.owner = host;
        changed.push_back(it->first);
        ++it;
    }
    return changed;
}

std::vector<EntityInfo> EntityRegistry::list(EntityKind kind) const {
    std::vector<EntityInfo> out;
    for (const auto& [id, e] : entities_)
        if (e.kind == kind) out.push_back(e);
    return out;
}

}  // namespace wp
