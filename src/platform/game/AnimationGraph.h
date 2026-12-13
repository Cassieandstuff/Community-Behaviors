#pragma once

#include <PCH.h>

class hkbBehaviorGraph;
class hkbCharacter;
class hkbGeneratorOutput;

/// @file
/// @brief Game functions of the animation graph's frame, declared so features can call them and Override<&fn> them.

namespace CB::platform::game {

    /// @brief Hands a generated frame's float slots to the graph's slot controllers (hkVis and hkFade nodes).
    /// @note  Called after every generate, on the graph's update thread, with the final output; not called on a frame
    ///        the graph skips generating, when the last values stand. Two callers (AE 0x140bae860, 0x140bae6c0).
    void BShkbAnimationGraph_ApplyFloatSlots(RE::BShkbAnimationGraph* graph, ::hkbGeneratorOutput* output);

    /// @brief Builds the graph's two generator outputs (graph+0x220, +0x228) for its character's skeleton.
    /// @note  Each is built with Skyrim's output constructor (AE 0x140abdf40: self, bones, ragdoll bones, attributes,
    ///        hands, tracks, float slots) passing **0 hands**, where Havok's own hkbWorld step passes the character
    ///        data's numHands: so the hand IK control tracks (13-20) get no room.
    void BShkbAnimationGraph_AllocateOutputs(RE::BShkbAnimationGraph* graph);

    /// @brief Builds the output a frame generates into for `character` (on the scrap heap unless `buffer` is given),
    ///        the one hkbHandIkModifier sees.
    /// @note  Lays its tracks out itself (AE 0x140ad26b0: bones, ragdoll bones, attributes, hands, float slots, tracks,
    ///        layout) with **0 hands**, like BShkbAnimationGraph_AllocateOutputs. Callers: the graph's update and
    ///        ApplyOutputWorldFromModel, among others.
    void* hkbCharacter_MakeFrameOutput(void* out, ::hkbCharacter* character, ::hkbBehaviorGraph* behavior, void* buffer);

}  // namespace CB::platform::game
