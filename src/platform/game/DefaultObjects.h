#pragma once

#include <PCH.h>

#include <cstddef>
#include <cstdint>

/// @note windows.h's GetObject macro (GetObjectW) would rename BGSDefaultObjectManager::GetObject.
#undef GetObject

/// @file
/// @brief The default objects CB reads, by the index each runtime's BGSDefaultObjectManager keeps them at.
/// @note Facts from each exe: the manager's description table (one 0x18-byte entry per object, named), its forms at
///       +0x20 and its "initialized" bools after them (InitItemImpl and Load walk both):
///       - 1.5.97: table 0x141db5e80, 364 objects, bools at +0xb80 (0x1402c0a60);
///       - 1.6.1170: table 0x141fd8f50, 366 objects, bools at +0xb90 (0x140315470);
///       - 1.7.104: table 0x14207bf40, 372 objects, bools at +0xbc0 (0x14031bad0); its six new objects sit between 158
///         and the mount keyword.
///       Other 1.6 builds are taken to keep 1.6.1170's layout. VR goes through CommonLib's DefaultObjectID.

namespace CB::platform::game {

    /// @brief Where one default object sits: its index before 1.7.99, from 1.7.99, and CommonLib's id for VR.
    struct DefaultObjectSlot {
        std::uint16_t       flat;
        std::uint16_t       from1799;
        RE::DefaultObjectID vr;
    };

    inline constexpr DefaultObjectSlot kKeywordHorse{ 155, 155, RE::DefaultObjectID::kKeywordHorse };
    inline constexpr DefaultObjectSlot kKeywordNPC{ 157, 157, RE::DefaultObjectID::kKeywordNPC };
    inline constexpr DefaultObjectSlot kKeywordMount{ 346, 352, RE::DefaultObjectID::kKeywordMount };
    inline constexpr DefaultObjectSlot kPlayerVoiceMale{ 14, 14, RE::DefaultObjectID::kPlayerVoiceMale };
    inline constexpr DefaultObjectSlot kPlayerVoiceMaleChild{ 15, 15, RE::DefaultObjectID::kPlayerVoiceMaleChild };
    inline constexpr DefaultObjectSlot kPlayerVoiceFemale{ 16, 16, RE::DefaultObjectID::kPlayerVoiceFemale };
    inline constexpr DefaultObjectSlot kPlayerVoiceFemaleChild{ 17, 17, RE::DefaultObjectID::kPlayerVoiceFemaleChild };
    inline constexpr DefaultObjectSlot kDialogueVoiceCategory{ 136, 136, RE::DefaultObjectID::kDialogueVoiceCategory };
    inline constexpr DefaultObjectSlot kDialogueOutputModel3D{ 147, 147, RE::DefaultObjectID::kDialogueOutputModel3D };
    inline constexpr DefaultObjectSlot kDialogueOutputModel2D{ 148, 148, RE::DefaultObjectID::kDialogueOutputModel2D };

    /// @return the default object at `slot` as a `T`, null while the manager has not initialized it or it is no `T`.
    template <class T>
    T* DefaultObjectOf(const DefaultObjectSlot& slot)
    {
        auto* manager = RE::BGSDefaultObjectManager::GetSingleton();
        if (!manager) return nullptr;
        if (REL::Module::IsVR()) {
            T** at = manager->GetObject<T>(slot.vr);
            return at ? *at : nullptr;
        }
        const REL::Version version = REL::Module::get().version();
        const bool         late    = version >= REL::Version{ 1, 7, 99, 0 };
        const std::size_t  bools   = late ? 0xbc0 : version >= REL::Version{ 1, 6, 0, 0 } ? 0xb90 : 0xb80;
        const std::size_t  index   = late ? slot.from1799 : slot.flat;
        const auto*        base    = reinterpret_cast<const std::byte*>(manager);
        if (!reinterpret_cast<const bool*>(base + bools)[index]) return nullptr;
        RE::TESForm* form = reinterpret_cast<RE::TESForm* const*>(base + 0x20)[index];
        return form ? form->As<T>() : nullptr;
    }

}  // namespace CB::platform::game
