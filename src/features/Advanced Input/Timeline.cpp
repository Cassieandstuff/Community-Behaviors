#include "PCH.h"

#include "Timeline.h"

#include "History.h"

#include <core/ui/UiInput.h>
#include <hky/locomotion/ActionTimeline.h>

#include <atomic>
#include <cstdint>
#include <format>
#include <mutex>
#include <vector>

/// @file
/// @brief The timeline behind Timeline.h: the moment registry, the game clock, the player's history and the
///        `fCBSince<Name>` writes, run after each input dispatch. The moments' edges are History.cpp's, for every actor.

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
        /// @brief The player's: a long record (minutes), for the dump and its replay.
        loco::ActionTimeline g_timeline{ loco::ActionHistory::kLong };
        /// @brief Game seconds: the frame time summed while the game runs, so slow time and menus stretch it as they
        ///        stretch the clips.
        /// @note  Atomic: every actor's history reads it from the graphs' threads. Written by the poll alone.
        std::atomic<double>        g_clock{ 0.0 };
        /// @brief The frames g_clock has counted: the history's frame stamp, for "within N frames".
        std::atomic<std::uint64_t> g_frame{ 0 };
        /// @brief The chain gap HistoryStatus shows: a combo step at most this long after the one before.
        constexpr float      kStatusChainGap = 1.0f;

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
            auto* ui     = RE::UI::GetSingleton();
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || (ui && ui->GameIsPaused())) return;
            const float dt = RE::GetSecondsSinceLastFrame();
            g_clock.store(g_clock.load(std::memory_order_relaxed) + dt, std::memory_order_relaxed);
            g_frame.fetch_add(1, std::memory_order_relaxed);
            WatchActors(dt);
            if (!player->Is3DLoaded()) return;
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
        loco::HistoryEntry e;
        e.kind    = id;
        e.phase   = phase;
        e.time    = GameClock();
        e.frame   = GameFrame();
        e.detail  = detail;
        e.heading = heading;
        {
            std::scoped_lock lock(g_lock);
            g_timeline.History().Record(e);
        }
        CountRecord();
    }

    void ReleaseMoment(MomentId id)
    {
        std::scoped_lock lock(g_lock);
        g_timeline.History().Release(id, GameClock());
    }

    void ReadPlayerHistory(const std::function<void(const loco::ActionHistory&, double now)>& read)
    {
        std::scoped_lock lock(g_lock);
        read(g_timeline.History(), GameClock());
    }

    double        GameClock() { return g_clock.load(std::memory_order_relaxed); }
    std::uint64_t GameFrame() { return g_frame.load(std::memory_order_relaxed); }

    float SinceMoment(MomentId id)
    {
        std::scoped_lock lock(g_lock);
        return g_timeline.Since(id, GameClock(), kNeverSince);
    }

    std::string TimelineStatus()
    {
        std::scoped_lock lock(g_lock);
        const double     now = GameClock();
        std::string      out;
        loco::ActionTimeline::Entry e;
        for (int i = 0; i < 6 && g_timeline.Recent(i, e); ++i) {
            if (e.moment < 0 || e.moment >= static_cast<int>(Registry().size())) continue;
            if (!out.empty()) out += ", ";
            out += std::format("{} {:.1f} s", Registry()[e.moment].name, now - e.time);
        }
        return out.empty() ? "nothing yet" : out;
    }

    std::string HistoryStatus()
    {
        static constexpr const char* kPhases[] = { "asked", "taken", "refused", "expired", "" };
        std::scoped_lock   lock(g_lock);
        const double       now     = GameClock();
        const auto&        history = g_timeline.History();
        std::string        out;
        loco::HistoryEntry e;
        for (int i = 0; i < 8 && history.Newest(i, e); ++i) {
            if (e.kind < 0 || e.kind >= static_cast<int>(Registry().size())) continue;
            if (!out.empty()) out += ", ";
            const char* phase = kPhases[static_cast<int>(e.phase)];
            out += std::format("{}{}{} {:.1f} s", Registry()[e.kind].name, *phase ? " " : "", phase, now - e.time);
            if (e.phase == loco::HistoryPhase::Asked && e.releasedAt >= 0.0) out += std::format(" (held {:.2f} s)", e.releasedAt - e.time);
        }
        if (out.empty()) return "nothing yet";
        return out + std::format("; chain {}", history.ChainOf(now, kStatusChainGap).length);
    }

}  // namespace CB::feature::input
