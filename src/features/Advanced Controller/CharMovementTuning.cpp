#include "PCH.h"

#include "CharMovementTuning.h"

#include <core/debug/Settings.h>

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>

namespace CB::feature::controller::tuning {

    namespace {

        using Profile = hky::locomotion::Profile;
        using Clock   = std::chrono::steady_clock;

        constexpr float kDeg = 57.2957795f;
        /// @brief Seconds a published profile holds: past it the character's graph no longer runs the modifier.
        constexpr double kStale = 0.5;

        constexpr std::array kFields{
            Field{ "accel", "Acceleration", "units/s^2", &Profile::accel, 1.0f, 3000.0f },
            Field{ "sprintAccelSlow", "Sprint acceleration (slow end)", "units/s^2", &Profile::sprintAccelSlow, 1.0f, 3000.0f },
            Field{ "friction", "Ground friction", "1/s", &Profile::friction, 1.0f, 20.0f },
            Field{ "sprintFrictionLow", "Sprint friction (slow end)", "1/s", &Profile::sprintFrictionLow, 1.0f, 20.0f },
            Field{ "brakingNoInput", "Braking without input", "units/s^2", &Profile::brakingNoInput, 1.0f, 5000.0f },
            Field{ "brakingWithInput", "Braking with input (over the cap)", "units/s^2", &Profile::brakingWithInput, 1.0f, 5000.0f },
            Field{ "brakingFrictionFactor", "Braking friction factor", "x friction", &Profile::brakingFrictionFactor, 1.0f, 5.0f },
            Field{ "facingHalflife", "Facing halflife (strafe)", "s", &Profile::facingHalflife, 1.0f, 1.0f },
            Field{ "turnAccel", "Turn acceleration (0 = spring)", "deg/s^2", &Profile::turnAccel, kDeg, 5000.0f },
            Field{ "turnRate", "Turn rate (moving)", "deg/s", &Profile::turnRate, kDeg, 720.0f },
            Field{ "turnGrip", "Turn grip (rate x speed)", "units/s^2", &Profile::turnGrip, 1.0f, 5000.0f },
            Field{ "turnMaxLead", "Velocity lead over facing (0 = off)", "deg", &Profile::turnMaxLead, kDeg, 90.0f },
            Field{ "turnInPlaceRate", "Turn in place rate", "deg/s", &Profile::turnInPlaceRate, kDeg, 1080.0f },
            Field{ "turnInPlaceAccel", "Turn in place acceleration", "deg/s^2", &Profile::turnInPlaceAccel, kDeg, 10000.0f },
            Field{ "airTurnRate", "Air turn rate", "deg/s", &Profile::airTurnRate, kDeg, 720.0f },
            Field{ "reverseAngle", "Reversal angle (0 = off)", "deg", &Profile::reverseAngle, kDeg, 180.0f },
            Field{ "reverseRelease", "Reversal release angle", "deg", &Profile::reverseRelease, kDeg, 180.0f },
            Field{ "reverseBraking", "Reversal braking", "units/s^2", &Profile::reverseBraking, 1.0f, 3000.0f },
            Field{ "reverseTurnSpeed", "Reversal turns below speed", "units/s", &Profile::reverseTurnSpeed, 1.0f, 400.0f },
            Field{ "reverseTurnRate", "Reversal turn rate", "deg/s", &Profile::reverseTurnRate, kDeg, 1080.0f },
            Field{ "reverseTurnAccel", "Reversal turn acceleration", "deg/s^2", &Profile::reverseTurnAccel, kDeg, 10000.0f },
            Field{ "lateralGrip", "Lateral grip (0 = off)", "units/s^2", &Profile::lateralGrip, 1.0f, 5000.0f },
            Field{ "brakingGrip", "Braking grip (0 = off)", "units/s^2", &Profile::brakingGrip, 1.0f, 5000.0f },
            Field{ "minTurnRadius", "Minimum turn radius", "units", &Profile::minTurnRadius, 1.0f, 1000.0f },
            Field{ "facingSpeedFloor", "Facing turns fully from (moving)", "units/s", &Profile::facingSpeedFloor, 1.0f, 600.0f },
            Field{ "facingTurnRadius", "Facing turn radius (0 = off)", "units", &Profile::facingTurnRadius, 1.0f, 500.0f },
            Field{ "carveGrip", "Carve grip (0 = off)", "units/s^2", &Profile::carveGrip, 1.0f, 5000.0f },
            Field{ "carveMinRadius", "Carve minimum radius", "units", &Profile::carveMinRadius, 1.0f, 500.0f },
        };

        /// @brief The settings.ini [Movement] keys the modifier's members replaced, in kFields order.
        constexpr std::array<std::string_view, kFields.size()> kRetired{
            "fAccel",          "fSprintAccelSlow", "fFriction",       "fSprintFrictionLow", "fBrakingNoInput",  "fBrakingWithInput",
            "fBrakingFrictionFactor", "fFacingHalflife", "fTurnAccel", "fTurnRate",        "fTurnGrip",          "fTurnMaxLead",
            "fTurnInPlaceRate", "fTurnInPlaceAccel", "fAirTurnRate",   "fReverseAngle",      "fReverseRelease",   "fReverseBraking",
            "fReverseTurnSpeed", "fReverseTurnRate", "fReverseTurnAccel", "fLateralGrip",    "fBrakingGrip",       "fMinTurnRadius",
            "", "", "", "",
        };

        struct Entry {
            Published         values;
            Clock::time_point at{};
            const void*       node = nullptr;
        };

        struct Store {
            std::mutex                            lock;
            std::unordered_map<RE::FormID, Entry> byActor;
            std::array<bool, kFields.size()>      overridden{};
            Profile                               override_ = hky::locomotion::kPlayer;
        };

        Store& S()
        {
            static Store s;
            return s;
        }

        /// @brief The [Character] keys stage 2 moved onto the modifier, with the member each became.
        constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kRetiredCharacter{ {
            { "fSlopeSpeedDown", "slopeSpeedDown" },
            { "fSlopeSpeedUp", "slopeSpeedUp" },
            { "fSlidePullStart", "slidePullStart" },
            { "fSlidePullFull", "slidePullFull" },
        } };

        /// @brief Warns once of every retired key still in settings.ini.
        void WarnRetired()
        {
            static std::once_flag once;
            std::call_once(once, [] {
                for (std::size_t i = 0; i < kFields.size(); ++i)
                    if (!kRetired[i].empty() && !core::debug::Value("Movement", kRetired[i]).empty())
                        LOG_WARN("movement tuning: settings.ini [Movement] {} is retired and ignored - set CBMotionModifier's '{}' in the graph",
                                 kRetired[i], kFields[i].key);
                for (const auto& [key, member] : kRetiredCharacter)
                    if (!core::debug::Value("Character", key).empty())
                        LOG_WARN("movement tuning: settings.ini [Character] {} is retired and ignored - set CBMotionModifier's '{}' in the graph",
                                 key, member);
            });
        }

        /// @pre `s.lock` held.
        Published BaseOf(Store& s, RE::FormID actor)
        {
            if (const auto it = s.byActor.find(actor);
                it != s.byActor.end() && std::chrono::duration<double>(Clock::now() - it->second.at).count() <= kStale)
                return it->second.values;
            return Published{};
        }

    }  // namespace

    std::span<const Field> Fields() { return kFields; }

    void Publish(RE::FormID actor, const Published& values, const void* node)
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        Entry&           e   = s.byActor[actor];
        const auto       now = Clock::now();
        /// @note A second modifier publishing within the same moment: the graph carries two (last one updated wins).
        if (e.node && e.node != node && std::chrono::duration<double>(now - e.at).count() < 0.05) {
            static std::atomic_bool warned{ false };
            if (!warned.exchange(true))
                LOG_WARN("movement tuning: two CBMotionModifiers run for one character ({:08X}) - the last one updated wins", actor);
        }
        e = Entry{ values, now, node };
    }

    Extras ExtrasOf(RE::FormID actor)
    {
        WarnRetired();
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        return BaseOf(s, actor).extras;
    }

    hky::locomotion::IntentRules IntentOf(RE::FormID actor)
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        return BaseOf(s, actor).intent;
    }

    std::shared_ptr<const std::string> RulesOf(RE::FormID actor)
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        return BaseOf(s, actor).rules;
    }

    Extras PlayerExtras()
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        return player ? ExtrasOf(player->GetFormID()) : Extras{};
    }

    Profile Current(RE::FormID actor)
    {
        WarnRetired();
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        Profile          p = BaseOf(s, actor).profile;
        if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->GetFormID() == actor)
            for (std::size_t i = 0; i < kFields.size(); ++i)
                if (s.overridden[i]) p.*kFields[i].member = s.override_.*kFields[i].member;
        /// @note settings.ini [Character] bTurnSolve turns the solve on for every character (only a stick's intent carves).
        static const bool turnSolve = core::debug::FlagOn("char_turn_solve");
        if (turnSolve) p.turnSolve = true;
        return p;
    }

    Profile Current()
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        return player ? Current(player->GetFormID()) : hky::locomotion::kPlayer;
    }

    hky::locomotion::FacingControls Controls(RE::FormID actor)
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        return BaseOf(s, actor).controls;
    }

    void Set(const Profile& profile)
    {
        auto*            player = RE::PlayerCharacter::GetSingleton();
        Store&           s      = S();
        std::scoped_lock guard(s.lock);
        const Profile    base = player ? BaseOf(s, player->GetFormID()).profile : hky::locomotion::kPlayer;
        for (std::size_t i = 0; i < kFields.size(); ++i) {
            const float v = profile.*kFields[i].member;
            if (s.overridden[i] || v != base.*kFields[i].member) s.overridden[i] = true, s.override_.*kFields[i].member = v;
        }
    }

    void Reset()
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        s.overridden.fill(false);
    }

    bool Overriding()
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        for (const bool o : s.overridden)
            if (o) return true;
        return false;
    }

}  // namespace CB::feature::controller::tuning
