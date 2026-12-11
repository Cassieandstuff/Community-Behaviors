#include "PCH.h"

#include "features/Hand IK/HandIk.h"

#include "core/debug/Settings.h"

#include <hky/locomotion/Dock.h>
#include <platform/hooks/Override.h>
#include <platform/ik/Fabrik.h>
#include <platform/ik/Math.h>

#include <Common/Base/hkBase.h>
#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterData.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Driver/FootIk/hkbFootIkDriver.h>
#include <Behavior/Behavior/Driver/HandIk/hkbHandIkDriverInfo.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>

#include <PluginLogger.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// @file
/// @brief The hands' solve: after foot IK, where the pose and the world-from-model are final, each hand a modifier
///        stated this frame fades toward its on-fraction and its arm reaches with FABRIK (shoulder, elbow, wrist; the
///        elbow a hinge about the data's axis within its angles); a hand no modifier states fades out.
/// @note  Rides hkbFootIkDriver::doFootIk (an Early subscriber, so it runs after CB's foot IK and vanilla's return):
///        vanilla never drives its hand IK driver, and doFootIk is the post-graph step CB already holds. So a character
///        without foot IK data gets no hand IK yet: an Override of the step that calls doFootIk is the follow-up.

namespace CB::feature::handik {

    namespace {

        namespace hooks = platform::hooks;
        namespace ik    = platform::ik;

        using DoFootIk = hooks::Override<&::hkbFootIkDriver::doFootIk>;

        constexpr float kPi = 3.14159265f;

        struct HandState {
            HandRequest request;
            float       on        = 0.0f;   ///< the linear fade, 0..1
            bool        refreshed = false;  ///< stated since the last solve
        };

        struct Entry {
            float                              timestep = 0.0f;
            std::array<HandState, kMaxHands> hands;
        };

        struct Table {
            std::mutex                                         lock;
            std::unordered_map<const ::hkbCharacter*, Entry> entries;
        };

        /// @note Never destroyed: a graph may still run during static destruction at exit.
        Table& Hands()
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
        ::hkQuaternion HkQ(const ik::Quat& q)
        {
            ::hkQuaternion out;
            out.m_vec.getQuad() = _mm_setr_ps(q.x, q.y, q.z, q.w);
            return out;
        }

        /// @brief Moves `on` toward `desired`: by timestep / fadeIn rising, timestep / fadeOut falling, at once for a zero
        ///        duration (vanilla hkbHandIkModifier's fade).
        float Fade(float on, float desired, float timestep, float fadeIn, float fadeOut)
        {
            if (desired > on) return fadeIn > 0.0f ? std::min(on + timestep / fadeIn, desired) : desired;
            if (desired < on) return fadeOut > 0.0f ? std::max(on - timestep / fadeOut, desired) : desired;
            return on;
        }

        /// @brief The output's pose in model space, scaled by the world-from-model's scale as vanilla's foot IK works.
        class Pose {
        public:
            Pose(const ::hkaSkeleton& skeleton, ::hkbGeneratorOutput& output) :
                m_parents(skeleton.m_parentIndices), m_out(output.accessPoseLocal()),
                m_scale(output.accessWorldFromModel().m_scale.getQuad().m128_f32[0])
            {
                const int n = std::min(output.getNumPoseLocal(), skeleton.m_parentIndices.getSize());
                m_t.resize(n);
                m_r.resize(n);
                m_lt.resize(n);
                m_lr.resize(n);
                for (int i = 0; i < n; ++i) {
                    m_lt[i] = V(m_out[i].m_translation) * m_scale;
                    m_lr[i] = Q(m_out[i].m_rotation);
                }
                Update();
            }

            bool     Valid(::hkInt16 b) const { return b >= 0 && b < static_cast<int>(m_t.size()); }
            ik::Vec3 Position(::hkInt16 b) const { return m_t[b]; }
            ik::Quat Rotation(::hkInt16 b) const { return m_r[b]; }
            float    Scale() const { return m_scale; }

            void Update()
            {
                for (std::size_t i = 0; i < m_t.size(); ++i) {
                    const ::hkInt16 p = m_parents[static_cast<int>(i)];
                    if (p >= 0 && p < static_cast<int>(i)) {
                        m_t[i] = m_t[p] + ik::Rotate(m_r[p], m_lt[i]);
                        m_r[i] = ik::Normalized(m_r[p] * m_lr[i]);
                    } else {
                        m_t[i] = m_lt[i];
                        m_r[i] = m_lr[i];
                    }
                }
            }

            /// @pre `b`'s parent's model rotation is current.
            void SetModelRotation(::hkInt16 b, const ik::Quat& rotation)
            {
                const ::hkInt16 p     = m_parents[b];
                const ik::Quat  local = p >= 0 ? ik::Normalized(ik::Conjugate(m_r[p]) * rotation) : rotation;
                m_lr[b]               = local;
                m_r[b]                = rotation;
                m_out[b].m_rotation   = HkQ(local);
            }

        private:
            const ::hkArray<::hkInt16>& m_parents;
            ::hkQsTransform*            m_out;
            float                       m_scale;
            std::vector<ik::Vec3>       m_t, m_lt;
            std::vector<ik::Quat>       m_r, m_lr;
        };

        /// @brief Turns `sibling` by the turn `from` -> `to` its partner just made, keeping their relation.
        void TurnSibling(Pose& pose, ::hkInt16 sibling, const ik::Quat& from, const ik::Quat& to)
        {
            if (!pose.Valid(sibling)) return;
            pose.SetModelRotation(sibling, ik::Normalized(to * ik::Conjugate(from) * pose.Rotation(sibling)));
        }

        /// @brief Reaches one arm's wrist `fraction` of the way to `targetWS`.
        /// @return False when the data's bones are not a chain this pose holds.
        bool SolveArm(Pose& pose, const ::hkbHandIkDriverInfo::Hand& arm, const ::hkQsTransform& wfm, ik::Vec3 targetWS, float fraction)
        {
            const ::hkInt16 s = arm.m_shoulderIndex, e = arm.m_elbowIndex, w = arm.m_wristIndex;
            if (!pose.Valid(s) || !pose.Valid(e) || !pose.Valid(w)) return false;

            /// @note Model space here is the pose's scaled one: world = t + r x model (the scale is in the pose already).
            const ik::Quat wr        = ik::Normalized(Q(wfm.m_rotation));
            const ik::Vec3 targetMS  = ik::Rotate(ik::Conjugate(wr), targetWS - V(wfm.m_translation));
            const ik::Quat wristRot  = pose.Rotation(w);
            const ik::Vec3 handPoint = pose.Position(w) + ik::Rotate(wristRot, V(arm.m_handOffsetLS) * pose.Scale());
            const ik::Vec3 goal      = pose.Position(w) + (targetMS - handPoint) * fraction;

            const std::array<ik::Vec3, 3> joints{ pose.Position(s), pose.Position(e), pose.Position(w) };
            ik::Chain                     chain = ik::MakeChain(joints);
            const ik::Vec3                axis  = ik::Normalized(ik::Rotate(pose.Rotation(e), V(arm.m_elbowAxisLS)));
            if (!chain.hinges.empty() && ik::Dot(axis, axis) > 0.25f) {
                /// @note The data limits the elbow's interior angle; a hinge limits the bend from straight. The animated
                ///       bend is always allowed, so a pose outside the range does not snap.
                const float    minBend  = std::max(0.0f, kPi - arm.m_maxElbowAngleDegrees * kPi / 180.0f);
                const float    maxBend  = std::min(ik::kDefaultMaxBend, kPi - arm.m_minElbowAngleDegrees * kPi / 180.0f);
                const ik::Vec3 upper    = ik::Normalized(joints[1] - joints[0]);
                const ik::Vec3 lower    = ik::Normalized(joints[2] - joints[1]);
                const float    animated = std::atan2(ik::Dot(axis, ik::Cross(upper, lower)), ik::Dot(upper, lower));
                chain.hinges[0]         = { axis, std::min(minBend, animated), std::max(maxBend, animated) };
            }
            ik::Solve(chain, goal);

            const std::array<ik::Quat, 3> source{ pose.Rotation(s), pose.Rotation(e), wristRot };
            const std::vector<ik::Quat>   aimed = ik::AimRotations(chain, source);
            pose.SetModelRotation(s, aimed[0]);
            TurnSibling(pose, arm.m_shoulderSiblingIndex, source[0], aimed[0]);
            pose.Update();
            pose.SetModelRotation(e, aimed[1]);
            TurnSibling(pose, arm.m_elbowSiblingIndex, source[1], aimed[1]);
            pose.Update();
            /// @note The hand keeps its animated model rotation, as foot IK keeps each foot's.
            pose.SetModelRotation(w, wristRot);
            pose.Update();
            return true;
        }

        void LogOnce(const ::hkbHandIkDriverInfo* info, const ::hkaSkeleton& skeleton)
        {
            static std::mutex                      lock;
            static std::unordered_set<const void*> seen;
            {
                std::scoped_lock guard(lock);
                if (!seen.insert(info).second) return;
            }
            const auto name = [&](::hkInt16 b) {
                const char* n = b >= 0 && b < skeleton.m_bones.getSize() ? skeleton.m_bones[b].m_name.cString() : nullptr;
                return n ? n : "-";
            };
            for (int i = 0; i < info->m_hands.getSize(); ++i) {
                const auto& h = info->m_hands[i];
                LOG_INFO("hand IK: hand {}: {} > {} > {}, elbow {:.0f}..{:.0f} deg", i, name(h.m_shoulderIndex), name(h.m_elbowIndex),
                         name(h.m_wristIndex), h.m_minElbowAngleDegrees, h.m_maxElbowAngleDegrees);
            }
        }

        void OnDoFootIk(DoFootIk::Next next, ::hkbFootIkDriver* driver, const ::hkbContext& context, ::hkbGeneratorOutput& output)
        {
            next(driver, context, output);
            const ::hkbCharacter* character = context.m_character;
            if (!character || !HandIkOn()) return;

            Entry entry;
            {
                Table&           table = Hands();
                std::scoped_lock guard(table.lock);
                auto             it = table.entries.find(character);
                if (it == table.entries.end()) return;
                bool any = false;
                for (HandState& h : it->second.hands) {
                    const float desired = h.refreshed ? h.request.onFraction : 0.0f;
                    h.on                = Fade(h.on, desired, it->second.timestep, h.request.fadeInDuration, h.request.fadeOutDuration);
                    h.refreshed         = false;
                    any                 = any || h.on > 0.0f;
                }
                entry = it->second;
                if (!any) table.entries.erase(it);
            }

            const ::hkbCharacterSetup*   setup    = character->m_setup.val();
            const ::hkbCharacterData*    data     = setup ? setup->m_data.val() : nullptr;
            const ::hkbHandIkDriverInfo* info     = data ? data->m_handIkDriverInfo.val() : nullptr;
            const ::hkaSkeleton*         skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (!info || !skeleton || !output.isValid(::hkbGeneratorOutput::TRACK_WORLD_FROM_MODEL)) return;
            LogOnce(info, *skeleton);

            Pose                   pose(*skeleton, output);
            const ::hkQsTransform& wfm = output.accessWorldFromModel();
            for (int i = 0; i < kMaxHands && i < info->m_hands.getSize(); ++i) {
                const HandState& h = entry.hands[i];
                if (h.on <= 0.0f) continue;
                const float fraction = hky::locomotion::ApplyBlendCurve(
                    static_cast<hky::locomotion::BlendCurve>(static_cast<::hkbBlendCurveUtils::BlendCurve>(info->m_fadeInOutCurve)), h.on);
                SolveArm(pose, info->m_hands[i], wfm, h.request.targetWS, fraction);
            }
        }

        /// @note Early: around CB's foot IK subscriber (Normal), so this runs once foot IK has returned.
        [[maybe_unused]] const bool s_doFootIk = DoFootIk::Subscribe(&OnDoFootIk, hooks::Priority::Early, "HandIk", "hand_ik");

    }  // namespace

    void Submit(const ::hkbCharacter* character, int handIndex, const HandRequest& request, float timestep)
    {
        if (!character || handIndex < 0 || handIndex >= kMaxHands) return;
        Table&           table = Hands();
        std::scoped_lock guard(table.lock);
        Entry&           entry = table.entries[character];
        entry.timestep         = timestep;
        HandState& h           = entry.hands[handIndex];
        h.request              = request;
        h.refreshed            = true;
    }

    bool HandIkOn()
    {
        static const bool on = core::debug::FlagOn("hand_ik");
        return on;
    }

}  // namespace CB::feature::handik
