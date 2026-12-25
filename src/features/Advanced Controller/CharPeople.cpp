#include "PCH.h"

#include "CharPeople.h"

#include <core/debug/Settings.h>
#include <hky/locomotion/Footing.h>
#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace CB::feature::controller::people {

    namespace {

        namespace game  = platform::game;
        namespace hooks = platform::hooks;
        using Frame     = hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;
        using StepRound = hooks::Override<&game::MovementPlanner_StepRound>;

        /// @brief Seconds a step round lasts after the planner's last one: someone at the edge of its reach has it change its
        ///        mind from frame to frame, and the path would pull the walker back in between.
        constexpr double kHold = 0.3;
        /// @brief How far off its path's way the planner's is before it counts as a step round (radians).
        constexpr float  kAside = 0.17f;
        /// @brief Entries past which the old ones go: a town's worth of people.
        constexpr std::size_t kMany = 256;
        constexpr int         kMaxLogs = 400;

        enum class Doing : std::uint8_t { Aside, Waiting };
        struct Step {
            Doing  doing = Doing::Aside;
            double at    = -1.0e9;   ///< the planner's last one
        };
        std::mutex                           g_lock;
        std::unordered_map<RE::FormID, Step> g_steps;
        std::atomic<int>                     g_logs{ 0 };

        /// @brief Whose frame this thread is computing: the planner doesn't say who it plans for.
        thread_local RE::Actor* t_actor = nullptr;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            RE::Actor* const before = t_actor;
            t_actor                 = controller ? controller->actor : nullptr;
            next(controller, deltaTime, out);
            t_actor = before;
        }

        void OnStepRound(StepRound::Next next, void* planner, game::MovementPlan* plan, const float* asked)
        {
            const float heading = plan->frame.angles[2], speed = plan->frame.speed;
            next(planner, plan, asked);
            RE::Actor* const actor = t_actor;
            if (!actor || !(speed > 0.0f)) return;
            const bool  waits = plan->frame.speed <= 0.0f;
            const float aside = hky::locomotion::HeadingDelta(plan->frame.angles[2], heading);
            if (!waits && std::abs(aside) < kAside) return;

            const Doing  doing = waits ? Doing::Waiting : Doing::Aside;
            const double now   = Now();
            bool         begins;
            {
                std::scoped_lock held(g_lock);
                if (g_steps.size() > kMany) std::erase_if(g_steps, [now](const auto& e) { return now - e.second.at > kHold; });
                Step& s = g_steps[actor->GetFormID()];
                begins  = now - s.at > kHold || s.doing != doing;
                s       = { doing, now };
            }
            static const bool logs = core::debug::On("logs.npc-people");
            if (!logs || !begins || g_logs.fetch_add(1, std::memory_order_relaxed) >= kMaxLogs) return;
            if (waits) LOG_INFO("people: {} ({:08X}) waits: someone is in the way and there is no way round", actor->GetName(), actor->GetFormID());
            else
                LOG_INFO("people: {} ({:08X}) steps round someone, {:.0f} deg to the {} at {:.0f}", actor->GetName(), actor->GetFormID(),
                         std::abs(aside) * 57.29578f, aside > 0.0f ? "right" : "left", plan->frame.speed);
        }

        [[maybe_unused]] const bool s_frame = Frame::Subscribe(&OnFrame, hooks::Priority::First, "CharPeople");
        [[maybe_unused]] const bool s_step  = StepRound::Subscribe(&OnStepRound, hooks::Priority::Normal, "CharPeople");

    }  // namespace

    bool SteppingRound(RE::FormID npc)
    {
        std::scoped_lock held(g_lock);
        const auto       it = g_steps.find(npc);
        return it != g_steps.end() && it->second.doing == Doing::Aside && Now() - it->second.at <= kHold;
    }

}  // namespace CB::feature::controller::people
