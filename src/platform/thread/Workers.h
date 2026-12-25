#pragma once

#include <hky/exec/Pool.h>

/// @file
/// @brief The one pool everything in the background runs on while the game is played: models read and baked, a cell's links, an NPC's route.
/// @note  A feature starts no thread of its own, and no std::async: added up, such threads take the game's cores just when a cell loads and it needs
///        them. The warm-up before the main menu has its own workers (CompileSequencer) and its own setting.
/// @note  To answer a job on the game thread, end it with OnGameThread (Thread.h).

namespace CB::platform::thread {

    using hky::exec::Rank;

    /// @brief The pool, made at the first call, at below normal priority, so it never gets ahead of the game's own threads.
    /// @note  `[Performance] iWorkers`: how many workers. 0 or absent: a quarter of the machine's threads, at least 2. Never more than iMaxThreads allows.
    /// @note  It lives until the process ends: a job may use what is never destroyed, or what it owns. Anything else it must not touch late.
    /// @note  A job never waits for another job (Pool::Post). For something done in parallel hand `Workers().AsLoop()` to what takes a loop, from anywhere.
    hky::exec::Pool& Workers();

}  // namespace CB::platform::thread
