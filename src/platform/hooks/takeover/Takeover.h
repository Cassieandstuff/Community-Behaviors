#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief The runtime takeover: every vanilla Havok function CB reimplements gets a jump at its entry to CB's code, so
///        every route into it — vtable, direct call, another plugin's call — runs CB's implementation.
/// @note Which code runs is chosen per class from a code source. `dll` is the CB SDK compiled into this plugin
///       (DllSource.h). settings.ini `[HavokRuntime]`: `bEnable` (the havok_runtime flag), `sOnly` (a comma list of
///       classes, empty = every class), `<Class>=dll|off` (absent = dll). Class names are compared exactly.

namespace CB::platform::hooks {

    /// @brief One vanilla function a code source replaces, with its replacement ready to run.
    struct Replacement {
        std::string_view name;
        std::string_view mangled;
        std::uint32_t    vanillaRva = 0;
        std::uint32_t    vanillaLength = 0;
        /// @brief FNV-1a 64 of vanilla's bytes as shipped: a loaded function that hashes otherwise was patched by
        ///        someone else (or is another build) and keeps vanilla.
        std::uint64_t    vanillaHash = 0;
        std::uintptr_t   entry = 0;
    };

    /// @brief Where a class's replacement code comes from.
    class ICodeSource {
    public:
        virtual ~ICodeSource() = default;
        [[nodiscard]] virtual const char* Name() const noexcept = 0;
        [[nodiscard]] virtual std::vector<std::string> Classes() const = 0;
        /// @return how many functions the source can provide, over all its classes.
        [[nodiscard]] virtual std::size_t Count() const noexcept = 0;
        /// @return `cls`'s replacements, placed and ready to run.
        /// @post The source owns the code, for the life of the process.
        [[nodiscard]] virtual std::vector<Replacement> Provide(std::string_view cls) = 0;
    };

    /// @brief Jumps every enabled class's vanilla functions to their replacements.
    /// @pre Called once, from SKSEPluginLoad, BEFORE hooks::InstallAll: Override<&fn> then finds each function's cell,
    ///      and any plugin loading later layers on top of the entry jumps.
    void InstallTakeover();

    /// @return the cell of the installed function whose symbol is `mangled`, or nullptr when it is not installed
    ///         (takeover off, class off, patched by another plugin, too short); `why` says which.
    /// @note Every route into such a function reaches its entry jump, which jumps through this cell: whatever the cell
    ///       holds runs it (CB's implementation, or an Override chain ending in it).
    [[nodiscard]] std::uintptr_t* FindCell(std::string_view mangled, std::string* why = nullptr);

    /// @return the address of the plugin's own compiled body for `mangled` (an SDK body the export ships), or 0 when the
    ///         plugin has none and the name binds to vanilla through the shim.
    /// @note  The plugin's other shipped bodies call this one directly, never through vanilla's entry or a cell: an
    ///        Override must also sit on it, or those calls skip its subscribers.
    [[nodiscard]] std::uintptr_t PluginBody(std::string_view mangled);

    /// @brief Restores vanilla for any replaced function whose body another plugin patched after InstallTakeover
    ///        (a call-site hook inside it would otherwise sit in code that no longer runs). Logs the summary.
    /// @pre Called at kDataLoaded, once every plugin has installed its hooks.
    void RecheckTakeover();

    /// @brief Hands every replaced function back to vanilla, for CB's stand-down (core/bootstrap/Compat.h).
    /// @note  An entry that still holds CB's jump gets vanilla's bytes back. One another plugin's entry detour sits on keeps
    ///        that detour, which reaches CB's matched body; the chains pass through when stood down, so that body runs
    ///        with no subscriber, as vanilla does.
    /// @return how many functions stay behind another plugin's detour (CB's matched body runs them).
    std::size_t HandBackTakeover();

    /// @return one line per replaced function another plugin patched after the takeover installed: its name, and where
    ///         the patch sits and what it reaches ("OpenAnimationReplacer.dll+0x1234"). For a stand-down's snapshot.
    std::vector<std::string> ForeignPatches();

}  // namespace CB::platform::hooks
