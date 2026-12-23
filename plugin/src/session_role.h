#pragma once
// Which player hosts the session we are in. It is player 0 unless the first host left and a
// guest took the session over: that guest keeps the id it had. Set by the session's worker
// every tick; read from any thread.
#include <atomic>

#include "wp/types.h"

namespace wp::plugin {

inline std::atomic<PlayerId> g_sessionHost{kHostPlayer};
inline PlayerId sessionHost() { return g_sessionHost.load(std::memory_order_relaxed); }

}  // namespace wp::plugin
