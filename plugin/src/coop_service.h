#pragma once
// Runs the network session on its own thread and talks to the game thread only
// through F4SE tasks, so no game object is touched off the main thread.
#include <memory>

#include "settings.h"

namespace wp::plugin {

class CoopService {
public:
    static CoopService& get();
    void start(const Settings& s);   // no-op if already running or mode=off
    void stop();
    ~CoopService();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wp::plugin
