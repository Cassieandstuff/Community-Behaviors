#pragma once

#include <PCH.h>

#include <string_view>

/// @file
/// @brief A button to press in time, shown on a bone: "press this action, on this bone, within this long". A ring shrinks onto the
///        button as the time runs out. Any scene may ask for one; it holds no scene's rules.
/// @note  The time is the game's (input::GameClock): a pause stops it and slow time stretches it, ring and deadline alike, since the
///        picture only draws the share of time left it is given (swf/CB_Widgets, CB.Prompt).
/// @note  The picture is a TrueHUD widget, no menu: it touches neither her controls nor the camera. Without TrueHUD nothing is drawn;
///        the time and the press work the same.
/// @note  AE only, as the input buffer is: elsewhere Ask answers None.

namespace CB::feature::prompt {

    enum class State : std::uint8_t {
        None,      ///< nobody can answer it: the game's input isn't ours to read, or another's prompt is up
        Waiting,
        Pressed,   ///< in time
        Missed,
    };

    struct Request {
        std::string_view action;            ///< the control as the game names it ("Shout"): its button is read from the player's controls
        RE::ActorHandle  on;
        std::string_view bone;              ///< of `on`'s 3D, exact case. A bone it hasn't: the button sits low in the screen's middle
        float            seconds = 0.0f;    ///< game seconds to press it in
        bool             takesPress = true; ///< the game isn't handed that button while the prompt waits (it would shout as well)
    };

    /// @brief `who` asks for a prompt, every frame for as long as it wants it. The first call starts the time; the rest say how it stands.
    ///        No longer asked for, it goes away by itself, with no result.
    /// @param who names the asker, by content
    /// @note  Once Pressed or Missed it answers the same until End, or until `who` stops asking: then the next Ask starts anew.
    /// @note  What the first call asked for stays; later requests aren't read. One prompt at a time. Any thread.
    State Ask(const char* who, const Request& request);

    /// @brief `who` is done with its prompt: the next Ask starts a new one. A result being shown still plays out.
    void End(const char* who);

}  // namespace CB::feature::prompt
