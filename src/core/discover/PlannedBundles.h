#pragma once

#include "core/discover/BundleReader.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

/// @file
/// @brief The bundles a launch uses, in the one order every reader of them follows.

namespace CB::core::discover {

    /// @brief One bundle of the plan.
    struct PlannedBundle {
        std::string                 stem;   ///< its load-order handle (PathKey of the file's stem)
        std::filesystem::path       path;
        int                         rank = 0;   ///< base-first position (lower = base)
        std::optional<BundleReader> reader;     ///< open for every mod (its manifest was read); Skyrim's opens in Reader()

        /// @return the bundle's reader, opened on first use; null when it can't be read.
        /// @note Skyrim's is left closed until asked for: opening it reads every one of its units' headers, and a
        ///       reader that only needs the mods (the set data) shouldn't pay for that.
        BundleReader* Reader()
        {
            if (!reader) reader = BundleReader::Open(path);
            return reader ? &*reader : nullptr;
        }
    };

    /// @brief Every bundle under `dataDir`/community_behaviors/plugins in the Resolver's order: masters first,
    ///        loadorder.txt breaking ties among peers, then the stem; a bundle whose declared master is absent is left out.
    /// @note  The graphs (the Resolver) and the animation data (the adsf, asdsf and speed servers) read the bundles
    ///        through this, so a mod that's dropped or ordered under its master changes neither or both.
    /// @note  Skyrim's manifest isn't read: every bundle masters it implicitly and it masters nothing.
    /// @param warnings gets the planner's warnings and the bundles that couldn't be opened; may be null.
    std::vector<PlannedBundle> PlannedBundles(const std::filesystem::path& dataDir, const std::filesystem::path& loadOrderIni,
                                              std::vector<std::string>* warnings = nullptr);

}  // namespace CB::core::discover
