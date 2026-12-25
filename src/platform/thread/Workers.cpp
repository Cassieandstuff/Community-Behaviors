#include "PCH.h"

#include <platform/thread/Workers.h>

#include "core/debug/Settings.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <thread>

namespace CB::platform::thread {

    namespace {

        unsigned Count()
        {
            const std::string text  = CB::core::debug::Value("Performance", "iWorkers");
            const long        asked = std::strtol(text.c_str(), nullptr, 10);
            const unsigned    own   = (std::max)(2u, std::thread::hardware_concurrency() / 4);
            return (std::min)(asked > 0 ? static_cast<unsigned>(asked) : own, hky::exec::MaxWorkers());
        }

        hky::exec::Pool* Make()
        {
            const unsigned count = Count();
            LOG_INFO("workers: {} at below normal priority, for everything in the background (settings: [Performance] iWorkers)", count);
            return new hky::exec::Pool(count, [] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); });
        }

    }  // namespace

    hky::exec::Pool& Workers()
    {
        /// @note Never destroyed: at exit the game ends threads in the middle of a job, and joining one of those would hang.
        static hky::exec::Pool* const pool = Make();
        return *pool;
    }

}  // namespace CB::platform::thread
