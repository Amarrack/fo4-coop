#include "load_watch.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <string_view>
#include <thread>

#include "crash_log.h"
#include "main_thread.h"

namespace wp::plugin::load_watch {
namespace {

using clock = std::chrono::steady_clock;

std::atomic<int>  g_stuckSeconds{45};
std::atomic<bool> g_loading{false};
std::atomic<long long> g_startedMs{0};          // steady clock, ms
std::atomic<unsigned long long> g_startFrame{0};
std::atomic<int>  g_count{0};
std::atomic<int>  g_done{0};

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch()).count();
}

std::string where() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return "no character yet";
    const auto p = player->GetPosition();
    const auto cell = player->parentCell ? player->parentCell->GetFormID() : 0u;
    return std::format("our character at ({:.0f}, {:.0f}, {:.0f}), cell {:08X}", p.x, p.y, p.z, cell);
}

class Watcher final : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& e,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        const std::string_view name = e.menuName.c_str() ? e.menuName.c_str() : "";
        if (name != "LoadingMenu") return RE::BSEventNotifyControl::kContinue;
        if (e.opening && !g_loading.exchange(true)) {
            g_startedMs = nowMs();
            g_startFrame = main_thread::frameNumber();
            const int n = ++g_count;
            LOG_I(Core, "loading: loading screen {} up; {}", n, where());
        } else if (!e.opening && g_loading.exchange(false)) {
            const double s = static_cast<double>(nowMs() - g_startedMs.load()) / 1000.0;
            LOG_I(Core, "loading: loading screen {} done after {:.1f} s; {}", g_count.load(), s, where());
            ++g_done;
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

Watcher g_watcher;

void watch(std::stop_token stop) {
    int dumpedFor = 0;
    long long nextNote = 0;
    while (!stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const int limit = g_stuckSeconds.load();
        if (!g_loading || limit <= 0) {
            nextNote = 0;
            continue;
        }
        const auto up = (nowMs() - g_startedMs.load()) / 1000;
        if (up < limit) continue;
        if (up >= nextNote) {
            nextNote = up + 30;
            const auto frames = main_thread::frameNumber() - g_startFrame.load();
            LOG_W(Core, "loading: loading screen {} has been up for {} s (our character updated {} times since); "
                        "it looks stuck",
                  g_count.load(), up, frames);
        }
        if (dumpedFor != g_count.load()) {
            dumpedFor = g_count.load();
            crash_log::writeHangDump("loading screen stuck");
        }
    }
}

}  // namespace

void configure(const Settings& s) { g_stuckSeconds = s.loadStuckSeconds; }

bool loading() { return g_loading; }

int loadsDone() { return g_done; }

void install() {
    static bool done = false;
    if (done) return;
    done = true;
    if (auto* ui = RE::UI::GetSingleton()) ui->RegisterSink<RE::MenuOpenCloseEvent>(&g_watcher);
    static std::jthread thread(watch);
    LOG_I(Core, "loading: watching loading screens (stuck after {} s)", g_stuckSeconds.load());
}

}  // namespace wp::plugin::load_watch
