#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

/// @file
/// @brief The Advanced Controller's load report (the debug list's logs.controller-load): what the controller predicts per frame, the frame
///        time beside it, the size of its per-controller tables, and every physics query tag's use (platform/physics
///        QueryStats: calls, time, lock wait, budget), logged every 30 s and plotted to Tracy every frame.
/// @note  The report also closes each frame for the query tags: their budgets are checked only while it runs.
/// @note  Why: a session's frame rate fell until it was unplayable, and the log had no frame time nor any count that
///        could tell work that grows (a table never pruned, casts multiplying) from work that scales with the crowd
///        (every managed NPC predicts). A line every 30 s tells them apart over a whole session.

namespace CB::feature::controller {

    enum class LoadCounter : std::uint8_t {
        PredictPlayer,      ///< trajectory predictions for the player (or the ridden horse)
        PredictNpc,         ///< trajectory predictions for managed NPCs
        PredictNpcSkipped,  ///< NPC steps the distance rate skipped (CharPredictor: fNpcPredictNear, fNpcPredictEvery)
        PredictMicros,      ///< microseconds spent predicting, every character
        ClipGenerates,      ///< hkbClipGenerator::generate calls, every character (a pose-search node's active children included)
        ClipGenerateMicros, ///< microseconds inside them
        PoseSearchActivates,    ///< pose-search node activations (each activates every child it keeps active)
        PoseSearchDeactivates,  ///< and deactivations
        PoseNonFinite,      ///< pose-search outputs whose input pose held a non-finite or flung bone
        CameraUpdates,      ///< CB's third-person camera updates (features/Camera)
        CameraMicros,       ///< microseconds in them, everything below included
        CameraVanillaMicros,  ///< of which vanilla's wrapped ThirdPersonState::Update
        CameraRulesMicros,    ///< of which the camera rules' step (their conditions evaluated)
        CameraLockMicros,     ///< of which the target lock's step (the combatants ranked)
        CameraNodeMicros,     ///< of which the camera root's NiNode update
        PredictStill,         ///< predictions that cast nothing ahead: she neither moves nor asks to, on ground that holds
        PredictFlat,          ///< NPC predictions that cast nothing ahead for distance (CharPredictor: fNpcPredictFlat)
        PredictThreadSeconds, ///< each thread counts once for every wall-clock second it predicted in
        kCount
    };

    /// @brief Adds `n` to `counter`. @note Any thread; one relaxed atomic add.
    void CountLoad(LoadCounter counter, std::uint64_t n = 1);

    /// @brief Times a scope into LoadCounter::PredictMicros.
    class LoadTimer {
    public:
        LoadTimer() : m_start(std::chrono::steady_clock::now()) {}
        ~LoadTimer()
        {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - m_start).count();
            CountLoad(LoadCounter::PredictMicros, static_cast<std::uint64_t>(us > 0 ? us : 0));
        }
        LoadTimer(const LoadTimer&)            = delete;
        LoadTimer& operator=(const LoadTimer&) = delete;

    private:
        std::chrono::steady_clock::time_point m_start;
    };

    /// @brief Remembers what the last non-finite input pose was (node, child, bone) for the next report.
    /// @note Any thread.
    void NotePoseNonFinite(std::string what);

    /// @brief Times a scope into any counter, in microseconds.
    class LoadScope {
    public:
        explicit LoadScope(LoadCounter counter) : m_counter(counter), m_start(std::chrono::steady_clock::now()) {}
        ~LoadScope()
        {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - m_start).count();
            CountLoad(m_counter, static_cast<std::uint64_t>(us > 0 ? us : 0));
        }
        LoadScope(const LoadScope&)            = delete;
        LoadScope& operator=(const LoadScope&) = delete;

    private:
        LoadCounter                           m_counter;
        std::chrono::steady_clock::time_point m_start;
    };

    /// @return the predictor's per-controller states (CharPredictor.cpp), entries never pruned.
    std::size_t PredictorStateCount();

}  // namespace CB::feature::controller
