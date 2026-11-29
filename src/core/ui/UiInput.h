#pragma once

#include <cstdint>
#include <string_view>

struct ImGuiIO;

/// @file
/// @brief The UI host's input: while an overlay wants input, the game's input events go to the host instead of the game.
/// @note  Taken through MASHER (libs-MASHER) at the one place every InputEvent sink (PlayerControls, menus, the camera)
///        is fed from: the dispatch call in BSInputDeviceManager::PollInputDevices. MASHER makes the one swallow
///        decision for every plugin that links it, before any of them records the frame, so nothing of CB's sees a
///        swallowed event either. AE only (the dispatch has no pin on SE or VR), so on those runtimes nothing can take
///        input.
/// @note  Events are queued on the main thread, where PollInputDevices runs, and handed to ImGui by the host just before
///        its frame, on the present call's thread: ImGui's event queue is not thread-safe.

namespace CB::core::ui {

    /// @brief Runs `fn` on the main thread after each input dispatch, once the game's sinks have seen its events
    ///        (swallowed or not): where PlayerControls::moveInputVec for this frame is first complete.
    /// @param who  for the log; @param flag a DebugFlags id: when non-empty and off at install, `fn` is left out.
    /// @pre   Static initialization or SKSEPluginLoad, before InstallInput.
    /// @return false (and logs) once InstallInput has run: `fn` will never run.
    bool AfterInputDispatch(void (*fn)(), const char* who, std::string_view flag = {});

    /// @brief Joins MASHER: the UI host's taker, Advanced Input's buffer when bAdvancedInput is on, and the
    ///        AfterInputDispatch subscribers.
    /// @pre   SKSEPluginLoad, once, after the compatibility preflight (it reads flags).
    void InstallInput();

    /// @return Whether the dispatch is hooked: whether an overlay's wish for input can be granted at all.
    bool CanTakeInput();

    /// @return How many times the game has dispatched its input events (one per game frame); 0 until the first.
    /// @note   A modal that sees this stand still knows the game is not pumping input and nobody can answer it.
    std::uint64_t InputPumps();

    /// @brief Moves the queued events into `io`. Present-call thread only.
    void DrainInput(ImGuiIO& io);

}  // namespace CB::core::ui
