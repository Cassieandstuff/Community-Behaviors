#include <platform/anim/FloatSlots.h>

#include <platform/anim/FloatSlotValue.h>
#include <platform/game/AnimationGraph.h>
#include <platform/hooks/hookslib.h>

#include <core/debug/Settings.h>

#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>

#include <PluginLogger.h>

#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <string>
#include <vector>

namespace CB::platform::anim {

    namespace {

        namespace hooks = platform::hooks;

        using ApplyFloatSlots = hooks::Override<&game::BShkbAnimationGraph_ApplyFloatSlots>;

        constexpr int kMaxAsked = 32;

        struct Asked {
            std::array<std::string, kMaxAsked>                names;
            std::array<std::atomic<std::uint32_t>, kMaxAsked> bits;
            int                                               count = 0;

            Asked()
            {
                for (auto& b : bits) b.store(kUnwrittenBits, std::memory_order_relaxed);
            }
        };

        /// @note Never destroyed: a graph may still run during static destruction at exit.
        Asked& All()
        {
            static Asked* asked = new Asked;
            return *asked;
        }

        struct ScopeRow {
            std::string_view scope;
            ScopeReader      reader = nullptr;
        };

        /// @note A function-local static: features register from their own static initializers, in any order.
        std::vector<ScopeRow>& Scopes()
        {
            static auto* scopes = new std::vector<ScopeRow>;
            return *scopes;
        }

        const ::hkaSkeleton* SkeletonOf(const RE::BShkbAnimationGraph& graph)
        {
            const auto& character = reinterpret_cast<const ::hkbCharacter&>(graph.characterInstance);
            const ::hkbCharacterSetup* setup = character.m_setup;
            return setup ? setup->m_animationSkeleton.val() : nullptr;
        }

        /// @note The player's graphs (third and first person) share their holder; the one on the third-person 3D is
        ///       the third-person graph.
        bool IsPlayersThirdPerson(const RE::BShkbAnimationGraph& graph)
        {
            const auto* player = RE::PlayerCharacter::GetSingleton();
            return player && graph.holder == player && graph.rootNode && graph.rootNode == player->Get3D(false);
        }

        struct SlotTrack {
            const float* data       = nullptr;
            int          count      = 0;
            float        onFraction = 0.0f;
        };

        SlotTrack TrackOf(::hkbGeneratorOutput& output)
        {
            SlotTrack track;
            if (!output.m_tracks || !output.isValid(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS)) return track;
            const auto& header = output.getTrackHeader(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS);
            track.data         = static_cast<const float*>(output.getTrackData(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS));
            track.count        = header.m_numData;
            track.onFraction   = header.m_onFraction;
            return track;
        }

        /// @note By name every frame: a dozen short names for one actor, and no cache to outlive a swapped skeleton.
        int IndexOf(const ::hkaSkeleton& skeleton, std::string_view name)
        {
            for (int i = 0; i < skeleton.m_floatSlots.getSize(); ++i) {
                const char* slot = skeleton.m_floatSlots[i].cString();
                if (slot && name == slot) return i;
            }
            return -1;
        }

        /// @note The values are read before the names: nearly every frame of every actor writes no slot at all.
        void ReadScopes(RE::Actor& actor, const ::hkaSkeleton& skeleton, const SlotTrack& track)
        {
            thread_local std::vector<ScopedFloat> written;
            const int                             count = skeleton.m_floatSlots.getSize();
            for (const ScopeRow& row : Scopes()) {
                written.clear();
                for (int i = 0; i < count; ++i) {
                    const auto value = SlotValue(track.data, track.count, track.onFraction, i);
                    if (!value) continue;
                    const char* slot = skeleton.m_floatSlots[i].cString();
                    const auto  name = slot ? NameInScope(slot, row.scope) : std::string_view{};
                    if (!name.empty()) written.push_back({ name, *value });
                }
                row.reader(actor, written);
            }
        }

        bool DebugOn()
        {
            static const bool on = core::debug::On("logs.float-slots");
            return on;
        }

        /// @brief Logs every slot of the player's skeleton when one changed, at most four times a second.
        void LogSlots(const ::hkaSkeleton& skeleton, const SlotTrack& track)
        {
            using Clock = std::chrono::steady_clock;
            static Clock::time_point                 last{};
            static std::vector<std::optional<float>> shown;

            const auto now = Clock::now();
            if (now - last < std::chrono::milliseconds(250)) return;

            const int                         count   = skeleton.m_floatSlots.getSize();
            std::vector<std::optional<float>> values(static_cast<std::size_t>(count));
            bool                              changed = shown.size() != values.size();
            for (int i = 0; i < count; ++i) {
                auto& v = values[static_cast<std::size_t>(i)];
                v       = SlotValue(track.data, track.count, track.onFraction, i);
                if (changed) continue;
                const auto& s = shown[static_cast<std::size_t>(i)];
                changed       = v.has_value() != s.has_value() || (v && std::fabs(*v - *s) > 0.01f);
            }
            if (!changed) return;

            std::string line;
            for (int i = 0; i < count; ++i) {
                const char* name = skeleton.m_floatSlots[i].cString();
                const auto& v    = values[static_cast<std::size_t>(i)];
                line += std::format("{}{} {}", line.empty() ? "" : " | ", name ? name : "?", v ? std::format("{:.3f}", *v) : "-");
            }
            LOG_INFO("float slots ({} of {} in the track, on {:.2f}): {}", track.count, count, track.onFraction, line);
            shown = std::move(values);
            last  = now;
        }

        void OnApply(ApplyFloatSlots::Next next, RE::BShkbAnimationGraph* graph, ::hkbGeneratorOutput* output)
        {
            next(graph, output);
            if (!graph || !output || !graph->holder) return;
            const bool players = graph->holder == RE::PlayerCharacter::GetSingleton();
            if (players && !IsPlayersThirdPerson(*graph)) return;
            const ::hkaSkeleton* skeleton = SkeletonOf(*graph);
            if (!skeleton) return;

            const SlotTrack track = TrackOf(*output);
            if (graph->holder->Is(RE::FormType::ActorCharacter)) ReadScopes(*graph->holder, *skeleton, track);
            if (!players) return;

            Asked&          asked = All();
            for (int id = 0; id < asked.count; ++id) {
                const auto i     = static_cast<std::size_t>(id);
                const auto value = SlotValue(track.data, track.count, track.onFraction, IndexOf(*skeleton, asked.names[i]));
                asked.bits[i].store(value ? std::bit_cast<std::uint32_t>(*value) : kUnwrittenBits, std::memory_order_relaxed);
            }
            if (DebugOn()) LogSlots(*skeleton, track);
        }

        [[maybe_unused]] const bool s_apply = ApplyFloatSlots::Subscribe(&OnApply, hooks::Priority::Normal, "FloatSlots");

    }  // namespace

    FloatSlotId AskFloatSlot(std::string_view name)
    {
        Asked& asked = All();
        for (int id = 0; id < asked.count; ++id)
            if (asked.names[static_cast<std::size_t>(id)] == name) return id;
        if (asked.count == kMaxAsked) {
            LOG_ERROR("float slots: no room to ask for '{}' ({} asked)", name, kMaxAsked);
            return kNoFloatSlot;
        }
        asked.names[static_cast<std::size_t>(asked.count)] = name;
        return asked.count++;
    }

    void ReadSlotScope(std::string_view scope, ScopeReader reader)
    {
        if (reader && !scope.empty()) Scopes().push_back({ scope, reader });
    }

    std::optional<float> PlayerFloat(FloatSlotId id)
    {
        Asked& asked = All();
        if (id < 0 || id >= asked.count) return std::nullopt;
        return Written(std::bit_cast<float>(asked.bits[static_cast<std::size_t>(id)].load(std::memory_order_relaxed)));
    }

}  // namespace CB::platform::anim
