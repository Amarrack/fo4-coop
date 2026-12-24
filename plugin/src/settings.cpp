#include "settings.h"

#include <algorithm>
#include <fstream>

namespace wp::plugin {
namespace {

std::string trim(std::string s) {
    auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
    return s;
}

std::vector<std::string> splitList(const std::string& v) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= v.size()) {
        const auto comma = v.find(',', start);
        auto item = trim(v.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (!item.empty()) out.push_back(std::move(item));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

bool toBool(const std::string& v) { return v == "1" || v == "true" || v == "on" || v == "yes"; }

// The party vote on story choices (votes.cpp). True when `key` was one of its keys.
bool voteKey(Settings& s, const std::string& key, const std::string& val) {
    if (key == "party_vote") s.partyVote = toBool(val);
    else if (key == "vote_seconds") s.voteSeconds = std::stoi(val);
    else if (key == "vote_retry_seconds") s.voteRetrySeconds = std::stoi(val);
    else if (key == "vote_key_yes") s.voteKeyYes = static_cast<int>(std::stoul(val, nullptr, 16));
    else if (key == "vote_key_no") s.voteKeyNo = static_cast<int>(std::stoul(val, nullptr, 16));
    else if (key == "vote_choices") s.voteChoices = splitList(val);
    else if (key == "vote_grants") s.voteGrants = splitList(val);
    else return false;
    return true;
}

// The host's companions and the NPC gait fix (npcs.cpp). True when `key` was one of them.
bool companionKey(Settings& s, const std::string& key, const std::string& val) {
    if (key == "guest_companion_talk") s.companionTalk = toBool(val);
    else if (key == "companion_factions") s.companionFactions = splitList(val);
    else if (key == "companion_refs") {
        s.companionRefs.clear();
        for (const auto& id : splitList(val))
            if (!id.empty()) s.companionRefs.push_back(static_cast<std::uint32_t>(std::stoul(id, nullptr, 16)));
    } else if (key == "npc_gait_fix") s.npcGaitFix = toBool(val);
    else if (key == "npc_dead_resend") s.npcDeadResend = std::stoi(val);
    else if (key == "npc_native_kill") s.npcNativeKill = toBool(val);
    else if (key == "npc_raise") s.npcRaise = toBool(val);
    else if (key == "npc_suppress_after") s.npcSuppressAfter = std::stoi(val);
    else return false;
    return true;
}

// Hex record ids, comma separated.
std::vector<std::uint32_t> idList(const std::string& val) {
    std::vector<std::uint32_t> out;
    for (const auto& id : splitList(val))
        if (!id.empty()) out.push_back(static_cast<std::uint32_t>(std::stoul(id, nullptr, 16)));
    return out;
}

// Calmed creatures, shared companions, who can't die, signals for help (allies.cpp). True
// when `key` was one of them.
bool allyKey(Settings& s, const std::string& key, const std::string& val) {
    if (key == "sync_allies") s.syncAllies = toBool(val);
    else if (key == "ally_effect_kinds") {
        s.allyEffectKinds.clear();
        for (const auto& k : splitList(val))
            if (!k.empty()) s.allyEffectKinds.push_back(std::stoi(k));
    }
    else if (key == "ally_effect_spells") s.allyEffectSpells = idList(val);
    else if (key == "companion_share") s.companionShare = toBool(val);
    else if (key == "companion_follow_key") s.companionFollowKey = static_cast<int>(std::stoul(val, nullptr, 16));
    else if (key == "companion_trade_key") s.companionTradeKey = static_cast<int>(std::stoul(val, nullptr, 16));
    else if (key == "companion_reach") s.companionReach = std::stof(val);
    else if (key == "sync_essential") s.syncEssential = toBool(val);
    else if (key == "sync_calls") s.syncCalls = toBool(val);
    else if (key == "call_guns") s.callGuns = idList(val);
    else if (key == "call_throws_host") s.callThrowsHost = idList(val);
    else if (key == "call_throws_own") s.callThrowsOwn = idList(val);
    else return false;
    return true;
}

// Settlements, companions' affinity and the quests only the host's game rolls
// (settlements.cpp, encounters.cpp). True when `key` was one of them.
bool settlementKey(Settings& s, const std::string& key, const std::string& val) {
    if (key == "host_quests") s.hostQuests = toBool(val);
    else if (key == "host_quest_names") s.hostQuestNames = splitList(val);
    else if (key == "sync_settlements") s.syncSettlements = toBool(val);
    else if (key == "settlement_ratings") s.settlementRatings = toBool(val);
    else if (key == "settlement_ownership") s.settlementOwnership = toBool(val);
    else if (key == "settlement_jobs") s.settlementJobs = toBool(val);
    else if (key == "settlement_wires") s.settlementWires = toBool(val);
    else if (key == "settlement_switches") s.settlementSwitches = toBool(val);
    else if (key == "settlement_turrets") s.settlementTurrets = toBool(val);
    else if (key == "workshop_host_counts") s.workshopHostCounts = toBool(val);
    else if (key == "companion_affinity") s.companionAffinity = toBool(val);
    else if (key == "settlement_values") s.settlementValues = splitList(val);
    else if (key == "companion_values") s.companionValues = splitList(val);
    else return false;
    return true;
}

// Enemy levels, loot, area refills, far-off areas and daily routines (zones.cpp, fates.cpp,
// containers.cpp, npcs.cpp). True when `key` was one of them.
bool worldRuleKey(Settings& s, const std::string& key, const std::string& val) {
    if (key == "sync_zones") s.syncZones = toBool(val);
    else if (key == "zone_levels") s.zoneLevels = toBool(val);
    else if (key == "zone_timers") s.zoneTimers = toBool(val);
    else if (key == "zone_unvisited") s.zoneUnvisited = toBool(val);
    else if (key == "sync_cleared") s.syncCleared = toBool(val);
    else if (key == "level_swap") s.levelSwap = std::stoi(val);
    else if (key == "npc_loot") s.npcLoot = toBool(val);
    else if (key == "sync_fates") s.syncFates = toBool(val);
    else if (key == "area_stewards") s.areaStewards = toBool(val);
    else if (key == "area_steward_range") s.areaStewardRangeMeters = std::stof(val);
    else if (key == "npc_routine_range") s.npcRoutineRangeMeters = std::stof(val);
    else if (key == "npc_routine_max") s.npcRoutineMax = std::stoi(val);
    else if (key == "npc_routine_ms") s.npcRoutineMs = std::stoi(val);
    else return false;
    return true;
}

}  // namespace

namespace {
std::string g_userIni;
void readInto(Settings& s, const std::string& path);
}  // namespace

void setUserIniPath(const std::string& path) { g_userIni = path; }
const std::string& userIniPath() { return g_userIni; }

Settings loadSettings(const std::string& path) {
    Settings s;
    readInto(s, path);
    if (!g_userIni.empty()) readInto(s, g_userIni);  // what the player chose in game wins
    // More animation detail: the extra values ride at the end of the same list.
    for (const auto& name : s.animFloatsExtra)
        if (!name.empty() && std::find(s.animFloats.begin(), s.animFloats.end(), name) == s.animFloats.end())
            s.animFloats.push_back(name);
    return s;
}

namespace {
void readInto(Settings& s, const std::string& path) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto key = trim(line.substr(0, eq));
        const auto val = trim(line.substr(eq + 1));
        // A separate chain: MSVC refuses one else-if chain longer than about 128 links.
        if (key.starts_with("menus_run")) {
            if (key == "menus_run") s.menusRun = toBool(val);
            else if (key == "menus_run_list") s.menusRunList = splitList(val);
            else if (key == "menus_run_backdrop") s.menusRunBlur = toBool(val);
            else if (key == "menus_run_show_world") (void)val;  // retired (Dec 20 Esc menu crash)
            else if (key == "menus_run_lock_controls") s.menusRunLockControls = toBool(val);
            else if (key == "menus_run_pipboy") s.menusRunPipboy = toBool(val);
            else if (key == "menus_run_pipboy_delay_ms") s.menusRunPipboyDelayMs = std::stoi(val);
            else if (key == "menus_run_ui_after_world") s.menusRunUIAfterWorld = std::stoi(val);
            else if (key == "menus_run_in_background") s.menusRunInBackground = toBool(val);
            continue;
        }
        if (key.starts_with("drift_check")) {
            if (key == "drift_check") s.driftCheck = toBool(val);
            else if (key == "drift_check_seconds") s.driftCheckSeconds = std::stof(val);
            else if (key == "drift_check_max") s.driftCheckMax = std::stoi(val);
            else if (key == "drift_check_range") s.driftCheckRange = std::stof(val);
            else if (key == "drift_check_kinds") s.driftCheckKinds = splitList(val);
            continue;
        }
        if (key.starts_with("vats_")) {
            if (key == "vats_realtime") s.vatsRealtime = toBool(val);
            else if (key == "vats_settings") s.vatsSettings = splitList(val);
            else if (key == "vats_time_guard") s.vatsTimeGuard = toBool(val);
            else if (key == "vats_probe") s.vatsProbe = toBool(val);
            else if (key == "vats_no_cinematic") s.vatsNoCinematic = toBool(val);
            continue;
        }
        if (key == "intro_skip_radio") {
            s.introSkipRadio = toBool(val);
            continue;
        }
        if (key == "intro_skip_hud") {
            s.introSkipHud = toBool(val);
            continue;
        }
        if (key == "intro_skip_movie") {
            s.introSkipMovie = toBool(val);
            continue;
        }
        if (key == "intro_skip_mirror_talk") {
            s.introSkipMirrorTalk = toBool(val);
            continue;
        }
        if (key == "intro_skip_starter_kit") {
            s.introSkipStarterKit = toBool(val);
            continue;
        }
        // Kept out of the chain below: MSVC refuses an else-if chain nested deeper than this.
        if (companionKey(s, key, val)) continue;
        if (allyKey(s, key, val)) continue;
        if (settlementKey(s, key, val)) continue;
        if (voteKey(s, key, val)) continue;
        if (worldRuleKey(s, key, val)) continue;
        if (key == "mode") s.mode = val;
        else if (key == "address") s.address = val;
        else if (key == "port") s.port = static_cast<std::uint16_t>(std::stoi(val));
        else if (key == "name") s.name = val.substr(0, 32);
        else if (key == "anim_sync") s.animSync = toBool(val);
        else if (key == "anim_floats") s.animFloats = splitList(val);
        else if (key == "anim_floats_extra") s.animFloatsExtra = splitList(val);
        else if (key == "anim_bools") s.animBools = splitList(val);
        else if (key == "anim_events") s.animEvents = toBool(val);
        else if (key == "anim_event_skip") s.animEventSkip = splitList(val);
        else if (key == "puppet_ai") s.puppetAi = toBool(val);
        else if (key == "slide_ai_off") s.slideAiOff = toBool(val);
        else if (key == "anim_move_start") s.animMoveStart = val;
        else if (key == "anim_move_stop") s.animMoveStop = val;
        else if (key == "move_mode") s.moveMode = val;
        else if (key == "weapon_draw") s.weaponDraw = val;
        else if (key == "action_replay") s.actionReplay = toBool(val);
        else if (key == "anim_spy") s.animSpy = toBool(val);
        else if (key == "gait_vars") s.gaitVars = splitList(val);
        else if (key == "gait_moving_var") s.gaitMovingVar = val;
        else if (key == "gait_walk_events") s.gaitWalkEvents = splitList(val);
        else if (key == "gait_run_events") s.gaitRunEvents = splitList(val);
        else if (key == "gait_jog_events") s.gaitJogEvents = splitList(val);
        else if (key == "standin_guard") s.standinGuard = toBool(val);
        else if (key == "fix_slow_run") s.fixSlowRun = toBool(val);
        else if (key == "fix_stuck_sneak") s.fixStuckSneak = toBool(val);
        else if (key == "pitch_when") s.pitchWhen = val;
        else if (key == "fix_blur") s.fixBlur = toBool(val);
        else if (key == "gait_values") {
            s.gaitValues.clear();
            for (const auto& n : splitList(val)) {
                try {
                    s.gaitValues.push_back(std::stoi(n));
                } catch (...) {
                }
            }
        }
        else if (key == "spawn_method") s.spawnMethod = val;
        else if (key == "puppet_custom_base") s.puppetCustomBase = toBool(val);
        else if (key == "sync_looks") s.syncLooks = toBool(val);
        else if (key == "look_parts") s.lookParts = splitList(val);
        else if (key == "standin_template") s.standinTemplate = val;
        else if (key == "standin_plugin") s.standinPlugin = toBool(val);
        else if (key == "standin_traits") s.standinTraits = toBool(val);
        else if (key == "standin_runtime_head") s.standinRuntimeHead = toBool(val);
        else if (key == "standin_head_check") s.standinHeadCheck = toBool(val);
        else if (key == "own_head_fix") s.ownHeadFix = std::stoi(val);
        else if (key == "gear_hidden") s.gearHidden = toBool(val);
        else if (key == "gear_method") s.gearMethod = val;
        else if (key == "papyrus_create_slot") s.papyrusCreateSlot = std::stoul(val, nullptr, 16);
        else if (key == "sync_gear") s.syncGear = toBool(val);
        else if (key == "sync_mods") s.syncMods = toBool(val);
        else if (key == "standin_cleanup") s.standinCleanup = toBool(val);
        else if (key == "physics_step") s.physicsStep = val;
        else if (key == "require_high_fps_fix") s.requireHighFpsFix = toBool(val);
        else if (key == "sync_npcs") s.syncNpcs = toBool(val);
        else if (key == "npc_range") s.npcRangeMeters = std::stof(val);
        else if (key == "npc_max") s.npcMax = std::stoi(val);
        else if (key == "npc_every") s.npcEvery = std::stoi(val);
        else if (key == "snapshot_repeat") s.snapshotRepeat = std::stoi(val);
        else if (key == "event_repeat") s.eventRepeat = std::stoi(val);
        else if (key == "event_timing") s.eventTiming = toBool(val);
        else if (key == "playback_delay_ms") s.playbackDelayMs = std::stof(val);
        else if (key == "playback_delay_max_ms") s.playbackDelayMaxMs = std::stof(val);
        else if (key == "npc_place") s.npcPlace = toBool(val);
        else if (key == "npc_hold") s.npcHold = val;
        else if (key == "npc_events") s.npcEvents = toBool(val);
        else if (key == "npc_furniture") s.npcFurniture = toBool(val);
        else if (key == "npc_health") s.npcHealth = toBool(val);
        else if (key == "npc_deaths") s.npcDeaths = toBool(val);
        else if (key == "xp_share") s.xpShare = toBool(val);
        else if (key == "npc_damage") s.npcDamage = toBool(val);
        else if (key == "npc_spawned") s.npcSpawned = toBool(val);
        else if (key == "npc_gear") s.npcGear = toBool(val);
        else if (key == "robot_parts") s.robotParts = toBool(val);
        else if (key == "npc_suppress_local") s.npcSuppressLocal = toBool(val);
        else if (key == "npc_restrain") s.npcRestrain = toBool(val);
        else if (key == "npc_fling_guard") s.npcFlingGuard = toBool(val);
        else if (key == "npc_cleanup") s.npcCleanup = toBool(val);
        else if (key == "npc_bodies") s.npcBodies = toBool(val);
        else if (key == "sync_objects") s.syncObjects = toBool(val);
        else if (key == "object_range") s.objectRangeMeters = std::stof(val);
        else if (key == "object_every") s.objectEvery = std::stoi(val);
        else if (key == "object_max") s.objectMax = std::stoi(val);
        else if (key == "object_place") s.objectPlace = toBool(val);
        else if (key == "object_hold") s.objectHold = toBool(val);
        else if (key == "object_copies") s.objectCopies = toBool(val);
        else if (key == "object_host_world") s.objectHostWorld = toBool(val);
        else if (key == "object_pickups") s.objectPickups = toBool(val);
        else if (key == "body_carry") s.bodyCarry = toBool(val);
        else if (key == "body_move") s.bodyMove = val;
        else if (key == "shot_probe") s.shotProbe = toBool(val);
        else if (key == "standin_shots_harmless") s.standinShotsHarmless = toBool(val);
        else if (key == "standin_silent") s.standinSilent = toBool(val);
        else if (key == "revive_instant") s.reviveInstant = toBool(val);
        else if (key == "sync_containers") s.syncContainers = toBool(val);
        else if (key == "container_truth") s.containerTruth = toBool(val);
        else if (key == "share_collectibles") s.shareCollectibles = toBool(val);
        else if (key == "collectible_fallback") s.collectibleFallback = toBool(val);
        else if (key == "sync_doors") s.syncDoors = toBool(val);
        else if (key == "sync_locks") s.syncLocks = toBool(val);
        // A chain of its own, for the same reason as the next one.
        if (key == "sync_shots") s.syncShots = toBool(val);
        else if (key == "standin_shot_aim") s.standinShotAim = toBool(val);
        else if (key == "standin_shot_fill") s.standinShotFill = toBool(val);
        else if (key == "shot_impact_fill") s.shotImpactFill = toBool(val);
        else if (key == "sync_hazards") s.syncHazards = toBool(val);
        else if (key == "anim_event_retry") s.animEventRetry = splitList(val);
        else if (key == "jump_watch") s.jumpWatch = toBool(val);
        // A new chain (a key matches one link only): MSVC refuses an else-if chain nested deeper than about 128.
        if (key == "sync_vendors") s.syncVendors = toBool(val);
        else if (key == "sync_crimes") s.syncCrimes = toBool(val);
        else if (key == "sync_talks") s.syncTalks = toBool(val);
        else if (key == "talk_lock") s.talkLock = toBool(val);
        else if (key == "talk_hold") s.talkHold = toBool(val);
        else if (key == "talk_notice") s.talkNotice = toBool(val);
        else if (key == "talk_world_values") s.talkWorldValues = toBool(val);
        else if (key == "talk_value_skip") s.talkValueSkip = splitList(val);
        else if (key == "sync_scenes") s.syncScenes = toBool(val);
        else if (key == "scene_stop_after") s.sceneStopAfter = std::clamp(std::stoi(val), 0, 600);
        else if (key == "scene_skip") s.sceneSkip = splitList(val);
        else if (key == "sync_crafting") s.syncCrafting = toBool(val);
        else if (key == "craft_notice") s.craftNotice = toBool(val);
        else if (key == "sync_uses") s.syncUses = toBool(val);
        else if (key == "sync_mines") s.syncMines = toBool(val);
        else if (key == "sync_fixtures") s.syncFixtures = toBool(val);
        else if (key == "sync_actor_switches") s.syncActorSwitches = toBool(val);
        else if (key == "sync_light") s.syncLight = toBool(val);
        else if (key == "light_form") s.lightForm = static_cast<std::uint32_t>(std::stoul(val, nullptr, 16));
        else if (key == "sync_chems") s.syncChems = toBool(val);
        else if (key == "chem_slow_time") s.chemSlowTime = toBool(val);
        else if (key == "sync_slow_time") s.syncSlowTime = toBool(val);
        else if (key == "sync_gore") s.syncGore = toBool(val);
        else if (key == "sync_legendary") s.syncLegendary = toBool(val);
        else if (key == "legendary_swap") s.legendarySwap = toBool(val);
        else if (key == "legendary_hold") s.legendaryHold = toBool(val);
        else if (key == "coop_saves") s.coopSaves = toBool(val);
        else if (key == "coop_save_minutes") s.coopSaveMinutes = std::clamp(std::stoi(val), 0, 240);
        else if (key == "coop_save_with_host") s.coopSaveWithHost = toBool(val);
        else if (key == "coop_save_on_leave") s.coopSaveOnLeave = toBool(val);
        else if (key == "save_backup") s.saveBackup = toBool(val);
        else if (key == "save_backup_keep") s.saveBackupKeep = std::clamp(std::stoi(val), 1, 20);
        else if (key == "trigger_sync") s.triggerSync = toBool(val);
        else if (key == "encounter_sync") s.encounterSync = toBool(val);
        else if (key == "encounter_scripts") s.encounterScripts = splitList(val);
        else if (key == "npc_fetch") s.npcFetch = toBool(val);
        else if (key == "encounter_mirror") s.encounterMirror = toBool(val);
        else if (key == "encounter_skip_code") s.encounterSkipCode = std::stoi(val);
        else if (key == "sync_throws") s.syncThrows = toBool(val);
        else if (key == "standin_grenade_defuse") s.standinGrenadeDefuse = toBool(val);
        else if (key == "sync_destruction") s.syncDestruction = toBool(val);
        else if (key == "sync_workshop") s.syncWorkshop = toBool(val);
        else if (key == "workshop_host_world") s.workshopHostWorld = toBool(val);
        else if (key == "workshop_materials") s.workshopMaterials = toBool(val);
        else if (key == "radio_sync") s.radioSync = toBool(val);
        else if (key == "radio_restart") s.radioRestart = toBool(val);
        else if (key == "sync_furniture") s.syncFurniture = toBool(val);
        else if (key == "furniture_lock") s.furnitureLock = toBool(val);
        else if (key == "sync_power_armor") s.syncPowerArmor = toBool(val);
        else if (key == "power_armor_animated") s.powerArmorAnimated = toBool(val);
        // A chain of its own (see below why): player status and combat effects.
        if (key == "sync_status") s.syncStatus = toBool(val);
        else if (key == "status_plate") s.statusPlate = toBool(val);
        else if (key == "status_limbs") s.statusLimbs = toBool(val);
        else if (key == "status_perks") s.statusPerks = toBool(val);
        else if (key == "sync_stagger") s.syncStagger = toBool(val);
        else if (key == "sync_knockdown") s.syncKnockdown = toBool(val);
        else if (key == "knockdown_seconds") s.knockdownSeconds = std::stof(val);
        else if (key == "sync_perk_fx") s.syncPerkFx = toBool(val);
        else if (key == "sync_weapon_fx") s.syncWeaponFx = toBool(val);
        else if (key == "weapon_fx_host") s.weaponFxHost = toBool(val);
        else if (key == "standin_blast_defuse") s.standinBlastDefuse = toBool(val);
        // A second chain: MSVC refuses one else-if chain longer than about 128 links (no key
        // of the chain above starts with "log_", which the last link below catches).
        if (key == "aggro_rules") s.aggroRules = toBool(val);
        else if (key == "sync_suit_wear") s.syncSuitWear = toBool(val);
        else if (key == "suit_pieces") s.suitPieces = toBool(val);
        else if (key == "suit_core_plate") s.suitCorePlate = toBool(val);
        else if (key == "suit_core_warn") s.suitCoreWarn = toBool(val);
        else if (key == "sync_jetpack") s.syncJetpack = toBool(val);
        else if (key == "jetpack_sound") s.jetpackSound = toBool(val);
        else if (key == "jetpack_sound_form") s.jetpackSoundForm = static_cast<std::uint32_t>(std::stoul(val, nullptr, 16));
        else if (key == "share_papers") s.sharePapers = toBool(val);
        else if (key == "paper_news") s.paperNews = toBool(val);
        else if (key == "holotape_listen_together") s.holotapeListenTogether = toBool(val);
        else if (key == "paper_skip") {
            s.paperSkip.clear();
            for (const auto& id : splitList(val))
                if (!id.empty()) s.paperSkip.push_back(static_cast<std::uint32_t>(std::stoul(id, nullptr, 16)));
        }
        else if (key == "force_difficulty") s.forceDifficulty = toBool(val);
        else if (key == "quest_sync") s.questSync = toBool(val);
        else if (key == "quest_objectives") s.questObjectives = toBool(val);
        else if (key == "quest_rewards") s.questRewards = toBool(val);
        else if (key == "quest_catch_up") s.questCatchUp = toBool(val);
        else if (key == "quest_skip") s.questSkip = splitList(val);
        else if (key == "restore_difficulty") s.restoreDifficulty = toBool(val);
        else if (key == "aggro_order") s.aggroOrder = toBool(val);
        else if (key == "aggro_sight") s.aggroSight = toBool(val);
        else if (key == "aggro_stick") s.aggroStick = std::stof(val);
        else if (key == "aggro_spread") s.aggroSpread = std::stof(val);
        else if (key == "aggro_range") s.aggroRange = std::stof(val);
        else if (key == "aggro_lost_sight") s.aggroLostSight = std::stof(val);
        // Enemy scaling, a chain of its own for the same MSVC limit as below.
        if (key == "enemy_scaling") s.enemyScaling = std::stoi(val);
        else if (key == "enemy_scaling_health") s.enemyScalingHealth = std::stoi(val);
        else if (key == "enemy_scaling_damage") s.enemyScalingDamage = std::stoi(val);
        else if (key == "enemy_scaling_legendary") s.enemyScalingLegendary = std::stoi(val);
        else if (key == "enemy_scaling_range") s.enemyScalingRange = std::stoi(val);
        // A new chain (a key matches one link only): MSVC refuses an else-if chain nested deeper than about 128.
        if (key == "aggro_taunt_hit") s.aggroTauntHit = std::stof(val);
        else if (key == "aggro_taunt_time") s.aggroTauntTime = std::stof(val);
        else if (key == "aggro_stealth") s.aggroStealth = std::stof(val);
        else if (key == "aggro_helpers") s.aggroHelpers = std::stof(val);
        else if (key == "standin_vulnerable") s.standinVulnerable = toBool(val);
        else if (key == "standin_teammate") s.standinTeammate = toBool(val);
        else if (key == "friendly_fire") s.friendlyFire = toBool(val);
        else if (key == "party_hits_guard") s.partyHitsGuard = toBool(val);
        else if (key == "party_shots_pass") s.partyShotsPass = toBool(val);
        else if (key == "player_essential") s.playerEssential = toBool(val);
        else if (key == "downed") s.downed = toBool(val);
        else if (key == "revive_key") s.reviveKey = static_cast<int>(std::stoul(val, nullptr, 16));
        else if (key == "revive_health") s.reviveHealth = std::stof(val);
        else if (key == "revive_range") s.reviveRange = std::stof(val);
        else if (key == "wipe_caps") s.wipeCaps = std::stof(val);
        else if (key == "dlc_rule") s.dlcRule = std::clamp(std::stoi(val), 0, 2);
        else if (key == "dlc_respawn") s.dlcRespawn = toBool(val);
        else if (key == "give_up_seconds") s.giveUpSeconds = std::stof(val);
        else if (key == "sync_weather") s.syncWeather = toBool(val);
        else if (key == "sync_time") s.syncTime = toBool(val);
        else if (key == "party_sleep") s.partySleep = std::stoi(val);
        else if (key == "rejoin_seconds") s.rejoinSeconds = std::stoi(val);
        else if (key == "host_handover") s.hostHandover = toBool(val);
        else if (key == "handover_wait_seconds") s.handoverWaitSeconds = std::stoi(val);
        else if (key == "sync_map_markers") s.syncMapMarkers = toBool(val);
        else if (key == "player_damage") s.playerDamage = toBool(val);
        else if (key == "sync_weapons") s.syncWeapons = toBool(val);
        else if (key == "gear_limit") s.gearLimit = std::stoi(val);
        else if (key == "gear_head") s.gearHead = toBool(val);
        else if (key == "gear_skip") {
            s.gearSkip.clear();
            for (const auto& id : splitList(val))
                if (!id.empty()) s.gearSkip.push_back(static_cast<std::uint32_t>(std::stoul(id, nullptr, 16)));
        }
        else if (key == "overlay") s.overlay = toBool(val);
        else if (key == "menu_key") s.menuKey = static_cast<int>(std::stoul(val, nullptr, 16));
        else if (key == "party_frames") s.partyFrames = toBool(val);
        else if (key == "trade") s.trade = toBool(val);
        else if (key == "trade_key") s.tradeKey = static_cast<int>(std::stoul(val, nullptr, 16));
        else if (key == "trade_range") s.tradeRange = std::stof(val);
        else if (key == "pings") s.pings = toBool(val);
        else if (key == "ping_key") s.pingKey = static_cast<int>(std::stoul(val, nullptr, 16));
        else if (key == "ping_seconds") s.pingSeconds = std::stof(val);
        else if (key == "ping_range") s.pingRange = std::stof(val);
        else if (key == "ping_ray") s.pingRay = toBool(val);
        else if (key == "main_menu_join") s.mainMenuJoin = toBool(val);
        else if (key == "nameplates") s.nameplates = toBool(val);
        else if (key == "nameplate_fade_start") s.nameplateFadeStart = std::stof(val);
        else if (key == "nameplate_fade_end") s.nameplateFadeEnd = std::stof(val);
        else if (key == "skip_intro") s.skipIntro = toBool(val);
        else if (key == "intro_skip_special") s.introSkipSpecial = toBool(val);
        else if (key == "intro_skip_commands") s.introSkipCommands = val;
        else if (key == "log_level") s.logLevel = val;
        else if (key == "log_keep") s.logKeep = std::stoi(val);
        else if (key == "crash_dump") s.crashDump = val;
        else if (key == "load_stuck_seconds") s.loadStuckSeconds = std::stoi(val);
        else if (key == "standin_state_every") s.standinStateEvery = std::stoi(val);
        else if (key == "drift_warn_m") s.driftWarnMeters = std::stof(val);
        else if (key.starts_with("log_")) s.logCategories.emplace_back(key.substr(4), val);
        else if (key == "puppet_base") s.puppetBase = static_cast<std::uint32_t>(std::stoul(val, nullptr, 16));
    }
}
}  // namespace

bool saveSetting(const std::string& path, const std::string& key, const std::string& value) {
    std::vector<std::string> lines;
    {
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    bool found = false;
    for (auto& line : lines) {
        const auto t = trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        const auto eq = t.find('=');
        if (eq == std::string::npos || trim(t.substr(0, eq)) != key) continue;
        line = key + " = " + value;
        found = true;
        break;
    }
    if (!found) lines.push_back(key + " = " + value);
    std::ofstream out(path, std::ios::trunc);
    for (const auto& line : lines) out << line << "\r\n";
    return static_cast<bool>(out);
}

}  // namespace wp::plugin
