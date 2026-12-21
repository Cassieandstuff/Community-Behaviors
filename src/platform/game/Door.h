#pragma once

#include <PCH.h>

#include <platform/hooks/VirtualSlot.h>

#include <cstddef>
#include <cstdint>

/// @file
/// @brief Doors: the engine's activation of one, and its open state.

namespace CB::platform::game {

    /// @brief TESBoundObject::Activate (vtable index 0x37) of TESObjectDOOR's own vtable.
    /// @note  Vanilla's runs locks, keys, scripts and the open state. With no NiControllerManager on the door's mesh it
    ///        flips the state at once and calls HandleOpen / HandleClose (the toggle, 0x1401d3ed0).
    /// @note  An NPC's activation may run inside its AI update, so a subscriber hands its own work to the game thread.
    struct DoorActivateSlot {
        static constexpr const char* name = "TESObjectDOOR::Activate";
        static REL::VariantID        Table() { return RE::VTABLE_TESObjectDOOR[0]; }
        static std::size_t           Index() { return 0x37; }
    };
    using DoorActivate = hooks::VirtualSlot<DoorActivateSlot, bool(RE::TESObjectDOOR*, RE::TESObjectREFR*, RE::TESObjectREFR*, std::uint8_t,
                                                                   RE::TESBoundObject*, std::int32_t)>;

    /// @return whether the engine holds `ref` open, or opening.
    inline bool DoorIsOpen(const RE::TESObjectREFR* ref)
    {
        const auto state = RE::BGSOpenCloseForm::GetOpenState(ref);
        return state == RE::BGSOpenCloseForm::OPEN_STATE::kOpen || state == RE::BGSOpenCloseForm::OPEN_STATE::kOpening;
    }

}  // namespace CB::platform::game
