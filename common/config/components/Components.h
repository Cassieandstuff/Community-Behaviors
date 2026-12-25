#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief The components other plugins declare to the compile (<CB-Components.h>): reading and checking their messages,
///        and the one order every declaration is used in. Game-free, so cb-tests checks it.

namespace CB::config::components {

    /// @brief One variable or event as CB keeps it: copied out of a plugin's message, or read from a BDI file.
    struct Declaration {
        std::string          source;    ///< "plugin:<SKSE sender>" or "bdi:<file name>": the owner every report names
        bool                 isEvent = false;
        std::string          project;   ///< path identity (PathKey), relative to Data/Meshes: "actors/character"
        std::string          graph;     ///< path identity, relative to each matching project's folder; empty = every graph
        std::string          name;      ///< byte-exact
        std::string          type;      ///< variables: a VariableType name, "VARIABLE_TYPE_REAL"
        std::int32_t         word = 0;  ///< BOOL and INTs: the value; REAL: its bits
        std::array<float, 4> quad{};    ///< VECTOR3/4 and QUATERNION
    };

    /// @brief What reading one message decided (a CB_ComponentsStatus), also written back into it where it fits.
    struct Outcome {
        std::uint32_t status = 0;
        std::string   detail;
    };

    /// @brief Reads one CB_ComponentsMessage of `dataLen` bytes at `data`, sent by SKSE plugin `sender`.
    /// @param closed declarations have closed: the message is LATE and nothing is read.
    /// @post  On TAKEN every component is appended to `out`; on anything else `out` is untouched (one bad component
    ///        refuses the message). `status`, `readVersion` and `detail` are written back only where both the message's
    ///        `size` and `dataLen` hold them.
    /// @note  Checks, in order: the sizes, the version, bytes past the sizes this CB reads (must be 0: NEWER), each
    ///        component's reserved fields (NEWER), kind and type (below 16 is a Havok number by mistake: INVALID; above the
    ///        known ones: NEWER), names (non-empty, under 256 bytes, no control characters) and values against their type.
    Outcome Read(void* data, std::uint32_t dataLen, std::string_view sender, bool closed, std::vector<Declaration>& out);

    /// @brief Puts one source's declarations in their one order: kind, name, project, graph, type, value.
    /// @note  Never arrival order: SKSE loads plugins in the order the folder lists them, and the order decides each new
    ///        variable's number, so it changes the compiled bytes. Two plugins may share a sender name; their messages add
    ///        up, and this order makes the result the same either way.
    void Sort(std::vector<Declaration>& decls);

    /// @return a hash of `decls` in their order, for the cache key's line for their source.
    std::uint64_t Hash(const std::vector<Declaration>& decls);

}  // namespace CB::config::components
