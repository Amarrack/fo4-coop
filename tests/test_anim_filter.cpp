#include <doctest/doctest.h>

#include "wp/anim_filter.h"

using wp::animEventNeedsGameSetup;

TEST_CASE("anim filter: furniture events are never replayed as bare names") {
    CHECK(animEventNeedsGameSetup("sitStartFromStand"));  // the Dec 21 crash
    CHECK(animEventNeedsGameSetup("SitStop"));
    CHECK(animEventNeedsGameSetup("g_idleSitInstant"));
    CHECK(animEventNeedsGameSetup("sleepStart"));
    CHECK(animEventNeedsGameSetup("FurnitureExit"));
    CHECK(animEventNeedsGameSetup("exitFurnitureToStand"));
}

TEST_CASE("anim filter: paired animations are never replayed as bare names") {
    CHECK(animEventNeedsGameSetup("pa_DogmeatHumanKneelGreet"));
    CHECK(animEventNeedsGameSetup("PA_Something"));
}

TEST_CASE("anim filter: everyday events go through") {
    for (const char* name :
         {"MoveStart", "MoveStop", "turnStop", "TurnLeft", "runStart", "walkRunBlendStart", "attackStartAuto",
          "attackRelease", "ReadyStateStart", "combatStateStart", "rifleSightedStart", "WeapEquip", "Unequip",
          "reloadStart", "ToTrotFastForward", "returnToDefault", "SprintStart", "sneakStart", "sneakStop",
          "enterCoverSneak", "standStart", "hitFlinchStart", "g_defaultState", "dyn_combatIdle", "Ragdoll",
          "sneakVault64", "ArchEye_Blink", "transitionStart", "positionReset", ""})
        CHECK_FALSE(animEventNeedsGameSetup(name));
}
