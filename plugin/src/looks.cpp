#include "looks.h"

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

// Runtime FormIDs for stand-in bases, far above the ones the game hands out.
std::uint32_t g_nextFormID = 0xFFF00000;

}  // namespace

std::string describeBase(const RE::TESNPC* npc) {
    if (!npc) return "none";
    auto* tmpl = npc->baseTemplateForm;
    return std::format(
        "{:08X} race {:08X} skin {:08X} class {:08X} combat style {:08X} voice {:08X} outfit {:08X} "
        "head parts {} face NPC {:08X} head data {} flags {:08X} template flags {:04X} template {:08X} (type {}) "
        "height {:.2f} packages list {:08X} from file {}",
        npc->GetFormID(), idOf(npc->formRace), idOf(npc->formSkin), idOf(npc->cl), idOf(npc->combatStyle),
        idOf(npc->voiceType), idOf(npc->defOutfit), static_cast<int>(npc->numHeadParts), idOf(npc->faceNPC),
        npc->headRelatedData != nullptr, npc->actorData.actorBaseFlags.underlying(),
        npc->actorData.templateUseFlags.underlying(), idOf(tmpl), tmpl ? static_cast<int>(tmpl->GetFormType()) : -1,
        npc->height, idOf(npc->defaultPackList), npc->GetFile(0) != nullptr);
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
        REX::INFO("co-op: step: sex -> {} (tint layers dropped: they belong to the other sex)",
                  look.female ? "female" : "male");
        if (look.female) npc->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kFemale);
        else npc->actorData.actorBaseFlags.reset(RE::ACTOR_BASE_DATA::Flag::kFemale);
        npc->tintingData = nullptr;
    }
    if (want("race"))
        if (auto* race = formAs<RE::TESRace>(look.race)) {
            REX::INFO("co-op: step: race {:08X}", look.race);
            npc->formRace = race;
        }

    // Fresh containers: the copied pointers still belong to the template.
    std::vector<RE::BGSHeadPart*> parts;
    if (want("headparts"))
        for (auto id : look.headParts)
            if (auto* p = formAs<RE::BGSHeadPart>(id)) parts.push_back(p);
    if (!parts.empty()) {
        REX::INFO("co-op: step: {} head parts", parts.size());
        auto** arr = RE::calloc<RE::BGSHeadPart*>(parts.size());
        std::copy(parts.begin(), parts.end(), arr);
        npc->headParts = arr;
        npc->numHeadParts = static_cast<std::int8_t>(parts.size());
    }
    if (want("colors")) {
        REX::INFO("co-op: step: hair colours and face details");
        auto* head = RE::calloc<RE::TESNPC::HeadRelatedData>(1);
        head->hairColor = formAs<RE::BGSColorForm>(look.hairColor);
        head->facialHairColor = formAs<RE::BGSColorForm>(look.facialHairColor);
        head->faceDetails = formAs<RE::BGSTextureSet>(look.faceDetails);
        npc->headRelatedData = head;
    }
    if (want("body")) {
        REX::INFO("co-op: step: body shape {:.2f}/{:.2f}/{:.2f}, height {:.2f}", look.morphWeight[0],
                  look.morphWeight[1], look.morphWeight[2], look.height);
        npc->morphWeight = RE::NiPoint3(look.morphWeight[0], look.morphWeight[1], look.morphWeight[2]);
        // The player's base may not carry a usable height (0 would shrink the stand-in to nothing).
        if (look.height > 0.5f && look.height < 2.0f) npc->height = look.height;
    }
    if (want("morphs")) {
        REX::INFO("co-op: step: {} region sliders, {} morph sliders", look.regionSliders.size(),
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
        REX::INFO("co-op: step: {} face bone sliders", look.boneSliders.size());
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
    // Skin tone and makeup (tint layers) still come from the template; next step.
    }

RE::TESNPC* makeStandInBase(RE::TESNPC* tmpl, const Appearance* look, const std::vector<std::string>& partList) {
    if (!tmpl) return nullptr;
    // Every step is logged before it runs: the log is flushed per line, so after a
    // crash its last line names the step.
    REX::INFO("co-op: step: create base NPC");
    auto factories = RE::IFormFactory::GetFormFactories();
    auto* factory = factories[std::to_underlying(RE::ENUM_FORM_ID::kNPC_)];
    auto* form = factory ? factory->DoCreate() : nullptr;
    auto* npc = form ? form->As<RE::TESNPC>() : nullptr;
    if (!npc) {
        REX::WARN("co-op: the game would not create a stand-in base NPC");
        return nullptr;
    }
    REX::INFO("co-op: step: copy template {:08X}", tmpl->GetFormID());
    npc->Copy(tmpl);
    REX::INFO("co-op: copied {:08X}: race {:08X}, skin {:08X}, height {:.2f}, {} head parts", tmpl->GetFormID(),
              idOf(npc->formRace), idOf(npc->formSkin), npc->height, static_cast<int>(npc->numHeadParts));
    if (!npc->formRace) {
        REX::WARN("co-op: copying the template base failed (no race); using the template itself");
        return nullptr;
    }
    if (!(npc->height > 0.5f && npc->height < 2.0f)) npc->height = 1.0f;
    if (!npc->formSkin && npc->formRace && npc->formRace->formSkin) {
        REX::INFO("co-op: step: no skin on the copy; using the race's {:08X}", npc->formRace->formSkin->GetFormID());
        npc->formSkin = npc->formRace->formSkin;
    }

    REX::INFO("co-op: step: strip AI, voice, outfit, templates");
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
    REX::INFO("co-op: step: assign FormID {:08X}", id);
    npc->SetFormID(id, false);
    if (RE::TESForm::GetFormByID(id) != npc)
        REX::WARN("co-op: stand-in base {:08X} is not registered; Papyrus calls on it may fail", id);
    REX::INFO("co-op: made stand-in base {:08X} from {:08X}{}", id, tmpl->GetFormID(), look ? " with the player's look" : "");
    return npc;
}

}  // namespace wp::plugin::looks
