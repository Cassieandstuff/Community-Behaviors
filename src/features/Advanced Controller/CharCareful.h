#pragma once

/// @file
/// @brief The left trigger with her weapons away (the user's, 2026-12-15; combat-design.md 1): she walks, and her leaps go to the next thing there is
///        and not to the one that flows (locomotion::RouteAsk::flow). Let go of, she runs, and they do.
/// @note  The game's own Left Attack, whatever key that is: on a mouse its right button. Vanilla draws the weapons with it; with them away it does not
///        any more, and Ready Weapon still does. Drawn it is vanilla's.

namespace CB::feature::controller::careful {

    /// @brief [Character] bCarefulTrigger (char_careful) at launch, then SetOn.
    bool On();
    void SetOn(bool on);
    /// @brief It is held, and her weapons are away. Any thread.
    bool Held();

}  // namespace CB::feature::controller::careful
