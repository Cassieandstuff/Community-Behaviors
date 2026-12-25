#pragma once

#include "FaceFiles.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

/// @file
/// @brief A tri file's shapes, and adding one to a head's points (game-free).

namespace CB::feature::face {

    /// @brief How far one point moves at weight 1, before the shape's scale.
    struct Offset {
        std::uint16_t point = 0;
        std::int16_t  x = 0, y = 0, z = 0;
    };

    struct Shape {
        float               scale = 0.0f;
        std::vector<Offset> offsets;  ///< the moved points only
    };

    /// @brief One tri file: a shape per name of the category, empty where the file has none of that name.
    struct Tri {
        std::uint32_t      points = 0;
        std::vector<Shape> shapes;
    };

    namespace detail {

        /// @brief Reads a file's bytes in order; past the end it reads zeros and says so.
        class Bytes {
        public:
            explicit Bytes(std::span<const std::uint8_t> data) : m_data(data) {}
            [[nodiscard]] bool Good() const { return m_good; }

            const std::uint8_t* Take(std::uint64_t size)
            {
                if (!m_good || size > m_data.size() - m_at) {
                    m_good = false;
                    return nullptr;
                }
                const auto* at = m_data.data() + m_at;
                m_at += static_cast<std::size_t>(size);
                return at;
            }

            template <class T>
            T Read()
            {
                T out{};
                if (const auto* at = Take(sizeof(T))) std::memcpy(&out, at, sizeof(T));
                return out;
            }

        private:
            std::span<const std::uint8_t> m_data;
            std::size_t                   m_at   = 0;
            bool                          m_good = true;
        };

    }  // namespace detail

    /// @brief Reads the shapes named in `category` out of a FaceGen tri (FRTRI003): its points, triangles and texture
    ///        coordinates are skipped.
    /// @return false, with `why`, for a file that is not one or ends early.
    inline bool ReadTri(std::span<const std::uint8_t> file, std::span<const std::string> category, Tri& out, std::string& why)
    {
        detail::Bytes bytes(file);
        const auto*   magic = bytes.Take(8);
        if (!magic || std::memcmp(magic, "FRTRI003", 8) != 0) {
            why = "not a FRTRI003 file";
            return false;
        }
        std::uint32_t head[14];
        for (auto& each : head) each = bytes.Read<std::uint32_t>();
        const std::uint64_t points = head[0], triangles = head[1], quads = head[2], pointLabels = head[3], surfaceLabels = head[4],
                            textured = head[5], shapes = head[7], extraPoints = head[9];
        const bool hasTexture = (head[6] & 1) != 0;
        if (points == 0 || points > 0xFFFF) {
            why = "a head of " + std::to_string(points) + " points";
            return false;
        }
        bytes.Take((points + extraPoints) * 12 + triangles * 12 + quads * 16);
        for (std::uint64_t i = 0; i < pointLabels && bytes.Good(); ++i) {
            bytes.Take(4);
            bytes.Take(bytes.Read<std::uint32_t>());
        }
        for (std::uint64_t i = 0; i < surfaceLabels && bytes.Good(); ++i) {
            bytes.Take(16);
            bytes.Take(bytes.Read<std::uint32_t>());
        }
        if (hasTexture) bytes.Take(textured == 0 ? points * 8 : textured * 8 + triangles * 12 + quads * 16);

        std::vector<std::string> wanted;
        for (const auto& name : category) wanted.push_back(Folded(name));
        out.points = static_cast<std::uint32_t>(points);
        out.shapes.assign(category.size(), {});
        for (std::uint64_t i = 0; i < shapes && bytes.Good(); ++i) {
            const auto       length = bytes.Read<std::uint32_t>();
            const auto*      text   = bytes.Take(length);
            const auto       scale  = bytes.Read<float>();
            const auto*      moves  = bytes.Take(points * 6);
            if (!text || !moves) break;
            std::string_view name(reinterpret_cast<const char*>(text), length);
            name            = name.substr(0, name.find('\0'));
            const auto found = std::ranges::find(wanted, Folded(name));
            if (found == wanted.end()) continue;
            Shape& shape = out.shapes[static_cast<std::size_t>(found - wanted.begin())];
            if (!shape.offsets.empty()) continue;
            shape.scale = scale;
            for (std::uint32_t p = 0; p < out.points; ++p) {
                std::int16_t move[3];
                std::memcpy(move, moves + std::size_t{ p } * 6, sizeof(move));
                if (move[0] || move[1] || move[2]) shape.offsets.push_back({ static_cast<std::uint16_t>(p), move[0], move[1], move[2] });
            }
            shape.offsets.shrink_to_fit();
        }
        if (!bytes.Good()) why = "it ends early";
        return bytes.Good();
    }

    /// @brief Adds `shape` at `weight` to `points`, four floats each, the fourth left alone.
    /// @pre   `points` holds at least as many points as the shape's tri.
    inline void AddShape(float* points, const Shape& shape, float weight)
    {
        const float by = shape.scale * weight;
        for (const Offset& o : shape.offsets) {
            float* const p = points + std::size_t{ o.point } * 4;
            p[0] += static_cast<float>(o.x) * by;
            p[1] += static_cast<float>(o.y) * by;
            p[2] += static_cast<float>(o.z) * by;
        }
    }

}  // namespace CB::feature::face
