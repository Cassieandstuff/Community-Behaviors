#pragma once

#include <PCH.h>

#include <platform/hooks/CallSite.h>

/// @file
/// @brief Game functions of actor movement, declared so features can call them and Override<&fn> them.
/// @note Free functions with the object first: the classes are CommonLib's (RE::), which this does not re-declare.

namespace RE {
    /// @brief The engine's movement message, only declared by CommonLib: what a path node's action holds (Jump, Door, PlayIdle, ...).
    /// @note  Its layout as far as a smart pointer needs it: a vtable, then the reference count at +0x08 (its constructors, e.g.
    ///        MovementMessageJump's at 0x1411fe850). Releasing the last reference calls the engine's own deleting destructor (slot 0).
    ///        Never made here.
    class MovementMessage : public BSIntrusiveRefCounted {
    public:
        virtual ~MovementMessage() = default;
    };
    static_assert(sizeof(MovementMessage) == 0x10);
}  // namespace RE

namespace CB::platform::game {

    /// @brief One frame's movement as an actor's movement controller computes it from its agents.
    /// @note Read by Actor_ApplyFrameMovement (0x1406698d0 AE): `speed` (game units/s) goes to the graph's `Speed`
    ///       (MiddleHighProcessData::currentMovementSpeed) AND, times the unit direction built from `angles` and dt,
    ///       becomes the translation handed to Actor::Move → bhkCharacterController::UpdatePhysics. One number feeds
    ///       both animation and physics. `angles[2]` goes to the process at +0xb8. `turn` is a rate (rad/s): in an
    ///       attached cell it calls Actor::SetHeading(heading + turn[2] * dt) — skipped for the player while
    ///       PlayerCharacter+0xbe5 bit 2 is set — then turn[0] (and turn[1]) go to the pitch or to the character
    ///       controller, all before Actor::Move takes the translation, so the move sees the new heading.
    struct MovementFrame {
        float angles[3];
        float speed;
        float turn[3];
    };
    static_assert(sizeof(MovementFrame) == 0x1c);

    /// @brief MovementControllerNPC's frame-movement computation (vtable +0x38): every agent's update, then the
    ///        handler, into `out`.
    /// @note Runs for every actor (the player's controller is a MovementControllerNPC too, built by
    ///       Actor::CreateMovementController), so an override filters by controller. Actor_ApplyFrameMovement calls it
    ///       in the default code-driven mode only (not ragdoll, not mounted in the ridden state, not when graph
    ///       bIsSynced takes the animation delta).
    void MovementControllerNPC_ComputeFrameMovement(RE::MovementControllerNPC* controller, float deltaTime, MovementFrame* out);

    /// @brief The actor's answer to MovementMessageWarpToLocation: it is put where the message says. The movement system's failsafe sends it when
    ///        an NPC's path has failed a few times over; doors and others do as well. Returns 1.
    /// @param message the game's own
    std::uint64_t Actor_WarpToLocation(RE::Actor* actor, void* message);
    /// @brief Actor::Move's short cut for an NPC that is OnGround, not looked at and far enough off (fNotVisibleNavmeshMoveDist:Actor; looked at,
    ///        fVisibleNavmeshMoveDist:Actor): along the navmesh, its height with it, and the character controller is not asked.
    /// @param at, by where it is and what it moves by, three floats each
    /// @return 1 when it did nothing and the controller is to move it
    std::int64_t Actor_MoveOnNavmesh(RE::Actor* actor, float* at, float* by, int flag);

    /// @brief Hands an actor's new path request to its mover: every package, combat and follower sends its request through here.
    /// @param request a BSTSmartPointer<RE::BSPathingRequest>
    /// @param a3, a4 passed on as they come (only one of them is read further down, as a pointer-sized value)
    void Actor_SubmitPathingRequest(RE::Actor* actor, void* request, void* a3, void* a4);
    /// @brief Builds the path `builder->request` asks for into `builder->solution`: the NAVI search across navmeshes, then the
    ///        detailed path by triangles and nodes. Every request type's builder runs it (the PathingRequest factory, 0x1404f21c0).
    /// @return false when no whole path was built (the solution may still hold a part: bIncompletePath)
    bool BSPathBuilder_Build(RE::BSPathBuilder* builder);
    /// @brief The detailed way between two of the solution's virtual nodes (`from`, `to`: indices into its virtualPathingNodes), over the
    ///        game's navmeshes: "Using navmeshes to build detailed path between virtual nodes %d through %d". Its nodes go onto the
    ///        solution through PathingSolution_AppendNode; the last gets the action of the virtual node it reaches (a door's).
    /// @return false when it found none (bIncompletePath says whether it got part of the way)
    bool PathBuilder_DetailedBetween(RE::BSPathBuilder* builder, std::uint32_t from, std::uint32_t to);
    /// @brief The engine's own append of a node onto a solution's currentPathingNodes: `at` copied, `tangent` with it.
    /// @return the node's index, 0xFFFFFFFF when the array could not grow
    std::uint32_t PathingSolution_AppendNode(RE::BSPathingSolution* solution, const RE::BSPathingLocation* at, const RE::NiPoint3* tangent);

    /// @brief The Follow procedure's (BGSProcedureFollow, 0x140468f10) one ask of how far the follower is from its target:
    ///        TESObjectREFR::GetDistanceBetweenSquared(follower, target, false, false), in 3D, FLT_MAX in another worldspace.
    /// @note  What it decides (1.6.1170): while the follower walks a path, the procedure takes the larger of this and the length
    ///        left on the path. Standing, it asks for a path only past the actors' bounds plus its max distance; walking, it
    ///        stops within its min distance. The same number picks walk or run (0x140680080) and how far the target may
    ///        stray before it asks again. Every other caller of the distance stays untouched.
    using FollowDistanceToTargetCall = hooks::CallSite<hooks::engine::Follow_DistanceToTargetCall, float(RE::TESObjectREFR*, RE::TESObjectREFR*, bool, bool)>;

    /// @brief What a path follower works with in a frame. @note Filled at 0x141227f90 (1.6.1170); the path, the goal and the speed come after.
    struct PathFollowContext {
        float at[3];       ///< where the actor is, game units
        float angles[3];   ///< how it stands, radians; [2] its heading
    };
    /// @brief Which way on along its path the actor is to go, into `out` (not of unit length).
    /// @return false where there is no way on: it stands at its goal already
    /// @warning Vanilla's leaves `out` as it is then, and two of its three callers never ask (0x1411b0870, 0x1411b3ad0; 1.6.1170).
    bool PathFollower_DirectionAhead(const PathFollowContext* context, float* out);
    /// @brief The heading of `direction`, three floats: 0 to 2 pi, 0 along +y, growing to the right.
    /// @warning Vanilla's never returns for a NaN: it adds full turns while the angle is "below 0".
    float HeadingOfDirection(const float* direction);

    /// @brief What an NPC's planner has come to for this frame, before the mover smooths it: `frame` is the part read here.
    /// @note  It holds the circles (moving, 0x1c each) and boxes (0xa8 each) in the way at +0x00 and +0x20 (1.6.1170).
    struct MovementPlan {
        std::byte     obstacles[0x40];
        MovementFrame frame;   ///< angles[2] is the heading in the world to go, speed how fast
    };
    static_assert(offsetof(MovementPlan, frame) == 0x40);
    /// @brief The planner's last word: whether what it means to do runs into anyone within about a second, and if so another
    ///        way: 45 or 90 degrees to either side of `asked`, then slower, else speed 0 (it waits).
    /// @param asked the way its path goes: angles[3], then the speed
    /// @note  Where the way is free `plan` is left as it was. Runs inside MovementControllerNPC_ComputeFrameMovement.
    void MovementPlanner_StepRound(void* planner, MovementPlan* plan, const float* asked);

    /// @brief What the AI asks SelectIdle for. Game units, seconds, radians.
    /// @note Filled at 0x141219750 (a path's start), 0x141218820 and 0x1411b3cb0 (its end), 1.6.1170.
    struct SelectIdleRequest {
        enum class Kind : std::int32_t { PathStart = 0, PathEnd = 1, LargeDelta = 2 };
        Kind  kind;
        float velocity[3];       ///< now
        float turnRate[3];       ///< now
        float displacement[3];   ///< 0 for a start or an end
        float turn[3];           ///< from the facing now to the one wanted, +-pi: the path's first direction, or the goal's facing
        float wanted[3];         ///< the velocity wanted, [1] the speed
    };
    static_assert(offsetof(SelectIdleRequest, turn) == 0x28);

    /// @brief MovementControllerNPC's choice of a canned clip to move by (IMovementSelectIdle, vtable slot 1): the idles
    ///        under ActionPathStart, ActionPathEnd or ActionLargeMovementDelta whose conditions hold and whose motion
    ///        `filter` takes, into `picked`. False = no clip fits, and the caller moves the actor without one.
    /// @note AI only: path followers ask as a path starts or ends (a human's NPC_TurnToWalk* and NPC_Turn*), the
    ///       large-delta agent on a sharp change of speed. Only in high process.
    /// @note `chooser` is the controller's IMovementSelectIdle base, `request` a SelectIdleRequest.
    bool MovementControllerNPC_SelectIdle(RE::IMovementSelectIdle* chooser, const void* request, void* filter, void* picked);

}  // namespace CB::platform::game
