// WastelandParty F4SE plugin entry point.
#include <format>
#include <string>

#include "coop_service.h"
#include "crash_log.h"
#include "main_thread.h"
#include "overlay.h"
#include "settings.h"
#include "steam_net.h"
#include "steam_probe.h"

namespace {

constexpr const char* kIniPath = "Data/F4SE/Plugins/WastelandParty.ini";

void onF4SEMessage(F4SE::MessagingInterface::Message* msg) {
    switch (msg->type) {
        case F4SE::MessagingInterface::kGameDataReady: {
            REX::INFO("WastelandParty: game data ready");
            wp::plugin::crash_log::install();
            auto settings = wp::plugin::loadSettings(kIniPath);
            // Use the Steam name unless the INI sets one.
            const auto& steamInfo = wp::plugin::steam::probe();
            if (settings.name == wp::plugin::Settings{}.name && !steamInfo.personaName.empty())
                settings.name = steamInfo.personaName.substr(0, 32);
            wp::plugin::CoopService::get().configure(settings);
            // Steam lobbies, invites and relay. An accepted invite joins that host.
            if (wp::plugin::steam::netInit()) {
                wp::plugin::steam::checkCommandLine();
                wp::plugin::steam::setJoinHandler([](const std::string& address, const std::string& hostName) {
                    auto& coop = wp::plugin::CoopService::get();
                    REX::INFO("co-op: joining {} ({}) from a Steam invite", hostName, address);
                    coop.addChatLine(std::format("* joining {} through Steam", hostName.empty() ? "your friend" : hostName));
                    coop.join(address, coop.settings().name);
                });
                wp::plugin::main_thread::everyFrame([] { wp::plugin::steam::pump(); });
            }
            if (settings.overlay) wp::plugin::overlay::install(settings.menuKey);
            break;
        }
        case F4SE::MessagingInterface::kPostLoadGame:
        case F4SE::MessagingInterface::kNewGame: {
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
    F4SE::Init(a_f4se, { .logRotate = 5 });
    REX::INFO("WastelandParty 0.1.0 loaded");
    wp::plugin::main_thread::install();

    if (!F4SE::GetMessagingInterface()->RegisterListener(onF4SEMessage)) {
        REX::ERROR("WastelandParty: could not register for F4SE messages");
        return false;
    }
    return true;
}
