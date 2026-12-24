#pragma once

#include <cstddef>
#include <cstdint>

class IAnimationClipLoader;
class hkbContext;

/// @file
/// @brief The clip loader at 64 bits (the experiment anim64.loader, AE only): AnimationFileManagerSingleton's five
///        IAnimationClipLoader slots, the resolver, triple lookup and binder below them, ported from the exe with the
///        binding index 64-bit throughout. Everything they reach below is already 32-bit or keyed by CRC triple.

namespace CB::feature::widen {

    /// @brief IAnimationClipLoader::loadAnimation with a 64-bit index: loads the animation at `index` (no clip involved).
    /// @return false while it is still loading.
    bool LoadAnimation(::IAnimationClipLoader* loader, const ::hkbContext& context, std::int64_t index);

    /// @brief IAnimationClipLoader::unloadAnimation with a 64-bit index: releases what LoadAnimation loaded.
    void UnloadAnimation(::IAnimationClipLoader* loader, const ::hkbContext& context, std::int64_t index);

    /// @brief Keeps the animations at `indices` of the context's character loaded in the animation EntryDB for the rest
    ///        of the session: each is asked to stream in, and once loaded one reference to it is held and never released.
    /// @note  Why: a loaded entry's last release hands it back to the EntryDB, which may evict it, and the next load of
    ///        that index streams it in again while its clip shows the reference pose (the motion-matching node
    ///        released its children's animations on every deactivation, and the player A-posed for a frame or two
    ///        after each charge jump). With the entry held, every character's loader binds it on its first ask.
    /// @note  Keyed by CRC triple, so characters sharing a project share the hold. AE only (the EntryDB calls have no
    ///        SE pin); elsewhere it does nothing.
    /// @return how many of them were new to the hold
    std::size_t HoldResident(const ::hkbContext& context, const std::int64_t* indices, std::size_t count);

    /// @brief Takes a reference to each held animation that has loaded since; asks again for any still out after a few
    ///        seconds. Cheap once all are in. Any thread.
    void PumpResident();

}  // namespace CB::feature::widen
