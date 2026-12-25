#pragma once

#include <hky/locomotion/WayWalk.h>

#include <cstdint>
#include <optional>
#include <vector>

/// @file
/// @brief The player led along a way on her own feet, CBPathModifier's `walk` (item reach plan, IR-5): hky::locomotion::WayWalk with the game under
///        it. The graph's node asks, a physics step looks for the way, the movement update puts it in place of her stick.
/// @note  One walk at a time, and hers alone: who else wants her led asks through a CBPathModifier too, or waits.
/// @note  Everything here is thread-safe.

namespace CB::feature::controller {
    struct Hull;
}

namespace CB::feature::path::walk {

    /// @name What sends her somewhere
    /// @{
    /// @brief On, if it is off: her stick is watched, and held one way breaks it off. She is not led yet.
    void Begin();
    /// @brief On, resting, and what the next question goes by that no graph knows: her body, with which hands are free, and whose turn it is.
    /// @note  The node asks again after this even for the goal it had. Never stated, the body is measured off the actor with both hands free.
    /// @note  After it the graph does not hear that she has arrived before Arrive.
    void Prepare(const hky::locomotion::ReachBody& body, hky::locomotion::Hand turn);
    /// @brief What starts on her arrival can start: the node raises its end event, now or once she is there.
    void Arrive();
    /// @brief Holds her where she is, turned as `to` faces.
    void Hold(const hky::locomotion::Stand& to);
    void Rest();
    void End();
    /// @}

    struct Now {
        hky::locomotion::WayWalk::At at = hky::locomotion::WayWalk::At::Off;
        bool                         there   = false;   ///< at the stand, and turned
        bool                         broke   = false;   ///< her stick ended it
        bool                         pushing = false;   ///< she holds her stick; false while nothing reads it (the camera, the graph moving her)
        const char*                  why     = "";      ///< Fails: a literal
        hky::locomotion::Stand       to;
        float                        left = 0.0f;
        std::uint32_t                turn = 0;          ///< another number each time someone changed what she does
    };
    Now State();
    /// @brief Whether the stick the movement model has is this walk's, not the player's.
    bool Leads();

    /// @name The graph's node
    /// @{
    struct Wish {
        hky::locomotion::Goal   goal;
        hky::locomotion::Offset offset;
        float                   longest = 0.0f;
        bool                    breaks  = true;
    };
    /// @brief Looks for a way for `actor`, the player, and leads her there. @return the question's number, for the rest of these
    std::uint32_t Ask(RE::Actor& actor, const Wish& wish);
    /// @brief Leads her a way that is known.
    std::uint32_t Go(hky::locomotion::StandWay way, bool breaks);
    /// @brief Another number after each Prepare.
    std::uint32_t Prepared();
    hky::locomotion::WayWalk::Told Tell(std::uint32_t turn);
    /// @brief The corners of the way found for question `turn`; none while it is looked for, or when she is led by something else since.
    std::optional<std::vector<hky::physics::Vec3>> Corners(std::uint32_t turn);
    /// @brief An attachment takes over the hold (WayWalk::Pin), turned to `at` when nothing led her to a stand.
    /// @return the number it holds her under, for State and Let; 0: whoever has her does not want her held
    std::uint32_t Pin(const RE::Actor& actor, const hky::physics::Vec3& at);
    /// @brief The node is done with question `turn`: unless something else has her since, it ends.
    void Let(std::uint32_t turn);
    /// @}

    /// @brief One physics step of the player's: looks for the way asked for, one search a step. Nothing asked, it costs nothing.
    void Solve(const controller::Hull& hull);

}  // namespace CB::feature::path::walk
