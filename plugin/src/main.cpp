// WastelandParty F4SE plugin entry point.
#include "coop_service.h"
#include "main_thread.h"
#include "settings.h"

namespace {

void onF4SEMessage(F4SE::MessagingInterface::Message* msg) {
    switch (msg->type) {
        case F4SE::MessagingInterface::kGameDataReady:
            REX::INFO("WastelandParty: game data ready");
            break;
        case F4SE::MessagingInterface::kPostLoadGame:
        case F4SE::MessagingInterface::kNewGame: {
            // Phase 0: session mode comes from the INI. Phase 1: the Co-op menu.
            const auto settings = wp::plugin::loadSettings("Data/F4SE/Plugins/WastelandParty.ini");
            wp::plugin::CoopService::get().start(settings);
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
