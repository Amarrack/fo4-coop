// WastelandParty F4SE plugin entry point.
#include <cstring>
#include <format>
#include <string>

#include "collectibles.h"
#include "quests.h"
#include "rewards.h"
#include "containers.h"
#include "doors.h"
#include "crimes.h"
#include "drift_check.h"
#include "locks.h"
#include "vendors.h"
#include "crafting.h"
#include "scenes.h"
#include "talks.h"
#include "switches.h"
#include "settlements.h"
#include "fx.h"
#include "papers.h"
#include "suit.h"
#include "status.h"
#include "combat_fx.h"
#include "gore.h"
#include "legendary.h"
#include "allies.h"
#include "zones.h"
#include "fates.h"
#include "map_markers.h"
#include "votes.h"
#include "workshop.h"
#include "xp.h"
#include "triggers.h"
#include "encounters.h"
#include "destruction.h"
#include "throwables.h"
#include "trade.h"
#include "pings.h"
#include "hazards.h"
#include "shot_sync.h"
#include "radio.h"
#include "furniture.h"
#include "load_watch.h"
#include "coop_service.h"
#include "diag.h"
#include "dlc.h"
#include "crash_log.h"
#include "frame_pace.h"
#include "nameplates.h"
#include "intro_skip.h"
#include "screen_fx.h"
#include "party_life.h"
#include "world_sync.h"
#include "wp/messages.h"
#include "main_thread.h"
#include "menu_pause.h"
#include "menu_join.h"
#include "ui_step.h"
#include "vats.h"
#include "npcs.h"
#include "objects.h"
#include "overlay.h"
#include "puppets.h"
#include "settings.h"
#include "party_hits.h"
#include "saves.h"
#include "scaling.h"
#include "shots.h"
#include "steam_net.h"
#include "steam_probe.h"

namespace {

constexpr const char* kIniPath = "Data/F4SE/Plugins/WastelandParty.ini";

const char* messageName(std::uint32_t type) {
    using M = F4SE::MessagingInterface;
    switch (type) {
        case M::kPostLoad: return "PostLoad";
        case M::kPostPostLoad: return "PostPostLoad";
        case M::kPreLoadGame: return "PreLoadGame";
        case M::kPostLoadGame: return "PostLoadGame";
        case M::kPreSaveGame: return "PreSaveGame";
        case M::kPostSaveGame: return "PostSaveGame";
        case M::kDeleteGame: return "DeleteGame";
        case M::kInputLoaded: return "InputLoaded";
        case M::kNewGame: return "NewGame";
        case M::kGameLoaded: return "GameLoaded";
        case M::kGameDataReady: return "GameDataReady";
        default: return "other";
    }
}

void onF4SEMessage(F4SE::MessagingInterface::Message* msg) {
    {
        using M = F4SE::MessagingInterface;
        std::string save;  // the save file's name, for load and save messages
        if ((msg->type == M::kPreLoadGame || msg->type == M::kPreSaveGame || msg->type == M::kPostSaveGame ||
             msg->type == M::kDeleteGame) && msg->data && msg->dataLen)
            save = std::string(static_cast<const char*>(msg->data), strnlen(static_cast<const char*>(msg->data), msg->dataLen));
        LOG_D(Core, "F4SE message {} ({}){}{}", messageName(msg->type), msg->type, save.empty() ? "" : ": ", save);
        // The exit save is the game's last act before it closes (quit from the pause menu).
        if (msg->type == M::kPreSaveGame && save.starts_with("Exitsave"))
            wp::plugin::crash_log::noteClosing("exit save written");
        // Which save the game came from and which it wrote (saves.h).
        if (msg->type == M::kPreLoadGame) wp::plugin::saves::onPreLoad(save);
        else if (msg->type == M::kPostSaveGame) wp::plugin::saves::onSaved(save);
        else if (msg->type == M::kDeleteGame) wp::plugin::saves::onDeleted(save);
        else if (msg->type == M::kPostLoadGame || msg->type == M::kNewGame)
            wp::plugin::saves::onLoaded(msg->type == M::kNewGame);
    }
    switch (msg->type) {
        case F4SE::MessagingInterface::kGameDataReady: {
            LOG_I(Core, "game data ready");
            wp::plugin::diag::writeLoadOrder();
            wp::plugin::dlc::dataLoaded();
            auto settings = wp::plugin::loadSettings(kIniPath);
            wp::plugin::crash_log::setDumpMode(settings.crashDump);
            wp::plugin::intro_skip::configure(settings);
            wp::plugin::intro_skip::install();
            wp::plugin::load_watch::configure(settings);
            wp::plugin::load_watch::install();
            wp::plugin::crash_log::install();
            // Use the Steam name unless the INI sets one.
            const auto& steamInfo = wp::plugin::steam::probe();
            if (settings.name == wp::plugin::Settings{}.name && !steamInfo.personaName.empty())
                settings.name = steamInfo.personaName.substr(0, 32);
            wp::plugin::CoopService::get().configure(settings);
            wp::plugin::menu_join::configure(settings);
            // Steam lobbies, invites and relay. An accepted invite joins that host.
            if (wp::plugin::steam::netInit()) {
                wp::plugin::steam::checkCommandLine();
                wp::plugin::steam::setJoinHandler([](const std::string& address, const std::string& hostName) {
                    auto& coop = wp::plugin::CoopService::get();
                    LOG_I(Core, "joining {} ({}) from a Steam invite", hostName, address);
                    coop.addChatLine(std::format("* joining {} through Steam", hostName.empty() ? "your friend" : hostName));
                    coop.join(address, coop.settings().name);
                });
                wp::plugin::steam::setJoinRefusedHandler([](const std::string& hostName, int theirs) {
                    const int ours = static_cast<int>(wp::kProtocolVersion);
                    const std::string who = hostName.empty() ? "your friend" : hostName;
                    wp::plugin::CoopService::get().joinProblem(
                        theirs > ours ? std::format("Can't join {}: their WastelandParty is newer than yours (version {}, yours "
                                                    "{}). Update the mod with the launcher, then join again.",
                                                    who, theirs, ours)
                                      : std::format("Can't join {}: their WastelandParty is older than yours (version {}, yours "
                                                    "{}). They need to update the mod with the launcher.",
                                                    who, theirs, ours));
                });
                wp::plugin::steam::setJoinFailedHandler([](int response) {
                    // EChatRoomEnterResponse: 2 gone, 4 full; the others are Steam's own refusals.
                    wp::plugin::CoopService::get().joinProblem(
                        response == 4   ? "Can't join: your friend's game is full."
                        : response == 2 ? "Can't join: your friend is not hosting any more."
                                        : std::format("Can't join: Steam did not let you into your friend's game (code {}). "
                                                      "Ask them for an invite.", response));
                });
                wp::plugin::main_thread::everyFrame([] { wp::plugin::steam::pump(); });
                wp::plugin::main_thread::everyFrame([] { wp::plugin::menu_join::onFrame(); });
            }
            if (settings.overlay) {
                wp::plugin::overlay::install(settings.menuKey);
                wp::plugin::nameplates::configure(settings);
                wp::plugin::main_thread::everyFrame([] { wp::plugin::nameplates::onFrame(); });
            }
            wp::plugin::frame_pace::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::frame_pace::onFrame(); });
            wp::plugin::screen_fx::install(settings);
            wp::plugin::menu_pause::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::menu_pause::onFrame(); });
            wp::plugin::vats::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::vats::onFrame(); });
            wp::plugin::main_thread::everyFrame([] { wp::plugin::objects::onFrame(); });
            wp::plugin::shots::install(settings);
            wp::plugin::party_hits::install(settings);
            wp::plugin::containers::configure(settings);
            wp::plugin::containers::install();
            wp::plugin::triggers::configure(settings);
            wp::plugin::triggers::install();
            wp::plugin::encounters::configure(settings);
            wp::plugin::encounters::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::encounters::onFrame(); });
            wp::plugin::main_thread::everyFrame([] { wp::plugin::containers::onFrame(); });
            wp::plugin::collectibles::configure(settings);
            wp::plugin::collectibles::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::collectibles::onFrame(); });
            wp::plugin::quests::configure(settings);
            wp::plugin::quests::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::quests::onFrame(); });
            wp::plugin::rewards::configure(settings);
            wp::plugin::rewards::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::rewards::onFrame(); });
            wp::plugin::doors::configure(settings);
            wp::plugin::doors::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::doors::onFrame(); });
            wp::plugin::saves::configure(settings);
            wp::plugin::saves::init();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::saves::onFrame(); });
            wp::plugin::locks::configure(settings);
            wp::plugin::locks::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::locks::onFrame(); });
            wp::plugin::vendors::configure(settings);
            wp::plugin::vendors::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::vendors::onFrame(); });
            wp::plugin::crimes::configure(settings);
            wp::plugin::crimes::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::crimes::onFrame(); });
            wp::plugin::talks::configure(settings);
            wp::plugin::talks::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::talks::onFrame(); });
            wp::plugin::scenes::configure(settings);
            wp::plugin::scenes::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::scenes::onFrame(); });
            wp::plugin::crafting::configure(settings);
            wp::plugin::crafting::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::crafting::onFrame(); });
            wp::plugin::switches::configure(settings);
            wp::plugin::switches::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::switches::onFrame(); });
            wp::plugin::fx::configure(settings);
            wp::plugin::fx::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::fx::onFrame(); });
            wp::plugin::suit::configure(settings);
            wp::plugin::suit::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::suit::onFrame(); });
            wp::plugin::papers::configure(settings);
            wp::plugin::papers::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::papers::onFrame(); });
            wp::plugin::status::configure(settings);
            wp::plugin::status::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::status::onFrame(); });
            wp::plugin::combat_fx::configure(settings);
            wp::plugin::combat_fx::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::combat_fx::onFrame(); });
            wp::plugin::gore::configure(settings);
            wp::plugin::gore::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::gore::onFrame(); });
            wp::plugin::legendary::configure(settings);
            wp::plugin::legendary::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::legendary::onFrame(); });
            wp::plugin::allies::configure(settings);
            wp::plugin::allies::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::allies::onFrame(); });
            wp::plugin::zones::configure(settings);
            wp::plugin::zones::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::zones::onFrame(); });
            wp::plugin::fates::configure(settings);
            wp::plugin::fates::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::fates::onFrame(); });
            wp::plugin::map_markers::configure(settings);
            wp::plugin::map_markers::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::map_markers::onFrame(); });
            wp::plugin::main_thread::everyFrame([] { wp::plugin::world_sync::onFrame(); });
            wp::plugin::drift_check::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::drift_check::onFrame(); });
            wp::plugin::votes::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::votes::onFrame(); });
            wp::plugin::xp::configure(settings);
            wp::plugin::xp::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::xp::onFrame(); });
            wp::plugin::destruction::configure(settings);
            wp::plugin::destruction::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::destruction::onFrame(); });
            wp::plugin::throwables::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::throwables::onFrame(); });
            wp::plugin::trade::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::trade::onFrame(); });
            wp::plugin::pings::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::pings::onFrame(); });
            wp::plugin::hazards::configure(settings);
            wp::plugin::main_thread::everyFrame([] { wp::plugin::hazards::onFrame(); });
            wp::plugin::shot_sync::configure(settings);
            wp::plugin::workshop::configure(settings);
            wp::plugin::workshop::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::workshop::onFrame(); });
            // Settlements and companions with the host's as the truth: ratings, jobs, wires, switches, affinity.
            wp::plugin::settlements::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::settlements::onFrame(); });
            wp::plugin::radio::configure(settings);
            wp::plugin::radio::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::radio::onFrame(); });
            wp::plugin::furniture::configure(settings);
            wp::plugin::furniture::install();
            wp::plugin::main_thread::everyFrame([] { wp::plugin::furniture::frame(); });
            wp::plugin::main_thread::everyFrame([] {
                std::vector<RE::Actor*> standIns;
                std::vector<wp::plugin::shot_sync::StandIn> shooters;
                for (const auto& s : wp::plugin::Puppets::get().standIns()) {
                    standIns.push_back(s.actor);
                    if (!s.actor) continue;
                    const auto h = s.actor->GetHandle();
                    std::uint32_t raw = 0;
                    static_assert(sizeof(h) == sizeof(raw));
                    std::memcpy(&raw, static_cast<const void*>(&h), sizeof(raw));
                    shooters.push_back({s.avatar, s.actor, raw});
                }
                wp::plugin::shot_sync::setStandIns(shooters);
                wp::plugin::shot_sync::onFrame();
                wp::plugin::shots::setStandIns(standIns);
                wp::plugin::party_hits::setStandIns(standIns);
                wp::plugin::scaling::onFrame();
                wp::plugin::party_hits::onFrame();
                wp::plugin::shots::onFrame();
            });
            break;
        }
        case F4SE::MessagingInterface::kPostLoadGame:
        case F4SE::MessagingInterface::kNewGame: {
            if (msg->type == F4SE::MessagingInterface::kNewGame) wp::plugin::intro_skip::onNewGame();
            else {
                wp::plugin::Puppets::get().resetPlayerAnimSoon();  // a new game gets it at the end of the intro skip
                wp::plugin::Puppets::get().checkOwnHeadSoon();     // our own head on our own screen (own_head_fix)
                wp::plugin::intro_skip::afterLoad();               // radio stations in an older skipped game
            }
            wp::plugin::menu_join::onGameStarted(msg->type == F4SE::MessagingInterface::kNewGame);
            wp::plugin::screen_fx::onGameLoaded(msg->type == F4SE::MessagingInterface::kNewGame);
            wp::plugin::npcs::afterLoad();  // undo what a save kept from an earlier session
            wp::plugin::talks::afterLoad();  // ... and NPCs it kept standing for a talk
            wp::plugin::main_thread::post([] { wp::plugin::furniture::afterLoad(); });  // ... and furniture it kept blocked
            if (msg->type == F4SE::MessagingInterface::kPostLoadGame)
                wp::plugin::main_thread::post([] {
                    wp::plugin::world_sync::afterLoad();
                    wp::plugin::party_life::afterLoad();
                    wp::plugin::quests::afterLoad();
                    wp::plugin::votes::afterLoad();
                });
            // The Co-op window (F6) starts sessions. mode = host/join in the INI still
            // auto-starts one on load, for the test bot.
            wp::plugin::crash_log::install();  // again, in case something replaced it
            auto& coop = wp::plugin::CoopService::get();
            if (!coop.running()) coop.start(wp::plugin::loadSettings(kIniPath));
            break;
        }
        default: break;
    }
}

}  // namespace

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
    // Keep the last five logs (WastelandParty.1.log ...), so a crash's log survives the relaunch.
    F4SE::Init(a_f4se, { .logRotate = 5, .trampoline = true, .trampolineSize = 128 });
    {
        const auto settings = wp::plugin::loadSettings(kIniPath);
        wp::plugin::diag::init(settings, a_f4se->RuntimeVersion(), a_f4se->F4SEVersion());
        wp::plugin::diag::setLiveExtra([] { return wp::plugin::Puppets::get().debugLines(); });
        if (!wp::plugin::diag::logFolder().empty())
            wp::plugin::setUserIniPath((wp::plugin::diag::logFolder() / "user.ini").string());
    }
    LOG_I(Core, "WastelandParty loaded");
    wp::plugin::main_thread::install();
    {
        // Before the game runs: these two hooks change code its threads execute every frame.
        const auto settings = wp::plugin::loadSettings(kIniPath);
        wp::plugin::ui_step::install(settings.menusRun && settings.menusRunUIAfterWorld > 0,
                                     a_f4se->RuntimeVersion().pack());
        // The party vote: the three calls that set a quest stage (votes.h).
        if (settings.partyVote) wp::plugin::votes::install(a_f4se->RuntimeVersion().pack());
    }

    if (!F4SE::GetMessagingInterface()->RegisterListener(onF4SEMessage)) {
        LOG_E(Core, "WastelandParty: could not register for F4SE messages");
        return false;
    }
    return true;
}
