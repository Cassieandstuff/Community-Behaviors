#pragma once

#include <hky/locomotion/RootOffset.h>

#include <cstdint>

class hkbCharacter;

/// @file
/// @brief The root offset's driver (traversal plan 2t): once a character's root graph has made its pose, it moves the pose's root bone by what
///        is between the drawn body and the one physics moves, within what the graph's CBRootOffsetControlsModifier allows.
/// @note  Before the hands (HandIkSolve, whose step on the same hook runs outside this one) and before the foot IK, which the game runs on
///        this output after: an arm or a leg reaches from where the body is drawn.
/// @note  Nothing goes back: the controller, the actor's position and every reader of it stay physics'.

namespace CB::feature::rootoffset {

    enum class Part : std::int8_t { Place, Turn };     ///< schema/metadata/enums/RootOffsetPart
    /// @brief Who asks for the offset: RootOffsetSource. One answers so far; another is a case in the driver's Ask.
    enum class Source : std::int8_t { PoseSearch };

    /// @brief What `character`'s graph allows of one part this frame, and whom that part follows; `timestep` is the graph's. Not said in a
    ///        frame, nothing is.
    void Allow(const ::hkbCharacter* character, Part part, const hky::locomotion::RootOffsetLimit& limit, Source source, float timestep);

    /// @brief Where `character` is drawn off physics, in physics' own frame, as of the last frame: for the source that is to cover it.
    /// @return false, and nothing, when she is drawn where physics has her
    bool OffsetOf(const ::hkbCharacter* character, hky::locomotion::RootTravel& out);

}  // namespace CB::feature::rootoffset
