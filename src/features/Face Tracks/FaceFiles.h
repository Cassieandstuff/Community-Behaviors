#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

/// @file
/// @brief The files that say which shapes a face has beyond the game's own, and where they are (game-free).
/// @note  The only place that knows their format: today the ini files of the Performance Capture mod, read as they are.

namespace CB::feature::face {

    /// @brief Paths under Data.
    inline constexpr const char* kExtensionsFile = "SKSE/Plugins/MuFacialExpressionExtended/performance capture.ini";
    inline constexpr const char* kCategoryFolder = "SKSE/Plugins/MuFacialExpressionExtended/Morphs";

    inline std::string Folded(std::string_view text)
    {
        std::string out(text);
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    }

    /// @brief A tri's path the way both the files and the head part records can be compared: lower case, backslashes, from
    ///        below Data/meshes.
    inline std::string TriKey(std::string_view path)
    {
        std::string out = Folded(path);
        std::ranges::replace(out, '/', '\\');
        for (const std::string_view root : { "data\\", "meshes\\" })
            if (out.starts_with(root)) out.erase(0, root.size());
        return out;
    }

    namespace detail {

        inline std::string_view Trimmed(std::string_view text)
        {
            const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
            while (!text.empty() && space(text.front())) text.remove_prefix(1);
            while (!text.empty() && space(text.back())) text.remove_suffix(1);
            return text;
        }

        /// @brief Calls `line(text)` for every line that is not empty and not a `#` or `;` comment.
        template <class Fn>
        void EachLine(std::string_view text, Fn&& line)
        {
            if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
            while (!text.empty()) {
                const auto end  = text.find('\n');
                const auto each = Trimmed(text.substr(0, end));
                text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
                if (!each.empty() && each.front() != '#' && each.front() != ';') line(each);
            }
        }

    }  // namespace detail

    /// @brief A head part's own tri (TriKey) to the tris that add shapes to it, in the file's order.
    using Extensions = std::unordered_map<std::string, std::vector<std::string>>;

    /// @brief Adds the `ExtensionFile = <main tri>, <extra tri>, ...` lines of `text`.
    /// @note  A main tri may have several lines: heads of different makers share a path, and the point count tells which
    ///        extra tri fits.
    inline void ReadExtensions(std::string_view text, Extensions& out)
    {
        detail::EachLine(text, [&](std::string_view line) {
            const auto at = line.find('=');
            if (at == std::string_view::npos || Folded(detail::Trimmed(line.substr(0, at))) != "extensionfile") return;
            std::string_view         rest = line.substr(at + 1);
            std::vector<std::string> files;
            while (!rest.empty()) {
                const auto comma = rest.find(',');
                const auto file  = detail::Trimmed(rest.substr(0, comma));
                if (!file.empty()) files.push_back(TriKey(file));
                rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
            }
            if (files.size() < 2) return;
            auto& extras = out[files.front()];
            for (std::size_t i = 1; i < files.size(); ++i)
                if (std::ranges::find(extras, files[i]) == extras.end()) extras.push_back(files[i]);
        });
    }

    /// @brief Adds the shape names of the `<category>|<shape>` lines of `text`, each once, whatever its case.
    inline void ReadShapeNames(std::string_view text, std::vector<std::string>& out)
    {
        detail::EachLine(text, [&](std::string_view line) {
            const auto at = line.find('|');
            if (at == std::string_view::npos) return;
            const auto name = detail::Trimmed(line.substr(at + 1));
            if (name.empty()) return;
            const auto same = [&](const std::string& each) { return Folded(each) == Folded(name); };
            if (std::ranges::none_of(out, same)) out.emplace_back(name);
        });
    }

}  // namespace CB::feature::face
