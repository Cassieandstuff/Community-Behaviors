#include "PCH.h"

#include "Timeline.h"

#include <core/ui/UiInput.h>
#include <hky/locomotion/ActionTimeline.h>

#include <cstdint>
#include <format>
#include <mutex>
#include <vector>

/// @file
/// @brief The timeline behind Timeline.h: the moment registry, the built-in moments' edge watch and the `fCBSince<Name>`
///        writes, run after each input dispatch.

namespace CB::feature::input {

    namespace {

        namespace loco = hky::locomotion;

        struct Moment {
            std::string       name;
            std::string       variable;
            /// @note Made on first write: the game's string pool is not up during static initialization.
            RE::BSFixedString handle;
        };

        /// @note Function-local: actions register their moments from their own static initializers.
        std::vector<Moment>& Registry()
        {
            static std::vector<Moment> r;
            return r;
        }

        std::mutex           g_lock;
        loco::ActionTimeline g_timeline;
        /// @brief Game seconds: the frame time summed while the game runs, so slow time and menus stretch it as they
        ///        stretch the clips.
        double               g_clock = 0.0;
        /// @brief The frames g_clock has counted: the history's frame stamp, for "within N frames".
        std::uint64_t        g_frame = 0;
        /// @brief The chain gap HistoryStatus shows: a combo step at most this long after the one before.
        constexpr float      kStatusChainGap = 1.0f;

        const MomentId kLand       = RegisterMoment("Land");
        const MomentId kJump       = RegisterMoment("Jump");
        const MomentId kAttackStart = RegisterMoment("AttackStart");
        const MomentId kAttackEnd  = RegisterMoment("AttackEnd");
        const MomentId kBlock      = RegisterMoment("Block");
        const MomentId kStagger    = RegisterMoment("Stagger");
        const MomentId kHit        = RegisterMoment("Hit");
        const MomentId kHitConfirm = RegisterMoment("HitConfirm");

        /// @brief Only a real fall lands (CharMotionMatching's kLandMinAir): a kerb or a stair touches down unmarked.
        constexpr float kLandMinAir = 0.3f;

        struct Edges {
            bool  air        = false;
            float airFor     = 0.0f;
            bool  jumping    = false;
            bool  attacking  = false;
            bool  blocking   = false;
            bool  staggering = false;
        };
        Edges g_edges;

        struct HitSink final : RE::BSTEventSink<RE::TESHitEvent> {
            RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* event, RE::BSTEventSource<RE::TESHitEvent>*) override
            {
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (!event || !player) return RE::BSEventNotifyControl::kContinue;
                if (event->target.get() == player) MarkMoment(kHit);
                else if (event->cause.get() == player) MarkMoment(kHitConfirm);
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        void WatchHits()
        {
            static HitSink sink;
            static bool    added = false;
            if (added) return;
            if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
                holder->AddEventSink<RE::TESHitEvent>(&sink);
                added = true;
            }
        }

        bool GraphBool(RE::PlayerCharacter* player, const RE::BSFixedString& name)
        {
            bool v = false;
            return player->GetGraphVariableBool(name, v) && v;
        }

        /// @brief Marks the built-in moments on their rising edges.
        void WatchEdges(RE::PlayerCharacter* player, float dt)
        {
            static const RE::BSFixedString isBlocking("IsBlocking");
            static const RE::BSFixedString isStaggering("IsStaggering");

            const auto* cc      = player->GetCharController();
            const auto  state   = cc ? cc->context.currentState : RE::hkpCharacterStateType::kOnGround;
            /// @note CB's own launch commits InAir and marks the controller's kJumping flag, never the Jumping state.
            const bool  jumping = cc && (state == RE::hkpCharacterStateType::kJumping || cc->flags.any(RE::CHARACTER_FLAGS::kJumping));
            const bool  air     = jumping || state == RE::hkpCharacterStateType::kInAir;
            if (jumping && !g_edges.jumping) MarkMoment(kJump);
            if (air) g_edges.airFor += dt;
            else {
                if (g_edges.air && g_edges.airFor >= kLandMinAir) MarkMoment(kLand);
                g_edges.airFor = 0.0f;
            }
            g_edges.jumping = jumping;
            g_edges.air     = air;

            const bool attacking = player->AsActorState()->GetAttackState() != RE::ATTACK_STATE_ENUM::kNone;
            if (attacking && !g_edges.attacking) MarkMoment(kAttackStart);
            if (!attacking && g_edges.attacking) MarkMoment(kAttackEnd);
            g_edges.attacking = attacking;

            const bool blocking = GraphBool(player, isBlocking);
            if (blocking && !g_edges.blocking) MarkMoment(kBlock);
            g_edges.blocking = blocking;

            const bool staggering = GraphBool(player, isStaggering);
            if (staggering && !g_edges.staggering) MarkMoment(kStagger);
            g_edges.staggering = staggering;
        }

        void WriteSince(RE::PlayerCharacter* player)
        {
            for (MomentId id = 0; id < static_cast<MomentId>(Registry().size()); ++id) {
                Moment& m = Registry()[id];
                if (m.handle.empty()) m.handle = RE::BSFixedString(m.variable.c_str());
                player->SetGraphVariableFloat(m.handle, SinceMoment(id));
            }
        }

        void Poll()
        {
            WatchHits();
            auto* ui     = RE::UI::GetSingleton();
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || (ui && ui->GameIsPaused())) return;
            const float dt = RE::GetSecondsSinceLastFrame();
            {
                std::scoped_lock lock(g_lock);
                g_clock += dt;
                ++g_frame;
            }
            if (!player->Is3DLoaded()) return;
            WatchEdges(player, dt);
            WriteSince(player);
        }

        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Poll, "Advanced Input timeline", "adv_input");

    }  // namespace

    MomentId RegisterMoment(const std::string& name)
    {
        auto& r = Registry();
        for (MomentId id = 0; id < static_cast<MomentId>(r.size()); ++id)
            if (r[id].name == name) return id;
        if (static_cast<int>(r.size()) >= loco::ActionTimeline::kMoments) {
            LOG_ERROR("timeline: no room for the moment '{}' ({} registered)", name, r.size());
            return kNoMoment;
        }
        r.push_back({ name, "fCBSince" + name, {} });
        return static_cast<MomentId>(r.size() - 1);
    }

    void MarkMoment(MomentId id, int detail)
    {
        RecordAction(id, loco::HistoryPhase::Event, detail);
    }

    void RecordAction(MomentId id, loco::HistoryPhase phase, int detail, float heading)
    {
        if (id < 0 || id >= loco::ActionTimeline::kMoments) return;
        std::scoped_lock   lock(g_lock);
        loco::HistoryEntry e;
        e.kind    = id;
        e.phase   = phase;
        e.time    = g_clock;
        e.frame   = g_frame;
        e.detail  = detail;
        e.heading = heading;
        g_timeline.History().Record(e);
    }

    void ReleaseMoment(MomentId id)
    {
        std::scoped_lock lock(g_lock);
        g_timeline.History().Release(id, g_clock);
    }

    float SinceMoment(MomentId id)
    {
        std::scoped_lock lock(g_lock);
        return g_timeline.Since(id, g_clock, kNeverSince);
    }

    std::string TimelineStatus()
    {
        std::scoped_lock lock(g_lock);
        std::string      out;
        loco::ActionTimeline::Entry e;
        for (int i = 0; i < 6 && g_timeline.Recent(i, e); ++i) {
            if (e.moment < 0 || e.moment >= static_cast<int>(Registry().size())) continue;
            if (!out.empty()) out += ", ";
            out += std::format("{} {:.1f} s", Registry()[e.moment].name, g_clock - e.time);
        }
        return out.empty() ? "nothing yet" : out;
    }

    std::string HistoryStatus()
    {
        static constexpr const char* kPhases[] = { "asked", "taken", "refused", "expired", "" };
        std::scoped_lock   lock(g_lock);
        const auto&        history = g_timeline.History();
        std::string        out;
        loco::HistoryEntry e;
        for (int i = 0; i < 8 && history.Newest(i, e); ++i) {
            if (e.kind < 0 || e.kind >= static_cast<int>(Registry().size())) continue;
            if (!out.empty()) out += ", ";
            const char* phase = kPhases[static_cast<int>(e.phase)];
            out += std::format("{}{}{} {:.1f} s", Registry()[e.kind].name, *phase ? " " : "", phase, g_clock - e.time);
            if (e.phase == loco::HistoryPhase::Asked && e.releasedAt >= 0.0) out += std::format(" (held {:.2f} s)", e.releasedAt - e.time);
        }
        if (out.empty()) return "nothing yet";
        return out + std::format("; chain {}", history.ChainOf(g_clock, kStatusChainGap).length);
    }

}  // namespace CB::feature::input
