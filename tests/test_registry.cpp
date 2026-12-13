#include <doctest/doctest.h>

#include "wp/entity_registry.h"

using namespace wp;

TEST_CASE("only NPCs change hands") {
    EntityRegistry reg;
    auto avatar = reg.create(EntityKind::PlayerAvatar, 1);
    auto npc = reg.create(EntityKind::Npc, kHostPlayer, 0x0001A4F2);
    auto door = reg.create(EntityKind::WorldRef, kHostPlayer, 0x0001F2A3);
    CHECK_FALSE(reg.setOwner(avatar, 2));
    CHECK_FALSE(reg.setOwner(door, 2));
    CHECK(reg.setOwner(npc, 2));
    CHECK(reg.isOwner(npc, 2));
    CHECK(reg.findByForm(0x0001A4F2) == npc);
}

TEST_CASE("a leaving player's NPCs return to the host and their avatar is removed") {
    EntityRegistry reg;
    auto avatar = reg.create(EntityKind::PlayerAvatar, 2);
    auto a = reg.create(EntityKind::Npc, 2);
    auto b = reg.create(EntityKind::Npc, 3);
    auto moved = reg.releasePlayer(2);
    CHECK(moved == std::vector<NetId>{a});
    CHECK(reg.isOwner(a, kHostPlayer));
    CHECK(reg.isOwner(b, 3));
    CHECK(reg.find(avatar) == nullptr);
}
