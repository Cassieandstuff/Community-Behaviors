#include "PCH.h"

#include "features/Root Offset/RootOffsetDriver.h"

#include "features/Advanced Controller/CharDebugHud.h"
#include "features/Advanced Controller/CharDragon.h"
#include "features/Advanced Controller/CharFeet.h"
#include "features/Advanced Controller/CharHang.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharTravel.h"

#include <platform/game/Character.h>
#include <platform/hooks/Override.h>
#include <platform/ik/Math.h>

#include <Common/Base/hkBase.h>
#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

namespace CB::feature::rootoffset {

    namespace {

        namespace lc    = hky::locomotion;
        namespace ch    = CB::feature::controller;
        namespace ik    = platform::ik;
        namespace hooks = platform::hooks;

        using RootGenerate = hooks::Override<static_cast<void (::hkbBehaviorGraph::*)(const ::hkbContext&, ::hkbGeneratorOutput&, bool, ::hkReal, bool)>(
            &::hkbBehaviorGraph::generate)>;

        struct Entry {
            lc::RootOffsetLimits limits;
            Source               source[2]{};    ///< by Part
            lc::RootOffset       offset;
            float                timestep = 0.0f;
            int                  quiet    = 0;   ///< frames since the graph last allowed anything
            bool                 said[2]{};      ///< this frame, by Part
        };
        struct Table {
            std::mutex                                       lock;
            std::unordered_map<const ::hkbCharacter*, Entry> entries;
        };
        /// @note Never destroyed: a graph may still run during static destruction at exit.
        Table& All()
        {
            static Table* table = new Table;
            return *table;
        }

        ik::Vec3 V(const ::hkVector4& v) { return { v.getQuad().m128_f32[0], v.getQuad().m128_f32[1], v.getQuad().m128_f32[2] }; }
        ik::Quat Q(const ::hkQuaternion& q)
        {
            const __m128& v = q.m_vec.getQuad();
            return { v.m128_f32[0], v.m128_f32[1], v.m128_f32[2], v.m128_f32[3] };
        }

        /// @brief The bone the whole body hangs from: NPC Root [Root], the first of Skyrim's skeletons.
        int RootBone(const ::hkaSkeleton& skeleton)
        {
            for (int i = 0; i < skeleton.m_bones.getSize() && i < 4; ++i)
                if (const char* n = skeleton.m_bones[i].m_name.cString(); n && std::strcmp(n, "NPC Root [Root]") == 0) return i;
            return -1;
        }

        /// @brief What `source` asks for `actor`. @note In the air the arc is physics' alone: the offset only closes.
        lc::RootAsk Ask(Source source, RE::Actor* actor)
        {
            lc::RootAsk ask;
            switch (source) {
                case Source::PoseSearch:
                    if (actor) ch::motion::AskOf(actor->GetFormID(), ask);
                    break;
            }
            if (!actor || actor->IsInMidair()) ask.travel.reset();
            return ask;
        }

        /// @brief Lies who hangs forward along the wall they are on (hang::Lean, travel::Lean), and her on a dragon along its skin (dragon::Tilt), about
        ///        their feet: the hands are solved after, from where that has her.
        void Incline(const ::hkbCharacter& character, ::hkbGeneratorOutput& output)
        {
            const RE::Actor* actor = platform::game::ActorOf(&character);
            const float      lean  = !actor ? 0.0f : actor->IsPlayerRef() ? ch::hang::Lean() : ch::travel::Lean(actor);
            const auto       tilt  = actor && actor->IsPlayerRef() ? ch::dragon::Tilt() : hky::physics::Quat{};
            const bool       lies  = std::fabs(tilt.w) < 0.99999f;
            if (!lies && std::fabs(lean) < 1.0e-3f) return;
            const ::hkbCharacterSetup* setup    = character.m_setup.val();
            const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            const int                  bone     = skeleton ? RootBone(*skeleton) : -1;
            if (bone < 0 || !output.isValid(::hkbGeneratorOutput::TRACK_POSE) || bone >= output.getNumPoseLocal()) return;
            ::hkQsTransform& root = output.accessPoseLocal()[bone];
            /// @note About her right: from up toward ahead.
            const ik::Quat about            = lies ? ik::Quat{ tilt.x, tilt.y, tilt.z, tilt.w } : ik::AxisAngle({ 1.0f, 0.0f, 0.0f }, -lean);
            const ik::Quat r                = ik::Normalized(about * Q(root.m_rotation));
            root.m_rotation.m_vec.getQuad() = _mm_setr_ps(r.x, r.y, r.z, r.w);
            static std::atomic<bool> logged{ false };
            if (!logged.exchange(true)) LOG_INFO("root offset: she lies along {}, {:.0f} deg", lies ? "a dragon" : "a slope",
                                                      (lies ? 2.0f * std::acos((std::min)(std::fabs(tilt.w), 1.0f)) : lean) * 57.29578f);
        }

        void OnRootGenerate(RootGenerate::Next next, ::hkbBehaviorGraph* self, const ::hkbContext& context, ::hkbGeneratorOutput& output, bool setCharacterPose,
                            ::hkReal timeOffset, bool doUpdateActiveNodesFirst)
        {
            next(self, context, output, setCharacterPose, timeOffset, doUpdateActiveNodesFirst);
            ::hkbCharacter* character = context.m_character;
            if (!character || character->m_behaviorGraph.val() != self || !character->m_worldFromModel) return;
            Incline(*character, output);
            Table&           table = All();
            std::scoped_lock lock(table.lock);
            const auto       it = table.entries.find(character);
            if (it == table.entries.end()) return;
            Entry& e = it->second;
            /// @note A graph that stops saying lets go: what is left is closed, then the character is forgotten.
            const bool place = std::exchange(e.said[0], false), turn = std::exchange(e.said[1], false);
            if (!place) e.limits.place = {};
            if (!turn) e.limits.turn = {};
            e.quiet = e.limits.place.most > 0.0f || e.limits.turn.most > 0.0f ? 0 : e.quiet + 1;

            RE::Actor*             actor = platform::game::ActorOf(character);
            const ::hkQsTransform& wfm   = *character->m_worldFromModel;
            const ik::Vec3         at = V(wfm.m_translation);
            const ik::Quat         q  = ik::Normalized(Q(wfm.m_rotation));
            const ik::Vec3         ahead = ik::Rotate(q, { 0.0f, 1.0f, 0.0f });
            /// @note One ask for both parts while there is one source; with two, each part's own.
            const lc::RootAsk ask = Ask(e.source[0], actor);
            e.offset.Step({ at.x, at.y, at.z }, std::atan2(ahead.x, ahead.y), ask, e.limits, e.timestep);

            const ::hkbCharacterSetup* setup    = character->m_setup.val();
            const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            const int                  bone     = skeleton ? RootBone(*skeleton) : -1;
            if (e.offset.Any() && bone >= 0 && output.isValid(::hkbGeneratorOutput::TRACK_POSE) && bone < output.getNumPoseLocal()) {
                const float    scale = (std::max)(wfm.m_scale.getQuad().m128_f32[0], 1.0e-3f);
                const ik::Vec3 move  = ik::Rotate(ik::Conjugate(q), { e.offset.X(), e.offset.Y(), 0.0f }) * (1.0f / scale);
                ::hkQsTransform& root = output.accessPoseLocal()[bone];
                __m128&          t    = root.m_translation.getQuad();
                t                     = _mm_add_ps(t, _mm_setr_ps(move.x, move.y, move.z, 0.0f));
                if (e.offset.Turn() != 0.0f) {
                    /// @note A heading turns clockwise, a rotation about z the other way.
                    const ik::Quat r        = ik::Normalized(ik::AxisAngle({ 0.0f, 0.0f, 1.0f }, -e.offset.Turn()) * Q(root.m_rotation));
                    root.m_rotation.m_vec.getQuad() = _mm_setr_ps(r.x, r.y, r.z, r.w);
                }
                static std::atomic<bool> logged{ false };
                if (!logged.exchange(true)) LOG_INFO("root offset: the first, {:.1f} units of {:.0f} allowed, on bone {}", e.offset.Distance(), e.limits.place.most, bone);
            }
            if (actor && actor->IsPlayerRef() && ch::hud::On()) {
                constexpr float    k = 69.991251f;
                ch::hud::RootOffset h;
                h.at = { at.x / k, at.y / k, at.z / k }, h.drawn = { (at.x + e.offset.X()) / k, (at.y + e.offset.Y()) / k, at.z / k };
                h.off = e.offset.Distance(), h.most = e.limits.place.most, h.turn = e.offset.Turn() * 57.29578f;
                h.clip = ask.travel.has_value(), h.feetUp = ask.feetUp, h.catchUp = ask.catchUp;
                ch::hud::Publish(h);
            }
            if (e.quiet > 0 && !e.offset.Any()) table.entries.erase(it);
        }

        /// @note Late, inside the limb hold's Normal step and the hands' Early one: this one's end comes before theirs.
        [[maybe_unused]] const bool s_rootGenerate = RootGenerate::Subscribe(&OnRootGenerate, hooks::Priority::Late, "RootOffset");

    }  // namespace

    void Allow(const ::hkbCharacter* character, Part part, const lc::RootOffsetLimit& limit, Source source, float timestep)
    {
        if (!character) return;
        if (part == Part::Place)
            if (const RE::Actor* actor = platform::game::ActorOf(character); actor && actor->IsPlayerRef()) ch::feet::Allowed(limit.most);
        Table&           table = All();
        std::scoped_lock lock(table.lock);
        const auto       it = table.entries.find(character);
        /// @note With no leave and nothing left to close there is nothing to do: no entry for the many who never are.
        if (it == table.entries.end() && limit.most <= 0.0f) return;
        Entry&     e = it != table.entries.end() ? it->second : table.entries[character];
        const auto i = static_cast<std::size_t>(part);
        (part == Part::Turn ? e.limits.turn : e.limits.place) = limit;
        e.source[i] = source, e.said[i] = true, e.timestep = timestep;
    }

    bool OffsetOf(const ::hkbCharacter* character, lc::RootTravel& out)
    {
        out = {};
        Table&           table = All();
        std::scoped_lock lock(table.lock);
        const auto       it = table.entries.find(character);
        if (it == table.entries.end() || !it->second.offset.Any()) return false;
        out = it->second.offset.Local();
        return true;
    }

}  // namespace CB::feature::rootoffset
