#pragma once

#include <masher/Masher.h>

/// @file
/// @brief Advanced Input (bAdvancedInput): CB reads every input event at the game's one dispatch point, before any
///        sink (PlayerControls, menus, the camera) sees it, into its own buffer. This is the query side.
/// @note  The buffer is MASHER's (libs-MASHER): CB's copy keeps it only while bAdvancedInput is on (core/ui/UiInput.cpp
///        initialises MASHER); off, every query answers its idle value and Frame() stays 0. Every event still reaches
///        the game unchanged.
/// @note  Thread-safe: the buffer is written on the main thread and read from anywhere (the movement frame runs on
///        job threads). Times are real seconds (steady clock), not game time.

namespace CB::feature::input {

    using masher::Axis2;
    using masher::Device;
    using masher::Key;
    using masher::kHistory;

    using masher::Frame;
    using masher::HeldFor;
    using masher::IsDown;
    using masher::LastPress;
    using masher::Mouse;
    using masher::Pressed;
    using masher::Released;
    using masher::Stick;
    using masher::Tapped;

}  // namespace CB::feature::input
