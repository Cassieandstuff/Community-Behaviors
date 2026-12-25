#include "PCH.h"

#include "Prompt.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <features/Advanced Input/Timeline.h>

/// @note The dragon climb is the controller topic's and not in every tree this compiles in; without it the tool has no dragon to ask about.
#if __has_include(<features/Advanced Controller/CharDragon.h>)
#    include <features/Advanced Controller/CharDragon.h>
#    define CB_PROMPT_HAS_DRAGONS 1
#endif

#include <array>
#include <cstddef>

/// @file
/// @brief The debug list's tools.prompt: the prompt on the head of the dragon she is on, over and over, before the scene that will ask for
///        it exists. It asks as a scene would.

namespace CB::feature::prompt {

    namespace {

        constexpr const char* kWho = "tools.prompt";
        /// @brief The takedown's three times, by how many words of the shout she knows.
        constexpr std::array kTimes{ 4.0f, 2.5f, 1.5f };
        /// @brief Game seconds between climbing on and the first prompt, and between a result and the next.
        constexpr double kRest = 2.0;
        /// @brief Off the dragon this long before she counts as off it, in game seconds and frames: the climb shows her on it by real
        ///        time, so after a pause it says no for a frame or two.
        constexpr double        kOffAfter  = 0.25;
        constexpr std::uint64_t kOffFrames = 5;

        /// @return the dragon she is on, empty off one
        RE::ActorHandle Dragon()
        {
#ifdef CB_PROMPT_HAS_DRAGONS
            controller::dragon::Frame frame;
            if (controller::dragon::On() && controller::dragon::Framing(frame) && frame.holds && frame.on) {
                auto* ref = RE::TESObjectREFR::FindReferenceFor3D(frame.on.get());
                if (auto* actor = ref ? ref->As<RE::Actor>() : nullptr) return actor->GetHandle();
            }
#endif
            return {};
        }

        void Poll()
        {
            static RE::ActorHandle dragon;
            static double          next  = 0.0, seen = 0.0;
            static std::uint64_t   seenFrame = 0;
            static std::size_t     round = 0;
            if (!core::debug::On("tools.prompt")) return;

            /// @note Nothing is asked in a pause, and nothing lapses in one: the prompt stands still until the game goes on.
            auto* ui = RE::UI::GetSingleton();
            if (ui && ui->GameIsPaused()) return;

            const double    now = input::GameClock();
            RE::ActorHandle on  = Dragon();
            if (on) {
                seen      = now;
                seenFrame = input::GameFrame();
            } else if (now - seen < kOffAfter || input::GameFrame() - seenFrame < kOffFrames) {
                on = dragon;
            }
            if (on != dragon) {
                dragon = on;
                next   = now + kRest;
                End(kWho);
            }
            if (!dragon || now < next) return;

            const float seconds = kTimes[round % kTimes.size()];
            const State state   = Ask(kWho, { .action = "Shout", .on = dragon, .bone = "NPC Head", .seconds = seconds });
            if (state == State::None || state == State::Waiting) return;
            LOG_INFO("prompt tool: {} ({} s)", state == State::Pressed ? "pressed" : state == State::Missed ? "missed" : "the dragon is gone", seconds);
            End(kWho);
            next = now + kRest;
            ++round;
        }

        [[maybe_unused]] const bool s_poll = core::ui::AfterInputDispatch(&Poll, "prompt tool");

    }  // namespace

}  // namespace CB::feature::prompt
