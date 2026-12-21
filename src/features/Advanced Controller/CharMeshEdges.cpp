#include "PCH.h"

#include "CharMeshEdges.h"
#include "CharDebugHud.h"
#include "CharSpots.h"

#include <platform/profile/Hitch.h>
#include <platform/physics/GameWorld.h>
#include <platform/physics/Triangles.h>

#include <BSHavok/bhkCollisionFilter.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <utility>
#include <vector>

namespace CB::feature::controller::mesh {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        platform::physics::QueryTag kReadTag{ "char.mesh.read" };
        platform::physics::QueryTag kAskTag{ "char.mesh.ask" };

        constexpr float k = ph::kHavokToGame;
        /// @brief How far round her is read (game units): to the sides, under her feet and over them.
        constexpr float  kAround = 320.0f, kUnder = 160.0f, kOver = 320.0f;
        constexpr float  kMoved  = 64.0f;   ///< read again once she is this far from where it last was ...
        constexpr double kOld    = 1.0;     ///< ... or after this many seconds, for what moves
        constexpr int    kRays   = 60;      ///< a step, for asking

        std::atomic<bool> g_on{ false };

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        struct Found {
            lc::MeshLips lips;
            float        ms = 0.0f;
        };
        /// @brief The physics thread's alone; never freed, so a search still running at exit has somewhere to end.
        struct State {
            lc::MeshLips                      lips;
            std::future<Found>                search;
            std::vector<lc::MeshTriangle>     triangles;
            platform::physics::TriangleReport read;
            ph::Vec3                          readAt;
            double                            readTime = -1.0e9, toldAt = -1.0e9, comparedAt = -1.0e9;
            float                             worstRead = 0.0f, searchMs = 0.0f;
            int                               up = 0, down = 0;   ///< how often the triangle under her feet faced up, and down
            lc::EdgeAgreement                 agree;
        };
        State& S()
        {
            static State* s = new State;
            return *s;
        }

        /// @brief Whether the ground she stands on faces up by its winding: 1, or -1 for down, 0 for no triangle close under her.
        int FacesUp(const std::vector<lc::MeshTriangle>& triangles, const ph::Vec3& feet)
        {
            const auto side = [&](const ph::Vec3& a, const ph::Vec3& b) { return (b.x - a.x) * (feet.y - a.y) - (b.y - a.y) * (feet.x - a.x); };
            for (const lc::MeshTriangle& t : triangles) {
                const float p = side(t.a, t.b), q = side(t.b, t.c), r = side(t.c, t.a);
                if (!((p > 0 && q > 0 && r > 0) || (p < 0 && q < 0 && r < 0))) continue;
                /// @note Its height under her, weighed by the opposite sides.
                const float z = (q * t.a.z + r * t.b.z + p * t.c.z) / (p + q + r);
                if (std::fabs(z - feet.z) < 6.0f) return p > 0 ? 1 : -1;
            }
            return 0;
        }

        /// @brief The layers that stop her, by the game's own table, less what is never scenery, and less terrain and ground, which the ring
        ///        takes no edge from either (RingTunables::groundLayers).
        std::uint64_t Layers(const ::hkpCollidable& self)
        {
            const ::bhkCollisionFilter* filter = ::bhkCollisionFilter::s_singleton;
            const std::uint64_t         stops  = filter ? filter->m_layerTable[self.getCollisionFilterInfo() & 0x3f] : ~0ull;
            return stops & ~SceneryFilter(self).ignoreLayers & ~(1ull << 13 | 1ull << 17);
        }
    }

    bool On() { return g_on.load(std::memory_order_relaxed); }
    void SetOn(bool on)
    {
        if (g_on.exchange(on, std::memory_order_relaxed) != on) LOG_INFO("config: the mesh edge test view is {} for this session", on ? "on" : "off");
    }

    std::span<const lc::MeshLips::Spot> Lips() { return S().lips.Spots(); }

    void Look(const Hull& hull, std::span<const std::span<const lc::EdgePoint>> ring)
    {
        if ((!On() && !spots::On()) || !hud::On() || !hull.valid || !hull.world || !hull.collidable) return;
        State&         s   = S();
        const double   now = Now();
        const ph::Vec3 feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };

        if (s.search.valid() && s.search.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            Found f    = s.search.get();
            s.lips     = std::move(f.lips);
            s.searchMs = f.ms;
        }
        const float moved = std::hypot(feet.x - s.readAt.x, feet.y - s.readAt.y, feet.z - s.readAt.z);
        if (!s.search.valid() && (moved > kMoved || now - s.readTime > kOld)) {
            platform::physics::TriangleBox box;
            box.min = { feet.x - kAround, feet.y - kAround, feet.z - kUnder }, box.max = { feet.x + kAround, feet.y + kAround, feet.z + kOver };
            box.layers  = Layers(*hull.collidable);
            s.read      = platform::physics::ReadTriangles(hull.world, kReadTag, box, s.triangles);
            s.worstRead = (std::max)(s.worstRead, s.read.ms);
            s.readAt = feet, s.readTime = now;
            if (const int up = FacesUp(s.triangles, feet)) ++(up > 0 ? s.up : s.down);
            /// @note The search is milliseconds of plain arithmetic over a town's triangles, so it is not this thread's: one worker, one search
            ///       at a time. What was asked goes with it, in a copy; until it is back the last edges are asked about and shown.
            s.search = std::async(std::launch::async, [lips = s.lips, triangles = s.triangles]() mutable {
                /// @note Below the game's own threads, and back after: the thread is the runtime's, and is used again.
                const HANDLE self = GetCurrentThread();
                const int    was  = GetThreadPriority(self);
                SetThreadPriority(self, THREAD_PRIORITY_BELOW_NORMAL);
                const ::CB::platform::profile::hitch::Busy hitchBusy("mesh edges: lip search");
                const auto from = std::chrono::steady_clock::now();
                lips.Set(triangles);
                const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
                SetThreadPriority(self, was);
                return Found{ std::move(lips), ms };
            });
        }

        const platform::physics::GameWorld world(hull.world, kAskTag);
        const int                          left = s.lips.Ask(world, SceneryFilter(*hull.collidable), feet, kRays);
        if (!On()) return;
        if (now - s.comparedAt > 0.5) s.agree = lc::CompareEdges(ring, s.lips.Spots(), feet, kAround - 20.0f), s.comparedAt = now;

        hud::MeshEdges out;
        const auto     at    = [](const ph::Vec3& p) { return hud::Point{ p.x / k, p.y / k, p.z / k }; };
        const auto     spots = s.lips.Spots();
        int            open = 0, buried = 0, level = 0;
        for (std::size_t i = 0; i < spots.size(); ++i) {
            open += spots[i].state == lc::LipState::Free, buried += spots[i].state == lc::LipState::Buried, level += spots[i].state == lc::LipState::Level;
            if (i == 0 || spots[i].first) continue;
            const lc::LipState a = spots[i - 1].state, b = spots[i].state;
            const bool         lip = a == lc::LipState::Free && b == lc::LipState::Free;
            const bool         waits = (a == lc::LipState::Unknown || a == lc::LipState::Free) && (b == lc::LipState::Unknown || b == lc::LipState::Free);
            if (waits) out.lines.push_back({ at(spots[i - 1].p.at), at(spots[i].p.at), lip });
        }
        const auto percent = [](float part, float whole) { return whole > 1.0f ? 100.0f * part / whole : -1.0f; };
        out.bodies = s.read.bodies, out.triangles = s.read.triangles, out.round = s.read.round, out.full = s.read.full;
        out.paths = s.lips.Paths(), out.left = left;
        out.readMs = s.read.ms, out.worstMs = s.worstRead, out.searchMs = s.searchMs;
        out.up = s.up, out.down = s.down;
        out.ringInMesh = percent(s.agree.tracedInMesh, s.agree.traced), out.meshInRing = percent(s.agree.meshInTraced, s.agree.mesh);
        hud::Publish(std::move(out));

        if (now - s.toldAt > 5.0 && left == 0 && s.agree.mesh > 0.0f) {
            s.toldAt = now;
            LOG_INFO("mesh edges at ({:.0f}, {:.0f}, {:.0f}): {} triangles of {} bodies read in {:.2f} ms (worst {:.2f}), {} edges in {:.2f} ms on a worker; "
                     "places: {} free, {} buried, {} level; {} round shapes left out{}; the ring's {:.0f} units are on them for {:.0f}, their {:.0f} in the ring for "
                     "{:.0f}; the ground under her faced up {} times, down {}",
                     feet.x, feet.y, feet.z, s.read.triangles, s.read.bodies, s.read.ms, s.worstRead, s.lips.Paths(), s.searchMs, open, buried, level, s.read.round,
                     s.read.full ? ", and full" : "", s.agree.traced, s.agree.tracedInMesh, s.agree.mesh, s.agree.meshInTraced, s.up, s.down);
        }
    }

}  // namespace CB::feature::controller::mesh
