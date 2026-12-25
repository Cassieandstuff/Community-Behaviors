#include "PCH.h"

#include "CharHands.h"
#include "CharAffordance.h"
#include "CharDebugHud.h"
#include "CharGraph.h"
#include "CharDragon.h"
#include "CharMoves.h"
#include "CharHang.h"
#include "CharItemReach.h"
#include "CharRail.h"

#include "features/Hand IK/HandIk.h"

#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameWorld.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <vector>

namespace CB::feature::controller::hands {

    namespace {
        namespace ph   = hky::physics;
        namespace lc   = hky::locomotion;
        namespace game = CB::platform::game;
        using Frame    = platform::hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        platform::physics::QueryTag kHandsTag{ "char.hands" };

        constexpr float  k      = ph::kHavokToGame;
        constexpr double kFresh = 0.15;
        /// @brief A weight is blended over the body's own pose, which must keep a little: at exactly 1 the bones outside the gesture's mask
        ///        have no pose at all.
        constexpr float  kMostLean = 0.995f;

        struct State {
            std::mutex                lock;
            Tuning                    tune;
            std::vector<lc::HandHold> faces;      ///< Look's, the physics thread's
            double                    facesAt = -1.0e9;
        };
        State& S()
        {
            static State s;
            return s;
        }
        /// @brief Whether she could take a hold at all: the frame says so to Look.
        std::atomic<bool> g_wanted{ false };

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        RE::Actor* PlayerOf(RE::MovementControllerNPC* controller)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return nullptr;
            const auto& mc = player->GetActorRuntimeData().movementController;
            return mc && static_cast<void*>(mc.get()) == controller ? player : nullptr;
        }

        /// @brief Which of her hands have nothing else to do.
        std::array<bool, 2> Free(RE::Actor* player)
        {
            const RE::ActorState* state = player->AsActorState();
            if (state->IsWeaponDrawn() || state->IsSwimming() || state->IsSneaking() || state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal ||
                player->IsInMidair() || player->IsOnMount() || rail::Riding())
                return { false, false };
            const RE::TESForm* left = player->GetEquippedObject(true);
            return { !(left && left->Is(RE::FormType::Light)), true };
        }

        /// @brief How far `hand`'s palm is from `target` (world, game units) as the actor is drawn now; -1 without the bone.
        float PalmMiss(RE::Actor* actor, const char* hand, const RE::NiPoint3& palm, const RE::NiPoint3& target)
        {
            RE::NiAVObject*       root = actor->Get3D(false);
            const RE::NiAVObject* bone = root ? root->GetObjectByName(hand) : nullptr;
            if (!bone) return -1.0f;
            const RE::NiTransform& t = bone->world;
            return (t.rotate * (palm * t.scale) + t.translate - target).Length();
        }

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            RE::Actor* player = out ? PlayerOf(controller) : nullptr;
            if (!player || deltaTime <= 0.0f) return;

            static lc::HandSolver            solver;
            static std::vector<lc::HandHold> holds;
            static RE::NiPoint3              was;
            static float                     speed = 0.0f;
            static std::array<float, 2>      normalOn{};
            static std::array<bool, 2>       had{};

            const Tuning       tune = Get();
            const RE::NiPoint3 at   = player->GetPosition();
            const float        dt = (std::min)(deltaTime, 0.1f), now = std::hypot(at.x - was.x, at.y - was.y) / dt;
            speed += ((std::min)(now, 1000.0f) - speed) * (std::min)(1.0f, dt / 0.08f);
            was = at;

            lc::HandBody body;
            body.feet  = { at.x, at.y, at.z };
            body.yaw   = player->GetAngleZ();
            body.speed = speed;
            /// @note Not while she picks something up: leaning on a counter blends the lean pose over the pickup, and its Interact slots fade with it.
            body.free  = tune.on && !itemreach::Busy() ? Free(player) : std::array<bool, 2>{ false, false };
            const bool wanted = (body.free[0] || body.free[1]) && speed <= 1.5f * tune.solver.walk;
            g_wanted.store(wanted, std::memory_order_relaxed);

            holds.clear();
            if (wanted) {
                affordance::HandHolds(body, tune.inset, tune.solver, holds);
                State&           s = S();
                std::scoped_lock lock(s.lock);
                if (Now() - s.facesAt < kFresh) holds.insert(holds.end(), s.faces.begin(), s.faces.end());
            }
            std::array<lc::HandAnswer, 2> hand = solver.Step(body, holds, dt, tune.solver);
            /// @note On a ledge they are where the hang has them.
            hang::Hands(hand);
            /// @note On a dragon they are where the climb has them, on the holds it goes by.
            if (std::array<lc::HandAnswer, 2> on; dragon::Hands(on))
                for (std::size_t i = 0; i < 2; ++i)
                    if (on[i].weight > 0.0f) hand[i] = on[i];
            /// @note On a move of the new parkour, where it has them.
            if (std::array<lc::HandAnswer, 2> on; moves::New() && moves::Hands(on))
                for (std::size_t i = 0; i < 2; ++i)
                    if (on[i].weight > 0.0f) hand[i] = on[i];
            /// @note A held strike (Combat's layer: her right arm, the weapon and the chest, while the climb and the left hand hold her) frees the
            ///       right hand: its hold and its pointing fade by the graph's own eased AT_HeldWeight. No such variable, nothing changes.
            if (float held = 0.0f; player->GetGraphVariableFloat("AT_HeldWeight", held) && std::isfinite(held))
                hand[1].weight *= 1.0f - std::clamp(held, 0.0f, 1.0f);
            /// @note A hand reaching for an item, whatever she is doing: sneaking included.
            itemreach::Hands(hand);

            static const char* const kHas[]    = { "TR_HasHandHoldL", "TR_HasHandHoldR" };
            static const char* const kWeight[] = { "TR_HandHoldWeightL", "TR_HandHoldWeightR" };
            static const char* const kTarget[] = { "TR_HandIkTargetL", "TR_HandIkTargetR" };
            static const char* const kNormal[] = { "TR_HandIkNormalL", "TR_HandIkNormalR" };
            static const char* const kTurn[]   = { "TR_HandIkNormalOnL", "TR_HandIkNormalOnR" };
            for (std::size_t i = 0; i < 2; ++i) {
                const lc::HandAnswer& h    = hand[i];
                const bool            have = h.weight > 0.0f;
                /// @note A hand swinging from a top to a wall turns on the way, not at once.
                const float turn = h.kind == lc::HoldKind::Face ? tune.faceOn : tune.topOn;
                normalOn[i]      = have && had[i] ? normalOn[i] + std::clamp(turn - normalOn[i], -5.0f * dt, 5.0f * dt) : turn;
                if (have || had[i]) {
                    const bool wrote = SetGraphBool(player, kHas[i], have);
                    SetGraphFloat(player, kWeight[i], h.weight);
                    SetGraphFloat(player, kTurn[i], normalOn[i] * h.weight);
                    /// @note Once per launch: a write the graph refuses means the variable is not declared (an older Advanced Locomotion).
                    static bool logged = false;
                    if (have && !std::exchange(logged, true))
                        LOG_INFO("hands: the first hold; {} {}", kHas[i], wrote ? "written" : "is NOT in the graph");
                }
                if (have) {
                    SetGraphPoint(player, kTarget[i], RE::NiPoint3{ h.at.x, h.at.y, h.at.z });
                    SetGraphPoint(player, kNormal[i], RE::NiPoint3{ h.normal.x, h.normal.y, h.normal.z });
                }
                had[i] = have;
            }
            SetGraphFloat(player, "TR_GestureWeight", kMostLean * solver.Lean());

            /// @note The first of each launch's changes of hold, to tell a hand that steps from one that flickers.
            {
                static std::array<lc::HandAnswer, 2> last{};
                static int                           lines = 0;
                for (std::size_t i = 0; i < 2 && lines < 200; ++i) {
                    if (hand[i].held == last[i].held) continue;
                    ++lines;
                    LOG_INFO("hands: {} {} {} at ({:.0f}, {:.0f}, {:.0f}), {:.0f} up, speed {:.0f}, {} to choose from", i ? "right" : "left",
                             hand[i].held ? "takes" : "lets go of", hand[i].kind == lc::HoldKind::Face ? "a wall" : "a top", hand[i].at.x, hand[i].at.y,
                             hand[i].at.z, hand[i].at.z - at.z, speed, holds.size());
                }
                last = hand;
            }

            /// @note An arm that is planted and still goes through her, the first of each launch: the hold, and what the swing made of it.
            const handik::ArmReport arms = handik::LastArms();
            {
                static std::array<bool, 2> told{};
                static int                 lines = 0;
                for (std::size_t i = 0; i < 2 && lines < 100; ++i) {
                    if (!hand[i].held) told[i] = false;
                    if (told[i] || hand[i].weight < 1.0f || arms.depth[i] <= 0.5f) continue;
                    told[i] = true, ++lines;
                    const float fx = std::sin(body.yaw), fy = std::cos(body.yaw), x = hand[i].at.x - at.x, y = hand[i].at.y - at.y;
                    LOG_INFO("hands: {} arm is {:.1f} inside her ({:.1f} before its elbow swung {:.0f} deg, collarbone {:.0f}) for a hold {:.0f} out, {:.0f} ahead, "
                             "{:.0f} up", i ? "right" : "left", arms.depth[i], arms.before[i], arms.swing[i], arms.collar[i], (i ? 1.0f : -1.0f) * (x * fy - y * fx),
                             x * fx + y * fy, hand[i].at.z - at.z);
                }
            }

            if (hud::On()) {
                hud::HandTargets h;
                const auto       draw = [](const ph::Vec3& v) { return hud::Point{ v.x / k, v.y / k, v.z / k }; };
                h.have = had[0] || had[1];
                h.left = draw(hand[0].at), h.right = draw(hand[1].at);
                h.weightL = hand[0].weight, h.weightR = hand[1].weight, h.gesture = solver.Lean();
                h.swingL = arms.swing[0], h.swingR = arms.swing[1], h.depthL = arms.depth[0], h.depthR = arms.depth[1];
                /// @note The palm in each hand bone's frame, as the characters' hand IK data has it.
                if (had[0]) h.missL = PalmOff(player, 0, { hand[0].at.x, hand[0].at.y, hand[0].at.z });
                if (had[1]) h.missR = PalmOff(player, 1, { hand[1].at.x, hand[1].at.y, hand[1].at.z });
                hud::Publish(h);
            }
        }

        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, platform::hooks::Priority::Normal, "CharHands");
    }

    void Look(const Hull& hull, float facing)
    {
        if (!g_wanted.load(std::memory_order_relaxed) || !hull.valid || !hull.world || !hull.collidable) return;
        const lc::HandTunables t = Get().solver;
        /// @brief Straight ahead, half out to the side and nearly all the way (radians), at about the height of the chest.
        constexpr float kOut[] = { 0.0f, 0.7f, 1.4f };
        constexpr float kHigh  = 96.0f;
        const platform::physics::GameWorld world(hull.world, kHandsTag);
        const ph::QueryFilter              filter = SceneryFilter(*hull.collidable);
        std::vector<lc::HandHold>          faces;
        for (const float side : { -1.0f, 1.0f }) {
            const float    fx = std::sin(facing), fy = std::cos(facing);
            const ph::Vec3 from{ hull.cx * k + fx * t.shoulderAhead + fy * side * t.shoulderOut, hull.cy * k + fy * t.shoulderAhead - fx * side * t.shoulderOut,
                                 hull.feetZ * k + kHigh };
            for (const float out : kOut) {
                const float a = facing + side * out, reach = t.keep + t.lean;
                const auto  hit = world.CastRay(from, { from.x + std::sin(a) * reach, from.y + std::cos(a) * reach, from.z }, filter);
                if (!hit || std::fabs(hit->normal.z) > 0.5f) continue;
                faces.push_back({ lc::HoldKind::Face, hit->point, hit->normal });
            }
        }
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.faces = std::move(faces), s.facesAt = Now();
    }

    float PalmOff(RE::Actor* actor, std::size_t side, const RE::NiPoint3& target)
    {
        return side ? PalmMiss(actor, "NPC R Hand [RHnd]", { 0.16f, -0.04f, 3.8f }, target) : PalmMiss(actor, "NPC L Hand [LHnd]", { -0.16f, -0.04f, 3.8f }, target);
    }

    Tuning Get()
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        return s.tune;
    }

    void Set(const Tuning& t)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.tune             = t;
        s.tune.solver.keep = (std::max)(t.solver.keep, t.solver.grab + 2.0f);
    }

}  // namespace CB::feature::controller::hands
