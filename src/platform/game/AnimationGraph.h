#pragma once

#include <PCH.h>

class hkbGeneratorOutput;

/// @file
/// @brief Game functions of the animation graph's frame, declared so features can call them and Override<&fn> them.

namespace CB::platform::game {

    /// @brief Hands a generated frame's float slots to the graph's slot controllers (hkVis and hkFade nodes).
    /// @note  Called after every generate, on the graph's update thread, with the final output; not called on a frame
    ///        the graph skips generating, when the last values stand. Two callers (AE 0x140bae860, 0x140bae6c0).
    void BShkbAnimationGraph_ApplyFloatSlots(RE::BShkbAnimationGraph* graph, ::hkbGeneratorOutput* output);

}  // namespace CB::platform::game
