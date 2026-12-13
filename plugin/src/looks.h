#pragma once
// Reading the local player's look and gear, and building a stand-in's own base NPC
// with another player's look. Game thread only.
#include <string>
#include <vector>

#include "wp/messages.h"

namespace wp::plugin::looks {

Appearance readAppearance(RE::PlayerCharacter* player);
// Equipped armor, clothing and weapons, with the mods attached to each.
Equipment readEquipment(RE::Actor* actor);

// A private copy of `tmpl` for one stand-in: no AI packages, voice, outfit or
// templates, so it never acts or talks like an NPC. If `look` is given, the copy
// gets that face and body. Returns nullptr if the game refused to make the form.
RE::TESNPC* makeStandInBase(RE::TESNPC* tmpl, const Appearance* look, const std::vector<std::string>& parts);

}  // namespace wp::plugin::looks
