#include "PCH.h"

#include "features/Hand IK/HandIk.h"
#include "features/Hand IK/HandIkBend.h"

#include "core/debug/Settings.h"

#include <hky/locomotion/Dock.h>
#include <platform/game/AnimationGraph.h>
#include <platform/game/Character.h>
#include <platform/hooks/Override.h>
#include <platform/ik/Fabrik.h>
#include <platform/ik/Math.h>
#include <platform/anim/FloatSlots.h>

#include <Common/Base/hkBase.h>
#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterData.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Driver/FootIk/hkbFootIkDriver.h>
#include <Behavior/Behavior/Driver/HandIk/hkbHandIkDriver.h>
#include <Behavior/Behavior/Driver/HandIk/hkbHandIkDriverInfo.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/HandIkControls/hkbHandIkControlData.h>

#include <PluginLogger.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <mutex>
#include <optional>
#include <span>
#include <chrono>
#include <string>
#include <format>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
        using RootGenerate = hooks::Override<static_cast<void (::hkbBehaviorGraph::*)(const ::hkbContext&, ::hkbGeneratorOutput&, bool, ::hkReal, bool)>(
            &::hkbBehaviorGraph::generate)>;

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
            /// @brief When the post-graph pass (doFootIk) last ran for each character, steady seconds.
            std::unordered_map<const ::hkbCharacter*, double> footIkAt;
        };

        /// @brief Seconds without a doFootIk for a character before its hands are solved in the graph instead.
        constexpr double kFootIkStale = 0.25;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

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
            /// @param scale the world-from-model's scale (the output's own track is not valid inside the graph)
            Pose(const ::hkaSkeleton& skeleton, ::hkbGeneratorOutput& output, float scale) :
                m_parents(skeleton.m_parentIndices), m_out(output.accessPoseLocal()), m_scale(scale)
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

        /// @brief A clip's float track (0 to 1) that lets the player's arm go straight on purpose (a dead hang): the least bend times one less it.
        const platform::anim::FloatSlotId kStraightSlot = platform::anim::AskFloatSlot("HandIkStraight");

        /// @brief `goal` brought within an arm's reach that keeps its elbow bent, from `shoulder`; `upper` and `fore` are the arm's lengths to
        ///        the elbow and on to the point aimed. A goal at the arm's full length leaves it bent `least`; farther ones ease toward a
        ///        reach that keeps 0.94 of that (1 - e^-x over the last gap, as wide as that gap again), so the elbow straightens smoothly to
        ///        about `least` and holds there. The ease's width shrinks with `least` (as its square): toward 0 it goes straight smoothly.
        /// @note  0.94: with the ease as wide as the gap it eases over, the bend at full length is `least` (1 / sqrt(1 + e^-2)).
        ik::Vec3 SoftReach(ik::Vec3 shoulder, ik::Vec3 goal, float upper, float fore, float least)
        {
            if (least <= 1.0e-4f || upper <= 0.0f || fore <= 0.0f) return goal;
            const float full  = upper + fore;
            const float keep  = 0.94f * least;
            const float cap   = std::sqrt(upper * upper + fore * fore + 2.0f * upper * fore * std::cos(keep));
            const float soft  = (std::max)(full - cap, 1.0e-3f);
            const float start = cap - soft;
            const ik::Vec3 way = goal - shoulder;
            const float    d   = ik::Length(way);
            if (d <= start || d < 1.0e-4f) return goal;
            const float to = start + soft * (1.0f - std::exp(-(d - start) / soft));
            return shoulder + way * (to / d);
        }

        /// @brief The least bend for `character` now: the setting's, the player's less by her clip's HandIkStraight.
        float LeastBend(const ::hkbCharacter* character)
        {
            float least = ElbowBend();
            if (const RE::Actor* actor = platform::game::ActorOf(character); actor && actor->IsPlayerRef())
                if (const auto straight = platform::anim::PlayerFloat(kStraightSlot)) least *= 1.0f - std::clamp(*straight, 0.0f, 1.0f);
            return least;
        }

        /// @brief Reaches one arm's wrist `fraction` of the way to `targetWS`, its elbow keeping at least `least` of bend (SoftReach).
        /// @return False when the data's bones are not a chain this pose holds.
        bool SolveArm(Pose& pose, const ::hkbHandIkDriverInfo::Hand& arm, const ::hkQsTransform& wfm, ik::Vec3 targetWS, float fraction, float least)
        {
            const ::hkInt16 s = arm.m_shoulderIndex, e = arm.m_elbowIndex, w = arm.m_wristIndex;
            if (!pose.Valid(s) || !pose.Valid(e) || !pose.Valid(w)) return false;

            /// @note Model space here is the pose's scaled one: world = t + r x model (the scale is in the pose already).
            const ik::Quat wr        = ik::Normalized(Q(wfm.m_rotation));
            const ik::Vec3 targetMS  = ik::Rotate(ik::Conjugate(wr), targetWS - V(wfm.m_translation));
            const ik::Quat wristRot  = pose.Rotation(w);
            const ik::Vec3 handPoint = pose.Position(w) + ik::Rotate(wristRot, V(arm.m_handOffsetLS) * pose.Scale());
            const std::array<ik::Vec3, 3> joints{ pose.Position(s), pose.Position(e), pose.Position(w) };
            /// @note The whole target softened first, then `fraction` of the way to it: a straight animated arm isn't pulled in as it fades in.
            const ik::Vec3 soft = SoftReach(joints[0], targetMS, ik::Length(joints[1] - joints[0]), ik::Length(handPoint - joints[1]), least);
            const ik::Vec3 goal = pose.Position(w) + (soft - handPoint) * fraction;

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

        /// @brief The engine driver's hands (hkbHandIkControlsModifier's non-blendable tracks, world space) brought within a reach that keeps
        ///        the elbow bent (SoftReach, LeastBend): after the collarbone has turned, which moves the shoulder. The driver aims the palm,
        ///        so the forearm's length runs to it (handOffsetLS). Her data lets the elbow go to 180 degrees.
        void SoftenTargets(const ::hkbCharacter& character, ::hkbGeneratorOutput& output)
        {
            const ::hkbCharacterSetup*   setup    = character.m_setup.val();
            const ::hkbCharacterData*    data     = setup ? setup->m_data.val() : nullptr;
            const ::hkbHandIkDriverInfo* info     = data ? data->m_handIkDriverInfo.val() : nullptr;
            const ::hkaSkeleton*         skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (!info || !skeleton || !output.isValid(::hkbGeneratorOutput::TRACK_POSE)) return;
            const float least = LeastBend(&character);
            if (least <= 1.0e-4f) return;
            const ::hkQsTransform& wfm   = output.accessWorldFromModel();
            const ik::Quat         wr    = ik::Normalized(Q(wfm.m_rotation));
            const ik::Vec3         at    = V(wfm.m_translation);
            const float            scale = wfm.m_scale.getQuad().m128_f32[0];
            std::optional<Pose>    pose;
            for (int i = 0; i < 2 && i < info->m_hands.getSize(); ++i) {
                const int track = ::hkbGeneratorOutput::TRACK_HAND_IK_CONTROLS_NON_BLENDABLE_0 + i;
                if (!output.isValid(track) || output.getTrackHeader(track).m_onFraction <= 0.0f) continue;
                auto& c = *static_cast<::hkbHandIkControlData*>(output.getTrackData(track));
                if (!(c.m_transformOnFraction > 0.0f && c.m_transformOnFraction <= 1.0f)) continue;
                const auto&     arm = info->m_hands[i];
                const ::hkInt16 s = arm.m_shoulderIndex, e = arm.m_elbowIndex, w = arm.m_wristIndex;
                if (!pose) pose.emplace(*skeleton, output, scale);
                if (!pose->Valid(s) || !pose->Valid(e) || !pose->Valid(w)) continue;
                const ik::Vec3 palm  = pose->Position(w) + ik::Rotate(pose->Rotation(w), V(arm.m_handOffsetLS) * pose->Scale());
                const ik::Vec3 from  = at + ik::Rotate(wr, pose->Position(s));
                const ik::Vec3 to    = SoftReach(from, V(c.m_targetPosition), ik::Length(pose->Position(e) - pose->Position(s)),
                                                 ik::Length(palm - pose->Position(e)), least);
                c.m_targetPosition.set(to.x, to.y, to.z, 0.0f);
            }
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

        /// @brief Fades `character`'s stated hands and reaches each arm on `output`, the world-from-model `wfm`.
        void SolveHands(const ::hkbCharacter* character, ::hkbGeneratorOutput& output, const ::hkQsTransform& wfm)
        {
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
            if (!info || !skeleton) return;
            LogOnce(info, *skeleton);

            Pose        pose(*skeleton, output, wfm.m_scale.getQuad().m128_f32[0]);
            const float least = LeastBend(character);
            for (int i = 0; i < kMaxHands && i < info->m_hands.getSize(); ++i) {
                const HandState& h = entry.hands[i];
                if (h.on <= 0.0f) continue;
                const float fraction = hky::locomotion::ApplyBlendCurve(
                    static_cast<hky::locomotion::BlendCurve>(static_cast<::hkbBlendCurveUtils::BlendCurve>(info->m_fadeInOutCurve)), h.on);
                SolveArm(pose, info->m_hands[i], wfm, h.request.targetWS, fraction, least);
            }
        }

        /// @brief Runs `context`'s character's own hkbHandIkDriver on the final output, as Havok's hkbHandIkSceneModifier
        ///        would: it solves the hands toward the targets hkbHandIkControlsModifier left in the hand IK tracks.
        /// @note  Skyrim builds the driver (for a character whose data has a handIkDriverInfo) but never runs it: its world
        ///        step runs foot IK and stops. hkbHandIkModifier, the graph-side solve, is Havok's deprecated path.
        /// @brief One hand IK control track made safe to drive: no handle, a sane on-fraction, off when it has no room.
        /// @note  The driver reads the non-blendable copies (17+) and follows a non-null targetHandle (control data +0x30,
        ///        hkbHandle::m_rigidBody at +0x18). A track nothing wrote this frame (TR_Root's side of the gesture blend
        ///        carries no controls) held garbage there and crashed it (2026-12-11). CB's controls never set a handle.
        void CleanHandTrack(::hkbGeneratorOutput& output, int track)
        {
            if (!output.isValid(track)) return;
            ::hkbGeneratorOutput::TrackHeader& h = output.getTrackHeader(track);
            if (h.m_capacity * h.m_elementSizeBytes < 0x38) {
                h.m_onFraction = 0.0f;
                return;
            }
            if (!(h.m_onFraction >= 0.0f && h.m_onFraction <= 1.0f)) h.m_onFraction = 0.0f;
            *reinterpret_cast<void**>(static_cast<char*>(output.getTrackData(track)) + 0x30) = nullptr;
        }

        namespace lc = hky::locomotion;

        struct ArmState {
            std::mutex lock;
            ArmTuning  tune;
            ArmReport  report;
            /// @brief How far each elbow is swung now, radians; gone once the hand is down.
            std::unordered_map<const ::hkbCharacter*, std::array<float, 2>> swing;
        };
        ArmState& ArmsNow()
        {
            static ArmState* state = new ArmState;
            return *state;
        }

        hky::physics::Vec3 P(const ik::Vec3& v) { return { v.x, v.y, v.z }; }
        ik::Vec3           P(const hky::physics::Vec3& v) { return { v.x, v.y, v.z }; }

        /// @brief One hand's control as the driver reads it, in the pose's space.
        struct Reach {
            float    on = 0.0f;
            ik::Vec3 target, normal;
        };

        /// @brief Her arms about a vanilla hand IK drive: the collarbone gives before it, and the elbow swings clear of her body after.
        /// @note  The wrist, the hand and so the palm stay where the driver put them; the turn the elbow's swing gives the arm is shared out
        ///        along the twist bones, so neither the wrist nor the shoulder is wrung.
        class ArmsAround {
        public:
            ArmsAround(const ::hkbContext& context, ::hkbGeneratorOutput& output) : m_character(context.m_character), m_output(output)
            {
                const ::hkbCharacterSetup* setup = m_character->m_setup.val();
                const ::hkbCharacterData*  data  = setup ? setup->m_data.val() : nullptr;
                m_info                           = data ? data->m_handIkDriverInfo.val() : nullptr;
                m_skeleton                       = setup ? setup->m_animationSkeleton.val() : nullptr;
                m_tune                           = Arms();
                if (!m_info || !m_skeleton || !m_tune.on || !output.isValid(::hkbGeneratorOutput::TRACK_POSE)) return;
                const ::hkQsTransform& wfm = output.accessWorldFromModel();
                const ik::Quat         in  = ik::Conjugate(ik::Normalized(Q(wfm.m_rotation)));
                const ik::Vec3         at  = V(wfm.m_translation);
                for (int i = 0; i < 2 && i < m_info->m_hands.getSize(); ++i) {
                    const int track = ::hkbGeneratorOutput::TRACK_HAND_IK_CONTROLS_NON_BLENDABLE_0 + i;
                    if (!output.isValid(track) || output.getTrackHeader(track).m_onFraction <= 0.0f) continue;
                    const auto& c = *static_cast<const ::hkbHandIkControlData*>(output.getTrackData(track));
                    if (!(c.m_transformOnFraction > 0.0f && c.m_transformOnFraction <= 1.0f)) continue;
                    m_reach[i] = { c.m_transformOnFraction, ik::Rotate(in, V(c.m_targetPosition) - at), ik::Rotate(in, V(c.m_targetNormal)) };
                    m_any      = true;
                }
                m_scale = wfm.m_scale.getQuad().m128_f32[0];
            }

            void Before()
            {
                if (!m_any) return;
                Pose pose(*m_skeleton, m_output, m_scale);
                for (int i = 0; i < 2; ++i) {
                    if (m_reach[i].on <= 0.0f) continue;
                    const ::hkInt16 shoulder = m_info->m_hands[i].m_shoulderIndex;
                    if (!pose.Valid(shoulder)) continue;
                    const ::hkInt16 collar = m_skeleton->m_parentIndices[shoulder];
                    if (!pose.Valid(collar) || !Named(collar, "Clavicle")) continue;
                    const lc::CollarTurn turn = lc::TurnCollar(P(pose.Position(collar)), P(pose.Position(shoulder)), P(m_reach[i].target), { 0.0f, 0.0f, 1.0f }, m_tune.arm);
                    const float          angle = turn.angle * Smooth(m_reach[i].on);
                    m_report.collar[i]         = angle * 180.0f / kPi;
                    if (angle <= 1.0e-4f) continue;
                    pose.SetModelRotation(collar, ik::Normalized(ik::AxisAngle(P(turn.axis), angle) * pose.Rotation(collar)));
                    pose.Update();
                }
            }

            void After(float timestep)
            {
                ArmState& s = ArmsNow();
                if (!m_any) {
                    std::scoped_lock lock(s.lock);
                    if (s.swing.erase(m_character) && Hers()) s.report = {};
                    return;
                }
                std::array<float, 2> swing{};
                {
                    std::scoped_lock lock(s.lock);
                    if (const auto it = s.swing.find(m_character); it != s.swing.end()) swing = it->second;
                }
                Pose                                pose(*m_skeleton, m_output, m_scale);
                std::array<hky::physics::Capsule, 8> body{};
                const std::size_t                   parts = Body(pose, body);
                for (int i = 0; i < 2; ++i) {
                    const auto& arm = m_info->m_hands[i < m_info->m_hands.getSize() ? i : 0];
                    if (m_reach[i].on <= 0.0f || !parts || !pose.Valid(arm.m_shoulderIndex) || !pose.Valid(arm.m_elbowIndex) || !pose.Valid(arm.m_wristIndex)) {
                        swing[i] = 0.0f;
                        continue;
                    }
                    const ::hkInt16   w = arm.m_wristIndex;
                    const lc::ArmPose now{ P(pose.Position(arm.m_shoulderIndex)), P(pose.Position(arm.m_elbowIndex)), P(pose.Position(w)),
                                           P(pose.Position(w) + ik::Rotate(pose.Rotation(w), V(arm.m_handOffsetLS) * pose.Scale())) };
                    std::optional<lc::ArmWall> wall;
                    const ik::Vec3             n = m_reach[i].normal;
                    if (ik::Length(n) > 0.5f && std::fabs(n.z) < 0.5f) wall = lc::ArmWall{ P(m_reach[i].target), P(ik::Normalized(n)) };
                    const std::span<const hky::physics::Capsule> parted(body.data(), parts);
                    const lc::ArmSwing                           to = lc::SwingClear(now, parted, wall, swing[i], m_tune.arm);
                    swing[i]                                        = lc::FollowSwing(swing[i], to.angle, timestep, m_tune.arm);
                    const float angle                               = swing[i] * Smooth(m_reach[i].on);
                    if (std::fabs(angle) > 1.0e-3f) Swing(pose, arm, angle);
                    m_report.before[i] = lc::ArmDepth(now, parted);
                    m_report.depth[i]  = lc::ArmDepth(lc::Swung(now, angle), parted);
                    m_report.swing[i]  = angle * 180.0f / kPi;
                }
                std::scoped_lock lock(s.lock);
                s.swing[m_character] = swing;
                if (Hers()) s.report = m_report;
            }

        private:
            /// @note The report is of the player's arms: others hang too.
            [[nodiscard]] bool Hers() const
            {
                const RE::Actor* actor = platform::game::ActorOf(m_character);
                return actor && actor->IsPlayerRef();
            }
            static float Smooth(float u) { return u * u * (3.0f - 2.0f * u); }
            const char*  Name(::hkInt16 b) const
            {
                const char* n = b >= 0 && b < m_skeleton->m_bones.getSize() ? m_skeleton->m_bones[b].m_name.cString() : nullptr;
                return n ? n : "";
            }
            bool Named(::hkInt16 b, const char* part) const { return std::strstr(Name(b), part) != nullptr; }

            /// @brief Her body's capsules in the pose; none on a skeleton without them all.
            std::size_t Body(const Pose& pose, std::array<hky::physics::Capsule, 8>& out) const
            {
                std::size_t n = 0;
                for (const lc::BodyPart& part : lc::BodyParts()) {
                    for (::hkInt16 b = 0; b < m_skeleton->m_bones.getSize() && n < out.size(); ++b) {
                        if (!pose.Valid(b) || std::strcmp(Name(b), part.bone) != 0) continue;
                        const auto at = [&](const hky::physics::Vec3& v) { return P(pose.Position(b) + ik::Rotate(pose.Rotation(b), P(v) * pose.Scale())); };
                        out[n++]      = { at(part.shape.a), at(part.shape.b), part.shape.radius * pose.Scale() * m_tune.body };
                        break;
                    }
                }
                return n == lc::BodyParts().size() ? n : 0;
            }

            /// @brief How far `turn` rolls a bone that points along `axis` about itself.
            static float Roll(const ik::Quat& turn, ik::Vec3 axis)
            {
                const ik::Quat still = ik::ShortestArc(axis, ik::Rotate(turn, axis));
                const ik::Quat roll  = ik::Conjugate(still) * turn;
                float          angle = 2.0f * std::atan2(ik::Dot({ roll.x, roll.y, roll.z }, axis), roll.w);
                return angle > kPi ? angle - 2.0f * kPi : angle < -kPi ? angle + 2.0f * kPi : angle;
            }

            /// @brief Turns back the twist bones of `bone` by as much of `roll` as `share` says at each one's place along it (0 to 1).
            /// @param along the bone's length, in its own frame, to its joint
            template <typename Share>
            void Unroll(Pose& pose, ::hkInt16 bone, ik::Vec3 along, float roll, Share share) const
            {
                const float    length = ik::Length(along);
                const ik::Vec3 axis   = ik::Normalized(along);
                if (length < 1.0f) return;
                const ik::Quat rot = pose.Rotation(bone);
                const ik::Vec3 at  = pose.Position(bone);
                for (::hkInt16 b = static_cast<::hkInt16>(bone + 1); b < m_skeleton->m_bones.getSize(); ++b) {
                    if (!pose.Valid(b) || !Named(b, "Twist")) continue;
                    const ::hkInt16 parent = m_skeleton->m_parentIndices[b];
                    if (parent != bone && !(parent > bone && m_skeleton->m_parentIndices[parent] == bone && Named(parent, "Twist"))) continue;
                    const float    u    = std::clamp(ik::Dot(ik::Rotate(ik::Conjugate(rot), pose.Position(b) - at), axis) / length, 0.0f, 1.0f);
                    const ik::Vec3 line = ik::Rotate(rot, axis);
                    m_turned.push_back({ b, ik::Normalized(ik::AxisAngle(line, -roll * share(u)) * pose.Rotation(b)) });
                }
                /// @note All worked out from the pose as it was, then set parents first: a twist bone on another keeps its own share.
                for (const auto& [b, r] : m_turned) {
                    pose.SetModelRotation(b, r);
                    pose.Update();
                }
                m_turned.clear();
            }

            void Swing(Pose& pose, const ::hkbHandIkDriverInfo::Hand& arm, float angle) const
            {
                const ::hkInt16 s = arm.m_shoulderIndex, e = arm.m_elbowIndex, w = arm.m_wristIndex;
                const ik::Vec3  line = pose.Position(w) - pose.Position(s);
                if (ik::Length(line) < 1.0f) return;
                const ik::Quat turn  = ik::AxisAngle(ik::Normalized(line), angle), hand = pose.Rotation(w), upper = pose.Rotation(s), fore = pose.Rotation(e);
                const ik::Vec3 toElbow = pose.Position(e) - pose.Position(s), toWrist = pose.Position(w) - pose.Position(e);
                const float    upperRoll = Roll(turn, ik::Normalized(toElbow)), foreRoll = Roll(turn, ik::Normalized(toWrist));
                pose.SetModelRotation(s, ik::Normalized(turn * upper));
                pose.Update();
                pose.SetModelRotation(e, ik::Normalized(turn * fore));
                pose.Update();
                pose.SetModelRotation(w, hand);
                pose.Update();
                Unroll(pose, s, ik::Rotate(ik::Conjugate(upper), toElbow), upperRoll, [](float u) { return 1.0f - u; });
                Unroll(pose, e, ik::Rotate(ik::Conjugate(fore), toWrist), foreRoll, [](float u) { return u; });
            }

            const ::hkbCharacter*        m_character;
            ::hkbGeneratorOutput&        m_output;
            const ::hkbHandIkDriverInfo* m_info     = nullptr;
            const ::hkaSkeleton*         m_skeleton = nullptr;
            ArmTuning                    m_tune;
            std::array<Reach, 2>         m_reach{};
            ArmReport                    m_report;
            float                        m_scale = 1.0f;
            bool                         m_any   = false;
            mutable std::vector<std::pair<::hkInt16, ik::Quat>> m_turned;
        };

        void DriveHands(const ::hkbContext& context, ::hkbGeneratorOutput& output)
        {
            ::hkbCharacter*    character = context.m_character;
            ::hkbHandIkDriver* hands     = character ? character->m_handIkDriver.val() : nullptr;
            if (!hands || !output.isValid(::hkbGeneratorOutput::TRACK_WORLD_FROM_MODEL)) return;
            float timestep = 1.0f / 60.0f;
            {
                static std::mutex                                     lock;
                static std::unordered_map<const ::hkbCharacter*, double> last;
                std::scoped_lock                                      guard(lock);
                const double                                          now = Now();
                auto [it, first]                                          = last.try_emplace(character, now);
                if (!first) timestep = static_cast<float>(std::clamp(now - it->second, 0.0, 0.1));
                it->second = now;
            }
            for (int i = 0; i < 4; ++i) {
                CleanHandTrack(output, ::hkbGeneratorOutput::TRACK_HAND_IK_CONTROLS_0 + i);
                CleanHandTrack(output, ::hkbGeneratorOutput::TRACK_HAND_IK_CONTROLS_NON_BLENDABLE_0 + i);
            }
            ArmsAround arms(context, output);
            arms.Before();
            SoftenTargets(*character, output);
            hands->drive(context, output, timestep, false);
            arms.After(timestep);
            static std::atomic<bool> logged{ false };
            if (!logged.exchange(true)) LOG_INFO("hand IK: the vanilla hand IK driver runs after foot IK (character {})", static_cast<const void*>(character));
        }

        void OnDoFootIk(DoFootIk::Next next, ::hkbFootIkDriver* driver, const ::hkbContext& context, ::hkbGeneratorOutput& output)
        {
            next(driver, context, output);
            DriveHands(context, output);
            const ::hkbCharacter* character = context.m_character;
            if (!character) return;
            {
                Table&           table = Hands();
                std::scoped_lock guard(table.lock);
                table.footIkAt[character] = Now();
            }
            if (!output.isValid(::hkbGeneratorOutput::TRACK_WORLD_FROM_MODEL)) return;
            SolveHands(character, output, output.accessWorldFromModel());
        }

        /// @brief The hands on a frame with no foot IK pass to ride: at the end of the character's root graph's generate, on the output the
        ///        engine then copies out.
        /// @note  The game asks for foot IK only while she stands, so without this a hand let go the moment she took a step. The pose's own
        ///        world-from-model is the last frame's plus the clip's motion; the driver wants where she is drawn (the same copy
        ///        BShkbAnimationGraph_ApplyOutputWorldFromModel makes before its foot IK), so it is lent for the call.
        void OnRootGenerate(RootGenerate::Next next, ::hkbBehaviorGraph* self, const ::hkbContext& context, ::hkbGeneratorOutput& output,
                            bool setCharacterPose, ::hkReal timeOffset, bool doUpdateActiveNodesFirst)
        {
            next(self, context, output, setCharacterPose, timeOffset, doUpdateActiveNodesFirst);
            ::hkbCharacter* character = context.m_character;
            if (!character || !character->m_handIkDriver.val() || character->m_behaviorGraph.val() != self || !character->m_worldFromModel) return;
            if (platform::game::WantsFootIk(character) || !output.isValid(::hkbGeneratorOutput::TRACK_WORLD_FROM_MODEL)) return;
            const ::hkQsTransform own    = output.accessWorldFromModel();
            output.accessWorldFromModel() = *character->m_worldFromModel;
            DriveHands(context, output);
            output.accessWorldFromModel() = own;
            static std::atomic<bool> logged{ false };
            if (!logged.exchange(true)) LOG_INFO("hand IK: the hands are driven in the graph while the game asks for no foot IK");
        }

        [[maybe_unused]] const bool s_rootGenerate = RootGenerate::Subscribe(&OnRootGenerate, hooks::Priority::Early, "HandIk");

        /// @note Early: around CB's foot IK subscriber (Normal), so this runs once foot IK has returned.
        [[maybe_unused]] const bool s_doFootIk = DoFootIk::Subscribe(&OnDoFootIk, hooks::Priority::Early, "HandIk");

    }  // namespace

    ArmTuning Arms()
    {
        ArmState&        s = ArmsNow();
        std::scoped_lock lock(s.lock);
        return s.tune;
    }

    void SetArms(const ArmTuning& t)
    {
        ArmState&        s = ArmsNow();
        std::scoped_lock lock(s.lock);
        s.tune = t;
    }

    ArmReport LastArms()
    {
        ArmState&        s = ArmsNow();
        std::scoped_lock lock(s.lock);
        return s.report;
    }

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

    void SolveInGraph(const ::hkbCharacter* character, ::hkbGeneratorOutput& output)
    {
        if (!character || !character->m_worldFromModel) return;
        {
            Table&           table = Hands();
            std::scoped_lock guard(table.lock);
            const auto       seen = table.footIkAt.find(character);
            if (seen != table.footIkAt.end() && Now() - seen->second < kFootIkStale) return;
            if (!table.entries.count(character)) return;
        }
        static std::mutex                             logLock;
        static std::unordered_set<const void*>        logged;
        {
            std::scoped_lock guard(logLock);
            if (logged.insert(character).second)
                LOG_INFO("hand IK: no post-graph foot IK pass for character {} - its hands are solved in the graph", static_cast<const void*>(character));
        }
        SolveHands(character, output, *character->m_worldFromModel);
    }

}  // namespace CB::feature::handik
