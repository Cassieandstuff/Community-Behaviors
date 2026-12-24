#include "PCH.h"

#include "platform/physics/Triangles.h"

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>
#include <Physics/Collide/Shape/Convex/Triangle/hkpTriangleShape.h>
#include <Physics/Collide/Shape/hkpShape.h>
#include <Physics/Collide/Shape/hkpShapeContainer.h>
#include <Physics/Dynamics/Entity/hkpRigidBody.h>
#include <Physics/Dynamics/World/hkpWorld.h>

#include <RE/H/hkAabb.h>
#include <RE/H/hkpBroadPhase.h>
#include <RE/H/hkpBroadPhaseCastCollector.h>
#include <RE/T/TESHavokUtilities.h>
#include <RE/T/TESObjectREFR.h>
#include <RE/H/hkpBvTreeShape.h>
#include <RE/H/hkpTypedBroadPhaseHandle.h>
#include <RE/H/hkpWorld.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <utility>

namespace CB::platform::physics {

    namespace {

        namespace ph = hky::physics;
        namespace lc = hky::locomotion;
        constexpr float kToGame = ph::kHavokToGame, kToHavok = 1.0f / ph::kHavokToGame;

        struct V3 {
            float x = 0, y = 0, z = 0;
            friend V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
            friend V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
            friend V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
        };
        V3    Of(const ::hkVector4& v) { return { v(0), v(1), v(2) }; }
        float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
        V3    Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }

        /// @brief A rotation's columns and a translation (Havok units), as hkTransform lays them out.
        struct Frame {
            V3 x{ 1, 0, 0 }, y{ 0, 1, 0 }, z{ 0, 0, 1 }, t;

            static Frame At(const void* transform)
            {
                const auto* f = static_cast<const float*>(transform);
                return { { f[0], f[1], f[2] }, { f[4], f[5], f[6] }, { f[8], f[9], f[10] }, { f[12], f[13], f[14] } };
            }
            V3    Turn(V3 v) const { return x * v.x + y * v.y + z * v.z; }
            V3    Out(V3 v) const { return Turn(v) + t; }
            Frame Then(const Frame& c) const { return { Turn(c.x), Turn(c.y), Turn(c.z), Out(c.t) }; }
        };

        /// @brief Walks one body's shape tree.
        /// @note  Offsets and slots from the exe (AE 1.6.1170), each read off a function that uses it: the mesh tree's query (slot 0x0C,
        ///        0x140b24550: the box in, at most that many keys out, how many there are back), a placed child and its placement (the ray
        ///        casts 0x140b24f70, 0x140b25680 and 0x140b29a90), and the broad phase's box query below.
        class Reader {
        public:
            Reader(const TriangleBox& box, std::vector<lc::MeshTriangle>& out, TriangleReport& report) :
                m_min{ box.min.x * kToHavok, box.min.y * kToHavok, box.min.z * kToHavok },
                m_max{ box.max.x * kToHavok, box.max.y * kToHavok, box.max.z * kToHavok }, m_out(out), m_report(report)
            {}

            void Read(const ::hkpShape* shape, const Frame& frame, int depth = 0)
            {
                if (!shape || depth > 6 || m_report.full) return;
                const auto at    = [&](std::ptrdiff_t offset) { return reinterpret_cast<const std::byte*>(shape) + offset; };
                const auto child = [&](std::ptrdiff_t offset) { return *reinterpret_cast<const ::hkpShape* const*>(at(offset)); };
                switch (shape->getType()) {
                case ::HK_SHAPE_TRIANGLE: {
                    m_open          = true;
                    const auto* tri = static_cast<const ::hkpTriangleShape*>(shape);
                    Add(frame.Out(Of(tri->getVertex(0))), frame.Out(Of(tri->getVertex(1))), frame.Out(Of(tri->getVertex(2))));
                    return;
                }
                case ::HK_SHAPE_BOX: return Box(*reinterpret_cast<const ::hkVector4*>(at(0x30)), *reinterpret_cast<const float*>(at(0x20)), frame);
                case ::HK_SHAPE_CONVEX_VERTICES: return Hull(at(0), frame);
                case ::HK_SHAPE_CONVEX_TRANSLATE: {
                    Frame placed;
                    placed.t = Of(*reinterpret_cast<const ::hkVector4*>(at(0x40)));
                    return Read(child(0x30), frame.Then(placed), depth + 1);
                }
                case ::HK_SHAPE_CONVEX_TRANSFORM: return Read(child(0x30), frame.Then(Frame::At(at(0x40))), depth + 1);
                case ::HK_SHAPE_TRANSFORM: return Read(child(0x28), frame.Then(Frame::At(at(0x50))), depth + 1);
                case ::HK_SHAPE_MOPP: return Tree(shape, frame, depth);
                /// @note The land: four pieces to a cell, 17 by 17 heights each (hkpTriSampledHeightFieldBvTreeShape, its type set at 0x140b2cc30,
                ///       made for the land at 0x1403f3570). Its container gives each half square of it as a triangle.
                case ::HK_SHAPE_BV_TREE: m_land = true; return Tree(shape, frame, depth);
                case ::HK_SHAPE_LIST:
                case ::HK_SHAPE_COLLECTION:
                case ::HK_SHAPE_COMPRESSED_MESH:
                case ::HK_SHAPE_EXTENDED_MESH:
                case ::HK_SHAPE_TRIANGLE_COLLECTION: return All(shape, frame, depth);
                default: ++m_report.round, m_open = true; return;
                }
            }

            /// @brief Whether what was read since the last asking was land.
            bool TookLand() { return std::exchange(m_land, false); }
            /// @brief Whether a leaf that is no closed solid was met (a mesh's triangle, a round or unread leaf).
            bool Open() const { return m_open; }

        private:
            void Add(V3 a, V3 b, V3 c)
            {
                const auto apart = [](float p, float q, float r, float lo, float hi) { return (std::max)({ p, q, r }) < lo || (std::min)({ p, q, r }) > hi; };
                if (apart(a.x, b.x, c.x, m_min.x, m_max.x) || apart(a.y, b.y, c.y, m_min.y, m_max.y) || apart(a.z, b.z, c.z, m_min.z, m_max.z)) return;
                if (static_cast<int>(m_out.size()) >= kMostTriangles) {
                    m_report.full = true;
                    return;
                }
                const auto game = [](V3 v) { return ph::Vec3{ v.x * kToGame, v.y * kToGame, v.z * kToGame }; };
                m_out.push_back({ game(a), game(b), game(c) });
            }

            /// @brief The read box in a shape's own frame, as an upright one round it.
            RE::hkAabb Local(const Frame& f) const
            {
                const V3   mid = (m_min + m_max) * 0.5f - f.t, half = (m_max - m_min) * 0.5f;
                const auto size = [&](V3 axis) { return std::fabs(axis.x) * half.x + std::fabs(axis.y) * half.y + std::fabs(axis.z) * half.z; };
                const V3   c{ Dot(mid, f.x), Dot(mid, f.y), Dot(mid, f.z) }, h{ size(f.x), size(f.y), size(f.z) };
                RE::hkAabb box;
                box.min = RE::hkVector4(c.x - h.x, c.y - h.y, c.z - h.z, 0.0f);
                box.max = RE::hkVector4(c.x + h.x, c.y + h.y, c.z + h.z, 0.0f);
                return box;
            }

            void Tree(const ::hkpShape* shape, const Frame& frame, int depth)
            {
                const ::hkpShapeContainer* container = shape->getContainer();
                if (!container) return;
                /// @note Its own at each depth: a tree under a tree must not write over the keys being walked.
                constexpr int                kMostKeys = 8192;
                std::vector<RE::hkpShapeKey> keys(kMostKeys);
                const RE::hkAabb             box   = Local(frame);
                const std::uint32_t          there = reinterpret_cast<const RE::hkpBvTreeShape*>(shape)->QueryAabbImpl(box, keys.data(), kMostKeys);
                if (there > static_cast<std::uint32_t>(kMostKeys)) m_report.full = true;
                for (std::uint32_t i = 0; i < there && i < static_cast<std::uint32_t>(kMostKeys); ++i) Child(*container, keys[i], frame, depth);
            }
            void All(const ::hkpShape* shape, const Frame& frame, int depth)
            {
                const ::hkpShapeContainer* container = shape->getContainer();
                if (!container) return;
                int left = kMostTriangles;
                for (auto key = container->getFirstKey(); key != HK_INVALID_SHAPE_KEY && left-- > 0 && !m_report.full; key = container->getNextKey(key))
                    Child(*container, key, frame, depth);
            }
            void Child(const ::hkpShapeContainer& container, ::hkpShapeKey key, const Frame& frame, int depth)
            {
                /// @note A triangle is built in the buffer: one a level, so a child's own child does not overwrite it.
                ::hkpShapeBuffer buffer;
                Read(container.getChildShape(key, buffer), frame, depth + 1);
            }

            void Box(const ::hkVector4& half, float radius, const Frame& frame)
            {
                const V3             h{ half(0) + radius, half(1) + radius, half(2) + radius };
                const auto           p = [&](int i) { return frame.Out({ i & 1 ? h.x : -h.x, i & 2 ? h.y : -h.y, i & 4 ? h.z : -h.z }); };
                static constexpr int kFaces[6][4] = { { 4, 5, 7, 6 }, { 0, 2, 3, 1 }, { 0, 1, 5, 4 }, { 2, 6, 7, 3 }, { 0, 4, 6, 2 }, { 1, 3, 7, 5 } };
                for (const auto& q : kFaces) {
                    Add(p(q[0]), p(q[1]), p(q[2]));
                    Add(p(q[0]), p(q[2]), p(q[3]));
                }
            }

            /// @brief A hull's faces from its corners: each plane that three of them make with all the rest behind it, its corners in order.
            /// @note  hkpConvexVerticesShape keeps the corners four at a time, their x, their y, their z (+0x50 the array, +0x60 how many).
            void Hull(const std::byte* shape, const Frame& frame)
            {
                constexpr int kMost = 48;
                const auto*   four  = *reinterpret_cast<const float* const*>(shape + 0x50);
                const int     n     = *reinterpret_cast<const std::int32_t*>(shape + 0x60);
                if (!four || n < 4 || n > kMost) {
                    ++m_report.round, m_open = true;
                    return;
                }
                std::vector<V3> v(static_cast<std::size_t>(n));
                V3              middle;
                for (int i = 0; i < n; ++i) {
                    const float* block             = four + (i / 4) * 12;
                    v[static_cast<std::size_t>(i)] = { block[i % 4], block[4 + i % 4], block[8 + i % 4] };
                    middle                         = middle + v[static_cast<std::size_t>(i)] * (1.0f / static_cast<float>(n));
                }
                constexpr float                   kFlat = 0.002f;   ///< Havok units off a plane and still on it
                std::vector<std::pair<V3, float>> planes;
                std::vector<V3>                   on;
                for (std::size_t i = 0; i < v.size(); ++i)
                    for (std::size_t j = i + 1; j < v.size(); ++j)
                        for (std::size_t l = j + 1; l < v.size(); ++l) {
                            V3          m    = Cross(v[j] - v[i], v[l] - v[i]);
                            const float size = std::sqrt(Dot(m, m));
                            if (size < 1.0e-6f) continue;
                            m       = m * (1.0f / size);
                            float d = Dot(m, v[i]);
                            if (Dot(m, middle) > d) m = m * -1.0f, d = -d;
                            if (std::any_of(planes.begin(), planes.end(), [&](const auto& p) { return Dot(p.first, m) > 0.9995f && std::fabs(p.second - d) < kFlat; })) continue;
                            on.clear();
                            bool outer = true;
                            for (const V3& p : v) {
                                const float off = Dot(m, p) - d;
                                if (off > kFlat) {
                                    outer = false;
                                    break;
                                }
                                if (off > -kFlat) on.push_back(p);
                            }
                            if (!outer || on.size() < 3) continue;
                            planes.emplace_back(m, d);
                            V3 centre;
                            for (const V3& p : on) centre = centre + p * (1.0f / static_cast<float>(on.size()));
                            const V3   ax = on[0] - centre, ay = Cross(m, ax);
                            const auto turn = [&](const V3& p) { return std::atan2(Dot(p - centre, ay), Dot(p - centre, ax)); };
                            std::sort(on.begin(), on.end(), [&](const V3& a, const V3& b) { return turn(a) < turn(b); });
                            for (std::size_t p = 1; p + 1 < on.size(); ++p) Add(frame.Out(on[0]), frame.Out(on[p]), frame.Out(on[p + 1]));
                        }
            }

            V3                             m_min, m_max;
            std::vector<lc::MeshTriangle>& m_out;
            TriangleReport&                m_report;
            bool                           m_land = false, m_open = false;
        };

        bool Fixed(const ::hkpCollidable& body)
        {
            const ::hkpRigidBody* rigid = ::hkpGetRigidBody(&body);
            return rigid && rigid->isFixed();
        }

        /// @brief Takes the bodies the broad phase has in the box.
        /// @note  hkpBroadPhase slot 0x14 (0x140bf2120, the game's hkp3AxisSweep) calls back with each handle that overlaps; a handle lies in
        ///        its collidable, its owner offset from that one's start (as vanilla's linear caster walks it, 0x140beab60).
        class Bodies final : public RE::hkpBroadPhaseCastCollector {
        public:
            Bodies(std::uint64_t layers, bool fixedOnly) : m_layers(layers), m_fixedOnly(fixedOnly) {}
            float AddBroadPhaseHandle(const RE::hkpBroadPhaseHandle* handle, std::int32_t) override
            {
                constexpr std::int8_t kEntity = 1;   ///< hkpWorldObject::BROAD_PHASE_ENTITY: not a phantom, nor a border
                const auto*           typed   = static_cast<const RE::hkpTypedBroadPhaseHandle*>(handle);
                if (typed->type != kEntity) return 1.0f;
                const auto*    body  = reinterpret_cast<const ::hkpCollidable*>(reinterpret_cast<const std::byte*>(handle) + typed->ownerOffset);
                const unsigned layer = body->getCollisionFilterInfo() & 0x7f;
                if (layer < 64 && ((m_layers >> layer) & 1u) && body->getShape() && body->m_motion &&
                    (!m_fixedOnly || Fixed(*body)))
                    found.push_back(body);
                return 1.0f;
            }
            std::vector<const ::hkpCollidable*> found;

        private:
            std::uint64_t m_layers;
            bool          m_fixedOnly;
        };

    }  // namespace

    TriangleReport ReadTriangles(::bhkWorld* world, QueryTag& tag, const TriangleBox& box, std::vector<lc::MeshTriangle>& out, std::vector<TriangleSource>* sources)
    {
        out.clear();
        if (sources) sources->clear();
        TriangleReport report;
        if (!world) return report;
        CB_ZONE_AT(zone, tag.Zone());
        QueryTimer  timer(tag.Stats());
        const auto  from  = std::chrono::steady_clock::now();
        const auto* havok = reinterpret_cast<const RE::hkpWorld*>(world->GetWorld2());
        if (!havok || !havok->broadPhase) return report;
        {
            const ::bhkWorldLock lock(world, 0);
            RE::hkAabb           around;
            around.min = RE::hkVector4(box.min.x * kToHavok, box.min.y * kToHavok, box.min.z * kToHavok, 0.0f);
            around.max = RE::hkVector4(box.max.x * kToHavok, box.max.y * kToHavok, box.max.z * kToHavok, 0.0f);
            Bodies bodies(box.layers, box.fixedOnly);
            havok->broadPhase->QuerySingleAabbWithCollector(around, &bodies);
            Reader reader(box, out, report);
            for (const ::hkpCollidable* body : bodies.found) {
                const std::size_t was = out.size();
                reader.Read(body->getShape(), Frame::At(&body->getTransform()));
                if (out.size() > was) ++report.bodies;
                const bool land = reader.TookLand();
                if (sources) {
                    const RE::TESObjectREFR* ref = RE::TESHavokUtilities::FindCollidableRef(*reinterpret_cast<const RE::hkpCollidable*>(body));
                    sources->resize(out.size(), { static_cast<std::uint8_t>(body->getCollisionFilterInfo() & 0x7f), land, ref ? ref->GetFormID() : 0u });
                }
                if (report.full) break;
            }
        }
        report.triangles = static_cast<int>(out.size());
        report.ms        = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
        timer.Hit(report.triangles > 0);
        return report;
    }

    namespace {
        /// @brief A frame's rotation as a unit quaternion (x, y, z, w), from its columns.
        ph::Quat QuatOf(const Frame& f)
        {
            const float m00 = f.x.x, m11 = f.y.y, m22 = f.z.z, trace = m00 + m11 + m22;
            ph::Quat    q;
            if (trace > 0.0f) {
                const float s = std::sqrt(trace + 1.0f) * 2.0f;
                q             = { (f.y.z - f.z.y) / s, (f.z.x - f.x.z) / s, (f.x.y - f.y.x) / s, 0.25f * s };
            } else if (m00 > m11 && m00 > m22) {
                const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
                q             = { 0.25f * s, (f.y.x + f.x.y) / s, (f.z.x + f.x.z) / s, (f.y.z - f.z.y) / s };
            } else if (m11 > m22) {
                const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
                q             = { (f.y.x + f.x.y) / s, 0.25f * s, (f.z.y + f.y.z) / s, (f.z.x - f.x.z) / s };
            } else {
                const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
                q             = { (f.z.x + f.x.z) / s, (f.z.y + f.y.z) / s, 0.25f * s, (f.x.y - f.y.x) / s };
            }
            return q;
        }
    }  // namespace

    TriangleReport ReadBodyTriangles(const ::hkpEntity* entity, const ::hkpWorld* world, std::vector<lc::MeshTriangle>& out, bool& closed)
    {
        out.clear();
        closed = false;
        TriangleReport report;
        if (!entity || !world) return report;
        const auto from = std::chrono::steady_clock::now();
        {
            const ::bhkWorldLock   lock(const_cast<::hkpWorld*>(world), 0);
            const ::hkpCollidable* body = entity->getCollidable();
            if (!body || !body->getShape()) return report;
            /// @note The whole body: a box round everything.
            TriangleBox all;
            all.min = { -1.0e9f, -1.0e9f, -1.0e9f }, all.max = { 1.0e9f, 1.0e9f, 1.0e9f };
            Reader reader(all, out, report);
            reader.Read(body->getShape(), Frame::At(&body->getTransform()));
            closed = !out.empty() && !reader.Open() && !report.full;
        }
        report.bodies    = out.empty() ? 0 : 1;
        report.triangles = static_cast<int>(out.size());
        report.ms        = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
        return report;
    }

    bool ReadBodyBox(const ::hkpEntity* entity, const ::hkpWorld* world, ph::Transform& frame, ph::Vec3& lo, ph::Vec3& hi)
    {
        if (!entity || !world) return false;
        const ::bhkWorldLock   lock(const_cast<::hkpWorld*>(world), 0);
        const ::hkpCollidable* body = entity->getCollidable();
        if (!body || !body->getShape()) return false;
        ::hkTransform identity;
        identity.setIdentity();
        ::hkAabb box;
        body->getShape()->getAabb(identity, 0.0f, box);
        const Frame f = Frame::At(&body->getTransform());
        frame.position = { f.t.x * kToGame, f.t.y * kToGame, f.t.z * kToGame };
        frame.rotation = QuatOf(f);
        frame.scale    = 1.0f;
        lo             = { box.m_min(0) * kToGame, box.m_min(1) * kToGame, box.m_min(2) * kToGame };
        hi             = { box.m_max(0) * kToGame, box.m_max(1) * kToGame, box.m_max(2) * kToGame };
        return true;
    }

}  // namespace CB::platform::physics
