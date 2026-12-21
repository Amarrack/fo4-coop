#include "main_thread.h"
#include "diag.h"

#include <mutex>
#include <vector>

namespace wp::plugin::main_thread {
namespace {

struct Job {
    std::function<void()> work;
    bool                  keep = false;  // never dropped (postKeep)
};
std::mutex gMutex;
std::vector<Job> gQueue;
std::size_t gDroppable = 0;   // jobs in gQueue that may be dropped
unsigned long long gDropped = 0, gDropLogs = 0;
constexpr std::size_t kMaxDroppable = 4096, kMaxKept = 200000;
std::vector<std::function<void()>> gEveryFrame;  // added at startup only
float gFrameDelta = 0;
unsigned long long gFrame = 0;

struct PlayerUpdateHook {
    static void thunk(RE::PlayerCharacter* self, float delta) {
        original(self, delta);
        gFrameDelta = delta;
        ++gFrame;
        std::vector<Job> work;
        {
            std::scoped_lock lock(gMutex);
            work.swap(gQueue);
            gDroppable = 0;
        }
        for (auto& w : work) w.work();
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
    std::size_t dropped = 0;
    {
        std::scoped_lock lock(gMutex);
        // Paused a long time: the oldest snapshots go rather than the queue growing forever.
        // Kept work stays, in its place.
        if (gDroppable > kMaxDroppable) {
            std::size_t toDrop = kMaxDroppable / 2;
            std::erase_if(gQueue, [&](const Job& j) {
                if (j.keep || !toDrop) return false;
                --toDrop;
                ++dropped;
                return true;
            });
            gDroppable -= dropped;
            gDropped += dropped;
        }
        gQueue.push_back({std::move(work), false});
        ++gDroppable;
    }
    if (dropped && gDropLogs < 50) {
        ++gDropLogs;
        LOG_I(Core, "main thread: the game has not run for a while (paused or loading): {} waiting snapshots dropped "
                    "({} so far); quest, item and world events are kept",
              dropped, gDropped);
    }
}

void postKeep(std::function<void()> work) {
    std::scoped_lock lock(gMutex);
    if (gQueue.size() - gDroppable >= kMaxKept) {
        // Hundreds of thousands of events without one frame: something is wrong; keep going.
        if (gDropLogs < 50) {
            ++gDropLogs;
            LOG_W(Core, "main thread: {} events waiting for the game to run again; this one is dropped", kMaxKept);
        }
        return;
    }
    gQueue.push_back({std::move(work), true});
}

}  // namespace wp::plugin::main_thread
