#pragma once

#include <hky/interface/AnimationDef.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

/// @file
/// @brief What the adsf projection needs of each animation, kept between launches so a launch parses only the animations
///        that changed: their duration, annotation tracks, motion record, motion target and preload flag.
/// @note  A cold projection parsed every animation's whole keyframe YAML, 40 s for 6,094 animations (2026-12-25 log); the
///        projection reads only these five fields (hky compile/AnimDataProjection.cpp).
/// @warning When the projection (or the override pick in AnimationDataServer.cpp) reads another field of AnimationDef, add
///        it to PutDef, GetDef and Keep and raise kVersion. Nothing fails to compile otherwise: a kept animation would
///        silently give that field's default.

namespace CB::core::serve {

    /// @brief The kept summaries: read once before a projection, looked up from any thread during it, written after it.
    class AnimationSummaries {
    public:
        /// @brief Reads the file at `path` if it was written by this compiler (`stamp`) and is whole; otherwise starts empty.
        /// @note  A file of another compiler, a broken, truncated or half-written one, or none at all is never believed: every
        ///        animation is then parsed, and the file written again. Deleting it is always harmless.
        void Load(const std::filesystem::path& path, std::string_view stamp);

        /// @return the summary of the animation at `key` whose text is `text`, if one is kept for exactly that text; a hit
        ///         is kept for the file written next as well.
        /// @note  The text's length and its FNV-1a 64 are compared: a changed animation always misses. Any thread.
        [[nodiscard]] std::optional<hky::anim::AnimationDef> Find(const std::string& key, std::string_view text) const;

        /// @brief Keeps the summary of `def`, parsed from `text`, for the file written next. Any thread.
        void Keep(const std::string& key, std::string_view text, const hky::anim::AnimationDef& def);

        /// @brief Writes every summary kept this launch (and only those), atomically.
        /// @return false with `err` set when it couldn't; the next launch then parses everything again.
        bool Save(const std::filesystem::path& path, std::string& err) const;

        [[nodiscard]] std::size_t Loaded() const noexcept { return m_loaded.size(); }
        [[nodiscard]] std::size_t Hits() const;

    private:
        struct Entry {
            std::uint64_t           size = 0, hash = 0;
            hky::anim::AnimationDef def;   ///< the five fields alone
        };

        std::string                            m_stamp;
        std::unordered_map<std::string, Entry> m_loaded;   ///< read-only once Load returns
        mutable std::mutex                     m_lock;
        mutable std::unordered_map<std::string, Entry> m_kept;   ///< under m_lock; Find adds its hits
        mutable std::size_t                    m_hits = 0;   ///< under m_lock
    };

}  // namespace CB::core::serve
