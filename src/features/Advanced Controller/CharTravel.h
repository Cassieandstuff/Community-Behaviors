#pragma once

#include "CharGround.h"

#include <hky/locomotion/LinkStops.h>
#include <hky/locomotion/Travel.h>
#include <hky/nav/NavMesh.h>
#include <memory>
#include <hky/locomotion/Path.h>

#include <optional>
#include <span>
#include <vector>

/// @file
/// @brief NPCs on our own navmesh (the graph in the game, D1c): each asks the way of our tiles on one worker (cells::RouteWorld), takes it
///        part by part (locomotion::Travel, a link move by move), and asks again when it is off it or what it goes to has moved.
/// @note  Only human NPCs on CB's controller (npc_controller), where our cells are built: both ends in cells with something placed.
///        Anywhere else, and where our tiles have no way, its AI goes on with the game's own pathing.
/// @note  While one is on a way its AI's own walking is not used. It goes on thinking, and has them back where the way ends.
/// @note  A place is one's at a time (locomotion::Crowd). Who finds the one they were going to taken looks for a way round it; with none worth
///        it they keep to their own and wait in line, and go elsewhere once they have waited too long.
/// @note  Three threads meet here: the NPC's frame (Steer), the physics step (Step) and the worker. Each traveller has its own lock.

namespace CB::feature::controller::travel {

    /// @brief Who comes after the player. This session's.
    enum class Chasers : std::uint8_t { Nobody, Everyone, Nazeems };
    Chasers Chase();
    void    SetChase(Chasers who);
    /// @brief Puts Nazeems round her till there are `count` of these, and has them come after her; the town's own comes along.
    /// @note  Copies of his own record, so all he says is the game's doing. They are in a save made while they are about.
    void SendNazeems(int count);
    void RemoveNazeems();
    /// @brief Everyone near to where she stands now, and no further.
    void CallHere();
    /// @brief In a few words how many are on their way, for the page.
    std::string Words();

    /// @brief What an NPC's frame is to be in place of the AI's.
    struct Drive {
        float                heading = 0.0f, speed = 0.0f;
        std::optional<float> facing;
    };
    /// @brief Whether a traveller can make `link` into parts, as its ways are made (PartsOfPath with its own rules). On any thread.
    bool Follows(const hky::nav::Link& link, std::span<const hky::locomotion::LinkStop> stops);
    /// @brief An NPC's frame. @return false when it is the AI's
    bool Steer(RE::Actor& npc, float dt, Drive& out);
    /// @brief An NPC's physics step. @return false when it is not on a way, or walks: the ground states go on as ever
    bool Step(const ::bhkCharacterController& ctrl, const Hull& hull, float dt, hky::locomotion::TravelStep& out);
    /// @brief How far `actor` lies along the wall it hangs on (radians, Hang::Lean); 0 when it does not.
    float Lean(const RE::Actor* actor);
    /// @brief Whether `actor` is on a way now: the engine does not move it by itself.
    bool Going(const RE::Actor* actor);

    /// @brief The player's step: where she is, and whether that is a place (locomotion::Crowd::Here::on).
    void Her(const hky::physics::Vec3& feet, bool on);
    /// @brief She leaps there, or winds up to: it is hers for that long, whoever had chosen it.
    void HerLeap(const hky::physics::Vec3& to, float seconds);
    /// @brief What is no place for `self` now (locomotion::Crowd::Taken). For the player only what someone is on, or in the air to.
    void Taken(RE::FormID self, std::vector<hky::physics::Vec3>& out);
    /// @brief The ways being gone, for the view.
    void Lines(std::vector<std::vector<hky::physics::Vec3>>& out);

    /// @brief A link on a way our router wrote into an NPC's path (traversal-cell-build.md 8c-3, stage c).
    struct LinkLeg {
        hky::physics::Vec3 from, to;
        hky::nav::LinkKind kind = hky::nav::LinkKind::Leap;
        std::uint32_t      id   = 0;
        std::int32_t       source = -1;   ///< its number in its cell's build (hky::nav::Link::source): its moves are found by it
        /// @brief Not empty: no link but a narrow top (a beam, a railing) the way walks along, this its line (lc::BeamsOf): she is carried
        ///        along it, as on a link, and the follower has her again where it ends.
        std::vector<hky::physics::Vec3> beam;
    };
    /// @brief The links of the way just written for `npc`, in order (any thread); what it had before goes. When the NPC comes to one's
    ///        start, its leg is gone here (the engine's path follower held off), and the follower goes on from where it lands.
    void LinkWay(RE::FormID npc, std::vector<LinkLeg> legs);
    /// @brief Whether `npc` failed link `id` lately (any thread): the router leaves a way through it to the engine for a while.
    bool LinkFailed(RE::FormID npc, std::uint32_t id);

    /// @brief The path the engine last built for `npc` (CharPathLog's OnBuild, ours included where we answered): what it follows.
    void Built(RE::FormID npc, std::vector<hky::physics::Vec3> nodes);
    /// @brief Where `npc`, its feet at `feet` going `speed` and asked by its follower for `want` (game units, units/s), goes along the path
    ///        it was built (traversal-hfw.md P1.7, the drunken walk): toward a point ahead on it, slowed before a bend for what the bend
    ///        allows, in place of straight at its next point. [Character] bNpcPursuit.
    /// @return the horizontal velocity; none with no recent path, or off it
    std::optional<hky::physics::Vec3> Pursue(RE::FormID npc, const hky::physics::Vec3& feet, float speed, float want);
    /// @brief The path `npc` follows, for its predicted trajectory to go along as its body will; null with none (or bNpcPursuit off).
    std::shared_ptr<const hky::locomotion::Path> Following(RE::FormID npc);

}  // namespace CB::feature::controller::travel
