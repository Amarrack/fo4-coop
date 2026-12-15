#include "main_thread.h"
#include "diag.h"

#include <mutex>
#include <vector>

namespace wp::plugin::main_thread {
namespace {

std::mutex gMutex;
std::vector<std::function<void()>> gQueue;
std::vector<std::function<void()>> gEveryFrame;  // added at startup only
float gFrameDelta = 0;
unsigned long long gFrame = 0;

struct PlayerUpdateHook {
    static void thunk(RE::PlayerCharacter* self, float delta) {
        original(self, delta);
        gFrameDelta = delta;
        ++gFrame;
        std::vector<std::function<void()>> work;
        {
            std::scoped_lock lock(gMutex);
            work.swap(gQueue);
        }
        for (auto& w : work) w();
        for (auto& f : gEveryFrame) f();
    }
    static inline REL::Relocation<decltype(thunk)> original;
};

constexpr std::size_t kUpdateVfunc = 0xCF;  // Actor::Update(float)

}  // namespace

void install() {
    REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE::PlayerCharacter[0] };
    PlayerUpdateHook::original = vtbl.write_vfunc(kUpdateVfunc, PlayerUpdateHook::thunk);
    LOG_I(Core, "main-thread hook installed");
}

void everyFrame(std::function<void()> work) { gEveryFrame.push_back(std::move(work)); }

float frameDelta() { return gFrameDelta; }
unsigned long long frameNumber() { return gFrame; }

void post(std::function<void()> work) {
    std::scoped_lock lock(gMutex);
    // Drop work if the game is paused for a long time rather than growing forever.
    if (gQueue.size() > 4096) gQueue.erase(gQueue.begin(), gQueue.begin() + 2048);
    gQueue.push_back(std::move(work));
}

}  // namespace wp::plugin::main_thread
