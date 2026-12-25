#include "PCH.h"

#include "CharCells.h"

#include "core/debug/Settings.h"
#include "platform/nav/Sources.h"
#include "platform/traversal/Traversal.h"
#include "platform/world/World.h"

#include <hky/locomotion/NavCells.h>

#include <hky/exec/Parallel.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

/// @file
/// @brief CharCells: the world hook's listener, the cells' builder and its sources. Needs pose-search's CB 931484ed (platform/world),
///        traversal's CB d0c5c092 (platform/traversal: the sources, BodyBox) and HKY 2b5bcfd, e85cfd1, 4e3c91d (through NavCells): it
///        builds in the wave.

/// @note Declared here, not by CharTravel.h: that brings Travel.h's Hold, which cannot meet Hop.h's (NavCells.h) in one source.
namespace CB::feature::controller::travel {
    bool Follows(const hky::nav::Link& link, std::span<const hky::locomotion::LinkStop> stops);
}

namespace CB::feature::controller::cells {

    namespace {
        namespace lc    = hky::locomotion;
        namespace hn    = hky::nav;
        namespace ph    = hky::physics;
        namespace world = CB::platform::world;

        /// @brief The builder's own workers, at BELOW_NORMAL, as the loop every parallel part of a build runs through: no loop out-competes
        ///        the game's threads.
        class Pool {
        public:
            explicit Pool(unsigned n)
            {
                loop.workers = n;
                loop.run     = [this](std::size_t count, std::size_t grain, const hky::exec::RangeBody& body) { Run(count, grain, body); };
                for (unsigned i = 0; i < n; ++i)
                    threads.emplace_back([this] {
                        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                        for (;;) {
                            std::function<void()> job;
                            {
                                std::unique_lock lock(m);
                                cv.wait(lock, [&] { return stop || !jobs.empty(); });
                                if (stop && jobs.empty()) return;
                                job = std::move(jobs.front());
                                jobs.pop_front();
                            }
                            job();
                        }
                    });
            }
            ~Pool()
            {
                {
                    std::lock_guard lock(m);
                    stop = true;
                }
                cv.notify_all();
                for (auto& t : threads) t.join();
            }
            hky::exec::Loop loop;
            /// @brief One job on a worker, not waited for.
            void Submit(std::function<void()> job)
            {
                {
                    std::lock_guard lock(m);
                    jobs.push_back(std::move(job));
                }
                cv.notify_one();
            }

        private:
            /// @note One job a worker, each its worker index for the call, taking ranges from one counter; the caller waits for all.
            void Run(std::size_t count, std::size_t grain, const hky::exec::RangeBody& body)
            {
                grain = (std::max)(grain, std::size_t{ 1 });
                std::atomic<std::size_t> next{ 0 };
                std::atomic<unsigned>    left{ loop.workers };
                std::mutex               dm;
                std::condition_variable  done;
                {
                    std::lock_guard lock(m);
                    for (unsigned w = 0; w < loop.workers; ++w)
                        jobs.push_back([&, w] {
                            for (;;) {
                                const std::size_t b = next.fetch_add(grain);
                                if (b >= count) break;
                                body(b, (std::min)(count, b + grain), w);
                            }
                            std::lock_guard l2(dm);
                            if (--left == 0) done.notify_all();
                        });
                }
                cv.notify_all();
                std::unique_lock l2(dm);
                done.wait(l2, [&] { return left.load() == 0; });
            }
            std::mutex                        m;
            std::condition_variable           cv;
            std::deque<std::function<void()>> jobs;
            std::vector<std::thread>          threads;
            bool                              stop = false;
        };

        struct BodyAt {
            RE::FormID                     ref = 0, cell = 0;
            std::string                    model, part;
            world::Motion                  motion = world::Motion::Fixed;
            ph::Transform                  place, root;
            std::optional<lc::OrientedBox> box;   ///< its shape's own box, at `place` (traversal's BodyBox)
        };

        ph::Quat Mul(const ph::Quat& a, const ph::Quat& b)
        {
            return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                     a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
        }
        ph::Quat Conj(const ph::Quat& q) { return { -q.x, -q.y, -q.z, q.w }; }
        ph::Vec3 Turn(const ph::Quat& q, const ph::Vec3& v)
        {
            const ph::Quat r = Mul(Mul(q, { v.x, v.y, v.z, 0.0f }), Conj(q));
            return { r.x, r.y, r.z };
        }
        /// @brief A box carried from where its body was to where it is.
        lc::OrientedBox Carried(const lc::OrientedBox& box, const ph::Transform& was, const ph::Transform& now)
        {
            const ph::Quat turn = Mul(now.rotation, Conj(was.rotation));
            const ph::Vec3 off  = Turn(turn, { box.place.position.x - was.position.x, box.place.position.y - was.position.y, box.place.position.z - was.position.z });
            lc::OrientedBox out = box;
            out.place.position  = { now.position.x + off.x, now.position.y + off.y, now.position.z + off.z };
            out.place.rotation  = Mul(turn, box.place.rotation);
            return out;
        }
        /// @brief A box's corners' box.
        void Grow(const lc::OrientedBox& b, ph::Vec3& lo, ph::Vec3& hi, bool& any)
        {
            for (int i = 0; i < 8; ++i) {
                const ph::Vec3 d = Turn(b.place.rotation, { (i & 1) ? b.half.x : -b.half.x, (i & 2) ? b.half.y : -b.half.y, (i & 4) ? b.half.z : -b.half.z });
                const ph::Vec3 p{ b.place.position.x + d.x, b.place.position.y + d.y, b.place.position.z + d.z };
                lo = any ? ph::Vec3{ (std::min)(lo.x, p.x), (std::min)(lo.y, p.y), (std::min)(lo.z, p.z) } : p;
                hi = any ? ph::Vec3{ (std::max)(hi.x, p.x), (std::max)(hi.y, p.y), (std::max)(hi.z, p.z) } : p, any = true;
            }
        }

        /// @brief A reference's copy of its fixed parts, by ref; a moving body's copy, by its body id (the hook's serials stay below this).
        constexpr std::uint64_t kRefCopy = 1ull << 63;

        struct State {
            std::mutex                                               lock;
            std::unique_ptr<Pool>                                    pool;
            std::shared_ptr<hn::NavWorld>                            tiles;
            std::unique_ptr<lc::NavCells>                            cells;
            std::unordered_map<RE::FormID, lc::NavCellKey>           keyOf;    ///< by attached cell
            std::unordered_map<world::BodyId, BodyAt>                bodies;
            std::unordered_map<RE::FormID, std::vector<world::BodyId>> fixedOf;   ///< by ref: its fixed bodies
            /// @brief Models by (model, part), for the builder's source: index into `models`.
            std::map<std::pair<std::string, std::string>, int>       modelIndex;
            std::vector<std::pair<std::string, std::string>>         models;
            std::unordered_map<int, float>                           radius;   ///< by model: its reach from its origin, once read
        };
        State& S()
        {
            static auto* s = new State;
            return *s;
        }

        /// @brief The published builds by attached cell, apart from State: its lock is held only to read or swap a pointer, never while a
        ///        tile is built or fitted (the review, 2026-12-25: the player's physics step waited behind the hook's delivery thread, which
        ///        holds State's lock into NavWorld's). Builds it lets go are freed on the pool, not on the reader's thread.
        /// @invariant Taken last: nothing else is locked while it is held, so it never waits on another lock.
        struct Shelf {
            std::mutex                                                          lock;
            std::unordered_map<RE::FormID, std::shared_ptr<const lc::NavCellBuild>> built;
            std::map<lc::NavCellKey, RE::FormID>                               formOf;   ///< by attached cell's key
            Pool*                                                               pool = nullptr;
            /// @brief Made once in Make and never changed: read here so a traveller's step never takes State's lock for them.
            std::shared_ptr<hn::NavWorld>                                       tiles;
            lc::NavCells*                                                       cells = nullptr;
            /// @brief The interior she is in: its own navmesh (the game's, no layer of ours), made on the pool once it attaches.
            RE::FormID                                                          indoorCell = 0;
            std::shared_ptr<const hn::NavWorld>                                 indoor;
        };
        Shelf& Sh()
        {
            static auto* s = new Shelf;
            return *s;
        }

        int ModelId(State& s, const std::string& model, const std::string& part)
        {
            const auto key = std::make_pair(model, part);
            if (const auto it = s.modelIndex.find(key); it != s.modelIndex.end()) return it->second;
            s.models.push_back(key);
            return s.modelIndex[key] = static_cast<int>(s.models.size()) - 1;
        }

        /// @note A box round a copy before its model is read: its reach once known, else a room's.
        /// @note Its parts' boxes when traversal had them (each body's own, oriented: the closing box and, while its model is coming, what
        ///       reads unknown), else a box round it by its model's reach once read, else a room's.
        lc::NavCopy CopyOf(State& s, std::uint64_t id, int model, const ph::Transform& place, std::vector<lc::OrientedBox> parts = {})
        {
            lc::NavCopy c;
            c.id = id, c.model = model, c.place = place, c.parts = std::move(parts);
            bool any = false;
            for (const auto& b : c.parts) Grow(b, c.min, c.max, any);
            if (any) return c;
            const auto  it = s.radius.find(model);
            const float r  = (it != s.radius.end() ? it->second : 256.0f) * (place.scale > 0.0f ? place.scale : 1.0f);
            c.min = { place.position.x - r, place.position.y - r, place.position.z - r };
            c.max = { place.position.x + r, place.position.y + r, place.position.z + r };
            return c;
        }
        std::vector<lc::OrientedBox> FixedParts(State& s, RE::FormID ref)
        {
            std::vector<lc::OrientedBox> out;
            for (const world::BodyId id : s.fixedOf[ref])
                if (const auto& b = s.bodies[id].box) out.push_back(*b);
            return out;
        }

        void Make(State& s)
        {
            if (s.cells) return;
            const std::string text = CB::core::debug::Value("Performance", "iNavWorkers", "2");
            const long        asked = text.empty() ? 2 : std::strtol(text.c_str(), nullptr, 10);
            const unsigned    n     = static_cast<unsigned>(std::clamp<long>(asked, 1, static_cast<long>(hky::exec::MaxWorkers())));
            s.pool                  = std::make_unique<Pool>(n);
            {
                std::lock_guard lock(Sh().lock);
                Sh().pool = s.pool.get();
            }
            s.tiles                 = std::make_shared<hn::NavWorld>(hn::WorldDesc{ .cellSize = 4096.0f, .firstLink = 1u << 31 });
            lc::NavCellSettings settings;
            settings.workers = static_cast<int>(n), settings.loop = &s.pool->loop;
            const std::string cellsText = CB::core::debug::Value("Performance", "iNavCells", "9");
            settings.most               = static_cast<int>(std::clamp<long>(cellsText.empty() ? 9 : std::strtol(cellsText.c_str(), nullptr, 10), 0, 64));
            lc::NavCellSources sources;
            sources.model = [](int model, float weight) {
                State& st = S();
                std::pair<std::string, std::string> key;
                {
                    std::lock_guard lock(st.lock);
                    key = st.models[static_cast<std::size_t>(model)];
                }
                lc::NavSourced<lc::MeshModel> got = CB::platform::nav::ModelFor(key.first, key.second, weight);
                if (got.value) {
                    float r = 0.0f;
                    for (const auto& node : got.value->place.nodes) r = (std::max)(r, std::hypot(node.at.x, node.at.y, node.at.z));
                    for (const auto& t : got.value->place.surface)
                        for (const ph::Vec3& p : { t.a, t.b, t.c }) r = (std::max)(r, std::hypot(p.x, p.y, p.z));
                    std::lock_guard lock(st.lock);
                    st.radius[model] = r;
                }
                return got;
            };
            /// @note A cell's field is asked by its form, as the hook named it at attach.
            sources.field = [](const lc::NavCellKey& key) {
                RE::FormID cell = 0;
                {
                    std::lock_guard lock(S().lock);
                    for (const auto& [form, k] : S().keyOf)
                        if (k == key) cell = form;
                }
                return cell ? CB::platform::nav::FieldFor(cell) : lc::NavSourced<lc::CellField>{};
            };
            sources.grid = [](const lc::NavCellKey&, const lc::NavCellBuild& b) -> std::optional<hn::SolidGrid> {
                if (b.key.interior || !b.place) return std::nullopt;
                return lc::NavCellGrid(b.field.get(), *b.place, b.key.x, b.key.y, b.unknown, 4096.0f, 4, -32768.0f, 32768.0f);
            };
            /// @note The router never offers a move its follower can't make: the same function makes a traveller's parts.
            sources.follows  = [](const hn::Link& link, std::span<const lc::LinkStop> stops) { return travel::Follows(link, stops); };
            sources.log      = [](const std::string& line) { LOG_INFO("{}", line); };
            sources.released = [] { CB::platform::traversal::TrimModels(); };
            sources.cached   = [] { return CB::platform::traversal::ModelsKeptBytes(); };
            sources.published = [](const lc::NavCellKey& key, const std::shared_ptr<const lc::NavCellBuild>& b) {
                std::shared_ptr<const lc::NavCellBuild> old;
                {
                    Shelf&          sh = Sh();
                    std::lock_guard lock(sh.lock);
                    const auto      f = sh.formOf.find(key);
                    if (f == sh.formOf.end()) return;
                    if (b) old = std::exchange(sh.built[f->second], b);
                    else if (const auto it = sh.built.find(f->second); it != sh.built.end()) old = std::move(it->second), sh.built.erase(it);
                }
            };
            sources.threadStart = [] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); };
            sources.name = [](int model) {
                std::lock_guard lock(S().lock);
                const auto& [m, part] = S().models[static_cast<std::size_t>(model)];
                return part.empty() ? m : m + " (" + part + ")";
            };
            s.cells = std::make_unique<lc::NavCells>(settings, std::move(sources), s.tiles);
            {
                std::lock_guard lock(Sh().lock);
                Sh().tiles = s.tiles, Sh().cells = s.cells.get();
            }
            CB::platform::traversal::OnSourcesChanged(&SourcesChanged);
            LOG_INFO("nav cells: on, {} worker(s) at below normal ([Performance] iNavWorkers {}, iMaxThreads {}), the {} cells nearest her kept ([Performance] iNavCells; 0 every one)",
                     n, asked, hky::exec::MaxWorkers(), settings.most);
        }

        lc::NavCellKey KeyOfInfo(const world::CellInfo& c)
        {
            return c.interior ? lc::NavCellKey{ c.cell, true, 0, 0 } : lc::NavCellKey{ c.space, false, c.x, c.y };
        }

        class Listener final : public world::Listener {
        public:
            void CellAttached(const world::CellInfo& cell) override
            {
                State& s = S();
                std::lock_guard lock(s.lock);
                Make(s);
                const lc::NavCellKey key = KeyOfInfo(cell);
                s.keyOf[cell.cell]       = key;
                {
                    std::lock_guard lock(Sh().lock);
                    Sh().formOf[key] = cell.cell;
                }
                s.cells->Attach(key);
                /// @note The game's own floor first, copied here (the main thread's), added on a worker: our tile joins it by seams.
                if (!cell.interior)
                    if (auto* form = RE::TESForm::LookupByID<RE::TESObjectCELL>(cell.cell)) {
                        hn::CellSource source = NavmeshesOf(*form);
                        source.x = cell.x, source.y = cell.y;
                        s.pool->Submit([tiles = s.tiles, source = std::move(source)] {
                            hn::TileReport r;
                            tiles->AddCell(source, &r);
                        });
                    }
                /// @note An interior's own navmesh, for walking on foot indoors (her walk to an item): copied here, made on the pool, kept
                ///       while the interior stays attached.
                if (cell.interior)
                    if (auto* form = RE::TESForm::LookupByID<RE::TESObjectCELL>(cell.cell)) {
                        hn::CellSource source = NavmeshesOf(*form);
                        s.pool->Submit([id = cell.cell, key, source = std::move(source)] {
                            auto           nav = std::make_shared<hn::NavWorld>(hn::WorldDesc{ .interior = true });
                            hn::TileReport r;
                            const bool     made = nav->AddCell(source, &r);
                            std::shared_ptr<const hn::NavWorld> old;
                            {
                                std::lock_guard lock(Sh().lock);
                                if (made && Sh().formOf.count(key)) old = std::exchange(Sh().indoor, std::move(nav)), Sh().indoorCell = id;
                            }
                            if (!made) LOG_INFO("nav cells: interior {:08X}'s navmesh made no tile ({}): her walks there go straight", id, r.error);
                        });
                    }
                if (const auto* player = RE::PlayerCharacter::GetSingleton()) {
                    const RE::NiPoint3 p = player->GetPosition();
                    s.cells->Focus({ p.x, p.y, p.z });
                }
            }
            void CellSettled(RE::FormID cell) override
            {
                State& s = S();
                std::lock_guard lock(s.lock);
                if (const auto it = s.keyOf.find(cell); it != s.keyOf.end() && s.cells) s.cells->Settled(it->second);
            }
            void CellDetaching(const world::CellInfo& cell) override
            {
                State& s = S();
                std::lock_guard lock(s.lock);
                const auto      it = s.keyOf.find(cell.cell);
                if (it == s.keyOf.end() || !s.cells) return;
                {
                    std::shared_ptr<const lc::NavCellBuild> gone;
                    std::shared_ptr<const hn::NavWorld>     indoor;
                    {
                        std::lock_guard lock(Sh().lock);
                        Sh().formOf.erase(it->second);
                        if (Sh().indoorCell == cell.cell) indoor = std::move(Sh().indoor), Sh().indoorCell = 0;
                        if (const auto b = Sh().built.find(cell.cell); b != Sh().built.end()) gone = std::move(b->second), Sh().built.erase(b);
                    }
                    if (gone) s.pool->Submit([gone = std::move(gone)]() mutable { gone.reset(); });
                    if (indoor) s.pool->Submit([indoor = std::move(indoor)]() mutable { indoor.reset(); });
                }
                s.cells->Detach(it->second);
                if (!it->second.interior) s.tiles->RemoveCell(it->second.x, it->second.y);
                s.keyOf.erase(it);
            }
            void BodyAdded(const world::Body& body) override
            {
                State& s = S();
                std::lock_guard lock(s.lock);
                const auto      key = s.keyOf.find(body.cell);
                if (key == s.keyOf.end() || !s.cells) return;
                /// @note A body with no model named has nothing to read: as a copy its model never came, and its cell was asked again and
                ///       again, "1 model(s) still coming (the heaviest )" (an interior, first-parkour-try.log, 2026-12-25).
                if (body.model.empty()) return;
                s.bodies[body.id] = { body.ref, body.cell, body.model, body.part, body.motion, body.place, body.root, CB::platform::traversal::BodyBox(body.id) };
                AddAsCopy(s, key->second, body.id);
            }
            void BodyRemoved(world::BodyId id) override
            {
                State& s = S();
                std::lock_guard lock(s.lock);
                if (!s.bodies.count(id) || !s.cells) return;
                RemoveAsCopy(s, id);
                s.bodies.erase(id);
            }
            void MotionChanged(world::BodyId id, world::Motion motion) override
            {
                State& s = S();
                std::lock_guard lock(s.lock);
                const auto      it = s.bodies.find(id);
                if (it == s.bodies.end() || !s.cells) return;
                const auto key = s.keyOf.find(it->second.cell);
                RemoveAsCopy(s, id);
                it->second.motion = motion;
                if (const auto now = world::World(id)) {
                    if (it->second.box) it->second.box = Carried(*it->second.box, it->second.place, *now);
                    it->second.place = *now;
                }
                if (key != s.keyOf.end()) AddAsCopy(s, key->second, id);
            }
            void Awake(std::span<const world::BodyId> ids, bool awake) override
            {
                if (awake) return;
                State& s = S();
                std::lock_guard lock(s.lock);
                if (!s.cells) return;
                for (const world::BodyId id : ids) {
                    const auto it = s.bodies.find(id);
                    if (it == s.bodies.end() || it->second.motion == world::Motion::Fixed) continue;
                    const auto now = world::World(id);
                    if (!now || *now == it->second.place) continue;
                    if (it->second.box) it->second.box = Carried(*it->second.box, it->second.place, *now);
                    it->second.place = *now;
                    const RE::FormID cell = world::CellAt(now->position);
                    const auto       key  = s.keyOf.find(cell ? cell : it->second.cell);
                    if (key == s.keyOf.end()) continue;
                    it->second.cell     = key->first;
                    std::vector<lc::OrientedBox> parts;
                    if (it->second.box) parts.push_back(*it->second.box);
                    const lc::NavCopy c = CopyOf(s, id, ModelId(s, it->second.model, it->second.part), *now, std::move(parts));
                    s.cells->Move(id, key->second, c.place, c.min, c.max);
                }
            }

        private:
            static void AddAsCopy(State& s, const lc::NavCellKey& key, world::BodyId id)
            {
                const BodyAt& b = s.bodies[id];
                if (b.motion == world::Motion::Fixed) {
                    auto& fixed = s.fixedOf[b.ref];
                    fixed.push_back(id);
                    /// @note Every fixed body of the reference is one copy: one more of its bodies is it again, with that body's box too.
                    if (fixed.size() > 1) s.cells->Remove(kRefCopy | b.ref);
                    s.cells->Add(key, CopyOf(s, kRefCopy | b.ref, ModelId(s, b.model, ""), b.root, FixedParts(s, b.ref)));
                } else {
                    std::vector<lc::OrientedBox> parts;
                    if (b.box) parts.push_back(*b.box);
                    s.cells->Add(key, CopyOf(s, id, ModelId(s, b.model, b.part), b.place, std::move(parts)));
                }
            }
            static void RemoveAsCopy(State& s, world::BodyId id)
            {
                const BodyAt& b = s.bodies[id];
                if (b.motion == world::Motion::Fixed) {
                    auto& fixed = s.fixedOf[b.ref];
                    fixed.erase(std::remove(fixed.begin(), fixed.end(), id), fixed.end());
                    s.cells->Remove(kRefCopy | b.ref);
                    /// @note Its other fixed bodies stay one copy, without this body's box.
                    if (fixed.empty()) s.fixedOf.erase(b.ref);
                    else if (const auto key = s.keyOf.find(s.bodies[fixed.front()].cell); key != s.keyOf.end())
                        s.cells->Add(key->second, CopyOf(s, kRefCopy | b.ref, ModelId(s, b.model, ""), s.bodies[fixed.front()].root, FixedParts(s, b.ref)));
                } else {
                    s.cells->Remove(id);
                }
            }
        };

        Listener   g_listener;
        [[maybe_unused]] const bool g_subscribed = world::Subscribe(&g_listener);
    }  // namespace

    bool Ready(RE::FormID cell)
    {
        Shelf&          sh = Sh();
        std::lock_guard lock(sh.lock);
        const auto      it = sh.built.find(cell);
        return it != sh.built.end() && it->second;
    }

    bool ReadyAt(const ph::Vec3& point) { return Ready(world::CellAt(point)); }

    std::vector<lc::LinkStop> StopsOf(const hn::Link& link)
    {
        lc::NavCells* cells = nullptr;
        {
            std::lock_guard lock(Sh().lock);
            cells = Sh().cells;
        }
        return cells ? cells->StopsOf(link) : std::vector<lc::LinkStop>{};
    }

    std::shared_ptr<const lc::NavCellBuild> Built(RE::FormID cell)
    {
        Shelf&          sh = Sh();
        std::lock_guard lock(sh.lock);
        const auto      it = sh.built.find(cell);
        return it != sh.built.end() ? it->second : nullptr;
    }

    void Release(std::shared_ptr<const lc::NavCellBuild> build)
    {
        if (!build) return;
        Pool* pool = nullptr;
        {
            std::lock_guard lock(Sh().lock);
            pool = Sh().pool;
        }
        if (pool) pool->Submit([build = std::move(build)]() mutable { build.reset(); });
    }

    std::vector<std::shared_ptr<const lc::NavCellBuild>> BuiltNear(const ph::Vec3& at, float radius)
    {
        std::vector<std::shared_ptr<const lc::NavCellBuild>> out;
        const RE::FormID                                     here = world::CellAt(at);
        Shelf&                                               sh   = Sh();
        std::lock_guard                                      lock(sh.lock);
        const auto mine = sh.built.find(here);
        if (mine != sh.built.end() && mine->second) {
            out.push_back(mine->second);
            if (mine->second->key.interior) return out;
        }
        constexpr float kCell = 4096.0f;
        for (const auto& [key, cell] : sh.formOf) {
            if (cell == here || key.interior || (!out.empty() && key.space != out.front()->key.space)) continue;
            const float x0 = static_cast<float>(key.x) * kCell - radius, y0 = static_cast<float>(key.y) * kCell - radius;
            if (at.x < x0 || at.y < y0 || at.x > x0 + kCell + 2.0f * radius || at.y > y0 + kCell + 2.0f * radius) continue;
            if (const auto b = sh.built.find(cell); b != sh.built.end() && b->second) out.push_back(b->second);
        }
        return out;
    }

    std::vector<lc::LinkSpot> SpotsOf(const hn::Link& link)
    {
        lc::NavCells* cells = nullptr;
        {
            std::lock_guard lock(Sh().lock);
            cells = Sh().cells;
        }
        return cells ? cells->SpotsOf(link) : std::vector<lc::LinkSpot>{};
    }

    std::shared_ptr<const hn::NavWorld> FloorAt(const ph::Vec3& at)
    {
        const RE::FormID cell = world::CellAt(at);
        std::lock_guard  lock(Sh().lock);
        if (cell && cell == Sh().indoorCell) return Sh().indoor;
        for (const auto& [key, form] : Sh().formOf)
            if (form == cell) return key.interior ? nullptr : Sh().tiles;
        return nullptr;
    }

    std::shared_ptr<const hn::NavWorld> Tiles()
    {
        std::lock_guard lock(Sh().lock);
        return Sh().tiles;
    }

    std::shared_ptr<const hn::NavWorld> RouteWorld(const ph::Vec3& from, const ph::Vec3& to)
    {
        /// @note Built with nothing placed (its sources answered none) is no graph of ours yet. An interior has a build but no tile of ours
        ///       (its grid is none): indoors the engine's own pathing has everyone.
        const auto built = [](const ph::Vec3& p) {
            const auto b = Built(world::CellAt(p));
            return b && !b->key.interior && b->place && !b->place->Placed().empty();
        };
        auto ours = Tiles();
        return ours && built(from) && built(to) ? ours : nullptr;
    }

    std::function<const lc::CellField*(const ph::Vec3&)> Fields()
    {
        auto held = std::make_shared<std::unordered_map<RE::FormID, std::shared_ptr<const lc::NavCellBuild>>>();
        return [held](const ph::Vec3& p) -> const lc::CellField* {
            const RE::FormID cell = world::CellAt(p);
            auto             it   = held->find(cell);
            if (it == held->end()) it = held->emplace(cell, Built(cell)).first;
            return it->second && it->second->field ? it->second->field.get() : nullptr;
        };
    }

    hn::CellSource NavmeshesOf(RE::TESObjectCELL& cell)
    {
        hn::CellSource          out;
        const RE::NavMeshArray* array = cell.GetRuntimeData().navMeshes;
        if (!array) return out;
        for (const auto& ptr : array->navMeshes) {
            const RE::NavMesh* nav = ptr.get();
            if (!nav) continue;
            hn::SourceMesh m;
            m.id      = nav->GetFormID();
            m.deleted = nav->IsDeleted();
            m.vertices.reserve(nav->vertices.size());
            for (const RE::BSNavmeshVertex& v : nav->vertices) m.vertices.push_back({ v.location.x, v.location.y, v.location.z });
            m.triangles.reserve(nav->triangles.size());
            /// @note An edge's link bit stays only for a walking join, the game's edge link of kind portal (to another navmesh): a ledge
            ///       or an enable-disable portal is no floor to walk on. With the bit set, the edge's neighbour slot is the link's index.
            for (const RE::BSNavmeshTriangle& t : nav->triangles) {
                std::uint16_t flags = t.triangleFlags.underlying();
                for (int e = 0; e < 3; ++e) {
                    const std::uint16_t bit = static_cast<std::uint16_t>(1u << e);
                    if (!(flags & bit)) continue;
                    const std::uint16_t at = t.triangles[e];
                    if (at >= nav->extraEdgeInfo.size() || nav->extraEdgeInfo[at].type.get() != RE::EDGE_EXTRA_INFO_TYPE::kPortal) flags &= static_cast<std::uint16_t>(~bit);
                }
                m.triangles.push_back({ { t.vertices[0], t.vertices[1], t.vertices[2] }, flags });
            }
            out.meshes.push_back(std::move(m));
        }
        return out;
    }

    void SourcesChanged()
    {
        State& s = S();
        std::lock_guard lock(s.lock);
        if (!s.cells) return;
        for (const auto& [form, key] : s.keyOf) s.cells->Ask(key);
    }

}  // namespace CB::feature::controller::cells
