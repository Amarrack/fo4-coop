#pragma once
// Reading the local player's look and gear, and building a stand-in's own base NPC
// with another player's look. Game thread only.
#include <span>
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
// Whether another player's item may be put on a stand-in: armor that is playable (record
// flag 0x4 marks non-playable armor) and weapons, never the Pip-Boy.
bool canWearOnStandIn(const RE::TESForm* item);

// Writes another player's face and body onto a base NPC: sex, race, head parts, hair
// colours, body shape, face morphs and bones (each part can be left out for testing).
void applyLook(RE::TESNPC* npc, const Appearance& look, const std::vector<std::string>& parts);

// "FemaleHeadHuman 0004D1C8 (face, female only)", and a list of them, for the log.
std::string describeHeadPart(const RE::BGSHeadPart* part);
std::string describeHeadParts(std::span<RE::BGSHeadPart* const> parts);

// One log line with what a base NPC has: race, skin, class, head parts, templates...
std::string describeBase(const RE::TESNPC* npc);

RE::TESNPC* makeStandInBase(RE::TESNPC* tmpl, const Appearance* look, const std::vector<std::string>& parts);

}  // namespace wp::plugin::looks
