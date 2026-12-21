#include "looks.h"
#include "diag.h"

#include <cstring>
#include <format>
#include <memory>

namespace wp::plugin::looks {
namespace {

constexpr std::uint32_t kPipBoy = 0x00021B3B;

std::uint32_t idOf(const RE::TESForm* f) { return f ? f->GetFormID() : 0; }

template <class T>
T* formAs(std::uint32_t id) {
    if (!id) return nullptr;
    auto* f = RE::TESForm::GetFormByID(id);
    return f ? f->As<T>() : nullptr;
}

// Allocates a game object on the game's heap, so the game may free it later.
template <class T, class... Args>
T* gameNew(Args&&... args) {
    void* mem = RE::malloc(sizeof(T));
    return mem ? std::construct_at(static_cast<T*>(mem), std::forward<Args>(args)...) : nullptr;
}

namespace Tint = RE::BGSCharacterTint;

std::size_t tintCount(const Tint::Entries* e) { return e ? e->entriesA.size() : 0; }

// The race's tint template entry (skin tone, lipstick, a scar ...) with this unique id.
const Tint::Template::Entry* findTintTemplate(const RE::TESRace* race, bool female, std::uint16_t id) {
    auto* face = race ? race->faceRelatedData[female ? 1 : 0] : nullptr;
    auto* groups = face ? face->tintingTemplate : nullptr;
    if (!groups) return nullptr;
    for (auto* g : groups->groups)
        if (g)
            for (auto* te : g->entries)
                if (te && te->uniqueID == id) return te;
    return nullptr;
}

// A tint layer object of the game's own kind (its vtable), on the game's heap so the game
// can free it with the base NPC's other face data.
template <class T>
T* newTintEntry() {
    void* mem = RE::malloc(sizeof(T));
    if (!mem) return nullptr;
    std::memset(mem, 0, sizeof(T));
    auto* e = static_cast<T*>(mem);
    REX::EMPLACE_VTABLE<T>(e);
    return e;
}

// Runtime FormIDs for stand-in bases, far above the ones the game hands out.
std::uint32_t g_nextFormID = 0xFFF00000;

using HeadPart = RE::BGSHeadPart;
using PartType = RE::BGSHeadPart::HeadPartType;

const char* partTypeName(PartType t) {
    switch (t) {
        case PartType::kMisc: return "misc";
        case PartType::kFace: return "face";
        case PartType::kEyes: return "eyes";
        case PartType::kHair: return "hair";
        case PartType::kFacialHair: return "beard";
        case PartType::kScar: return "scar";
        case PartType::kEyebrows: return "brows";
        case PartType::kMeatcaps: return "meatcaps";
        case PartType::kTeeth: return "teeth";
        case PartType::kHeadRear: return "head rear";
    }
    return "?";
}

// Whether a head part may be worn by this sex (its "can't be male/female" flags).
bool fitsSex(const HeadPart* p, bool female) {
    return !p->flags.any(female ? HeadPart::Flag::kCantBeFemale : HeadPart::Flag::kCantBeMale);
}

// The parts every head is built on: without one of these the game takes whatever head it
// has to hand, which on a female stand-in was the male default head (Dec 21 test).
bool isBasePart(PartType t) {
    return t == PartType::kFace || t == PartType::kEyes || t == PartType::kHeadRear || t == PartType::kTeeth;
}

}  // namespace

std::string describeHeadPart(const RE::BGSHeadPart* p) {
    if (!p) return "none";
    const char* edid = p->formEditorID.c_str();
    std::string sex;
    if (p->flags.any(HeadPart::Flag::kCantBeFemale)) sex = ", male only";
    else if (p->flags.any(HeadPart::Flag::kCantBeMale)) sex = ", female only";
    return std::format("{} {:08X} ({}{}{})", edid && *edid ? edid : "?", p->GetFormID(), partTypeName(p->type.get()),
                       sex, p->IsExtraPart() ? ", extra" : "");
}

std::string describeHeadParts(std::span<RE::BGSHeadPart* const> parts) {
    std::string out;
    for (auto* p : parts) {
        if (!out.empty()) out += "; ";
        out += describeHeadPart(p);
    }
    return out.empty() ? "none" : out;
}

std::string describeBase(const RE::TESNPC* npc) {
    if (!npc) return "none";
    auto* tmpl = npc->baseTemplateForm;
    return std::format(
        "{:08X} race {:08X} skin {:08X} class {:08X} combat style {:08X} voice {:08X} outfit {:08X} "
        "head parts {} face NPC {:08X} head data {} flags {:08X} template flags {:04X} template {:08X} (type {}) "
        "height {:.2f} packages list {:08X} tints {} body tint {:02X}{:02X}{:02X}{:02X} from file {}",
        npc->GetFormID(), idOf(npc->formRace), idOf(npc->formSkin), idOf(npc->cl), idOf(npc->combatStyle),
        idOf(npc->voiceType), idOf(npc->defOutfit), static_cast<int>(npc->numHeadParts), idOf(npc->faceNPC),
        npc->headRelatedData != nullptr, npc->actorData.actorBaseFlags.underlying(),
        npc->actorData.templateUseFlags.underlying(), idOf(tmpl), tmpl ? static_cast<int>(tmpl->GetFormType()) : -1,
        npc->height, idOf(npc->defaultPackList), tintCount(npc->tintingData),
        static_cast<std::uint8_t>(npc->bodyTintColorR), static_cast<std::uint8_t>(npc->bodyTintColorG),
        static_cast<std::uint8_t>(npc->bodyTintColorB), static_cast<std::uint8_t>(npc->bodyTintColorA),
        npc->GetFile(0) != nullptr);
}

bool canWearOnStandIn(const RE::TESForm* item) {
    if (!item || item->GetFormID() == kPipBoy) return false;
    if (item->GetFormType() == RE::ENUM_FORM_ID::kARMO) return (item->GetFormFlags() & 0x4) == 0;
    return item->GetFormType() == RE::ENUM_FORM_ID::kWEAP;
}

Appearance readAppearance(RE::PlayerCharacter* player) {
    Appearance a;
    auto* npc = player ? player->GetNPC() : nullptr;
    if (!npc) return a;
    a.female = npc->IsFemale();
    a.race = idOf(player->race ? player->race : npc->formRace);
    for (auto* part : npc->GetHeadParts())
        if (part && a.headParts.size() < kMaxHeadParts) a.headParts.push_back(part->GetFormID());
    if (auto* h = npc->headRelatedData) {
        a.hairColor = idOf(h->hairColor);
        a.facialHairColor = idOf(h->facialHairColor);
        a.faceDetails = idOf(h->faceDetails);
    }
    a.morphWeight[0] = npc->morphWeight.x;
    a.morphWeight[1] = npc->morphWeight.y;
    a.morphWeight[2] = npc->morphWeight.z;
    a.height = npc->height;
    if (auto* r = npc->morphRegionSliderValues)
        for (float v : *r)
            if (a.regionSliders.size() < kMaxRegionSliders) a.regionSliders.push_back(v);
    if (auto* m = npc->morphSliderValues)
        for (const auto& kv : *m)
            if (a.morphSliders.size() < kMaxMorphSliders) a.morphSliders.emplace_back(kv.first, kv.second);
    if (auto* b = npc->facialBoneRegionSliderValues)
        for (const auto& kv : *b) {
            if (a.boneSliders.size() >= kMaxBoneSliders) break;
            BoneSlider s;
            s.key = kv.first;
            const auto& t = kv.second;
            const float vals[9] = {t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y,
                                   t.rotation.z, t.scale.x,    t.scale.y,    t.scale.z};
            std::copy(std::begin(vals), std::end(vals), s.t);
            a.boneSliders.push_back(s);
        }

    // Skin colour. The face's skin tone, makeup, brows and scars are tint layers; the body
    // has one colour of its own. Without them a stand-in shows the template's light skin.
    a.bodyTint[0] = static_cast<std::uint8_t>(npc->bodyTintColorR);
    a.bodyTint[1] = static_cast<std::uint8_t>(npc->bodyTintColorG);
    a.bodyTint[2] = static_cast<std::uint8_t>(npc->bodyTintColorB);
    a.bodyTint[3] = static_cast<std::uint8_t>(npc->bodyTintColorA);
    if (!a.faceDetails && player->complexion) a.faceDetails = player->complexion->GetFormID();
    // The player keeps a tint list of its own next to the base NPC's; use whichever has layers,
    // the player's first (that is the one character creation edits).
    const Tint::Entries* tints = player->tintingData;
    if (!tintCount(tints)) tints = npc->tintingData;
    if (tints)
        for (auto* e : tints->entriesA) {
            if (!e || a.tints.size() >= kMaxTintLayers) continue;
            TintLayer t;
            const auto type = e->GetType();
            t.type = static_cast<std::uint8_t>(type);
            t.id = e->idLink;
            t.value = e->tintingValue;
            if (type == Tint::EntryType::kPalette) {
                auto* pe = static_cast<const Tint::PaletteEntry*>(e);
                t.color = pe->tintingColor;
                t.swatch = pe->swatchID;
            }
            a.tints.push_back(t);
        }
    return a;
}

Equipment readEquipment(RE::Actor* actor) {
    Equipment e;
    auto* inv = actor ? actor->inventoryList : nullptr;
    if (!inv) return e;
    RE::BSAutoReadLock lock(inv->rwLock);
    for (auto& item : inv->data) {
        auto* obj = item.object;
        if (!obj) continue;
        const auto type = obj->GetFormType();
        if (type != RE::ENUM_FORM_ID::kARMO && type != RE::ENUM_FORM_ID::kWEAP) continue;
        // Not the Pip-Boy or other non-playable items: equipping those on an NPC is unsafe.
        if (!canWearOnStandIn(obj)) continue;
        for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
            if (!stack->IsEquipped()) continue;
            EquippedItem eq;
            eq.form = obj->GetFormID();
            if (stack->extra)
                if (auto* mods = stack->extra->GetByType<RE::BGSObjectInstanceExtra>())
                    for (const auto& m : mods->GetIndexData())
                        if (!m.disabled && eq.mods.size() < kMaxModsPerItem) eq.mods.push_back(m.objectID);
            if (e.items.size() < kMaxEquipped) e.items.push_back(std::move(eq));
            break;  // one equipped stack per item is enough
        }
    }
    return e;
}

void applyLook(RE::TESNPC* npc, const Appearance& look, const std::vector<std::string>& partList) {
    auto want = [&partList](const char* part) {
        for (const auto& p : partList)
            if (p == "all" || p == part) return true;
        return false;
    };
    if (want("sex") && look.female != npc->IsFemale()) {
        LOG_D(Looks, "step: sex -> {} (tint layers dropped: they belong to the other sex)",
                  look.female ? "female" : "male");
        if (look.female) npc->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kFemale);
        else npc->actorData.actorBaseFlags.reset(RE::ACTOR_BASE_DATA::Flag::kFemale);
        npc->tintingData = nullptr;
    }
    if (want("race"))
        if (auto* race = formAs<RE::TESRace>(look.race)) {
            LOG_D(Looks, "step: race {:08X}", look.race);
            npc->formRace = race;
        }

    // Fresh containers: the copied pointers still belong to the template.
    std::vector<RE::BGSHeadPart*> parts;
    if (want("headparts")) {
        // The head must match the body: a part the other sex can't wear is left out, and a
        // base part (face, eyes, back of the head, teeth) the list lacks comes from the
        // race's defaults for this sex. Otherwise the game builds the head from whatever it
        // has, and a female character got the male default head (Dec 21 test).
        const bool female = npc->IsFemale();
        std::size_t unknown = 0;
        for (auto id : look.headParts) {
            auto* p = formAs<RE::BGSHeadPart>(id);
            if (!p) {
                ++unknown;
                continue;
            }
            if (!fitsSex(p, female)) {
                LOG_W(Looks, "head part {} is for the other sex; left out", describeHeadPart(p));
                continue;
            }
            parts.push_back(p);
        }
        LOG_I(Looks, "head parts from the player ({}): {}", female ? "female" : "male", describeHeadParts(parts));
        if (unknown) LOG_W(Looks, "{} head parts are not in our game (a mod the other player has?)", unknown);
        auto* face = npc->formRace ? npc->formRace->faceRelatedData[female ? 1 : 0] : nullptr;
        if (!parts.empty() && face && face->headParts) {
            auto has = [&parts](PartType t) {
                for (auto* p : parts)
                    if (p->type.get() == t && !p->IsExtraPart()) return true;
                return false;
            };
            for (auto* d : *face->headParts) {
                if (!d || d->IsExtraPart() || !isBasePart(d->type.get()) || has(d->type.get()) || !fitsSex(d, female))
                    continue;
                LOG_I(Looks, "head part added from the race's {} defaults: {}", female ? "female" : "male",
                      describeHeadPart(d));
                parts.push_back(d);
            }
        }
    }
    if (!parts.empty()) {
        LOG_D(Looks, "step: {} head parts", parts.size());
        auto** arr = RE::calloc<RE::BGSHeadPart*>(parts.size());
        std::copy(parts.begin(), parts.end(), arr);
        npc->headParts = arr;
        npc->numHeadParts = static_cast<std::int8_t>(parts.size());
    }
    if (want("colors")) {
        LOG_D(Looks, "step: hair colours and face details");
        auto* head = RE::calloc<RE::TESNPC::HeadRelatedData>(1);
        head->hairColor = formAs<RE::BGSColorForm>(look.hairColor);
        head->facialHairColor = formAs<RE::BGSColorForm>(look.facialHairColor);
        head->faceDetails = formAs<RE::BGSTextureSet>(look.faceDetails);
        npc->headRelatedData = head;
    }
    if (want("body")) {
        LOG_D(Looks, "step: body shape {:.2f}/{:.2f}/{:.2f}, height {:.2f}", look.morphWeight[0],
                  look.morphWeight[1], look.morphWeight[2], look.height);
        npc->morphWeight = RE::NiPoint3(look.morphWeight[0], look.morphWeight[1], look.morphWeight[2]);
        // The player's base may not carry a usable height (0 would shrink the stand-in to nothing).
        if (look.height > 0.5f && look.height < 2.0f) npc->height = look.height;
    }
    if (want("morphs")) {
        LOG_D(Looks, "step: {} region sliders, {} morph sliders", look.regionSliders.size(),
                  look.morphSliders.size());
        auto* regions = new RE::BSTArray<float>();
        for (float v : look.regionSliders) regions->push_back(v);
        npc->morphRegionSliderValues = regions;

        using MorphMap = RE::BSTHashMap<std::uint32_t, float>;
        auto* morphs = gameNew<MorphMap>();
        for (const auto& [k, v] : look.morphSliders) morphs->insert(MorphMap::value_type(k, v));
        npc->morphSliderValues = morphs;
    }
    if (want("bones")) {
        LOG_D(Looks, "step: {} face bone sliders", look.boneSliders.size());
        using BoneMap = RE::BSTHashMap<std::uint32_t, RE::BGSCharacterMorph::Transform>;
        auto* bones = gameNew<BoneMap>();
        for (const auto& b : look.boneSliders) {
            RE::BGSCharacterMorph::Transform t{};
            t.position = RE::NiPoint3(b.t[0], b.t[1], b.t[2]);
            t.rotation = RE::NiPoint3(b.t[3], b.t[4], b.t[5]);
            t.scale = RE::NiPoint3(b.t[6], b.t[7], b.t[8]);
            bones->insert(BoneMap::value_type(b.key, t));
        }
        npc->facialBoneRegionSliderValues = bones;
    }
    if (want("skin")) {
        if (look.bodyTint[0] || look.bodyTint[1] || look.bodyTint[2] || look.bodyTint[3]) {
            LOG_D(Looks, "step: body tint {:02X}{:02X}{:02X}{:02X}", look.bodyTint[0], look.bodyTint[1],
                  look.bodyTint[2], look.bodyTint[3]);
            npc->bodyTintColorR = static_cast<std::int8_t>(look.bodyTint[0]);
            npc->bodyTintColorG = static_cast<std::int8_t>(look.bodyTint[1]);
            npc->bodyTintColorB = static_cast<std::int8_t>(look.bodyTint[2]);
            npc->bodyTintColorA = static_cast<std::int8_t>(look.bodyTint[3]);
        }
        // Each layer points at the race's template entry for it, so layers are matched by id
        // against the stand-in's own race and sex; one the race doesn't know is left out.
        if (look.tints.empty()) return;
        auto* entries = gameNew<Tint::Entries>();
        std::size_t missing = 0;
        for (const auto& t : look.tints) {
            const auto* tmpl = findTintTemplate(npc->formRace, look.female, t.id);
            if (!tmpl) {
                ++missing;
                continue;
            }
            Tint::Entry* e = nullptr;
            switch (static_cast<Tint::EntryType>(t.type)) {
                case Tint::EntryType::kPalette: {
                    auto* pe = newTintEntry<Tint::PaletteEntry>();
                    if (pe) {
                        pe->tintingColor = t.color;
                        pe->swatchID = t.swatch;
                    }
                    e = pe;
                    break;
                }
                case Tint::EntryType::kMask: e = newTintEntry<Tint::MaskEntry>(); break;
                case Tint::EntryType::kTexture: e = newTintEntry<Tint::TextureSetEntry>(); break;
                default: ++missing; continue;
            }
            if (!e) continue;
            // The header types this as an Entry*, but it holds the template entry.
            e->templateEntry = reinterpret_cast<Tint::Entry*>(const_cast<Tint::Template::Entry*>(tmpl));
            e->idLink = t.id;
            e->tintingValue = t.value;
            entries->entriesA.push_back(e);
        }
        LOG_D(Looks, "step: {} face tint layers ({} not found in the race's template)", entries->entriesA.size(),
              missing);
        npc->tintingData = entries;  // the old list may be the template's: leave it alone
    }
}

RE::TESNPC* makeStandInBase(RE::TESNPC* tmpl, const Appearance* look, const std::vector<std::string>& partList) {
    if (!tmpl) return nullptr;
    // Every step is logged before it runs: the log is flushed per line, so after a
    // crash its last line names the step.
    LOG_D(Looks, "step: create base NPC");
    auto factories = RE::IFormFactory::GetFormFactories();
    auto* factory = factories[std::to_underlying(RE::ENUM_FORM_ID::kNPC_)];
    auto* form = factory ? factory->DoCreate() : nullptr;
    auto* npc = form ? form->As<RE::TESNPC>() : nullptr;
    if (!npc) {
        LOG_W(Looks, "the game would not create a stand-in base NPC");
        return nullptr;
    }
    LOG_D(Looks, "step: copy template {:08X}", tmpl->GetFormID());
    npc->Copy(tmpl);
    LOG_I(Looks, "copied {:08X}: race {:08X}, skin {:08X}, height {:.2f}, {} head parts", tmpl->GetFormID(),
              idOf(npc->formRace), idOf(npc->formSkin), npc->height, static_cast<int>(npc->numHeadParts));
    if (!npc->formRace) {
        LOG_W(Looks, "copying the template base failed (no race); using the template itself");
        return nullptr;
    }
    if (!(npc->height > 0.5f && npc->height < 2.0f)) npc->height = 1.0f;
    if (!npc->formSkin && npc->formRace && npc->formRace->formSkin) {
        LOG_D(Looks, "step: no skin on the copy; using the race's {:08X}", npc->formRace->formSkin->GetFormID());
        npc->formSkin = npc->formRace->formSkin;
    }

    LOG_D(Looks, "step: strip AI, voice, outfit, templates");
    // Never an NPC: no packages, no voice (so no greetings or chatter), no outfit,
    // no templates (which would replace the face), nothing to give or steal.
    std::construct_at(&npc->aiPackList);  // forget the copied list without freeing the template's
    npc->defaultPackList = nullptr;
    npc->voiceType = nullptr;
    npc->defOutfit = nullptr;
    npc->sleepOutfit = nullptr;
    npc->giftFilter = nullptr;
    npc->crimeFaction = nullptr;
    npc->deathItem = nullptr;
    npc->baseTemplateForm = nullptr;
    npc->templateForms = nullptr;
    npc->actorData.templateUseFlags.reset();

    if (look) applyLook(npc, *look, partList);

    const auto id = g_nextFormID++;
    LOG_D(Looks, "step: assign FormID {:08X}", id);
    npc->SetFormID(id, false);
    if (RE::TESForm::GetFormByID(id) != npc)
        LOG_W(Looks, "stand-in base {:08X} is not registered; Papyrus calls on it may fail", id);
    LOG_I(Looks, "made stand-in base {:08X} from {:08X}{}", id, tmpl->GetFormID(), look ? " with the player's look" : "");
    return npc;
}

}  // namespace wp::plugin::looks
