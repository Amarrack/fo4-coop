// WastelandParty F4SE plugin entry point.
#include "coop_service.h"
#include "main_thread.h"
#include "overlay.h"
#include "settings.h"

namespace {

constexpr const char* kIniPath = "Data/F4SE/Plugins/WastelandParty.ini";

void onF4SEMessage(F4SE::MessagingInterface::Message* msg) {
    switch (msg->type) {
        case F4SE::MessagingInterface::kGameDataReady: {
            REX::INFO("WastelandParty: game data ready");
            const auto settings = wp::plugin::loadSettings(kIniPath);
            wp::plugin::CoopService::get().configure(settings);
            if (settings.overlay) wp::plugin::overlay::install(settings.menuKey);
            break;
        }
        case F4SE::MessagingInterface::kPostLoadGame:
        case F4SE::MessagingInterface::kNewGame: {
            // The Co-op window (F6) starts sessions. mode = host/join in the INI still
            // auto-starts one on load, for the test bot.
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
    F4SE::Init(a_f4se);
    REX::INFO("WastelandParty 0.1.0 loaded");
    wp::plugin::main_thread::install();

    if (!F4SE::GetMessagingInterface()->RegisterListener(onF4SEMessage)) {
        REX::ERROR("WastelandParty: could not register for F4SE messages");
        return false;
    }
    return true;
}
