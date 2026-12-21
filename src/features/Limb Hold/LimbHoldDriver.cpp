#include "PCH.h"

#include "features/Limb Hold/LimbHoldDriver.h"

#include "features/Advanced Controller/CharMotionMatching.h"

#include <platform/anim/ModelPose.h>
#include <platform/game/Character.h>
#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Context/hkbContext.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace CB::feature::limbhold {

    namespace {

        namespace lc    = hky::locomotion;
        namespace ph    = hky::physics;
        namespace ch    = CB::feature::controller;
        namespace ik    = platform::ik;
        using platform::anim::ModelPose;
        using platform::anim::ToQuat;
        using platform::anim::ToVec;
        namespace hooks = platform::hooks;
        using Clock     = std::chrono::steady_clock;

        using RootGenerate = hooks::Override<static_cast<void (::hkbBehaviorGraph::*)(const ::hkbContext&, ::hkbGeneratorOutput&, bool, ::hkReal, bool)>(
            &::hkbBehaviorGraph::generate)>;

        constexpr float  kMissed  = 0.1f;    ///< units short of what was asked: the limb holds where it got to instead
        constexpr double kForget  = 10.0;    ///< seconds a character was last seen
        constexpr float  kTell    = 20.0f;   ///< seconds of her feet down between two lines in the log

        struct Limb {
            int          end  = -1;   ///< the bone that is down; its parent and theirs are the limb
            bool         down = false;
            lc::LimbHold hold;
            ph::Vec3     posed, drawn;   ///< last frame's, for the count
            bool         counted = false;
            ph::Vec3     at;             ///< last frame's, as drawn, and how it was turned
            ik::Quat     faced;
            bool         stood = false;   ///< down then
            std::optional<Stray> stray;
        };
        /// @brief A character's. @note One thread at a time updates a character; only the table is shared.
        struct Entry {
            Allowance                 allowed;
            float                     timestep = 0.0f;
            bool                      said     = false;   ///< this frame
            float                     drop     = 0.0f;
            std::vector<Limb>         limbs;
            std::vector<lc::BoneDown> downs;
            Clock::time_point         seen{};
            /// @brief The player's: what her feet would have slid, and did.
            float                     seconds = 0.0f, posed = 0.0f, drawn = 0.0f, lowest = 0.0f;
        };
        struct Table {
            std::mutex                                                        lock;
            std::unordered_map<const ::hkbCharacter*, std::shared_ptr<Entry>> entries;
            std::uint32_t                                                     calls = 0;
        };
        /// @note Never destroyed: a graph may still run during static destruction at exit.
        Table& All()
        {
            static Table* table = new Table;
            return *table;
        }

        ph::Vec3 P(const ik::Vec3& v) { return { v.x, v.y, v.z }; }
        ik::Vec3 I(const ph::Vec3& v) { return { v.x, v.y, v.z }; }
        /// @brief What `source` says is down of `actor`. @note In the air nothing is, whatever the clip has.
        void Downs(Source source, RE::Actor* actor, std::vector<lc::BoneDown>& out)
        {
            out.clear();
            if (!actor || actor->IsInMidair()) return;
            switch (source) {
                case Source::PoseSearch:
                    ch::motion::ContactsOf(actor->GetFormID(), out);
                    break;
            }
        }

        void Count(Entry& e, Limb& l, const ph::Vec3& posed, const ph::Vec3& drawn)
        {
            if (l.down && l.counted) {
                e.seconds += e.timestep;
                e.posed += std::hypot(posed.x - l.posed.x, posed.y - l.posed.y), e.drawn += std::hypot(drawn.x - l.drawn.x, drawn.y - l.drawn.y);
            }
            l.posed = posed, l.drawn = drawn, l.counted = l.down;
            e.lowest = (std::max)(e.lowest, e.drop);
            if (e.seconds < kTell) return;
            LOG_INFO("limb hold: with a foot down {:.0f} s, the clips' moved {:.1f} units a second and hers {:.1f} (reach {:.0f}); her body came down {:.1f} at most", e.seconds, e.posed / e.seconds,
                     e.drawn / e.seconds, e.allowed.leave.most, e.lowest);
            e.seconds = e.posed = e.drawn = e.lowest = 0.0f;
        }

        void Solve(Entry& e, const ::hkbCharacter& character, const ::hkaSkeleton& skeleton, RE::Actor* actor, ::hkbGeneratorOutput& output)
        {
            for (Limb& l : e.limbs) l.down = false;
            for (const lc::BoneDown& d : e.downs) {
                auto it = std::find_if(e.limbs.begin(), e.limbs.end(), [&](const Limb& l) { return l.end == d.bone; });
                if (it == e.limbs.end()) e.limbs.push_back({ d.bone }), it = std::prev(e.limbs.end());
                it->down = d.down;
            }

            const ::hkQsTransform& wfm   = *character.m_worldFromModel;
            const ik::Vec3         place = ToVec(wfm.m_translation);
            const ik::Quat         turn  = ik::Normalized(ToQuat(wfm.m_rotation));
            const float            scale = (std::max)(wfm.m_scale.getQuad().m128_f32[0], 1.0e-3f);
            ModelPose              pose(skeleton, output);

            struct Bent {
                Limb*         limb;
                int           root, mid, top;   ///< top: what the whole of it hangs from, the bone under the root
                ModelPose::Xf rootAt, midAt, endAt;
                lc::LimbAim   aim;
                ph::Vec3      world;
            };
            std::vector<Bent>        bent;
            std::vector<lc::LimbAim> aims;
            bool                     any = e.drop > 0.0f;
            for (Limb& l : e.limbs) {
                Bent b{ &l, -1, pose.Parent(l.end), -1 };
                b.root = pose.Parent(b.mid), b.top = b.root;
                if (b.root < 0 || pose.Parent(b.root) < 0) continue;
                /// @note The skeleton's root is the place she stands at; what hangs from it is the body.
                while (pose.Parent(pose.Parent(b.top)) >= 0) b.top = pose.Parent(b.top);
                b.rootAt = pose.Model(b.root), b.midAt = pose.Model(b.mid), b.endAt = pose.Model(l.end);
                b.world  = P(place + ik::Rotate(turn, b.endAt.t * scale));
                const ph::Vec3 off = l.hold.Step(b.world, l.down, e.allowed.leave, e.timestep);
                any |= l.hold.Any();
                b.aim = { { P(b.rootAt.t), P(b.midAt.t), P(b.endAt.t) }, P(b.endAt.t + ik::Rotate(ik::Conjugate(turn), I(off)) * (1.0f / scale)) };
                bent.push_back(b), aims.push_back(b.aim);
            }
            e.drop = lc::FollowDrop(e.drop, any ? lc::DropFor(aims, e.allowed.drop) : 0.0f, e.timestep);

            if (any) {
                std::vector<int> lowered;
                for (const Bent& b : bent)
                    if (e.drop > 0.0f && std::find(lowered.begin(), lowered.end(), b.top) == lowered.end()) pose.Move(b.top, { 0.0f, 0.0f, -e.drop }), lowered.push_back(b.top);
                for (Bent& b : bent) {
                    if (e.drop <= 0.0f && !b.limb->hold.Any()) continue;
                    lc::LimbPose from = b.aim.limb;
                    from.root.z -= e.drop, from.mid.z -= e.drop, from.end.z -= e.drop;
                    const lc::LimbPose to = lc::ReachFor(from, b.aim.target, { 0.0f, 1.0f, 0.0f });
                    pose.Turn(b.root, ik::Normalized(ik::ShortestArc(I(from.mid) - I(from.root), I(to.mid) - I(to.root)) * b.rootAt.r));
                    pose.Turn(b.mid, ik::Normalized(ik::ShortestArc(I(from.end) - I(from.mid), I(to.end) - I(to.mid)) * b.midAt.r));
                    /// @note The sole stays as the clip has it.
                    pose.Turn(b.limb->end, b.endAt.r);
                    if (ik::Length(I(to.end) - I(b.aim.target)) > kMissed)
                        b.limb->hold.Reached(P(ik::Rotate(turn, (I(to.end) - b.endAt.t) * scale)));
                    b.aim.target = to.end;
                }
            }
            for (Bent& b : bent) {
                Limb&          l     = *b.limb;
                const ph::Vec3 at    = P(place + ik::Rotate(turn, I(b.aim.target) * scale));
                const ik::Quat faced = ik::Normalized(turn * b.endAt.r);
                const ik::Quat since = faced * ik::Conjugate(l.faced);
                l.stray = l.down && l.stood ? std::optional<Stray>({ std::hypot(at.x - l.at.x, at.y - l.at.y), std::remainder(2.0f * std::atan2(since.z, since.w), 6.2831853f) }) : std::nullopt;
                l.at = at, l.faced = faced, l.stood = l.down;
            }
            if (actor && actor->IsPlayerRef())
                for (Bent& b : bent) Count(e, *b.limb, b.world, P(place + ik::Rotate(turn, I(b.aim.target) * scale)));
        }

        void OnRootGenerate(RootGenerate::Next next, ::hkbBehaviorGraph* self, const ::hkbContext& context, ::hkbGeneratorOutput& output, bool setCharacterPose,
                            ::hkReal timeOffset, bool doUpdateActiveNodesFirst)
        {
            next(self, context, output, setCharacterPose, timeOffset, doUpdateActiveNodesFirst);
            ::hkbCharacter* character = context.m_character;
            if (!character || character->m_behaviorGraph.val() != self || !character->m_worldFromModel) return;
            std::shared_ptr<Entry> held;
            {
                Table&           table = All();
                std::scoped_lock lock(table.lock);
                if (const auto it = table.entries.find(character); it != table.entries.end()) held = it->second;
            }
            if (!held) return;
            Entry& e = *held;
            /// @note A graph that stops saying lets go: what is held goes back into the pose.
            if (!std::exchange(e.said, false)) e.allowed.leave.most = 0.0f;
            RE::Actor* actor = platform::game::ActorOf(character);
            Downs(e.allowed.source, actor, e.downs);
            const bool idle = e.downs.empty() && e.drop <= 0.0f && std::none_of(e.limbs.begin(), e.limbs.end(), [](const Limb& l) { return l.hold.Any(); });
            if (idle) {
                e.limbs.clear();
                return;
            }
            const ::hkbCharacterSetup* setup    = character->m_setup.val();
            const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (!skeleton || !output.isValid(::hkbGeneratorOutput::TRACK_POSE)) return;
            Solve(e, *character, *skeleton, actor, output);
        }

        /// @note Normal: the root offset's Late step is inside this one, the hands' Early outside it.
        [[maybe_unused]] const bool s_rootGenerate = RootGenerate::Subscribe(&OnRootGenerate, hooks::Priority::Normal, "LimbHold");

    }  // namespace

    void Allow(const ::hkbCharacter* character, const Allowance& allowance, float timestep)
    {
        if (!character) return;
        const auto       now   = Clock::now();
        Table&           table = All();
        std::scoped_lock lock(table.lock);
        if (++table.calls % 1024 == 0)
            std::erase_if(table.entries, [&](const auto& kv) { return std::chrono::duration<double>(now - kv.second->seen).count() > kForget; });
        const auto it = table.entries.find(character);
        if (it == table.entries.end() && allowance.leave.most <= 0.0f) return;
        auto& slot = it != table.entries.end() ? it->second : table.entries[character];
        if (!slot) slot = std::make_shared<Entry>();
        slot->allowed = allowance, slot->timestep = timestep, slot->said = true, slot->seen = now;
    }

    std::optional<Stray> TakeStray(const ::hkbCharacter* character, int bone)
    {
        std::shared_ptr<Entry> held;
        {
            Table&           table = All();
            std::scoped_lock lock(table.lock);
            if (const auto it = table.entries.find(character); it != table.entries.end()) held = it->second;
        }
        if (!held) return std::nullopt;
        for (Limb& l : held->limbs)
            if (l.end == bone) return std::exchange(l.stray, std::nullopt);
        return std::nullopt;
    }

}  // namespace CB::feature::limbhold
