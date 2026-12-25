#pragma once

#include <cstdint>
#include <string_view>

/// @file
/// @brief CB's own Havok type registries, standing where vanilla's would: the type-info registry (finishes every object
///        a packfile places, by class name), the vtable-class registry and the class-name registry.
/// @note  Why three globals are enough (RE'd, AE 1.6.1170): every consumer reaches the registries through
///        hkBuiltinTypeRegistry's getters, which read g_hkTypeInfoRegistry / g_hkVtableClassRegistry /
///        g_hkClassNameRegistry, or reads those globals directly (three functions), always calling through the object's
///        vtable. Havok's start-up (hkBaseSystem::init, from WinMain) creates a singleton only while its global is null,
///        then registers every built-in type into whatever the globals hold.
/// @note  Every slot forwards to vanilla's code on vanilla's own field layout, and logs. A class named in
///        [HavokRuntime] sOwnTypes (default hkbClipGenerator) is CB's: the registry hands out CB's record for it, whose
///        finish constructor runs vanilla's and then stamps CB's copy of the vtable, and a node's cloneNode slot in that
///        copy stamps it on clones too. A node's activate slot counts the calls that reach it. Every slot still runs
///        vanilla's function.
/// @warning Exe code that tests an object's vtable against vanilla's would see an owned object as another class. None
///          does for hkbClipGenerator or hkbTimerModifier (AE 1.6.1170: their vtables are only stored by constructors
///          and returned by getVtable); check before owning another class.

namespace CB::platform::classes {

    /// @brief Puts CB's registries in Havok's three registry globals.
    /// @pre   Called from SKSEPluginLoad, which SKSE runs before WinMain, so before Havok's start-up creates any.
    /// @note  Leaves vanilla's in charge when a global is already set, or a registry symbol has no pin on this runtime.
    void InstallTypeRegistries();

    /// @brief CB's stand-down (core/bootstrap/Compat.h): gives Havok back its own registries if Havok has not used CB's
    ///        yet (its start-up then creates vanilla's), and otherwise keeps CB's forwarding with nothing owned.
    /// @return true when the globals were handed back, false when Havok had started (owned classes then keep vanilla's
    ///         vtable on every object, since the stand-down comes before any behavior loads).
    bool HandBackTypeRegistries();

    /// @brief A feature's hook on an owned class's objects: after CB's finish constructor (`source` null), or on a fresh
    ///        copy cloneNode made (`source` the original). It runs on the loading or cloning thread.
    using ObjectHook = void (*)(void* object, const void* source);

    /// @brief Runs `hook` on every loaded and cloned object of owned class `cls` (named exactly, and in sOwnTypes).
    /// @pre   Called before Havok's start-up registers the class: from a static initializer.
    /// @note  One hook per class; registering another for the same class is refused (logged).
    void OnOwnedObject(std::string_view cls, ObjectHook hook);

    /// @brief A feature's hook on an owned node class's activate, called with the object before vanilla's activate runs.
    using ActivateHook = void (*)(void* object);

    /// @brief Runs `hook` before every activate of owned node class `cls` that dispatches through CB's vtable.
    /// @pre   As OnOwnedObject: from a static initializer. One hook per class.
    void OnOwnedActivate(std::string_view cls, ActivateHook hook);

    /// @return how many times an owned node class's activate has run through CB's vtable (0 for a class CB does not own).
    /// @note  Against a count of every route (the takeover cell's), the rest ran on objects carrying vanilla's vtable:
    ///        ones vanilla's constructors built outside the packfile loader and cloneNode.
    std::uint64_t ActivationsThroughOwnedVtable(std::string_view cls);

    /// @brief Logs what the registries have seen (objects finished per class, since start-up) and whether the globals
    ///        still hold CB's. Called at kDataLoaded and after each new or loaded game.
    void ReportTypeRegistries();

}  // namespace CB::platform::classes
