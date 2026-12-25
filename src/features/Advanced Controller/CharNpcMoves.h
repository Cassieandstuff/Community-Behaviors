#pragma once

#include <hky/runtime/Physics.h>

namespace hky::nav { struct Link; }

/// @file
/// @brief NPCs make our links' moves as the player makes hers (npc-moves.md): one ParkourRun of moves' per traveller, given the link's
///        moves one by one (cells::SpotsOf), each played by the clip her graph's pose search picks for it, the move timed by that clip.
/// @note  Its own source file: ParkourRun.h brings Hop.h's Hold, which clashes with Holds.h's (through Travel.h) in CharTravel.cpp.
/// @note  The debug choice `travel.newMoves` (DevBench), on: off, a link is gone as before, by the old hang clip, for the comparison only. It
///        goes with the old parkour.
/// @invariant Begin and End on the NPC's frame (Steer), Step on its physics step; each traveller's state has its own lock.
/// @note  Done or Failed, the run goes on being stepped for kClosing seconds without holding the body: it says TR_MovesEnd again for a
///        clip that answered late (a refused or late move is cancelled first, so the graph never stays in a hang).

namespace CB::feature::controller::npcmoves {

    /// @brief Whether NPCs take our links' moves on ParkourRun.
    bool On();

    /// @brief Starts `npc` on `link`'s moves, from where it stands. @return false: none to give (the link's build is gone, or it has no move
    ///        the run takes), and the caller goes the old way
    bool Begin(RE::Actor& npc, const hky::nav::Link& link);

    /// @brief What the physics step is to do with the body.
    struct Motion {
        enum class Do : std::uint8_t {
            Own,      ///< the body goes on its own (a move let it go, the next not under way yet)
            Carry,    ///< it moves at `velocity`, nothing else
            Wait,     ///< it stays where the run holds it (a hang between moves)
            Done,     ///< every move made: the link is over where it should end
            Failed,   ///< a move refused, or the run let go short of its end
        };
        Do                 does = Do::Own;
        hky::physics::Vec3 velocity;
        float              heading = 0.0f;
        bool               air     = false;   ///< no floor under it
    };
    /// @brief One physics step of a traveller on its link's moves: `feet` and `velocity` its body's, `grounded` its controller's.
    Motion Step(RE::Actor& npc, const hky::physics::Vec3& feet, const hky::physics::Vec3& velocity, bool grounded, float dt);

    /// @brief Whether `npc` has a run: on a link's moves, or after them while the run still tells its graph (Step goes on being asked).
    bool Running(RE::FormID npc);
    /// @brief Whether it is on a link's moves now: no other link is to be taken.
    bool Moving(RE::FormID npc);
    /// @brief Its body is not stepped any more (out of sight): the moves are given up, and its graph is told they ended.
    void Abort(RE::Actor& npc);
    /// @brief The run goes at once.
    void End(RE::FormID npc);

}  // namespace CB::feature::controller::npcmoves
