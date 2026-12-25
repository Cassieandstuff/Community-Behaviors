#pragma once

#include <PCH.h>

/// @note TrueHUD's header is vendored as published; its inline RequestPluginAPI calls GetModuleHandle with a narrow
///       string, which CB's UNICODE build maps to the wide function. The macro is pointed at the narrow one for it alone.
#pragma push_macro("GetModuleHandle")
#undef GetModuleHandle
#define GetModuleHandle GetModuleHandleA
#include <external/TrueHUD/TrueHUDAPI.h>
#pragma pop_macro("GetModuleHandle")

#include <cstdint>
#include <string_view>

/// @file
/// @brief CB's one connection to TrueHUD (a soft dependency) and its one widget library.
/// @note  TrueHUD keeps ONE widget library per plugin: its AS LoadCustomWidgets recreates the plugin's container, so a
///        second load would drop the first library and every widget in it. Every CB widget therefore lives in
///        CB_Widgets.swf (swf/CB_Widgets, compiled by BUILDER), loaded once here, its widget types registered here.

namespace CB::platform::hud {

    /// @brief Relative to Data/Interface, where BUILDER stages swf/CB_Widgets.
    constexpr std::string_view kWidgetsSwf = "CommunityBehaviors/CB_Widgets.swf";

    /// @brief CB's widget types with TrueHUD, unique within this plugin's widgets.
    constexpr std::uint32_t kTargetMarker = 0x4342544D;   ///< 'CBTM', symbol CB_TargetMarker
    constexpr std::uint32_t kPrompt = 0x43425052;   ///< 'CBPR', symbol CB_Prompt

    /// @brief TrueHUD's API, connected (and the widget library loaded) on the first call; nullptr without TrueHUD.
    /// @pre   Main thread, at or after SKSE's kDataLoaded.
    TRUEHUD_API::IVTrueHUD1* Api();

    /// @brief CB's SKSE plugin handle, as TrueHUD keys its widgets.
    SKSE::PluginHandle Handle();

    /// @brief Whether CB_Widgets.swf loaded and every type above is registered. Any thread.
    bool WidgetsReady();

}  // namespace CB::platform::hud
