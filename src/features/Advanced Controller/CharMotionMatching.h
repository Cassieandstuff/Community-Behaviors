#pragma once

#include "CharFacing.h"

#include <hky/locomotion/ClipTravel.h>
#include <hky/locomotion/Warp.h>
#include <hky/locomotion/BodyTurn.h>
#include <hky/locomotion/Footfalls.h>
#include <hky/locomotion/PoseHistory.h>
#include <hky/locomotion/PoseSearch.h>
#include <hky/locomotion/SlopeLayer.h>

#include <array>
#include <string>
#include <vector>

/// @file
/// @brief Motion matching: the character's side, which sets the graph variables its chooser asks and what its query object is
///        filled from (CharPoseQuery.h), and the node's side, its per-character run and its database.
/// @note  The predictor's query comes from the physics thread; the graph variables are written in the per-frame movement
///        hook (the update thread), where the engine itself hands the graph its `Speed`; the node reads both on the job
///        updating its graph.

class hkbContext;

namespace CB::feature::controller::motion {

    class PoseSearchGenerator;

    /// @brief The predictor's query: where the character will be and face at the database's sample times ahead
    ///        (engine::anim::features::kAhead, real seconds), where they were and faced that long ago (kBack), and how they
    ///        face and move now (kNow), in the current root space (x right, y forward), game units.
    struct Query {
        hky::locomotion::QueryTrajectory samples{};
        /// @brief The request (the stick at its speed cap) in world space, game units/s: a jump in it forces a search.
        float desiredX = 0, desiredY = 0;
    };

    /// @brief Whether motion matching runs (char_motion_matching); the predictor builds no query otherwise.
    bool On();

    /// @brief [Character] bFreeFoot (char_free_foot) at launch, then SetFreeFoot: the search is told when a foot comes down, and that it is the one she did
    ///        not push off with. Needs an Advanced Locomotion with contact channels.
    bool FreeFoot();
    void SetFreeFoot(bool on);

    /// @brief How far a move's clip may be played off its own pace and way before the log says a clip is missing: everyone's, for the session.
    /// @note  Thread-safe.
    hky::locomotion::GapLimits GapLimits();
    void SetGapLimits(const hky::locomotion::GapLimits& limits);

    /// @brief `actor`'s latest query, which its graph's query object is filled from (CharPoseQuery.h).
    /// @note  Called by the predictor each step.
    void Publish(RE::FormID actor, const Query& q);
    /// @brief The predictor has no query for `actor` this step: the node searches nothing until the next.
    void PublishNoQuery(RE::FormID actor);

    /// @brief One update of `context`'s character's matcher for `node`: reads its graph's variables, searches when one is
    ///        due (every 0.1 s, at once near a clip's end, on a sharp change of the request, or on an interrupt) and writes
    ///        what plays next to the variables the graph binds.
    /// @param restart forget what played: the graph is coming back to the node.
    /// @return the child that plays next, -1 when the matcher has none (no database yet, no query yet, or no actor)
    int RunMatcher(const ::hkbContext& context, PoseSearchGenerator& node, float timestep, bool restart);
    /// @brief `actor`'s hands are wanted free within `seconds` (a leap to a hold): the graph hears `HandsFree`, which sheathes what is drawn as vanilla's
    ///        Unequip does, and a sheathe still going a moment before that time is cut short, the weapon's own mark raised if it was still to come.
    /// @note  Asks nothing of the game's code: what a cut leaves out, it raises as the clip would have.
    void FreeHands(RE::Actor* actor, float seconds);
    /// @brief Drops what is kept for the node at this address: a new one has taken it.
    void ForgetNode(const void* node);

    /// @return the database `spec` states, measured through `rig`, null until it is built; the first request queues its build
    /// @note  Thread-safe. Equal selectors over equal rigs share one database, whichever graphs and characters they come from.
    const hky::locomotion::Database* DatabaseFor(const hky::locomotion::DatabaseSpec& spec,
                                                        const hky::anim::Rig& rig = {});

    /// @brief SetTimeToLand's value when the predicted path doesn't land within its horizon (GASP's open upper bound).
    inline constexpr float kNoLanding = 999.0f;

    /// @brief The predictor's landing time for the chooser's MM_TimeToLand: seconds until its predicted path is first
    ///        grounded, kNoLanding when it isn't within the horizon. Read only while `actor` is airborne (0 on the
    ///        ground), so the predictor may publish it every step.
    /// @note  Thread-safe: the predictor (physics thread) writes it, the frame hook (update thread) reads it.
    void SetTimeToLand(RE::FormID actor, float seconds);

    /// @brief What distance matching reads of a character, as of its latest movement frame.
    /// @brief The movement model's distances distance matching plays by (the engine's).
    using Distances = hky::locomotion::Distances;

    /// @brief `actor`'s distances from the movement model (locomotion::PredictStopDistance, PredictPivotDistance).
    /// @return false when no movement frame has published them (CB does not drive the actor)
    /// @note  Thread-safe: the frame hook writes them, graph nodes read them. Also written to the graph variables
    ///        MM_DistanceToStop and MM_DistanceToPivot where a graph declares them.
    bool DistancesOf(RE::FormID actor, Distances& out);

    /// @brief The distance curve of the clip `animationName` (byte-exact, below the character folder) from `marker`,
    ///        measured from its animation unit on first use and kept.
    /// @return null when CB ships no unit for it, or before the load order is read (asked again later)
    /// @note  Thread-safe. The first ask for a clip measures it on the asking thread (a few milliseconds).
    std::shared_ptr<const hky::locomotion::DistanceCurve> DistanceCurveOf(const std::string& animationName,
                                                                                 hky::locomotion::DistanceMarker marker);


    /// @brief The root of the clip `animationName` frame by frame (x, y, z) in its own space, and the ledge its curves LedgeForward and
    ///        LedgeHeight mark in it, from its animation unit.
    /// @return false when CB ships no unit for it, it marks none, or the load order is not read yet
    /// @note  Thread-safe, and slow: the whole unit is read and measured. Call it once, off the game's threads.
    bool RootPathOf(const std::string& animationName, std::vector<float>& root, double& dt, float& ledgeForward, float& ledgeHeight);

    /// @brief The root motion of the clip `animationName` as the warp reads it (HKY `WarpClipOf`, traversal-hfw.md P1.1): from its animation
    ///        unit, measured on first use and kept.
    /// @return null when CB ships no unit for it, or before the load order is read (asked again later)
    /// @note  Thread-safe; the first ask for a clip measures it on the asking thread (milliseconds). A vanilla clip's motion is its adsf
    ///        record (HKY's other `WarpClipOf`), which CB does not keep once served: not read here until a warp needs one.
    std::shared_ptr<const hky::locomotion::WarpClip> ClipMotionOf(const std::string& animationName);

    /// @brief What `actor`'s pose search node plays now: its clip, how far into it, and how fast.
    struct Playing {
        std::string clip;        ///< the clip generator's animationName
        double      time = 0.0;  ///< seconds of the clip's own time, carried on to now at `rate`
        std::array<hky::locomotion::HandMarks, 2> hands;   ///< when each hand leaves its hold and takes the next, 0 the left, 1 the right (HoldInMove)
        int         pointing = 0;        ///< the hand the clip has off its hold to point: -1 left, 1 right, 0 none (PointIn::clipHand)
        float       rate = 1.0f; ///< clip seconds a second
        double      ago  = 0.0;  ///< seconds since a node last showed it
        bool        traversal = false;   ///< it carries her body: a Traversal node shows it (a step state's), or an event picked it. Not the locomotion's search
        std::uint32_t play = 0;          ///< another number each time a clip is started or a move begins in the one that plays, whoever's and whichever node's
    };
    /// @return false with none shown within `within` seconds (the graph is elsewhere)
    /// @note  Thread-safe.
    bool PlayingOf(RE::FormID actor, Playing& out, double within = 0.25);

    /// @brief PlayingOf as HKY's warp and path take it. No clip in it: none shown lately.
    /// @param withMotion fill in its root motion too (ClipMotionOf): the first ask for a clip measures it on the asking thread
    /// @note  Thread-safe.
    hky::locomotion::ClipNow Plays(RE::FormID actor, bool withMotion = true);

    /// @brief What the player's node plays now, for her footfalls (locomotion::NextFootfalls): the clip's feet, where in it she is, its rate.
    /// @return false with no clip playing, none lately (the graph is elsewhere), or one whose feet were not measured
    /// @note  Thread-safe. The feet are the database's, which is never freed.
    bool PlayerFeet(hky::locomotion::FeetPlaying& out);

    /// @brief What `actor`'s pose search node asks of its drawn root (features/Root Offset): how its clip's root went in its last update, and
    ///        how soon it wants the body back on the capsule.
    /// @return false with none running lately; no travel in it for a clip without root positions, or a traversal's, whose travel the body
    ///         itself is given
    bool AskOf(RE::FormID actor, hky::locomotion::RootAsk& out);

    /// @brief Which of `actor`'s limbs the clip its pose search node plays has down now, by its Contact channels' bones, into `out`.
    /// @note  Through the first half of a blend what it comes from says it: that is what is mostly drawn.
    /// @return false, and none, with no such node running lately, or a traversal's, whose clip carries the body itself
    bool ContactsOf(RE::FormID actor, std::vector<hky::locomotion::BoneDown>& out);

    /// @brief What the clip `actor`'s pose search node plays leaves to its body (features/Body Turn): its way and its turns against where `actor` goes.
    /// @return false as ContactsOf, or where nobody predicts its path
    bool BodyAskOf(RE::FormID actor, hky::locomotion::BodyAsk& out);

    /// @brief How steep `actor`'s predicted way is, and where in its stride the clip is that plays (CBWorldSensorModifier reads the first for stairs).
    /// @return false as BodyAskOf; in the air and sneaking as well
    bool SlopeAskOf(RE::FormID actor, hky::locomotion::SlopeAsk& out);
    /// @brief The clip `animationName` (as a clip generator names it), from its animation unit.
    /// @return none when CB ships no unit for it or the load order is not read yet
    /// @note  Thread-safe, and slow, as RootPathOf.
    std::optional<hky::anim::AnimationDef> AnimationOf(const std::string& animationName);

    /// @brief The player's motion matching state for a diagnostic line: the clip, its database and frame playing, the
    ///        dead blend's time left and the seconds since the last switch.
    std::string Describe();

}  // namespace CB::feature::controller::motion
