#include "PCH.h"

#include "platform/traversal/Traversal.h"

#include "platform/physics/QueryTag.h"
#include "platform/physics/Triangles.h"

#include <RE/T/TESObjectCELL.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace CB::platform::traversal {

    namespace {
        namespace lc = hky::locomotion;
        namespace ph = hky::physics;
        namespace wd = CB::platform::world;

        constexpr float kCell = 4096.0f, kSquare = 128.0f, kBorder = 256.0f;
        constexpr int   kSide = 33;   ///< land heights a side: 32 squares of 128
        const float     kUnset = std::numeric_limits<float>::quiet_NaN();

        /// @brief One exterior cell's land as its collision lies (33 by 33 heights, 128 apart from its corner) and its water.
        struct Land {
            RE::FormID         cell = 0, space = 0;
            int                x = 0, y = 0;
            std::vector<float> heights = std::vector<float>(kSide * kSide, kUnset);
            float              lo = 0.0f, hi = 0.0f;
            float              water = kUnset;   ///< its water's surface, NaN when it has none
            std::uint64_t      version = 0;      ///< which reading of it this is
            bool               read = false;
        };
        struct Built {
            std::shared_ptr<const lc::CellField> field;
            std::vector<std::uint64_t>           versions;   ///< of itself and its eight neighbours, when built
        };
        struct State {
            std::mutex                                                 mutex;
            std::unordered_map<RE::FormID, Land>                       land;
            std::map<std::tuple<RE::FormID, int, int>, RE::FormID>     at;   ///< (worldspace, x, y) to the cell attached there
            std::unordered_map<RE::FormID, bool>                       interior;
            std::unordered_map<RE::FormID, Built>                      built;
            std::unordered_map<RE::FormID, wd::CellInfo>               info;
            std::uint64_t                                              versions = 0;
        };
        /// @note Leaked on purpose, as the models' state.
        State& S()
        {
            static auto* s = new State;
            return *s;
        }

        /// @brief The land's collision in the cell's grid square, its corners' heights kept: false when the land isn't there yet.
        /// @note  The land's shape gives each half square as a triangle (Triangles.cpp), so every corner of the 128 grid is a vertex of one.
        bool ReadLand(const wd::CellInfo& info, Land& out)
        {
            auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(info.cell);
            if (!cell) return false;
            ::bhkWorld* world = reinterpret_cast<::bhkWorld*>(cell->GetbhkWorld());
            if (!world) return false;
            static CB::platform::physics::QueryTag tag("traversal: a cell's land");
            CB::platform::physics::TriangleBox      box;
            const float                             x0 = float(info.x) * kCell, y0 = float(info.y) * kCell;
            box.min = { x0 - 1.0f, y0 - 1.0f, -1.0e6f }, box.max = { x0 + kCell + 1.0f, y0 + kCell + 1.0f, 1.0e6f };
            /// @note The land alone: the cell's meshes are what a whole cell's box would read most of, and none of them is kept here.
            box.fixedOnly = true, box.landOnly = true;
            std::vector<lc::MeshTriangle>                       tris;
            std::vector<CB::platform::physics::TriangleSource> sources;
            CB::platform::physics::ReadTriangles(world, tag, box, tris, &sources);
            int got = 0;
            out.lo = 1e30f, out.hi = -1e30f;
            for (std::size_t t = 0; t < tris.size(); ++t) {
                if (!sources[t].land) continue;
                for (const ph::Vec3& v : { tris[t].a, tris[t].b, tris[t].c }) {
                    const float fi = (v.x - x0) / kSquare, fj = (v.y - y0) / kSquare;
                    const int   i = int(std::lround(fi)), j = int(std::lround(fj));
                    if (i < 0 || j < 0 || i >= kSide || j >= kSide || std::fabs(fi - float(i)) > 0.05f || std::fabs(fj - float(j)) > 0.05f) continue;
                    float& h = out.heights[std::size_t(j) * kSide + std::size_t(i)];
                    if (std::isnan(h)) ++got;
                    h = v.z, out.lo = (std::min)(out.lo, v.z), out.hi = (std::max)(out.hi, v.z);
                }
            }
            if (got < kSide * kSide / 2) return false;
            /// @note The cell's water, flat across its square (XCLW); none when the cell has none.
            if (cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater)) out.water = cell->GetExteriorWaterHeight();
            return true;
        }

        /// @brief The cell and its eight neighbours as read when a field is built, copied so it is built outside the lock.
        struct Around {
            int         x = 0, y = 0;    ///< the middle cell's grid square
            const Land* cells[3][3]{};   ///< [dy + 1][dx + 1]; null where none is read
            std::vector<Land> kept;      ///< the copies they point into
        };

        /// @brief The land's height at (x, y) from the cells round it, between its corners; NaN off every land read.
        float HeightAt(const Around& a, float x, float y)
        {
            const int cx = int(std::floor(x / kCell)), cy = int(std::floor(y / kCell)), dx = cx - a.x, dy = cy - a.y;
            if (dx < -1 || dx > 1 || dy < -1 || dy > 1 || !a.cells[dy + 1][dx + 1]) return kUnset;
            const Land& l  = *a.cells[dy + 1][dx + 1];
            const float fi = (x - float(cx) * kCell) / kSquare, fj = (y - float(cy) * kCell) / kSquare;
            const int   i  = std::clamp(int(fi), 0, kSide - 2), j = std::clamp(int(fj), 0, kSide - 2);
            const float u = fi - float(i), v = fj - float(j);
            const auto  h = [&](int p, int q) { return l.heights[std::size_t(q) * kSide + std::size_t(p)]; };
            const float h00 = h(i, j), h10 = h(i + 1, j), h01 = h(i, j + 1), h11 = h(i + 1, j + 1);
            if (std::isnan(h00) || std::isnan(h10) || std::isnan(h01) || std::isnan(h11)) return kUnset;
            return (h00 * (1 - u) + h10 * u) * (1 - v) + (h01 * (1 - u) + h11 * u) * v;
        }
        void Read(const wd::CellInfo& info)
        {
            Land land;
            land.cell = info.cell, land.space = info.space, land.x = info.x, land.y = info.y;
            if (!ReadLand(info, land)) return;
            {
                State&           s = S();
                std::scoped_lock lock(s.mutex);
                land.read    = true;
                land.version = ++s.versions;
                s.land[info.cell] = std::move(land);
            }
            detail::SourcesChangedNow();
        }

        class Listener final : public wd::Listener {
        public:
            void CellAttached(const wd::CellInfo& cell) override
            {
                {
                    State&           s = S();
                    std::scoped_lock lock(s.mutex);
                    s.info[cell.cell]     = cell;
                    s.interior[cell.cell] = cell.interior;
                    if (!cell.interior) s.at[{ cell.space, cell.x, cell.y }] = cell.cell;
                }
                if (!cell.interior) Read(cell);
            }
            /// @note The land's collision can come after its cell is attached: read again once its first bodies are in, if not read yet.
            void CellSettled(RE::FormID id) override
            {
                wd::CellInfo info;
                {
                    State&           s  = S();
                    std::scoped_lock lock(s.mutex);
                    const auto       it = s.info.find(id);
                    if (it == s.info.end() || it->second.interior) return;
                    const auto land = s.land.find(id);
                    if (land != s.land.end() && land->second.read) return;
                    info = it->second;
                }
                Read(info);
            }
            void CellDetaching(const wd::CellInfo& cell) override
            {
                State&           s = S();
                std::scoped_lock lock(s.mutex);
                s.land.erase(cell.cell), s.built.erase(cell.cell), s.info.erase(cell.cell), s.interior.erase(cell.cell);
                if (const auto it = s.at.find({ cell.space, cell.x, cell.y }); it != s.at.end() && it->second == cell.cell) s.at.erase(it);
            }
        };

        Listener                    g_listener;
        [[maybe_unused]] const bool g_subscribed = wd::Subscribe(&g_listener);
    }  // namespace

    FieldAnswer FieldFor(RE::FormID cell)
    {
        State&                     s = S();
        Around                     a;
        std::vector<std::uint64_t> versions;
        float                      water = kUnset, lo = 1e30f, hi = -1e30f;
        {
            std::scoped_lock lock(s.mutex);
            if (const auto it = s.interior.find(cell); it == s.interior.end()) return { nullptr, true };
            else if (it->second) return { nullptr, false };
            const auto land = s.land.find(cell);
            if (land == s.land.end() || !land->second.read) return { nullptr, true };
            const Land& l = land->second;
            a.x = l.x, a.y = l.y, water = l.water;
            a.kept.reserve(9);
            /// @note Built again only when it or a neighbour has been read again since: a field given out never changes.
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto at    = s.at.find({ l.space, l.x + dx, l.y + dy });
                    const auto nb    = at == s.at.end() ? s.land.end() : s.land.find(at->second);
                    const bool there = nb != s.land.end() && nb->second.read;
                    versions.push_back(there ? nb->second.version : 0);
                    if (!there) continue;
                    lo = (std::min)(lo, nb->second.lo), hi = (std::max)(hi, nb->second.hi);
                    a.kept.push_back(nb->second);
                }
            if (const auto b = s.built.find(cell); b != s.built.end() && b->second.field && b->second.versions == versions) return { b->second.field, false };
        }
        std::size_t k = 0;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx)
                if (versions[std::size_t((dy + 1) * 3 + dx + 1)] != 0) a.cells[dy + 1][dx + 1] = &a.kept[k++];
        const float x0 = float(a.x) * kCell - kBorder, y0 = float(a.y) * kCell - kBorder;
        /// @note Up to a tall building over the land's highest, and a little under its lowest.
        const ph::Vec3 min{ x0, y0, lo - 512.0f }, max{ x0 + kCell + 2.0f * kBorder, y0 + kCell + 2.0f * kBorder, hi + 4096.0f };
        auto           field = std::make_shared<lc::CellField>(min, max);
        const float    below = min.z - 1.0f;
        field->AddLandscape([&](float x, float y) {
            const float h = HeightAt(a, x, y);
            return std::isnan(h) ? below : h;
        });
        if (!std::isnan(water) && water > min.z)
            field->AddWater({ float(a.x) * kCell, float(a.y) * kCell, min.z }, { float(a.x) * kCell + kCell, float(a.y) * kCell + kCell, max.z }, min.z, water);
        std::shared_ptr<const lc::CellField> made = std::move(field);
        std::scoped_lock                     lock(s.mutex);
        /// @note Kept only while the cell is still attached, and only over an older one: two builders may race to the same cell.
        if (s.land.contains(cell)) {
            Built& b = s.built[cell];
            if (b.versions != versions || !b.field) b.field = made, b.versions = std::move(versions);
        }
        return { made, false };
    }
}  // namespace CB::platform::traversal
