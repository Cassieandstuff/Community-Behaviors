#include "PCH.h"

#include "platform/physics/Triangles.h"

#include "platform/physics/HavokThread.h"

#include <Common/Base/Memory/Router/hkMemoryRouter.h>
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
#include <RE/B/bhkShape.h>
#include <RE/H/hkpBvTreeShape.h>
#include <RE/H/hkpTypedBroadPhaseHandle.h>
#include <RE/H/hkpWorld.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_set>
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
        ///        0x140b24550, see Tree), a placed child and its placement (the ray casts 0x140b24f70, 0x140b25680 and 0x140b29a90), and the
        ///        broad phase's box query below.
        class Reader {
        public:
            /// @param whole every mesh walked key by key, never asked by box: one body read whole
            Reader(const TriangleBox& box, std::vector<lc::MeshTriangle>& out, TriangleReport& report, int most = kMostTriangles, bool whole = false) :
                m_min{ box.min.x * kToHavok, box.min.y * kToHavok, box.min.z * kToHavok },
                m_max{ box.max.x * kToHavok, box.max.y * kToHavok, box.max.z * kToHavok }, m_out(out), m_report(report), m_most(most),
                m_whole(whole), m_landOnly(box.landOnly)
            {}

            /// @brief What each triangle read is made of, one per triangle of `out` (the game's MATERIAL_ID; 0 unknown).
            std::vector<std::uint32_t>& Materials() { return m_materials; }

            void Read(const ::hkpShape* shape, const Frame& frame, int depth = 0)
            {
                if (!shape || depth > 6 || m_report.full) return;
                /// @note A shape the game made from a NIF holds its bhkShape in its user data (+0x10: the impact code's own reading, 0x1403f5810),
                ///       and that its material; a triangle a container builds in a buffer has none, and keeps the one its key gave (Child).
                const std::uint32_t material = m_material;
                if (const auto* bs = BhkOf(shape)) m_material = static_cast<std::uint32_t>(bs->materialID);
                struct Restore {
                    std::uint32_t& at;
                    std::uint32_t  was;
                    ~Restore() { at = was; }
                } restore{ m_material, material };
                const auto at    = [&](std::ptrdiff_t offset) { return reinterpret_cast<const std::byte*>(shape) + offset; };
                const auto child = [&](std::ptrdiff_t offset) { return *reinterpret_cast<const ::hkpShape* const*>(at(offset)); };
                const auto type  = shape->getType();
                /// @note Land only: what can hold the land is gone through, every other shape is passed by, unread and uncounted.
                if (m_landOnly && !m_inLand && type != ::HK_SHAPE_TRANSFORM && type != ::HK_SHAPE_LIST && type != ::HK_SHAPE_BV_TREE) return;
                switch (type) {
                case ::HK_SHAPE_TRIANGLE: {
                    m_open          = true;
                    const auto* tri = static_cast<const ::hkpTriangleShape*>(shape);
                    Add(frame.Out(Of(tri->getVertex(0))), frame.Out(Of(tri->getVertex(1))), frame.Out(Of(tri->getVertex(2))));
                    return;
                }
                case ::HK_SHAPE_BOX: return Box(*reinterpret_cast<const ::hkVector4*>(at(0x30)), *reinterpret_cast<const float*>(at(0x20)), frame);
                /// @note Round leaves as closed solids, so the place graph's test knows them as it knows a box (a hand cart's wheels, a sign
                ///       on its chains, a bottle; the user's first parkour try, stuck on a wheelbarrow her way had gone through). The radius is
                ///       hkpConvexShape's (+0x20), the ends hkpCapsuleShape's and hkpCylinderShape's (+0x30, +0x40), a cylinder's own radius
                ///       +0x28 (OPEN-HAVOK's cb-havok headers).
                case ::HK_SHAPE_SPHERE: {
                    const float r = *reinterpret_cast<const float*>(at(0x20));
                    return Round({}, {}, r, r, frame);
                }
                case ::HK_SHAPE_CAPSULE: {
                    const float r = *reinterpret_cast<const float*>(at(0x20));
                    return Round(Of(*reinterpret_cast<const ::hkVector4*>(at(0x30))), Of(*reinterpret_cast<const ::hkVector4*>(at(0x40))), r, r, frame);
                }
                case ::HK_SHAPE_CYLINDER: {
                    const float shell = *reinterpret_cast<const float*>(at(0x20));
                    return Round(Of(*reinterpret_cast<const ::hkVector4*>(at(0x30))), Of(*reinterpret_cast<const ::hkVector4*>(at(0x40))),
                                 *reinterpret_cast<const float*>(at(0x28)) + shell, shell, frame);
                }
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
                case ::HK_SHAPE_BV_TREE: {
                    /// @note The land's material is by place (TES::GetLandMaterialType), not by shape: not read here yet.
                    m_material      = 0;
                    m_land          = true;
                    const bool was  = std::exchange(m_inLand, true);
                    Tree(shape, frame, depth);
                    m_inLand = was;
                    return;
                }
                case ::HK_SHAPE_LIST:
                case ::HK_SHAPE_COLLECTION:
                case ::HK_SHAPE_COMPRESSED_MESH:
                case ::HK_SHAPE_EXTENDED_MESH:
                case ::HK_SHAPE_TRIANGLE_COLLECTION:
                    if (const ::hkpShapeContainer* container = shape->getContainer()) All(*container, frame, depth);
                    return;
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
                if (static_cast<int>(m_out.size()) >= m_most) {
                    m_report.full = true;
                    return;
                }
                const auto game = [](V3 v) { return ph::Vec3{ v.x * kToGame, v.y * kToGame, v.z * kToGame }; };
                m_out.push_back({ game(a), game(b), game(c) });
                m_materials.push_back(m_material);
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

            /// @note The query (slot 0x0C, 0x140b24550) wraps `keys` as an hkArray it does not own (capacity | 0x80000000) and, once the box
            ///       holds more keys than that, grows it through the thread's Havok memory router (0x140a89880: TlsGetValue, then +0x58):
            ///       on a thread with no router, CB's own, that reads through null. It returns how many keys there are, not how many it
            ///       wrote, and frees what it grew; so with too many it is asked again with room for them all. With no router, or a
            ///       whole read, the tree's container is walked instead: the same container and keys, so the same triangles (a scaled
            ///       mopp's, hkScaledMoppBvTreeShape, come scaled from its hkpCompressedMeshShapeShared container, 0x140f1fbd0).
            void Tree(const ::hkpShape* shape, const Frame& frame, int depth)
            {
                const ::hkpShapeContainer* container = shape->getContainer();
                if (!container) return;
                const RE::bhkShape* owner = BhkOf(shape);
                if (m_whole || !::hkMemoryRouter::getInstancePtr()) return All(*container, frame, depth, owner);
                constexpr std::uint32_t kFirstKeys = 8192, kMostKeys = 1u << 20;
                const auto*             tree       = reinterpret_cast<const RE::hkpBvTreeShape*>(shape);
                const RE::hkAabb        box        = Local(frame);
                /// @note Its own at each depth: a tree under a tree must not write over the keys being walked.
                std::vector<RE::hkpShapeKey> keys(kFirstKeys);
                std::uint32_t                there = tree->QueryAabbImpl(box, keys.data(), static_cast<std::int32_t>(kFirstKeys));
                if (there > kFirstKeys) {
                    if (there > kMostKeys) return All(*container, frame, depth, owner);
                    keys.resize(there);
                    there = (std::min)(tree->QueryAabbImpl(box, keys.data(), static_cast<std::int32_t>(there)), there);
                }
                for (std::uint32_t i = 0; i < there && !m_report.full; ++i) Child(*container, keys[i], frame, depth, owner);
            }
            /// @note getFirstKey and getNextKey allocate nothing (a compressed mesh's, 0x140f1f990 and 0x140f1f9a0, skip its degenerate
            ///       triangles by building each in a buffer on the stack). The bound is for a container that never ends: reaching it
            ///       cuts what is read.
            void All(const ::hkpShapeContainer& container, const Frame& frame, int depth, const RE::bhkShape* owner = nullptr)
            {
                constexpr int kMostWalked = 1 << 22;
                int           left        = kMostWalked;
                for (auto key = container.getFirstKey(); key != HK_INVALID_SHAPE_KEY && !m_report.full; key = container.getNextKey(key)) {
                    if (left-- == 0) {
                        m_report.full = true;
                        return;
                    }
                    Child(container, key, frame, depth, owner);
                }
            }
            /// @warning A compressed mesh's convex piece is built in a scratch buffer picked by a thread index in TLS (0x140f1fbd0, slot
            ///          0x1431c6828), unset on CB's threads, so there two threads may share one. Vanilla's meshes have none.
            /// @param owner the bhkShape of the shape whose container this is: what the child is made of, by its key (bhkShape::GetMaterialID,
            ///        as the impact code asks it: a compressed mesh's material table, a list's child)
            void Child(const ::hkpShapeContainer& container, ::hkpShapeKey key, const Frame& frame, int depth, const RE::bhkShape* owner = nullptr)
            {
                if (owner) m_material = static_cast<std::uint32_t>(owner->GetMaterialID(static_cast<RE::hkpShapeKey>(key)));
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

            /// @brief A round leaf as a closed twelve-sided prism round the line from `a` to `b`, `radius` out and `past` beyond each end
            ///        (a capsule's ends, a cylinder's shell); a sphere's line is a point, its prism as tall as it is wide. Wound outward.
            ///        Havok units.
            void Round(V3 a, V3 b, float radius, float past, const Frame& frame)
            {
                /// @note Thinner than a hand cart's wheel it stays unread, as before: a bottle or a critter (a fish, a dragonfly) never
                ///       snags her, and a moving one made solid would have its cell read again as it swims.
                constexpr float kLeast = 10.0f * kToHavok;
                if (!(radius >= kLeast) || radius > 1.0e3f) {
                    ++m_report.round, m_open = true;
                    return;
                }
                const V3    line = b - a;
                const float len  = std::sqrt(Dot(line, line));
                const V3    u    = len > 1.0e-6f ? line * (1.0f / len) : V3{ 0.0f, 0.0f, 1.0f };
                a = a - u * past, b = b + u * past;
                const V3 side = std::fabs(u.z) < 0.9f ? V3{ 0.0f, 0.0f, 1.0f } : V3{ 1.0f, 0.0f, 0.0f };
                V3       p1   = Cross(u, side);
                p1            = p1 * (1.0f / std::sqrt(Dot(p1, p1)));
                const V3 p2   = Cross(u, p1);
                constexpr int kSides = 12;
                std::array<V3, kSides> lo, hi;
                for (int k = 0; k < kSides; ++k) {
                    const float turn = 6.28318531f * static_cast<float>(k) / static_cast<float>(kSides);
                    const V3    out  = (p1 * std::cos(turn) + p2 * std::sin(turn)) * radius;
                    lo[k] = frame.Out(a + out), hi[k] = frame.Out(b + out);
                }
                for (int k = 0; k < kSides; ++k) {
                    const int n = (k + 1) % kSides;
                    Add(lo[k], lo[n], hi[n]);
                    Add(lo[k], hi[n], hi[k]);
                }
                for (int k = 1; k + 1 < kSides; ++k) {
                    Add(hi[0], hi[k], hi[k + 1]);
                    Add(lo[0], lo[k + 1], lo[k]);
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

            static const RE::bhkShape* BhkOf(const ::hkpShape* shape) { return shape ? reinterpret_cast<const RE::bhkShape*>(shape->getUserData()) : nullptr; }

            V3                             m_min, m_max;
            std::vector<lc::MeshTriangle>& m_out;
            std::vector<std::uint32_t>     m_materials;
            std::uint32_t                  m_material = 0;
            TriangleReport&                m_report;
            int                            m_most;
            bool                           m_whole, m_landOnly;
            bool                           m_land = false, m_open = false, m_inLand = false;
        };

        /// @brief Whether this thread may call into Havok: it has a router, the game's or one given it here (HavokThread).
        /// @note  Without one nothing is read, said once a caller: an unread mesh is better than a crash.
        bool HavokReady(const char* caller)
        {
            if (HavokThread("CommunityBehaviors")) return true;
            static std::mutex                      mutex;
            static std::unordered_set<std::string> said;
            std::scoped_lock                       lock(mutex);
            if (said.insert(caller).second) LOG_WARN("physics: '{}' reads nothing: this thread has no Havok memory router, and none could be made", caller);
            return false;
        }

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
        if (!world || !HavokReady(tag.Zone()->name)) return report;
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
                if (sources && out.size() > was) {
                    const RE::TESObjectREFR* ref = RE::TESHavokUtilities::FindCollidableRef(*reinterpret_cast<const RE::hkpCollidable*>(body));
                    sources->resize(out.size(), { static_cast<std::uint8_t>(body->getCollisionFilterInfo() & 0x7f), land, ref ? ref->GetFormID() : 0u });
                    const auto& made = reader.Materials();
                    for (std::size_t t = was; t < out.size() && t < made.size(); ++t) (*sources)[t].material = made[t];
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

    TriangleReport ReadBodyTriangles(const ::hkpEntity* entity, const ::hkpWorld* world, std::vector<lc::MeshTriangle>& out, bool& closed,
                                     std::vector<std::uint32_t>* materials)
    {
        out.clear();
        if (materials) materials->clear();
        closed = false;
        TriangleReport report;
        if (!entity || !world || !HavokReady("ReadBodyTriangles")) return report;
        const auto from = std::chrono::steady_clock::now();
        {
            const ::bhkWorldLock   lock(const_cast<::hkpWorld*>(world), 0);
            const ::hkpCollidable* body = entity->getCollidable();
            if (!body || !body->getShape()) return report;
            /// @note The whole body: a box round everything.
            TriangleBox all;
            all.min = { -1.0e9f, -1.0e9f, -1.0e9f }, all.max = { 1.0e9f, 1.0e9f, 1.0e9f };
            Reader reader(all, out, report, kMostBodyTriangles, true);
            reader.Read(body->getShape(), Frame::At(&body->getTransform()));
            closed = !out.empty() && !reader.Open() && !report.full;
            if (materials) *materials = std::move(reader.Materials());
        }
        report.bodies    = out.empty() ? 0 : 1;
        report.triangles = static_cast<int>(out.size());
        report.ms        = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
        return report;
    }

    bool ReadBodyBox(const ::hkpEntity* entity, const ::hkpWorld* world, ph::Transform& frame, ph::Vec3& lo, ph::Vec3& hi)
    {
        if (!entity || !world || !HavokReady("ReadBodyBox")) return false;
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
