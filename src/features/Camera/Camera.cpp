#include "PCH.h"

#include "Camera.h"
#include "CameraRig.h"
#include "CameraLock.h"
#include "CameraRules.h"
#include "CameraTracks.h"
#include "CameraZoom.h"
#include "TargetMarkers.h"
#include "TrackSmoothing.h"

#include "features/Advanced Controller/CharDragon.h"
#include "features/Advanced Controller/CharLoad.h"
#include "features/Advanced Controller/CharSweep.h"

#include <Common/Base/Types/Geometry/Aabb/hkAabb.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>
#include <Physics/Collide/Shape/hkpShape.h>
#include <core/debug/Settings.h>
#include <platform/game/Camera.h>
#include <platform/hooks/CallSite.h>
#include <platform/hooks/VirtualSlot.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <mutex>
#include <utility>
#include <vector>

/// @file
/// @brief CB drives the third-person camera (bCamera) through two slots of ThirdPersonState's vtable, for the player's
///        cameraStates[kThirdPerson] object only, and aims the crosshair pick along it (one call site). Riding keeps
///        third person current: the Mounted component frames the rider instead of vanilla's HorseCameraState.
/// @note Vanilla's Update still runs, wrapped: it reads the look and zoom input, switches the player's model, eases the
///       zoom, the shoulder dolly and the pitch zoom, applies camera shake and the Camera Control bone's image-space
///       modifiers, and switches to first person on a full zoom-in. Around it CB owns the camera's yaw and pitch (kept
///       in world space and handed to vanilla as the free-rotation offset) and replaces the position with its rig.
/// @note The same class also serves kAnimated (killcams, applyOffsets off), which passes through untouched; Horse,
///       Bleedout and Dragon have their own vtables.

namespace CB::feature::camera {

    namespace {

        namespace hooks = platform::hooks;
        using Clock     = std::chrono::steady_clock;

        /// @warning Indices go through the three-argument REL::Relocate(se, ae, vr): the two-argument form is
        ///          (seAndVR, ae), and (0x3, 0x4) once hooked GetRotation and UpdateRotation on AE.
        struct UpdateSlot {
            static constexpr const char* name = "ThirdPersonState::Update";
            static REL::VariantID        Table() { return RE::VTABLE_ThirdPersonState[0]; }
            static std::size_t           Index() { return REL::Relocate<std::size_t>(0x3, 0x3, 0x4); }
        };
        struct FreeRotationSlot {
            static constexpr const char* name = "ThirdPersonState::SetFreeRotationMode";
            static REL::VariantID        Table() { return RE::VTABLE_ThirdPersonState[0]; }
            static std::size_t           Index() { return REL::Relocate<std::size_t>(0xD, 0xD, 0xE); }
        };
        struct EndSlot {
            static constexpr const char* name = "ThirdPersonState::End";
            static REL::VariantID        Table() { return RE::VTABLE_ThirdPersonState[0]; }
            static std::size_t           Index() { return REL::Relocate<std::size_t>(0x2, 0x2, 0x2); }
        };
        using Update       = hooks::VirtualSlot<UpdateSlot, void(RE::ThirdPersonState*, RE::BSTSmartPointer<RE::TESCameraState>*)>;
        using FreeRotation = hooks::VirtualSlot<FreeRotationSlot, void(RE::ThirdPersonState*, bool)>;
        using End          = hooks::VirtualSlot<EndSlot, void(RE::ThirdPersonState*)>;

        constexpr float  kPi       = 3.14159265f;
        constexpr float  kTwoPi    = 6.2831853f;
        constexpr float  kMaxPitch = 1.5707964f;  ///< vanilla's body pitch limit (Actor::ModifyRotationX)
        constexpr double kStale    = 0.25;        ///< seconds without a camera frame before the yaw stops being handed out
        constexpr const char* kBodyNode = "NPC COM [COM ]";  ///< exact: the trailing space is the skeleton's

        float WrapPi(float a)
        {
            a = std::fmod(a + kPi, kTwoPi);
            if (a < 0.0f) a += kTwoPi;
            return a - kPi;
        }

        float Wrap2Pi(float a)
        {
            a = std::fmod(a, kTwoPi);
            return a < 0.0f ? a + kTwoPi : a;
        }

        /// @note Whether a rival camera mod (True Directional Movement, SmoothCam) is loaded is the compatibility registry's
        ///       call (config/compat): it forces the `camera` flag off before the hooks attach, so none of this runs.
        bool Enabled()
        {
            static const bool on = [] {
                if (REL::Module::IsVR()) {
                    LOG_WARN("camera: VR is not supported - vanilla's camera stays");
                    return false;
                }
                LOG_INFO("camera: CB drives the third-person camera");
                return true;
            }();
            return on;
        }

        bool Owns(const RE::TESCameraState* state)
        {
            const auto* camera = RE::PlayerCamera::GetSingleton();
            return state && camera && Enabled() && camera->GetRuntimeData().cameraStates[RE::CameraState::kThirdPerson].get() == state;
        }

        RE::ThirdPersonState* HorseState(RE::PlayerCamera* camera)
        {
            return static_cast<RE::ThirdPersonState*>(camera->GetRuntimeData().cameraStates[RE::CameraState::kMount].get());
        }

        /// @brief CB kept third person current through the mount (OnMountPush) and owes vanilla's mount end.
        std::atomic<bool> g_mountTaken{ false };

        /// @brief How far above `actor`'s root vanilla's camera pivots on it; 0 where the function is not pinned.
        float CameraHeight(RE::Actor* actor)
        {
            return hooks::engine::Available(hooks::engine::Actor_GetCameraHeight) ? platform::game::Actor_GetCameraHeight(actor) : 0.0f;
        }

        /// @brief What ExitMountCamera does when the horse state is current, less what CB's camera keeps: the pop, the
        ///        retarget, the freeRotation reset and the transition blend.
        void ReleaseMount(RE::PlayerCamera* camera, const char* why)
        {
            if (hooks::engine::Available(hooks::engine::HUDData_GenerateHUDMessage)) platform::game::HUDData_GenerateHUDMessage("HorseMode", false);
            if (auto* horse = HorseState(camera)) {
                RE::RefHandle none = 0;
                horse->SetCameraHandle(none);
            }
            LOG_INFO("camera: mount ended ({}) - Mounted component easing out", why);
        }

        float IniFloat(std::string_view name, float def)
        {
            if (auto* ini = RE::INISettingCollection::GetSingleton())
                if (auto* s = ini->GetSetting(name)) return s->GetFloat();
            if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton())
                if (auto* s = prefs->GetSetting(name)) return s->GetFloat();
            return def;
        }

        /// @brief The built-in profile: vanilla's look rate and boom lengths, so the default camera feels and frames
        ///        like vanilla's.
        const rig::Profile& DefaultProfile()
        {
            static const rig::Profile profile = [] {
                rig::Profile p;
                p.orientation.speed = IniFloat("fFreeRotationSpeed:Camera", 3.0f);
                p.boom.minDistance  = IniFloat("fVanityModeMinDist:Camera", 155.0f);
                p.boom.maxDistance  = IniFloat("fVanityModeMaxDist:Camera", 600.0f);
                p.collision.passThin = !core::debug::On("camera.collide-thin");
                p.probes.enabled     = !core::debug::On("camera.no-probes");
                LOG_INFO("camera: profile '{}' - look rate {:.2f}, boom {:.0f}..{:.0f}, anchor lag xy {:.2f} s / z {:.2f} s, collision radius {:.0f}",
                         p.name, p.orientation.speed, p.boom.minDistance, p.boom.maxDistance, p.anchor.halflifeXY, p.anchor.halflifeZ,
                         p.collision.radius);
                return p;
            }();
            return profile;
        }

        /// @brief The camera's own state, under g_lock (the update and ControlYaw's readers never share more than the
        ///        atomics below; the lock guards against a second caller of the state's Update).
        struct Live {
            rig::OrientationState view;
            rig::State            rig;
            rig::EaseState        mounted;
            rig::Vec3             mountShoulder;
            bool                  mountShoulderInit = false;
            RE::ActorHandle       mount;       ///< the last mount CB framed; kept through the ease out
            rig::Vec3             mountPivot;  ///< its last pivot, for when its 3D is gone
            rig::EaseState        body;        ///< how far the rider's pivot follows the body rather than the root
            rig::Vec3             comOffset;   ///< the body (NPC COM) from the on-foot pivot, measured on foot
            int                   mountDiags = 0;
            Clock::time_point     lastMountDiag{};
            bool                  comInit = false;
            bool                  seeded = false;
            int                   seeds  = 0;
            float                 fovBase  = 0.0f;    ///< the world FOV before a camera rule or track took it
            bool                  fovOwned = false;   ///< a camera rule or track holds the world FOV
            bool                  zoomInit   = false;
            bool                  zoomPinned = false;   ///< vanilla's zoom offset was pinned last frame: what moved it since is the wheel
            float                 zoom       = 0.0f;    ///< the boom's length shown, game units (the pitch zoom left out)
            float                 zoomGoal   = 0.0f;    ///< where the zoom is heading
            /// @brief A combatant being framed: its point, its weight easing in while it is a candidate the anchor can see.
            struct Framed {
                RE::ActorHandle  actor;
                rig::FramePoint  point;
                bool             candidate = false;
                bool             visible   = false;
            };
            std::vector<Framed>   framed;
            rig::Vec3             fightCentre;            ///< last frame's weighted centre of the framed combatants
            float                 fightWeight  = 0.0f;    ///< and their summed weight
            float                 nudge        = 0.0f;    ///< the look stick's offset from facing the fight, radians
            bool                  blocking     = false;   ///< last frame held the block recenter (BlockFacing)
            float                 blockYaw     = 0.0f;    ///< the yaw the blocking body faces, turned by the look stick
            float                 framingExtra = 0.0f;    ///< the boom length the framing adds over the zoom, eased
            /// @brief The climb as a framing source (CharDragon.h, Framing): its weight eased in and out, and the bone she holds by as it
            ///        was last frame, to carry the anchor with the dragon.
            float                 climbWeight = 0.0f;
            const void*           climbBone   = nullptr;
            rig::Vec3             climbLast;
            /// @brief The climb's facing (CharDragon.h, Goal): its weight eased in and out, the way to the goal in the dragon's own frame
            ///        (smoothed there), the yaw and pitch that gives, and the look stick's nudge off them.
            float                 faceWeight = 0.0f;
            rig::Vec3             goalLocal;
            bool                  goalInit  = false;
            float                 goalYaw   = 0.0f, goalPitch = 0.0f;
            float                 faceNudgeYaw = 0.0f, faceNudgePitch = 0.0f;
            bool                  faceTold  = false;
            int                   diags  = 0;
            Clock::time_point     last{};
            Clock::time_point     lastDiag{};
        };
        Live       g_live;
        std::mutex g_lock;

        /// @pre `g_lock` held.
        void ReleaseFov(RE::PlayerCamera& camera, Live& l)
        {
            if (std::exchange(l.fovOwned, false)) camera.GetRuntimeData2().worldFOV = l.fovBase;
        }

        /// @brief What ControlYaw hands out, stamped with the camera frame that wrote it.
        std::atomic<float>  g_yaw{ 0.0f };
        std::atomic<float>  g_pitch{ 0.0f };   ///< ControlPitch's, written with g_yaw
        std::atomic<double> g_at{ -1.0e9 };
        /// @brief What BlockFacing hands out, written with g_yaw.
        std::atomic<float>  g_blockYaw{ 0.0f };
        std::atomic<bool>   g_blockOn{ false };

        /// @brief settings.ini [Camera] bBlockRecenter (default on): while blocking, the camera eases in behind the body
        ///        and the look stick turns the body, instead of the body turning to face the camera.
        bool BlockRecenter()
        {
            static const bool on = [] {
                const std::string text = core::debug::Value("Camera", "bBlockRecenter");
                const bool        v    = !(text == "false" || text == "0");
                LOG_INFO("camera: block recenter {} (settings.ini [Camera] bBlockRecenter)", v ? "on" : "off");
                return v;
            }();
            return on;
        }

        /// @brief Eases `view`'s yaw toward `goal` with the facing half-life: the recenter the lock and the block share.
        void EaseYawTo(rig::OrientationState& view, float goal, float dt)
        {
            constexpr float kFaceHalflife = 0.35f;
            const float     k             = dt > 0.0f ? 1.0f - std::exp(-0.6931472f * dt / kFaceHalflife) : 0.0f;
            view.yaw                      = Wrap2Pi(view.yaw + WrapPi(goal - view.yaw) * k);
        }

        /// @brief Eases `view`'s pitch toward `goal` with the same half-life.
        void EasePitchTo(rig::OrientationState& view, float goal, float dt)
        {
            constexpr float kFaceHalflife = 0.35f;
            const float     k             = dt > 0.0f ? 1.0f - std::exp(-0.6931472f * dt / kFaceHalflife) : 0.0f;
            view.pitch += (goal - view.pitch) * k;
        }

        /// @brief The climb's goal as a yaw and pitch for the view, from where she is (`her`): the way to it is taken into the dragon's own
        ///        frame (its 3D root), smoothed there and turned back into the world, so the dragon's own turning passes straight through and a
        ///        bone's flap or a bank only slowly. Nearly straight above or below, the last yaw stays (no spin about the vertical).
        void StepClimbGoal(Live& l, const CB::feature::controller::dragon::Frame& f, const RE::NiPoint3& her, float dt)
        {
            using Goal = CB::feature::controller::dragon::Goal;
            const RE::NiPoint3& head  = f.head->world.translate;
            const RE::NiPoint3& spine = f.spine->world.translate;
            const RE::NiPoint3  way   = f.goal == Goal::Forward ? head - spine : f.goal == Goal::Head ? head - her : spine - her;
            if (way.Length() < 1.0f) return;
            const RE::NiMatrix3& r     = f.body->world.rotate;
            RE::NiPoint3         local = r.Transpose() * way;
            local.Unitize();
            constexpr float kGoalHalflife = 0.25f;
            if (!l.goalInit) l.goalLocal = { local.x, local.y, local.z }, l.goalInit = true;
            else
                l.goalLocal = { rig::Damp(l.goalLocal.x, local.x, kGoalHalflife, dt), rig::Damp(l.goalLocal.y, local.y, kGoalHalflife, dt),
                                rig::Damp(l.goalLocal.z, local.z, kGoalHalflife, dt) };
            RE::NiPoint3 w = r * RE::NiPoint3(l.goalLocal.x, l.goalLocal.y, l.goalLocal.z);
            const float  len   = w.Length();
            const float  level = std::hypot(w.x, w.y);
            if (len < 1.0e-4f) return;
            constexpr float kLevelLeast = 0.25f;   ///< under this share level (some 75 degrees off it) the yaw stays
            constexpr float kPitchMost  = 1.2f;    ///< inside the camera's own limit (kMaxPitch): never straight up or down
            if (level > kLevelLeast * len) l.goalYaw = Wrap2Pi(std::atan2(w.x, w.y));
            l.goalPitch = std::clamp(-std::atan2(w.z, level), -kPitchMost, kPitchMost);
        }

        double Seconds(Clock::time_point t) { return std::chrono::duration<double>(t.time_since_epoch()).count(); }

        /// @brief What the boom's ray met.
        struct Cast {
            float clear = 1.0f;  ///< the share of the ray that is clear (1 = nothing hit)
            int   layer = -1;    ///< the hit's collision layer (COL_LAYER), -1 without a hit
            bool  thin  = false; ///< the hit is a thin object
        };


        constexpr std::uint64_t LayerBit(RE::COL_LAYER layer) { return 1ull << static_cast<unsigned>(layer); }

        /// @brief Layers the camera passes through: bodies and what they drop. Vanilla's caster skips the living ones
        ///        (0x14054f720) and stops on debris, weapons and corpses; CB's does not.
        constexpr std::uint64_t kPassLayers = LayerBit(RE::COL_LAYER::kCharController) | LayerBit(RE::COL_LAYER::kBiped) |
                                              LayerBit(RE::COL_LAYER::kBipedNoCC) | LayerBit(RE::COL_LAYER::kDeadBip) |
                                              LayerBit(RE::COL_LAYER::kWeapon) | LayerBit(RE::COL_LAYER::kDebrisSmall) |
                                              LayerBit(RE::COL_LAYER::kDebrisLarge) | LayerBit(RE::COL_LAYER::kShellCasting) |
                                              LayerBit(RE::COL_LAYER::kCollisionBox);

        /// @note The trees layer, or bounds whose second-largest extent is small: a pole or a railing qualifies, a wall
        ///       (long and tall) does not however thin it is. World AABBs overestimate a tilted object, which then stays
        ///       solid: the safe side. The shape's getAabb is vtable slot 7 (see CharGround.cpp).
        bool IsThin(const ::hkpCollidable* body, float widthHavok)
        {
            const unsigned layer = body->getCollisionFilterInfo() & 0x7f;
            if (layer == static_cast<unsigned>(RE::COL_LAYER::kTrees)) return true;
            if (layer == static_cast<unsigned>(RE::COL_LAYER::kTerrain) || layer == static_cast<unsigned>(RE::COL_LAYER::kGround)) return false;
            const ::hkpShape* shape = body->getShape();
            if (!shape || !body->m_motion) return false;
            ::hkAabb aabb;
            using Fn      = void (*)(const ::hkpShape*, const ::hkTransform&, float, ::hkAabb&);
            const auto fn = reinterpret_cast<Fn>((*reinterpret_cast<void* const* const*>(shape))[7]);
            fn(shape, body->getTransform(), 0.0f, aabb);
            float e[3] = { aabb.m_max(0) - aabb.m_min(0), aabb.m_max(1) - aabb.m_min(1), aabb.m_max(2) - aabb.m_min(2) };
            std::sort(e, e + 3);
            return e[1] < widthHavok;
        }

        struct ThinFilter {
            float widthHavok  = 0.0f;
            float thinFrom    = 1.0f;  ///< a thin hit counts only between these shares of the path: where the eye sits
            float thinTo      = 0.0f;
            bool  sawThinBest = false;
        };

        platform::physics::QueryTag kBoomTag{ "camera.boom" };
        platform::physics::QueryTag kCasterTag{ "camera.caster" };

        /// @note A thin hit counts only where the eye would sit in it.
        bool AcceptHit(void* user, const hky::physics::Hit& hit)
        {
            auto&       f    = *static_cast<ThinFilter*>(user);
            const auto* body = reinterpret_cast<const ::hkpCollidable*>(hit.userData);
            const bool  thin = body && IsThin(body, f.widthHavok);
            if (thin && (hit.fraction < f.thinFrom || hit.fraction > f.thinTo)) return false;
            f.sawThinBest = thin;
            return true;
        }

        /// @brief Sweeps vanilla's camera sphere (PlayerCamera+0x120's phantom) from `from` to `to`, without moving it.
        /// @note Vanilla sets the sphere's radius on this same chain before each cast (0x14054f720), so writing it here
        ///       is safe: ApplyCameraCaster sets its own again.
        /// @param thinFrom,thinTo the shares of the path where a thin object counts; the defaults never.
        Cast SweepBoom(RE::PlayerCharacter* player, RE::PlayerCamera* camera, const rig::CollisionParams& p, float radius, rig::Vec3 from, rig::Vec3 to,
                       float thinFrom = 1.0f, float thinTo = 0.0f)
        {
            auto* cell   = player->GetParentCell();
            auto* world  = cell ? cell->GetbhkWorld() : nullptr;
            auto* caster = camera->GetRuntimeData().unk120;
            auto* bhk    = caster ? caster->unk00.get() : nullptr;
            /// @note bhkRefObject's referenced Havok object, +0x10 (0x14054f720 reads it so).
            auto* object = bhk ? *reinterpret_cast<void* const*>(reinterpret_cast<const std::uint8_t*>(bhk) + 0x10) : nullptr;
            if (!world || !object) return {};
            const float s      = RE::bhkWorld::GetWorldScale();
            const float length = rig::Length(to - from);
            if (length <= 1.0e-3f) return {};
            const auto* collidable = reinterpret_cast<const ::hkpCollidable*>(reinterpret_cast<const std::uint8_t*>(object) + 0x20);
            const auto* wrapper    = reinterpret_cast<const std::uint8_t*>(collidable->getShape());
            const auto* child      = wrapper ? *reinterpret_cast<const std::uint8_t* const*>(wrapper + 0x10) : nullptr;
            auto*       sphere     = child ? *reinterpret_cast<std::uint8_t* const*>(child + 0x10) : nullptr;
            if (!sphere) return {};
            *reinterpret_cast<float*>(sphere + 0x20) = radius * s;

            ThinFilter filter{ p.thinWidth * s, thinFrom, thinTo };
            const controller::HitFilter hitFilter{ &AcceptHit, &filter };
            ::hkVector4 start, end;
            start.set(from.x * s, from.y * s, from.z * s, 0.0f);
            end.set(to.x * s, to.y * s, to.z * s, 0.0f);
            const controller::SweepHit hit = controller::SweepFrom(kBoomTag, reinterpret_cast<::bhkWorld*>(world), collidable, start, end, 0.0f, 2.0f,
                                                                   kPassLayers, p.passThin ? &hitFilter : nullptr);
            if (!hit.hit) return {};
            return { std::clamp(hit.fraction, 0.0f, 1.0f), hit.body ? static_cast<int>(hit.body->getCollisionFilterInfo() & 0x7f) : -1,
                     p.passThin && filter.sawThinBest };
        }

        /// @brief Vanilla's own Update is inside OnUpdate: its caster call is skipped there (OnVanillaCaster).
        thread_local bool t_inOwnedUpdate = false;

        void OnUpdate(Update::Next next, RE::ThirdPersonState* tps, RE::BSTSmartPointer<RE::TESCameraState>* nextState)
        {
            auto* player   = RE::PlayerCharacter::GetSingleton();
            auto* camera   = RE::PlayerCamera::GetSingleton();
            auto* controls = RE::PlayerControls::GetSingleton();
            if (!player || !controls || !Owns(tps)) return next(tps, nextState);
            namespace ctl = controller;
            ctl::CountLoad(ctl::LoadCounter::CameraUpdates);
            const ctl::LoadScope timed(ctl::LoadCounter::CameraMicros);

            std::scoped_lock    lock(g_lock);
            Live&               l       = g_live;
            const rig::Profile& profile = DefaultProfile();
            const auto          now     = Clock::now();
            const float         heading = player->GetHeading(false);
            float               dt      = static_cast<float>(std::chrono::duration<double>(now - l.last).count());

            /// @note A load or a teleport can end the ride without the dismount's StopHorseCamera.
            const auto sit = player->AsActorState()->GetSitSleepState();
            if (g_mountTaken.load(std::memory_order_relaxed) && sit == RE::SIT_SLEEP_STATE::kNormal && !player->IsOnMount() &&
                g_mountTaken.exchange(false))
                ReleaseMount(camera, "no longer riding");
            /// @note Eases in from the mount's start (its paired clip plays meanwhile) and out from the dismount's.
            const float mountTarget = g_mountTaken.load(std::memory_order_relaxed) && sit != RE::SIT_SLEEP_STATE::kWantToStand ? 1.0f : 0.0f;
            /// @note Through the mount and dismount clips the rider's root stays put (on the ground mounting, on the
            ///       saddle dismounting, until the clip ends and the rider is moved to the body), so the rider's pivot
            ///       follows the body meanwhile.
            const bool  clip       = g_mountTaken.load(std::memory_order_relaxed) &&
                              (sit == RE::SIT_SLEEP_STATE::kWantToSit || sit == RE::SIT_SLEEP_STATE::kWaitingForSitAnim ||
                               sit == RE::SIT_SLEEP_STATE::kWantToStand);
            const float bodyTarget = clip ? 1.0f : 0.0f;
            /// @note Re-entering third person (or the first frame) starts from what vanilla shows: the body's heading
            ///       and pitch plus any free-rotation offset left over.
            const bool restart = !l.seeded || dt > kStale;
            if (restart) {
                l.view.yaw   = Wrap2Pi(heading + (tps->freeRotationEnabled ? tps->freeRotation.x : 0.0f));
                l.view.pitch = std::clamp(player->data.angle.x - (tps->freeRotationEnabled ? tps->freeRotation.y : 0.0f), -kMaxPitch, kMaxPitch);
                l.rig        = {};
                l.mounted    = { mountTarget, 0.0f };
                l.body       = { bodyTarget, 0.0f };
                l.seeded     = true;
                l.zoomPinned = false;
                l.blocking   = false;
                l.faceWeight = 0.0f, l.goalInit = false, l.faceNudgeYaw = l.faceNudgePitch = 0.0f;
                dt           = 0.0f;
                if (++l.seeds <= 20)
                    LOG_INFO("camera: third person entered - yaw {:.1f} deg, pitch {:.1f} deg", l.view.yaw * 57.29578f, l.view.pitch * 57.29578f);
            }
            l.last = now;
            dt     = (std::min)(dt, 0.1f);
            const float mounted = rig::StepEase(profile.mounted.ease, l.mounted, mountTarget, dt);
            const float body    = rig::StepEase(profile.mounted.body, l.body, bodyTarget, dt);
            /// @note The camera rules (CameraRules): each output laid on the rig's own number where the stage reads it.
            const rules::Result ruled = [&] {
                const ctl::LoadScope t(ctl::LoadCounter::CameraRulesMicros);
                return rules::Step(*player, dt);
            }();
            const rules::ModifierState& cam   = ruled.state;
            const auto                  shape = [&](rules::Output o, float base) { return cam.Shape(rules::Index(o), base); };
            /// @note What the player's clips author (CameraTracks), added after the rules: an offset on the camera they leave.
            const tracks::Values        authored = tracks::Step(dt, restart);

            /// @note CB turns the view by the look input itself (the rig's Orientation stage, by time), so the view
            ///       is the camera's own rather than vanilla's free-rotation offset; vanilla's HandleLookInput is fed no
            ///       look while it runs, so the look is not counted twice (put back after).
            const RE::NiPoint2 look = controls->data.lookInputVec;
            const float        yawIn = l.view.yaw;
            /// @note Locked onto a fight (CameraLock), the yaw eases in behind the player, looking where the body faces
            ///       (which is at the primary target): the player's facing is framed first, the rest of the fight only as
            ///       far as the pull-back allows. The stick's sideways look only nudges it (springing back on release);
            ///       its pitch is the player's as ever.
            /// @note Why not face the fight's centre: a camera chasing the whole fight swung around the player at will and
            ///       lost them.
            const lock::Frame locked = [&] {
                const ctl::LoadScope t(ctl::LoadCounter::CameraLockMicros);
                return lock::Step(*player, dt, look.x, look.y, l.view.yaw);
            }();
            markers::Show(locked);
            /// @note On a dragon (the user, 03:20: it should always point toward the goal relative to the dragon and not really be allowed
            ///       to rotate) the view eases to the climb's goal, and the look stick only nudges it, springing back, less than the lock's.
            ///       Her moves are steered by this yaw, so up the stick is toward the goal: on its back along the spine to the head; on a
            ///       flank or under a wing into the dragon, which the climb takes as up its skin toward the spine. Before the lock and the
            ///       block: the lock takes no part while she climbs.
            {
                namespace dragon = CB::feature::controller::dragon;
                dragon::Frame face;
                const bool    goal = dragon::Framing(face) && face.holds && face.body && face.head && face.spine && face.goal != dragon::Goal::None;
                const float   want = goal ? lock::Current().climbFacing : 0.0f;
                l.faceWeight       = rig::Damp(l.faceWeight, want, 0.3f, dt);
                if (goal) {
                    const RE::NiPoint3 at = player->GetPosition();
                    StepClimbGoal(l, face, { at.x, at.y, at.z + 120.0f }, dt);
                } else if (l.faceWeight < 0.02f)
                    l.goalInit = false;
                if ((l.faceWeight > 0.02f) != l.faceTold) {
                    l.faceTold = !l.faceTold;
                    LOG_INFO("camera: {} the climb's goal", l.faceTold ? "faces" : "no longer faces");
                }
            }
            const bool        climbFacing = l.faceWeight > 0.02f;
            const bool        facingFight = !climbFacing && locked.engaged && l.fightWeight > 0.05f;
            /// @note Blocking (bBlockRecenter), the body keeps the heading it blocked at and the look stick turns it
            ///       (CharFacing faces BlockFacing); the camera eases in behind it. The lock wins over it, riding ends it.
            const bool blocking = !climbFacing && !facingFight && BlockRecenter() && !g_mountTaken.load(std::memory_order_relaxed) && player->IsBlocking();
            if (blocking && !l.blocking) l.blockYaw = heading;
            l.blocking = blocking;
            if (climbFacing) {
                /// @note Between on and off (and under fClimbFacing 1) the stick's share is the free look's, the rest the nudge's.
                constexpr float kMaxNudgeYaw = 0.45f, kMaxNudgePitch = 0.3f, kNudgeReturn = 0.25f;
                const float     w = std::clamp(l.faceWeight, 0.0f, 1.0f);
                rig::StepOrientation(profile.orientation, l.view, { look.x * (1.0f - w), look.y * (1.0f - w), dt });
                if (std::abs(look.x) > 0.05f) l.faceNudgeYaw = std::clamp(l.faceNudgeYaw + look.x * w * profile.orientation.speed * dt, -kMaxNudgeYaw, kMaxNudgeYaw);
                else l.faceNudgeYaw = rig::Damp(l.faceNudgeYaw, 0.0f, kNudgeReturn, dt);
                if (std::abs(look.y) > 0.05f)
                    l.faceNudgePitch = std::clamp(l.faceNudgePitch - look.y * w * profile.orientation.speed * dt, -kMaxNudgePitch, kMaxNudgePitch);
                else l.faceNudgePitch = rig::Damp(l.faceNudgePitch, 0.0f, kNudgeReturn, dt);
                EaseYawTo(l.view, l.goalYaw + l.faceNudgeYaw, dt * w);
                EasePitchTo(l.view, std::clamp(l.goalPitch + l.faceNudgePitch, -profile.orientation.maxPitch, profile.orientation.maxPitch), dt * w);
                l.nudge = 0.0f;
            } else if (facingFight) {
                l.faceNudgeYaw = l.faceNudgePitch = 0.0f;
                constexpr float kMaxNudge = 1.0f, kNudgeReturn = 0.3f;
                rig::StepOrientation(profile.orientation, l.view, { 0.0f, look.y, dt });
                if (std::abs(look.x) > 0.05f) l.nudge = std::clamp(l.nudge + look.x * profile.orientation.speed * dt, -kMaxNudge, kMaxNudge);
                else l.nudge = rig::Damp(l.nudge, 0.0f, kNudgeReturn, dt);
                EaseYawTo(l.view, heading + l.nudge, dt);
            } else if (blocking) {
                l.nudge    = 0.0f;
                l.blockYaw = Wrap2Pi(l.blockYaw + look.x * profile.orientation.speed * dt);
                rig::StepOrientation(profile.orientation, l.view, { 0.0f, look.y, dt });
                EaseYawTo(l.view, l.blockYaw, dt);
            } else {
                l.nudge = 0.0f;
                rig::StepOrientation(profile.orientation, l.view, { look.x, look.y, dt });
            }

            /// @note Vanilla is handed CB's yaw as the offset from the body's heading, so its UpdateRotation (yaw =
            ///       heading + freeRotation.x in free rotation) shows CB's world yaw however the body turned. Pitch goes
            ///       through the body's pitch, which the body's aim needs anyway.
            tps->freeRotationEnabled      = true;
            tps->freeRotation.x           = WrapPi(l.view.yaw - heading);
            tps->freeRotation.y           = 0.0f;
            player->data.angle.x          = l.view.pitch;
            controls->data.lookInputVec   = RE::NiPoint2(0.0f, 0.0f);
            /// @note CB owns the zoom (CameraZoom.h): the wheel is vanilla's zoom offset moved since it was pinned, then it
            ///       is pinned again, so vanilla's Update neither eases it nor switches to first person on a full zoom-in.
            constexpr float kZoomPin = 0.5f;
            const float     wheel    = l.zoomPinned ? tps->targetZoomOffset - kZoomPin : 0.0f;
            tps->targetZoomOffset = tps->currentZoomOffset = kZoomPin;
            l.zoomPinned          = true;
            t_inOwnedUpdate = true;
            {
                const ctl::LoadScope t(ctl::LoadCounter::CameraVanillaMicros);
                next(tps, nextState);
            }
            t_inOwnedUpdate = false;
            controls->data.lookInputVec   = look;
            const float headingAfter      = player->GetHeading(false);

            /// @note The mounted direct-at aim (BSDirectAtModifierInterface 0x1407c6ad0) looks along the rider's heading
            ///       plus the HORSE state's freeRotation.x, current or not: it is handed CB's yaw.
            if (g_mountTaken.load(std::memory_order_relaxed))
                if (auto* horse = HorseState(camera)) horse->freeRotation.x = WrapPi(l.view.yaw - headingAfter);

            /// @note Vanilla's UpdatePitch writes the body's pitch itself where free rotation does not stop it
            ///       (swimming, a flying mount, gamepad aim assist); then that is the view's pitch.
            if (player->data.angle.x != l.view.pitch) l.view.pitch = std::clamp(player->data.angle.x, -kMaxPitch, kMaxPitch);
            player->data.angle.x = l.view.pitch;
            tps->freeRotation.y  = 0.0f;

            /// @note A full zoom-in switched to first person inside vanilla's Update: first person looks along the
            ///       body, so the body turns to where the camera looked.
            if (camera->currentState.get() != tps) {
                if (camera->IsInFirstPerson()) player->SetHeading(l.view.yaw);
                return;
            }

            auto* root = player->Get3D(false);
            if (!root) return;
            const float         height = tps->thirdPersonCameraObj ? tps->thirdPersonCameraObj->local.translate.z : 0.0f;
            const RE::NiPoint3& at     = root->world.translate;

            rig::Basis      basis;
            const RE::NiMatrix3 m = tps->rotation.ToRotation();
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) basis.m[r][c] = m.entry[r][c];

            /// @note Mounted, the pivot moves to vanilla's mounted one: the mount's root plus its camera height (a horse
            ///       has no camera node), not the rider's, whose root rides the saddle.
            rig::Vec3   pivot{ at.x, at.y, at.z + height };
            float       comZ = 0.0f;
            /// @note The body's offset is taken from the whole on-foot pivot, camera height included, so following
            ///       the body leaves out what the mount and dismount clips key on Camera3rd.
            if (const auto* com = root->GetObjectByName(kBodyNode)) {
                const RE::NiPoint3& c = com->world.translate;
                const rig::Vec3     offset{ c.x - pivot.x, c.y - pivot.y, c.z - pivot.z };
                comZ                      = c.z;
                if (!g_mountTaken.load(std::memory_order_relaxed) && sit == RE::SIT_SLEEP_STATE::kNormal) {
                    if (!l.comInit) l.comOffset = offset;
                    l.comInit     = true;
                    const float h = profile.mounted.comHalflife;
                    l.comOffset   = { rig::Damp(l.comOffset.x, offset.x, h, dt), rig::Damp(l.comOffset.y, offset.y, h, dt),
                                      rig::Damp(l.comOffset.z, offset.z, h, dt) };
                }
                if (body > 1.0e-3f && l.comInit)
                    pivot = rig::Lerp(pivot, rig::Vec3{ c.x, c.y, c.z } - l.comOffset, body);
            }
            const rig::Vec3 rider = pivot;
            if (mounted > 1.0e-3f) {
                const auto  mount   = l.mount.get();
                const auto* mount3D = mount ? mount->Get3D(false) : nullptr;
                if (mount3D) {
                    const RE::NiPoint3& m = mount3D->world.translate;
                    l.mountPivot          = { m.x, m.y, m.z + CameraHeight(mount.get()) + profile.mounted.height };
                }
                pivot = rig::Lerp(pivot, l.mountPivot, mounted);
            }
            /// @note Diagnostic: ten times a second around a mount, the terms the pivot is made of.
            if ((g_mountTaken.load(std::memory_order_relaxed) || body > 1.0e-3f || mounted > 1.0e-3f) && l.mountDiags < 800 &&
                now - l.lastMountDiag > std::chrono::milliseconds(100)) {
                l.lastMountDiag = now;
                ++l.mountDiags;
                LOG_INFO("camera: mount pivot - sit {} body {:.2f} mounted {:.2f}: root z {:.0f} + camera height {:.0f}, body z {:.0f} "
                         "(offset z {:.0f}) -> rider ({:.0f}, {:.0f}, {:.0f}); mount ({:.0f}, {:.0f}, {:.0f}) -> pivot ({:.0f}, {:.0f}, {:.0f})",
                         static_cast<int>(sit), body, mounted, at.z, height, comZ, l.comOffset.z, rider.x, rider.y, rider.z, l.mountPivot.x,
                         l.mountPivot.y, l.mountPivot.z, pivot.x, pivot.y, pivot.z);
            }
            /// @note Framing sources besides the fight, in one list (the lean comes here too): each eases its weight, may carry the anchor
            ///       with what it moves with, and gives a point to keep in frame. The climb: on a dragon the anchor goes with the bone she
            ///       holds by before it is smoothed, so the smoothing works in the dragon's frame (at 2,600 units/s up, the anchor's 0.06 s
            ///       halflife alone trails some 225 units, which comes and goes as it turns); the part of it ahead of her is framed with
            ///       her. Its bones are read here, in the frame they are drawn in, or she shakes against them. It turns nothing: the horizon
            ///       stays level and the look stick is the look stick's.
            std::vector<rig::FramePoint> sourcePoints;
            {
                namespace dragon = CB::feature::controller::dragon;
                dragon::Frame climb;
                const bool    framed = dragon::Framing(climb);
                l.climbWeight        = rig::Damp(l.climbWeight, framed && climb.holds ? lock::Current().climbFraming : 0.0f, 0.3f, dt);
                if (framed) {
                    const RE::NiPoint3& b = climb.on->world.translate;
                    const rig::Vec3     at{ b.x, b.y, b.z };
                    if (l.climbBone == climb.on.get() && l.rig.anchor.init) l.rig.anchor.pos = l.rig.anchor.pos + (at - l.climbLast) * l.climbWeight;
                    l.climbBone = climb.on.get(), l.climbLast = at;
                    const RE::NiPoint3& a = climb.ahead->world.translate;
                    if (l.climbWeight > 1.0e-3f) sourcePoints.push_back({ { a.x, a.y, a.z }, 150.0f, l.climbWeight });
                } else
                    l.climbBone = nullptr;
            }
            rig::AnchorParams anchorParams = profile.anchor;
            anchorParams.halflifeXY        = shape(rules::Output::AnchorLag, anchorParams.halflifeXY);
            anchorParams.halflifeZ         = shape(rules::Output::AnchorLag, anchorParams.halflifeZ);
            const rig::Vec3 follow = rig::StepAnchor(anchorParams, l.rig.anchor, { pivot, dt });
            rig::BoomIn     boomIn;
            boomIn.shoulder  = { tps->posOffsetActual.x, tps->posOffsetActual.y, tps->posOffsetActual.z };
            /// @note The horse state keeps its offset current while it is not (UpdateThirdPerson broadcasts weapon
            ///       draws to it; StartMountCamera handed it the mount).
            auto* horse = mounted > 1.0e-3f ? HorseState(camera) : nullptr;
            if (horse) {
                const rig::Vec3 want{ horse->posOffsetExpected.x, horse->posOffsetExpected.y, horse->posOffsetExpected.z };
                if (!l.mountShoulderInit) l.mountShoulder = want;
                l.mountShoulderInit = true;
                const float h       = profile.mounted.shoulderHalflife;
                l.mountShoulder     = { rig::Damp(l.mountShoulder.x, want.x, h, dt), rig::Damp(l.mountShoulder.y, want.y, h, dt),
                                        rig::Damp(l.mountShoulder.z, want.z, h, dt) };
                boomIn.shoulder     = rig::Lerp(boomIn.shoulder, l.mountShoulder, mounted);
            } else {
                l.mountShoulderInit = false;
            }
            boomIn.pitchZoom  = tps->pitchZoomOffset;
            boomIn.rotation   = basis;
            boomIn.shoulder.x = shape(rules::Output::ShoulderX, shape(rules::Output::ShoulderScale, boomIn.shoulder.x));
            boomIn.shoulder.z = shape(rules::Output::ShoulderZ, shape(rules::Output::ShoulderScale, boomIn.shoulder.z));
            boomIn.shoulder.x += authored.shoulderX;
            boomIn.shoulder.z += authored.shoulderZ;

            /// @note The zoom's range is vanilla's wheel range (fVanityModeMinDist..MaxDist) unless a rule sets it, scaled,
            ///       capped; with no zoom rule its goal is the player's preferred distance. A wheel move holds until the
            ///       rules stating a zoom output change, then the zoom heads for the new context's preferred distance.
            const zoom::Settings   zs = zoom::Current();
            const rules::ZoomGoals& zg = ruled.zoom;
            float zmin = (std::isnan(zg.min) ? profile.boom.minDistance : zg.min) * zg.scale;
            float zmax = (std::isnan(zg.max) ? profile.boom.maxDistance : zg.max) * zg.scale;
            if (!std::isnan(zg.cap)) zmax = (std::min)(zmax, zg.cap);
            zmin = (std::min)(zmin, zmax);
            const float preferred = std::clamp((std::isnan(zg.preferred) ? zs.preferred : zg.preferred) * zg.scale, zmin, zmax);
            if (!l.zoomInit || zg.changed || !zs.manual) l.zoomGoal = preferred;
            if (!l.zoomInit) l.zoom = l.zoomGoal, l.zoomInit = true;
            if (zs.manual && wheel != 0.0f) {
                /// @note One wheel step moves as far as it moved vanilla's camera: its share of vanilla's own range.
                if (wheel < 0.0f && zs.firstPerson && l.zoomGoal <= zmin + 0.5f) {
                    if (auto* tasks = SKSE::GetTaskInterface())
                        tasks->AddTask([] {
                            if (auto* c = RE::PlayerCamera::GetSingleton()) c->ForceFirstPerson();
                        });
                } else {
                    l.zoomGoal += wheel * (profile.boom.maxDistance - profile.boom.minDistance);
                }
            }
            l.zoomGoal = std::clamp(l.zoomGoal, zmin, zmax);
            l.zoom     = zs.halflife > 0.0f ? rig::Damp(l.zoom, l.zoomGoal, zs.halflife, dt) : l.zoomGoal;
            zoom::PublishShown(l.zoom);
            /// @note The authored boom stays out of the zoom itself, so the wheel, the first-person switch and the menu's
            ///       "Set current" keep seeing the player's own length.
            const float boomLength = tracks::BoomLength(l.zoom, authored.boom, zmin, zmax);

            /// @note Combat framing (CameraLock): each candidate the anchor can see eases in, the rest ease out; the anchor
            ///       leans toward them and the boom pulls back to fit them, over the zoom and past any rule's range, up to
            ///       fFramingMaxDistance.
            const lock::Settings ls = lock::Current();
            for (auto& f : l.framed) f.candidate = false;
            for (const lock::Candidate& c : locked.candidates) {
                auto it = std::ranges::find_if(l.framed, [&](const Live::Framed& f) { return f.actor == c.actor; });
                if (it == l.framed.end()) it = l.framed.insert(l.framed.end(), Live::Framed{ c.actor, {}, false });
                it->point.pos    = { c.x, c.y, c.z };
                it->point.radius = c.radius;
                it->candidate    = true;
            }
            /// @note A combatant's weight falls off with its distance from the player (full to fFramingFullWeight, none from
            ///       fFramingZeroWeight), so a far one barely steers the framing; the primary always weighs in full.
            std::vector<rig::FramePoint> points;
            const RE::NiPoint3           me = player->GetPosition();
            for (auto& f : l.framed) {
                f.visible        = f.candidate && SweepBoom(player, camera, profile.collision, 5.0f, follow, f.point.pos).clear >= 0.97f;
                const float away = std::hypot(f.point.pos.x - me.x, f.point.pos.y - me.y);
                const float closeness = f.actor == locked.primary
                                       ? 1.0f
                                       : std::clamp(1.0f - (away - ls.fullWeightAt) / (ls.zeroWeightAt - ls.fullWeightAt), 0.0f, 1.0f);
                f.point.weight   = rig::Damp(f.point.weight, f.visible ? closeness : 0.0f, 0.3f, dt);
                if (f.point.weight > 1.0e-3f) points.push_back(f.point);
            }
            /// @note The primary target, the one the body faces and attacks go at, in sight or not.
            bool      havePrimary = false;
            rig::Vec3 primary;
            if (!locked.candidates.empty() && locked.candidates.front().actor == locked.primary) {
                const lock::Candidate& c = locked.candidates.front();
                havePrimary              = true;
                primary                  = { c.x, c.y, c.z };
            }
            std::erase_if(l.framed, [](const Live::Framed& f) { return !f.candidate && f.point.weight < 0.01f; });
            points.insert(points.end(), sourcePoints.begin(), sourcePoints.end());
            const float                fov  = camera->GetRuntimeData2().worldFOV;
            const float                tanH = std::tan((fov > 1.0f ? fov : 75.0f) * 0.5f * 0.01745329f);
            const rig::FramingOut framing = rig::StepFraming({}, { follow, points, basis, boomIn.shoulder, tanH, tanH * 9.0f / 16.0f });
            l.fightCentre  = framing.centre;
            l.fightWeight  = framing.weight;
            const bool  sourced   = !sourcePoints.empty();
            const float extraGoal = (locked.engaged || sourced) && framing.weight > 0.0f ? (std::max)(0.0f, (std::min)(framing.distance, ls.maxDistance) - boomLength) : 0.0f;
            l.framingExtra = rig::Damp(l.framingExtra, extraGoal, 0.3f, dt);
            lock::PublishPrimary(locked.engaged && havePrimary, primary.x, primary.y);

            const rig::Vec3 anchor = follow + framing.shift;
            boomIn.anchor          = anchor;
            boomIn.distance = (std::max)(0.0f, boomLength + l.framingExtra + tps->pitchZoomOffset);
            const rig::BoomOut boom = rig::StepBoom(profile.boom, boomIn);

            /// @note Two legs: the shoulder can reach through a wall the player stands against, where a sweep starting at
            ///       the pivot would miss it from behind. So the pivot is swept out from the anchor first.
            const rig::CollisionParams& col = profile.collision;
            const rig::ProbeParams&     pro = profile.probes;
            const float     shoulderLength = rig::Length(boom.pivot - anchor);
            const Cast      shoulderCast   = SweepBoom(player, camera, col, col.radius, anchor, boom.pivot,
                                                       shoulderLength > 0.0f ? 1.0f - 2.0f * col.radius / shoulderLength : 0.0f, 1.0f);
            const rig::Vec3 pivotSafe    = rig::StepCollision(profile.collision, l.rig.shoulder, { anchor, boom.pivot, shoulderCast.clear, shoulderCast.thin, 0.0f, dt });
            const rig::Vec3 eyeWant      = pivotSafe + (boom.eye - boom.pivot);

            /// @note The boom is swept a probe's reach past the eye: a surface there shortens it softly, so the camera
            ///       slows on its way to a wall behind it instead of stopping dead.
            const float     armLength = rig::Length(eyeWant - pivotSafe);
            const float     reach     = pro.enabled ? pro.reach : 0.0f;
            const float     farLength = armLength + reach;
            const rig::Vec3 eyeFar    = armLength > 1.0e-3f ? pivotSafe + (eyeWant - pivotSafe) * (farLength / armLength) : eyeWant;
            const float     thinFrom  = farLength > 0.0f ? (armLength - 2.0f * col.radius) / farLength : 0.0f;
            const float     thinTo    = farLength > 0.0f ? armLength / farLength : 1.0f;
            const Cast      farCast   = SweepBoom(player, camera, col, col.radius, pivotSafe, eyeFar, thinFrom, thinTo);
            const float     hitAt     = farCast.clear * farLength;
            Cast            cast      = farCast;
            float           softPull  = 0.0f;
            if (farCast.clear >= 1.0f || hitAt >= armLength) {
                if (farCast.clear < 1.0f) softPull = rig::SoftPull(pro, hitAt - armLength);
                cast.clear = 1.0f;
            } else if (armLength > 1.0e-3f) {
                cast.clear = hitAt / armLength;
            }
            const rig::Vec3 eyeBoom = rig::StepCollision(col, l.rig.collision, { pivotSafe, eyeWant, cast.clear, cast.thin, softPull, dt });

            /// @note Probed from the boom's eye, not the shifted one: the push never feeds itself, so it cannot limit-cycle.
            rig::Vec3 eye = eyeBoom;
            if (pro.enabled) {
                const auto probe = [&](rig::Vec3 local) {
                    return SweepBoom(player, camera, col, pro.radius, eyeBoom, eyeBoom + basis.Apply(local)).clear;
                };
                const rig::ProbeIn probes{ probe({ -pro.reach, 0.0f, 0.0f }), probe({ pro.reach, 0.0f, 0.0f }),
                                           probe({ 0.0f, 0.0f, -pro.reach }), probe({ 0.0f, 0.0f, pro.reach }), dt };
                const rig::Vec3 shifted = eyeBoom + basis.Apply(rig::StepProbes(pro, l.rig.probes, probes));
                if (rig::Length(shifted - eyeBoom) > 0.1f) {
                    const Cast clamp = SweepBoom(player, camera, col, col.radius, eyeBoom, shifted);
                    eye              = rig::Lerp(eyeBoom, shifted, clamp.clear);
                }
            }

            /// @note Vanilla's caster only for what it does besides its position: fading the player and the actors at the
            ///       camera, here at the eye CB shows. The position it answers is dropped.
            RE::NiPoint3 fadeAt(eye.x, eye.y, eye.z);
            platform::physics::VanillaQuery(kCasterTag, [&] { return platform::game::PlayerCamera_ApplyCameraCaster(camera, &fadeAt, true); });

            /// @note Diagnostic: twice a second, what the camera read and what it showed; and every boom hit (up to a
            ///       budget), with what it hit.
            constexpr float kDeg = 57.29578f;
            if (cast.layer >= 0 && l.diags < 600) {
                ++l.diags;
                LOG_INFO("camera: boom hit layer {}{} at {:.2f} of {:.0f}", cast.layer, cast.thin ? " (thin)" : "", cast.clear, rig::Length(boom.eye - boom.pivot));
            }
            if (now - l.lastDiag > std::chrono::milliseconds(500) && l.diags < 600) {
                l.lastDiag = now;
                ++l.diags;
                LOG_INFO("camera: thread {} dt {:.3f} - look ({:.2f}, {:.2f}) turned {:.2f}, yaw {:.1f} deg, body {:.1f} -> {:.1f} across "
                         "vanilla, pitch {:.1f}, zoom {:.0f} -> {:.0f}, boom {:.0f} shown {:.0f} (clear {:.2f}), mounted {:.2f}",
                         ::GetCurrentThreadId(), dt, look.x, look.y, WrapPi(l.view.yaw - yawIn) * kDeg, l.view.yaw * kDeg, heading * kDeg,
                         headingAfter * kDeg, l.view.pitch * kDeg, l.zoom, l.zoomGoal, rig::Length(boom.eye - boom.pivot),
                         rig::Length(eye - boom.pivot), cast.clear, mounted);
            }

            tps->translation = RE::NiPoint3(eye.x, eye.y, eye.z);
            if (auto* node = camera->cameraRoot.get()) {
                node->local.translate = tps->translation;
                RE::NiUpdateData update;
                const ctl::LoadScope t(ctl::LoadCounter::CameraNodeMicros);
                node->Update(update);
            }

            /// @note A rule's or track's FOV is laid on the FOV it found when it took hold, and that FOV is put back once
            ///       every one has eased out (or third person ends: OnEnd).
            float&     worldFov = camera->GetRuntimeData2().worldFOV;
            const bool fovRule  = cam.weight[rules::Index(rules::Output::Fov)] > 0.0f || cam.value[rules::Index(rules::Output::FovScale)] != 1.0f;
            if (fovRule || std::fabs(authored.fov) > 0.01f) {
                if (!l.fovOwned) l.fovBase = worldFov, l.fovOwned = true;
                constexpr float kMinFov = 10.0f, kMaxFov = 170.0f;
                worldFov = std::clamp(shape(rules::Output::FovScale, shape(rules::Output::Fov, l.fovBase)) + authored.fov, kMinFov, kMaxFov);
            } else {
                ReleaseFov(*camera, l);
            }

            g_yaw.store(l.view.yaw, std::memory_order_relaxed);
            g_pitch.store(l.view.pitch, std::memory_order_relaxed);
            g_blockYaw.store(l.blockYaw, std::memory_order_relaxed);
            g_blockOn.store(l.blocking, std::memory_order_relaxed);
            g_at.store(Seconds(now), std::memory_order_release);
        }

        /// @note First person, killcams and the rest show the same world FOV, so a FOV CB laid on it must not outlive third person.
        /// @note A full zoom-in ends the state from inside OnUpdate, which holds the lock already.
        void OnEnd(End::Next next, RE::ThirdPersonState* tps)
        {
            auto* camera = RE::PlayerCamera::GetSingleton();
            if (camera && Owns(tps)) {
                std::unique_lock lock(g_lock, std::defer_lock);
                if (!t_inOwnedUpdate) lock.lock();
                ReleaseFov(*camera, g_live);
            }
            next(tps);
        }

        /// @note Vanilla allows free rotation only while sheathed and standing, and leaving it turns the body to the
        ///       camera (Actor::ModifyRotationZ's only caller): the snap. CB's camera keeps it on, so neither happens.
        void OnFreeRotation(FreeRotation::Next next, RE::ThirdPersonState* tps, bool sheathed)
        {
            if (!Owns(tps)) return next(tps, sheathed);
            tps->freeRotationEnabled = true;
        }

        /// @brief The player's per-frame crosshair pick asking PlayerCamera::IsInFreeRotation (0x140764310).
        using AimPickFree = hooks::CallSite<hooks::engine::AimPick_IsInFreeRotationCall, bool(RE::PlayerCamera*)>;

        /// @note In free rotation the pick casts from the body's eye along its heading and pitch, else from the camera
        ///       along its view. CB keeps free rotation on only to own the camera's yaw (OnFreeRotation), so it answers
        ///       "not free" here: the crosshair and its target follow the camera. The other readers keep the true answer:
        ///       turned off, the player-turning and Planner Player Controls paths would turn the body with the look stick.
        bool OnAimPickFree(AimPickFree::Next next, RE::PlayerCamera* camera)
        {
            if (float yaw = 0.0f; ControlYaw(yaw)) return false;
            return next(camera);
        }

        /// @brief StartMountCamera's push of the horse (or dragon) state (0x1408e3da0).
        using MountPush = hooks::CallSite<hooks::engine::MountCamera_PushCameraStateCall, void(RE::PlayerCamera*, RE::CameraState)>;

        /// @note Riding a horse keeps CB's third person current (the Mounted component frames it), so the transition
        ///       from foot to saddle is one camera. What StartMountCamera did before the push stays (the horse state
        ///       holds the mount: its offsets and the direct-at aim read it), and so does the HUD's "HorseMode" after;
        ///       only the camera's target goes back to the rider, whom CB's rig follows. Dragons keep vanilla's.
        void OnMountPush(MountPush::Next next, RE::PlayerCamera* camera, RE::CameraState state)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            const auto& states = camera->GetRuntimeData().cameraStates;
            if (state != RE::CameraState::kMount || !player || camera->currentState.get() != states[RE::CameraState::kThirdPerson].get() ||
                !Owns(states[RE::CameraState::kThirdPerson].get()))
                return next(camera, state);
            const auto mount = camera->cameraTarget.get();
            {
                std::scoped_lock lock(g_lock);
                g_live.mount = camera->cameraTarget;
                if (const auto* mount3D = mount ? mount->Get3D(false) : nullptr) {
                    const RE::NiPoint3& m = mount3D->world.translate;
                    g_live.mountPivot     = { m.x, m.y, m.z + CameraHeight(mount.get()) + DefaultProfile().mounted.height };
                }
            }
            camera->cameraTarget = RE::ActorHandle(player);
            g_mountTaken.store(true, std::memory_order_relaxed);
            const auto* horse = HorseState(camera);
            LOG_INFO("camera: mount started - third person stays current, Mounted component easing in (mount offset {:.0f}, {:.0f}, {:.0f}, "
                     "mount camera height {:.0f})",
                     horse ? horse->posOffsetExpected.x : 0.0f, horse ? horse->posOffsetExpected.y : 0.0f,
                     horse ? horse->posOffsetExpected.z : 0.0f, mount ? CameraHeight(mount.get()) : 0.0f);
        }

        /// @brief The player's mount end calling ExitMountCamera (0x14074b3d0).
        using MountExit = hooks::CallSite<hooks::engine::MountEnd_ExitMountCameraCall, void(RE::PlayerCamera*)>;

        /// @note Vanilla's exit does nothing unless the horse or dragon state is current, so with CB's third person
        ///       current it falls through and CB does the rest.
        void OnMountExit(MountExit::Next next, RE::PlayerCamera* camera)
        {
            next(camera);
            if (!g_mountTaken.exchange(false)) return;
            ReleaseMount(camera, "dismounted");
        }

        /// @brief ThirdPersonState's position math calling PlayerCamera::ApplyCameraCaster (0x1408e8640).
        using VanillaCaster = hooks::CallSite<hooks::engine::ThirdPersonPosition_ApplyCameraCasterCall, bool(RE::PlayerCamera*, RE::NiPoint3*, bool)>;

        /// @note The same code serves kAnimated and the other third-person states, so it is skipped only inside CB's
        ///       update: vanilla's position is discarded there and its fades would fight the ones at CB's eye. "No hit"
        ///       takes vanilla's recovery path, which is idle.
        bool OnVanillaCaster(VanillaCaster::Next next, RE::PlayerCamera* camera, RE::NiPoint3* position, bool fade)
        {
            return t_inOwnedUpdate ? false : next(camera, position, fade);
        }

        [[maybe_unused]] const bool s_vanillaCaster = VanillaCaster::Subscribe(&OnVanillaCaster, hooks::Priority::Normal, "Camera", "camera");
        [[maybe_unused]] const bool s_update       = Update::Subscribe(&OnUpdate, hooks::Priority::Normal, "Camera", "camera");
        [[maybe_unused]] const bool s_end          = End::Subscribe(&OnEnd, hooks::Priority::Normal, "Camera", "camera");
        [[maybe_unused]] const bool s_freeRotation = FreeRotation::Subscribe(&OnFreeRotation, hooks::Priority::Normal, "Camera", "camera");
        [[maybe_unused]] const bool s_aimPick      = AimPickFree::Subscribe(&OnAimPickFree, hooks::Priority::Normal, "Camera", "camera");
        [[maybe_unused]] const bool s_mountPush    = MountPush::Subscribe(&OnMountPush, hooks::Priority::Normal, "Camera", "camera");
        [[maybe_unused]] const bool s_mountExit    = MountExit::Subscribe(&OnMountExit, hooks::Priority::Normal, "Camera", "camera");

    }  // namespace

    bool ControlYaw(float& yaw)
    {
        const auto* camera = RE::PlayerCamera::GetSingleton();
        const auto* state = camera ? camera->currentState.get() : nullptr;
        if (!state || (state->id != RE::CameraState::kThirdPerson && state->id != RE::CameraState::kVRThirdPerson)) return false;
        if (Seconds(Clock::now()) - g_at.load(std::memory_order_acquire) > kStale) return false;
        yaw = g_yaw.load(std::memory_order_relaxed);
        return true;
    }

    bool ControlPitch(float& pitch)
    {
        float yaw = 0.0f;
        if (!ControlYaw(yaw)) return false;
        pitch = g_pitch.load(std::memory_order_relaxed);
        return true;
    }

    bool BlockFacing(float& yaw)
    {
        float camera = 0.0f;
        if (!ControlYaw(camera) || !g_blockOn.load(std::memory_order_relaxed)) return false;
        yaw = g_blockYaw.load(std::memory_order_relaxed);
        return true;
    }

}  // namespace CB::feature::camera
