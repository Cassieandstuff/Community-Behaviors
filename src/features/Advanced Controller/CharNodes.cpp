#include "PCH.h"

#include "CharClimbRules.h"
#include "CharNodes.h"
#include "CharTravel.h"
#include "CharDebugHud.h"
#include "CharHang.h"
#include "CharMoves.h"
#include "CharMotionMatching.h"
#include "CharRail.h"

#include <platform/bench/Bench.h>
#include <platform/profile/Hitch.h>
#include <hky/locomotion/Corpus.h>
#include <hky/locomotion/HeightField.h>
#include <hky/locomotion/NavGrid.h>
#include <hky/locomotion/NodeGraph.h>
#include <hky/locomotion/NodeRoute.h>
#include <hky/nav/NavMesh.h>

#include <platform/physics/GameWorld.h>
#include <platform/physics/Triangles.h>

#include <BSHavok/bhkCollisionFilter.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace CB::feature::controller::nodes {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;
        namespace hn = hky::nav;

        platform::physics::QueryTag kReadTag{ "char.nodes.read" };

        constexpr float k = ph::kHavokToGame;
        /// @brief Every cell the game has attached is read, and only those (traversal-cell-build.md step 2): what the game keeps
        ///        loaded is what everyone, her and the NPCs, can be on. A detached cell's blocks are let go.
        constexpr int    kNear   = 3;               ///< a leap's length about her: a change in these is handed over at once
        constexpr double kEvery  = 0.5;             ///< seconds between two worlds handed over while it is only further off that is new
        constexpr float  kHalf   = 4096.0f;         ///< over and under her feet: what a block is read through when its cell has no navmesh
        constexpr float  kBelow  = 2048.0f;         ///< read under a cell's lowest navmesh ...
        constexpr float  kAbove  = 8192.0f;         ///< ... and over its highest: roofs and towers stand far over the ground's navmesh
        constexpr float  kAround = 512.0f;          ///< an interior is read this far round its navmeshes
        constexpr double kAgain  = 0.5;             ///< seconds between looking again at one of the nearest blocks, for what has changed
        constexpr double kLate   = 4.0;             ///< seconds after a cell attaches that its blocks are read once more: its 3D comes in late
        constexpr double kPoll   = 0.25;            ///< seconds between two looks at which cells the game has attached
        constexpr double kShow   = 0.1;             ///< seconds between two looks at what Jump would do
        constexpr int    kCell   = 8;               ///< blocks to a cell's side
        constexpr float  kCellSize = 4096.0f;       ///< a cell's side
        constexpr int    kSeam   = 8;               ///< columns read from the neighbours round a cell's own tile, so its sides meet theirs
        constexpr unsigned kRock = 13, kGround = 17;   ///< Skyrim's collision layers: cliffs and boulders (its "terrain"), and what is laid as ground

        std::atomic<bool> g_on{ false };
        /// @brief Whether the field is read and worked at all (DevBench's cb.feature "nodes.worker"): off, what is known stays and nothing new comes.
        std::atomic<bool> g_work{ true };
        [[maybe_unused]] const bool s_switch = platform::bench::AddSwitch(
            "nodes.worker", "Parkour's node field: reading the loaded cells a block a frame, and the worker that makes nodes and ways of it. Off: what is known stays.",
            g_work);
        /// @brief The real-world corpus (traversal-hfw.md P0 step 0): every block read, cell navmesh added and tile baked is also written,
        ///        beside the log, for nav-tests and the scenario runner to build exactly what the game built. DevBench's "nodes.capture".
        /// @note  On for the capture runs of P0; up to kCaptureMost bytes a session, then it stops by itself. One worldspace at a time
        ///        (cells are named by their grid alone).
        std::atomic<bool>          g_capture{ true };
        [[maybe_unused]] const bool s_captureSwitch = platform::bench::AddSwitch(
            "nodes.capture", "Write every block read, cell navmesh and baked tile to the corpus folder beside the log, for offline tests.", g_capture);
        std::atomic<std::uint64_t> g_captured{ 0 };
        constexpr std::uint64_t    kCaptureMost = 512ull << 20;

        std::filesystem::path CorpusDir()
        {
            static const std::filesystem::path dir = [] {
                const auto logs = SKSE::log::log_directory();
                return logs ? *logs / "CommunityBehaviors corpus" : std::filesystem::path{};
            }();
            return dir;
        }

        /// @brief Writes what this job read and made into the corpus, while it is on and under its size.
        template <class Reads, class Navs, class Bakes>
        void Capture(const Reads& reads, const Navs& navs, const Bakes& bakes)
        {
            if (!g_capture.load(std::memory_order_relaxed) || g_captured.load(std::memory_order_relaxed) >= kCaptureMost) return;
            const std::filesystem::path dir = CorpusDir();
            if (dir.empty()) return;
            int         n = 0;
            std::string err;
            for (const auto& r : reads) {
                lc::CorpusBlock b{ r.key, r.low, r.high, r.triangles, r.kinds };
                n += lc::WriteCorpusBlock(dir, b, &err) ? 1 : 0;
                g_captured.fetch_add(37ull * r.triangles.size() + 32, std::memory_order_relaxed);
            }
            for (const hn::CellSource& c : navs) n += lc::WriteCorpusNavmesh(dir, c, &err) ? 1 : 0;
            for (const auto& [cell, range] : bakes) n += lc::WriteCorpusBake(dir, { cell, range.first, range.second }, &err) ? 1 : 0;
            static std::atomic<int> told{ 0 };
            if (n && told.fetch_add(1) < 5) LOG_INFO("cells: corpus: {} file(s) written to {}{}", n, dir.string(), err.empty() ? "" : " (failed: " + err + ")");
            if (g_captured.load(std::memory_order_relaxed) >= kCaptureMost) LOG_INFO("cells: corpus: {} MB written, which is enough: no more this session", kCaptureMost >> 20);
        }

        /// @brief What others read: a copy, handed over whole.
        std::mutex                   g_knownLock;
        std::shared_ptr<const World> g_known;
        void Publish(std::shared_ptr<const World> w)
        {
            std::scoped_lock lock(g_knownLock);
            g_known = std::move(w);
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        float  Ms(std::chrono::steady_clock::time_point from) { return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count(); }

        /// @brief A cell the game has attached, as the main thread saw it: its navmeshes copied, and how far it reaches.
        struct Seen {
            lc::BlockKey   key;               ///< the exterior grid cell; {0, 0} for an interior
            std::uint32_t  form     = 0;      ///< the cell's own form
            bool           interior = false;
            hn::CellSource nav;
            bool           bounded = false;   ///< it has a navmesh, so the box below is its
            float          xmin = 0.0f, ymin = 0.0f, xmax = 0.0f, ymax = 0.0f, low = 0.0f, high = 0.0f;
        };
        /// @brief From the main thread to the physics step: what attached and what went since the last look.
        struct Mailbox {
            std::mutex                lock;
            std::uint32_t             space = 0;    ///< the worldspace, or the interior cell, the cells belong to
            bool                      moved = false;   ///< the space changed: drop everything first
            /// @brief The space is an interior, told with `moved`.
            /// @note  Not read off the cells attached: the interior's cell can attach a poll after the space changes.
            bool                      interior = false;
            std::vector<Seen>         attached;
            std::vector<lc::BlockKey> detached;
            std::atomic<bool>         asked{ false };    ///< a look is queued on the main thread
            std::atomic<bool>         resend{ false };   ///< the physics step let everything go: tell it every cell again
        };
        Mailbox& M()
        {
            static Mailbox* m = new Mailbox;
            return *m;
        }

        /// @brief The cell's navmeshes, copied as they are now, and the box they span.
        void CopyNavmeshes(RE::TESObjectCELL& cell, Seen& out)
        {
            const RE::NavMeshArray* array = cell.GetRuntimeData().navMeshes;
            if (!array) return;
            bool any = false;
            for (const auto& ptr : array->navMeshes) {
                const RE::NavMesh* nav = ptr.get();
                if (!nav) continue;
                hn::SourceMesh m;
                m.id      = nav->GetFormID();
                m.deleted = nav->IsDeleted();
                m.vertices.reserve(nav->vertices.size());
                for (const RE::BSNavmeshVertex& v : nav->vertices) m.vertices.push_back({ v.location.x, v.location.y, v.location.z });
                m.triangles.reserve(nav->triangles.size());
                for (const RE::BSNavmeshTriangle& t : nav->triangles)
                    m.triangles.push_back({ { t.vertices[0], t.vertices[1], t.vertices[2] }, t.triangleFlags.underlying() });
                if (!m.deleted)
                    for (const auto& v : m.vertices) {
                        if (v.z < -30000.0f) continue;
                        out.xmin = any ? (std::min)(out.xmin, v.x) : v.x, out.xmax = any ? (std::max)(out.xmax, v.x) : v.x;
                        out.ymin = any ? (std::min)(out.ymin, v.y) : v.y, out.ymax = any ? (std::max)(out.ymax, v.y) : v.y;
                        out.low  = any ? (std::min)(out.low, v.z) : v.z, out.high = any ? (std::max)(out.high, v.z) : v.z;
                        any      = true;
                    }
                out.nav.meshes.push_back(std::move(m));
            }
            out.bounded = any;
            if (any) out.low -= kBelow, out.high += kAbove;
        }

        /// @brief The main thread's: which cells the game has attached now, against the last look; their navmeshes are copied here.
        void Poll()
        {
            static std::map<lc::BlockKey, std::uint32_t> was;
            static std::uint32_t                         wasSpace = 0;
            Mailbox&                                     box      = M();
            if (box.resend.exchange(false, std::memory_order_acq_rel)) was.clear(), wasSpace = ~0u;
            const auto*                                  tes      = RE::TES::GetSingleton();
            const auto*                                  player   = RE::PlayerCharacter::GetSingleton();
            std::map<lc::BlockKey, RE::TESObjectCELL*>   now;
            std::uint32_t                                space = 0;
            bool                                         interior = false;
            if (tes && player) {
                if (RE::TESObjectCELL* cell = tes->interiorCell) {
                    space = cell->GetFormID(), interior = true;
                    if (cell->IsAttached()) now[{ 0, 0 }] = cell;
                } else if (tes->gridCells) {
                    const auto* world = player->GetWorldspace();
                    space             = world ? world->GetFormID() : 0;
                    const std::uint32_t n = tes->gridCells->length;
                    for (std::uint32_t x = 0; x < n; ++x)
                        for (std::uint32_t y = 0; y < n; ++y) {
                            RE::TESObjectCELL* cell = tes->gridCells->GetCell(x, y);
                            if (!cell || !cell->IsAttached() || cell->IsInteriorCell()) continue;
                            const auto* c = cell->GetCoordinates();
                            if (c) now[{ c->cellX, c->cellY }] = cell;
                        }
                }
            }
            std::vector<Seen>         attached;
            std::vector<lc::BlockKey> detached;
            const bool                moved = space != wasSpace;
            if (moved) was.clear(), wasSpace = space;
            for (const auto& [key, cell] : now) {
                const auto it = was.find(key);
                if (it != was.end() && it->second == cell->GetFormID()) continue;
                if (it != was.end()) detached.push_back(key);
                Seen s;
                s.key = key, s.form = cell->GetFormID(), s.interior = interior;
                s.nav.x = key.x, s.nav.y = key.y;
                CopyNavmeshes(*cell, s);
                attached.push_back(std::move(s));
                was[key] = cell->GetFormID();
            }
            for (auto it = was.begin(); it != was.end();)
                if (!now.contains(it->first)) detached.push_back(it->first), it = was.erase(it);
                else ++it;
            {
                std::scoped_lock lock(box.lock);
                if (moved) box.moved = true, box.space = space, box.interior = interior, box.attached.clear(), box.detached.clear();
                for (Seen& s : attached) box.attached.push_back(std::move(s));
                box.detached.insert(box.detached.end(), detached.begin(), detached.end());
            }
            box.asked.store(false, std::memory_order_release);
        }

        /// @brief A block's triangles on their way to the worker.
        struct Read {
            lc::BlockKey                  key;
            std::vector<lc::MeshTriangle> triangles;
            std::vector<lc::SurfaceKind>  kinds;
            float                         low = 0.0f, high = 0.0f;
        };
        /// @brief All that has been read, block by block, and the loaded cells' navmeshes. One job's at a time, handed on and
        ///        never copied on the game's thread.
        struct Store {
            World                          world;
            /// @brief An interior's navmesh: our own layer is built outside only, for now.
            std::shared_ptr<hn::NavWorld>  nav = std::make_shared<hn::NavWorld>();
            /// @brief Outside, the one navmesh: the game's floor of each cell and our layer over it (sections, room and links), joined
            ///        (traversal-cell-build.md steps 3 and 8c-0).
            std::shared_ptr<hn::NavWorld>  own = std::make_shared<hn::NavWorld>(hn::WorldDesc{ .cellSize = kCellSize });
            bool                           interior = false;   ///< the cells loaded are an interior's
            std::vector<lc::BlockKey>      owned;   ///< the cells that have a tile of our own
            std::map<lc::BlockKey, std::uint64_t> grids;   ///< the hash of the solids each cell's own tile was last built from
            std::map<lc::BlockKey, std::vector<hn::WallSurface>> walls;   ///< each cell's walls, found with its tile
            std::map<lc::BlockKey, lc::GridHolds>                holds;   ///< ... and its holds
            bool                           fresh  = false;     ///< more is known than the last world handed over had
            double                         toldAt = -1.0e9;
            /// @brief Climbs by holds made closed (BuildDesc::deferChains), each opened once the climb graph finds holds up it.
            struct PendingChain {
                lc::BlockKey  cell;
                std::uint32_t id = 0;
                ph::Vec3      from, to;
            };
            std::vector<PendingChain>      chains;
        };
        /// @brief What the worker is to do besides the reads: cells' navmeshes to add, cells to let go.
        struct Orders {
            std::vector<hn::CellSource> navAdd;
            std::vector<lc::BlockKey>   gone;     ///< cells detached: their navmeshes and blocks go
            std::vector<lc::BlockKey>   drop;     ///< the blocks of those cells
            /// @brief Cells whose blocks and neighbours' are all read: their own tiles are built again, read between these heights.
            std::vector<std::pair<lc::BlockKey, std::pair<float, float>>> bake;
        };
        struct Done {
            std::shared_ptr<const World> world;   ///< null: as it was
            Store              store;
            std::vector<std::pair<lc::BlockKey, hn::TileReport>> tiles;
            std::vector<std::pair<lc::BlockKey, hn::BuildReport>> baked;
            std::vector<std::tuple<lc::BlockKey, hn::WallReport, int>> walled;   ///< and how many were shut in or over nothing
            int                                                    same = 0;   ///< cells asked again whose solids had not changed
            int                chainsAsked = 0, chainsOpened = 0, chainsWaiting = 0;   ///< climbs by holds asked this job, opened, still to ask
            float              chainMs = 0.0f;
            float              fieldMs = 0.0f, graphMs = 0.0f, stitchMs = 0.0f, navMs = 0.0f;
            int                blocks = 0, graphs = 0;
        };
        struct BlockRead {
            std::uint64_t hash = 0;
            double        at   = -1.0e9;
        };
        /// @brief A loaded cell, as the physics step keeps it.
        struct Cell {
            Seen                      seen;      ///< its navmeshes are handed on and emptied
            std::vector<lc::BlockKey> blocks;    ///< all of its blocks
            std::vector<lc::BlockKey> pending;   ///< those still to read
            double                    attachedAt = 0.0;
            bool                      late = false;   ///< read once more for its late 3D
            bool                      dirty = true;   ///< its own tile is to be built again once it and its neighbours are read
        };

        /// @brief The physics thread's alone; never freed, so a job still running at exit has somewhere to end.
        struct State {
            const void*                   world = nullptr;
            std::uint32_t                 space = 0;
            std::shared_ptr<const World>  now = std::make_shared<const World>();
            Store                         store;
            std::map<lc::BlockKey, Cell>  cells;
            std::map<lc::BlockKey, BlockRead> known;
            std::vector<Read>             reads;
            Orders                        orders;
            std::future<Done>             job;
            int                           turn = 0, job_ = 0;   ///< which world it is, and which the job is of
            double                        againAt = -1.0e9, shownAt = -1.0e9, toldAt = -1.0e9, polledAt = -1.0e9;
            lc::LeapMemory               memory;
            float                         readMs = 0.0f, worstMs = 0.0f, fieldMs = 0.0f, graphMs = 0.0f, stitchMs = 0.0f, jumpMs = 0.0f;
            int                           step = 0, toldWorld = -1;
            /// @brief The nodes she has come to of late, the latest last, and the one she is coming to rest on.
            struct Visit {
                lc::NodeId   node;
                lc::NodeKind kind = lc::NodeKind::End;
                lc::Limb     limb = lc::Limb::None;
                ph::Vec3     at;
                float        speed = 0.0f;
                bool         leapt = false;
                double       t     = 0.0;
            };
            std::vector<Visit>   trail;
            std::optional<Visit> coming;
            bool                 flew = false, away = true;
            int                  asked = 0, got = 0;   ///< leaps that asked for a foot, and those that came down on it
        };
        State& S()
        {
            static State* s = new State;
            return *s;
        }

        /// @brief The layers that stop her, by the game's own table, less what is never scenery.
        std::uint64_t Layers(const ::hkpCollidable& self)
        {
            const ::bhkCollisionFilter* filter = ::bhkCollisionFilter::s_singleton;
            const std::uint64_t         stops  = filter ? filter->m_layerTable[self.getCollisionFilterInfo() & 0x3f] : ~0ull;
            return stops & ~SceneryFilter(self).ignoreLayers;
        }

        std::uint64_t HashOf(const std::vector<lc::MeshTriangle>& triangles)
        {
            std::uint64_t h = 1469598103934665603ull ^ triangles.size();
            for (const lc::MeshTriangle& t : triangles) {
                std::uint32_t words[sizeof(t) / 4];
                std::memcpy(words, &t, sizeof(t));
                for (const std::uint32_t w : words) h = (h ^ w) * 1099511628211ull;
            }
            return h;
        }

        Read ReadBlock(State& s, const Hull& hull, lc::BlockKey key, float low, float high, platform::physics::TriangleReport& report)
        {
            Read r;
            r.key = key, r.low = low, r.high = high;
            platform::physics::TriangleBox box;
            box.min = { static_cast<float>(key.x) * lc::kBlockSize, static_cast<float>(key.y) * lc::kBlockSize, r.low };
            box.max = { box.min.x + lc::kBlockSize, box.min.y + lc::kBlockSize, r.high };
            box.layers = Layers(*hull.collidable), box.fixedOnly = true;
            static std::vector<platform::physics::TriangleSource> sources;
            report = platform::physics::ReadTriangles(hull.world, kReadTag, box, r.triangles, &sources);
            r.kinds.reserve(sources.size());
            for (const platform::physics::TriangleSource& f : sources) {
                lc::SurfaceKind kind = f.land ? lc::SurfaceKind::Landscape : f.layer == kRock ? lc::SurfaceKind::Rock : f.layer == kGround ? lc::SurfaceKind::Ground : lc::SurfaceKind::Thing;
                /// @note What mod authors say of it (traversal-hfw.md P4): never climbed is ground, walked on, never held and never climbed onto (no climb
                ///       link ends on it; leaps and drops still do); always climbed is a thing, held where its shape allows. The land itself stays the land.
                if (!f.land)
                    switch (climbrules::Of(f.ref)) {
                    case climbrules::Climb::Never: kind = lc::SurfaceKind::Unclimbed; break;
                    case climbrules::Climb::Always: kind = lc::SurfaceKind::Thing; break;
                    case climbrules::Climb::Default: break;
                    }
                r.kinds.push_back(kind);
            }
            s.readMs = report.ms, s.worstMs = (std::max)(s.worstMs, report.ms);
            return r;
        }

        /// @brief The worker's: the loaded cells' navmeshes into Detour, the reads into columns, the nodes of every block whose own or
        ///        neighbours' columns are new, and all of them put together.
        /// @param middle her block: a change this near is handed over at once
        /// @param last   nothing is left to read for now
        Done Work(Store store, std::vector<Read> reads, Orders orders, lc::BlockKey middle, bool last)
        {
            /// @note Below the game's own threads, and back after: the thread is the runtime's, and is used again.
            const HANDLE self     = GetCurrentThread();
            const int    priority = GetThreadPriority(self);
            SetThreadPriority(self, THREAD_PRIORITY_BELOW_NORMAL);
            const ::CB::platform::profile::hitch::Busy hitchBusy("nodes: field work");
            Done                      d;
            World&                    all = store.world;
            const auto                navFrom = std::chrono::steady_clock::now();
            for (const lc::BlockKey& c : orders.gone) {
                store.nav->RemoveCell(c.x, c.y), store.own->RemoveCell(c.x, c.y);
                std::erase(store.owned, c), store.grids.erase(c), store.walls.erase(c), store.holds.erase(c);
            }
            for (const hn::CellSource& c : orders.navAdd) {
                hn::TileReport r;
                /// @note Outside, the game's floor goes into the one navmesh before our layer is built over it (AddBuiltCell judges against it).
                (store.interior ? store.nav : store.own)->AddCell(c, &r);
                d.tiles.emplace_back(lc::BlockKey{ c.x, c.y }, std::move(r));
            }
            if (!orders.gone.empty() || !orders.navAdd.empty()) d.navMs = Ms(navFrom);

            Capture(reads, orders.navAdd, orders.bake);
            std::vector<lc::BlockKey> fresh;
            const auto off = [&](const lc::BlockKey& key) { return (std::max)(std::abs(key.x - middle.x), std::abs(key.y - middle.y)); };
            for (Read& r : reads) {
                const auto     from  = std::chrono::steady_clock::now();
                lc::FieldBlock block = lc::FieldBlock::Build(r.key, r.triangles, r.kinds, r.low, r.high);
                d.fieldMs += Ms(from), ++d.blocks;
                all.field.Set(std::move(block));
                fresh.push_back(r.key);
            }
            const auto from = std::chrono::steady_clock::now();
            for (const lc::BlockKey& key : orders.drop) all.field.Remove(key);
            for (const lc::BlockKey& key : orders.drop)
                for (int y = -1; y <= 1; ++y)
                    for (int x = -1; x <= 1; ++x) all.graph.Remove({ key.x + x, key.y + y });
            const bool close = std::any_of(fresh.begin(), fresh.end(), [&](const lc::BlockKey& key) { return off(key) <= kNear; });
            /// @note A navmesh added or gone is news on its own: indoors it can come with no block read in the same job.
            store.fresh = store.fresh || !orders.drop.empty() || !fresh.empty() || !orders.navAdd.empty() || !orders.gone.empty();
            std::vector<lc::BlockKey> again;
            for (const lc::BlockKey& f : fresh)
                for (int y = -1; y <= 1; ++y)
                    for (int x = -1; x <= 1; ++x) again.push_back({ f.x + x, f.y + y });
            std::sort(again.begin(), again.end());
            again.erase(std::unique(again.begin(), again.end()), again.end());
            std::erase_if(again, [&](const lc::BlockKey& key) { return !lc::GraphReady(all.field, key); });
            for (const lc::BlockKey& key : again) all.graph.Set(lc::BuildGraph(all.field, key)), ++d.graphs;
            if (d.graphs) d.graphMs = Ms(from);
            /// @note A link's clearance is asked of the field once, here, when the link is made. A climb too high for one move (a chain)
            ///       is asked of the climb graph instead: whether holds lead up it, from its foot to its top (traversal-cell-build.md 8c-3 (d)).
            lc::RouteAsk chainRules;
            chainRules.launch = rail::Launch(), chainRules.places = rail::Rules();
            /// @brief Whether holds lead up a chain, from its foot to its top: the climb graph's way, about as long as climbing that high.
            const auto holdsUp = [&](const ph::Vec3& from, const ph::Vec3& to) {
                constexpr int kChainLooks = 3000;
                lc::WayAsk    ask;
                ask.feet = from, ask.spot = to, ask.closest = false, ask.most = kChainLooks, ask.rules = chainRules;
                const lc::WayThere way = lc::FindWay(all.field, all.graph, ask);
                return way.found && way.seconds < 6.0f + (to.z - from.z) / 100.0f;
            };
            /// @note A link is made only where the body gets through and the mover can make its leg (LinkLegOf): the router then never
            ///       offers a move CharTravel cannot take ("cannot take our leap link: no leg for it").
            const auto clearOf = [&](const hn::LinkCandidate& c) { return c.chain ? holdsUp(c.from, c.to) : lc::LinkClearOf(all.field, c) && lc::LinkLegOf(c, chainRules); };
            /// @note Chains are deferred: asked here they cost a tile half a minute (a climb-graph search of 30 ms each, a thousand of them in
            ///       Whiterun's cells, 2026-12-20). Made closed, the tile is ready in a second or two, and they open after (below).
            hn::BuildDesc desc;
            desc.deferChains = true;
            for (const lc::BlockKey& c : orders.gone) std::erase_if(store.chains, [&](const Store::PendingChain& p) { return p.cell.x == c.x && p.cell.y == c.y; });
            for (const auto& [cell, range] : orders.bake) {
                const hn::SolidGrid grid = lc::SolidGridOf(all.field, cell.x, cell.y, kCellSize, kSeam, range.first, range.second);
                /// @note A neighbour's edge or the late reading marks a cell again with nothing in it changed: the same solids make the same tile.
                std::uint64_t hash = 1469598103934665603ull ^ grid.spans.size();
                for (const std::uint32_t f : grid.from) hash = (hash ^ f) * 1099511628211ull;
                for (const hn::SolidSpan& sp : grid.spans) {
                    std::uint32_t words[2];
                    std::memcpy(&words[0], &sp.bottom, 4), std::memcpy(&words[1], &sp.top, 4);
                    hash = (((hash ^ words[0]) * 1099511628211ull ^ words[1]) * 1099511628211ull ^ static_cast<std::uint32_t>(sp.walkable)) * 1099511628211ull;
                }
                if (const auto it = store.grids.find(cell); it != store.grids.end() && it->second == hash) {
                    ++d.same;
                    continue;
                }
                hn::BuildReport     r;
                if (store.own->AddBuiltCell(cell.x, cell.y, grid, desc, clearOf, &r)) {
                    if (std::find(store.owned.begin(), store.owned.end(), cell) == store.owned.end()) store.owned.push_back(cell);
                    std::erase_if(store.chains, [&](const Store::PendingChain& p) { return p.cell.x == cell.x && p.cell.y == cell.y; });
                    for (const hn::Link& l : store.own->Links(cell.x, cell.y))
                        if (l.chain && !l.open) store.chains.push_back({ cell, l.id, l.from, l.to });
                    store.grids[cell] = hash;
                    hn::WallReport wr;
                    auto walls = hn::FindWalls(grid, {}, &wr);
                    const int gone = hn::KeepOpen(walls, *store.own);
                    store.walls[cell] = std::move(walls);
                    store.holds[cell] = lc::HoldsOfGrid(grid);
                    d.walled.emplace_back(cell, wr, gone);
                } else
                    std::erase(store.owned, cell), store.grids.erase(cell), store.walls.erase(cell), store.holds.erase(cell);
                d.baked.emplace_back(cell, std::move(r));
                store.fresh = true;
            }
            /// @note The deferred chains, nearest to her first, for a slice of each job: one that finds holds up it is opened, one that does
            ///       not stays closed and is not asked again (until its cell is built again).
            if (!store.chains.empty()) {
                constexpr double kChainSlice = 150.0;
                const auto       chainFrom   = std::chrono::steady_clock::now();
                const auto       away        = [&](const Store::PendingChain& p) {
                    const lc::BlockKey b = lc::BlockAt(p.from.x, p.from.y);
                    return (std::max)(std::abs(b.x - middle.x), std::abs(b.y - middle.y));
                };
                std::stable_sort(store.chains.begin(), store.chains.end(), [&](const auto& a, const auto& b) { return away(a) < away(b); });
                std::size_t done = 0;
                while (done < store.chains.size() && Ms(chainFrom) < kChainSlice) {
                    const Store::PendingChain& p = store.chains[done++];
                    ++d.chainsAsked;
                    if (holdsUp(p.from, p.to) && store.own->SetLinkOpen(p.id, true)) ++d.chainsOpened, store.fresh = true;
                }
                store.chains.erase(store.chains.begin(), store.chains.begin() + static_cast<std::ptrdiff_t>(done));
                d.chainMs = Ms(chainFrom), d.chainsWaiting = static_cast<int>(store.chains.size());
            }
            if (store.fresh && (close || last || Now() - store.toldAt > kEvery)) {
                const auto stitchFrom = std::chrono::steady_clock::now();
                all.graph.Stitch(&all.field);
                all.reaches = lc::ReachesOf(all.field, all.graph.Holds());
                all.own   = store.own;
                all.floor = store.interior ? store.nav : store.own;
                all.links.clear();
                for (const lc::BlockKey& c : store.owned) {
                    const std::vector<hn::Link> links = store.own->Links(c.x, c.y);
                    all.links.insert(all.links.end(), links.begin(), links.end());
                }
                all.walls.clear();
                for (const auto& [c, walls] : store.walls) all.walls.insert(all.walls.end(), walls.begin(), walls.end());
                all.ourHolds.clear(), all.ourReaches.clear();
                for (const auto& [c, h] : store.holds) {
                    const int base = static_cast<int>(all.ourHolds.size());
                    all.ourHolds.insert(all.ourHolds.end(), h.holds.begin(), h.holds.end());
                    for (lc::HoldReach r : h.reaches) r.from += base, r.to += base, all.ourReaches.push_back(r);
                }
                all.holdsAt.clear();
                for (int i = 0; i < static_cast<int>(all.ourHolds.size()); ++i)
                    for (int n = 0; n < static_cast<int>(all.ourHolds[static_cast<std::size_t>(i)].points.size()); ++n) {
                        const ph::Vec3& p = all.ourHolds[static_cast<std::size_t>(i)].points[static_cast<std::size_t>(n)].at;
                        all.holdsAt[{ static_cast<int>(std::floor(p.x / World::kHoldSquare)), static_cast<int>(std::floor(p.y / World::kHoldSquare)) }].push_back({ i, n });
                    }
                d.stitchMs  = Ms(stitchFrom);
                d.world     = std::make_shared<const World>(all), store.fresh = false, store.toldAt = Now();
            }
            d.store = std::move(store);
            SetThreadPriority(self, priority);
            return d;
        }

        /// @brief What the world she is in is called, for its places' names (PlaceId::space): an interior by its cell, all else by its worldspace.
        /// @note  A form's number begins with its plugin's place in the load order. For a name kept on disk that has to be the plugin's own name.
        std::uint32_t SpaceOf(const RE::PlayerCharacter* player)
        {
            if (!player) return 0;
            if (const auto* cell = player->GetParentCell(); cell && cell->IsInteriorCell()) return cell->GetFormID();
            const auto* world = player->GetWorldspace();
            return world ? world->GetFormID() : 0;
        }

        hud::Point At(const ph::Vec3& p) { return { p.x / k, p.y / k, p.z / k }; }

        /// @brief `line` cut into pieces no longer than 80 units, so one end behind the camera does not lose the whole.
        std::vector<hud::Point> Pieces(const std::vector<ph::Vec3>& line)
        {
            std::vector<hud::Point> out;
            for (std::size_t i = 0; i < line.size(); ++i) {
                if (i > 0) {
                    const ph::Vec3 &a = line[i - 1], &b = line[i];
                    const int       n = static_cast<int>(std::hypot(b.x - a.x, b.y - a.y) / 80.0f);
                    for (int j = 1; j <= n; ++j) {
                        const float u = static_cast<float>(j) / static_cast<float>(n + 1);
                        out.push_back(At({ a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u, a.z + (b.z - a.z) * u }));
                    }
                }
                out.push_back(At(line[i]));
            }
            return out;
        }

        lc::Limb Wanted(const State& s);

        /// @param jump the hold Jump goes for from where she is now, when it is one: NodeGraph::Spots'
        void Show(State& s, const ph::Vec3& feet, const std::optional<lc::RouteLeg>& jump)
        {
            constexpr float kFar = 1400.0f, kTops = 180.0f;
            hud::Nodes      out;
            const auto      nodes = s.now->graph.Nodes();
            const auto      links = s.now->graph.Links();
            const auto      close = [&](const ph::Vec3& p) { return std::hypot(p.x - feet.x, p.y - feet.y) < kFar; };
            for (const hky::nav::Link& l : s.now->links) {
                if (!l.open || (!close(l.from) && !close(l.to))) continue;
                const auto kind = l.kind == hky::nav::LinkKind::Leap ? hud::Nodes::Line::SectionLeap : l.kind == hky::nav::LinkKind::Climb ? hud::Nodes::Line::SectionClimb : hud::Nodes::Line::SectionDrop;
                const float lift = l.kind == hky::nav::LinkKind::Drop ? 0.0f : 40.0f;
                const ph::Vec3 mid{ 0.5f * (l.from.x + l.to.x), 0.5f * (l.from.y + l.to.y), (std::max)(l.from.z, l.to.z) + lift };
                out.lines.push_back({ Pieces({ l.from, mid, l.to }), kind, 1.0f });
            }
            /// @note A wall as its foot, its head (the lip yellow where a top she can stand on meets it) and its two ends.
            for (const hky::nav::WallSurface& w : s.now->walls) {
                if (w.strips.empty()) continue;
                const hky::nav::WallStrip& first = w.strips.front();
                if (!close({ first.x, first.y, first.low }) && !close({ w.strips.back().x, w.strips.back().y, w.strips.back().low })) continue;
                const auto runs = [&](bool top) {
                    std::vector<ph::Vec3> line;
                    bool                  apex = false;
                    const auto            flush = [&] {
                        if (line.size() >= 2) out.lines.push_back({ Pieces(line), top ? (apex ? hud::Nodes::Line::WallApex : hud::Nodes::Line::WallTop) : hud::Nodes::Line::WallFoot, 1.0f });
                        line.clear();
                    };
                    const hky::nav::WallStrip* was = nullptr;
                    for (const hky::nav::WallStrip& t : w.strips) {
                        const float z = top ? t.high : t.low;
                        if (was && (t.along - was->along > 12.0f || std::fabs(z - (top ? was->high : was->low)) > 20.0f || (top && t.apex != apex))) flush();
                        if (line.empty()) apex = t.apex, line.push_back({ t.x - w.alongX * 4.0f, t.y - w.alongY * 4.0f, z });
                        line.push_back({ t.x + w.alongX * 4.0f, t.y + w.alongY * 4.0f, z });
                        was = &t;
                    }
                    flush();
                };
                runs(false), runs(true);
                for (const hky::nav::WallStrip* t : { &w.strips.front(), &w.strips.back() })
                    out.lines.push_back({ Pieces({ { t->x, t->y, t->low }, { t->x, t->y, t->high } }), hud::Nodes::Line::WallFoot, 1.0f });
            }
            std::vector<std::vector<ph::Vec3>> ways;
            travel::Lines(ways);
            for (const auto& way : ways) out.lines.push_back({ Pieces(way), hud::Nodes::Line::Way });
            for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
                const lc::GraphNode& n = nodes[static_cast<std::size_t>(i)];
                out.crossings += n.kind == lc::NodeKind::Crossing, out.ends += n.kind == lc::NodeKind::End, out.posts += n.kind == lc::NodeKind::Post, out.lips += n.kind == lc::NodeKind::Lip;
                if (!close(n.at)) continue;
                hud::Nodes::Node h;
                h.at = At(n.at), h.arms = static_cast<int>(s.now->graph.Arms(i).size()), h.fits = n.fits;
                h.kind = n.kind == lc::NodeKind::Crossing ? hud::Nodes::Kind::Crossing : n.kind == lc::NodeKind::End ? hud::Nodes::Kind::End : n.kind == lc::NodeKind::Post ? hud::Nodes::Kind::Post : hud::Nodes::Kind::Lip;
                h.end    = n.kind == lc::NodeKind::End ? lc::Name(n.end) : "";
                out.nodes.push_back(h);
            }
            /// @note The lips, each with ticks on the side she would hang; and the ones a leap from here would have her catch.
            constexpr float                   kTicks = 600.0f;
            /// @note On our own tiles their holds are drawn, and the graph's are not: what is drawn is what her hands go by.
            if (s.now->Owns(feet)) {
                out.holds = static_cast<int>(s.now->ourHolds.size());
                for (const lc::Hold& h : s.now->ourHolds) {
                    if (std::none_of(h.points.begin(), h.points.end(), [&](const lc::LipPoint& p) { return close(p.at); })) continue;
                    std::vector<ph::Vec3> line;
                    bool                  walled = false;
                    const auto            flush  = [&] {
                        if (line.size() > 1) out.lines.push_back({ Pieces(line), walled ? hud::Nodes::Line::Hold : hud::Nodes::Line::HoldFree, 1.0f });
                        line.clear();
                    };
                    for (const lc::LipPoint& p : h.points) {
                        if (!line.empty() && p.wall != walled) flush();
                        if (line.empty()) walled = p.wall;
                        line.push_back(p.at);
                        /// @note A stance: her feet on a foothold under it, drawn down to it.
                        if (p.drop < lc::HoldTunables{}.palm && std::hypot(p.at.x - feet.x, p.at.y - feet.y) < kTicks)
                            out.lines.push_back({ { At(p.at), At({ p.at.x, p.at.y, p.at.z - p.drop }) }, hud::Nodes::Line::HoldReach, 1.0f });
                    }
                    flush();
                }
                for (const lc::HoldReach& r : s.now->ourReaches)
                    if (close(r.a.at)) out.lines.push_back({ { At(r.a.at), At(r.b.at) }, hud::Nodes::Line::HoldReach, 1.0f });
                out.reaches = static_cast<int>(s.now->ourReaches.size());
            } else {
                const auto                        holds = s.now->graph.Holds();
                const auto                        spots = s.now->graph.Spots();
                std::vector<std::pair<int, int>>  free(holds.size());
                for (const lc::HoldSpot& p : spots) {
                    auto& [none, all] = free[static_cast<std::size_t>(p.hold)];
                    none += !p.on.wall, ++all;
                    if (std::hypot(p.on.at.x - feet.x, p.on.at.y - feet.y) < kTicks)
                        out.lines.push_back({ { At(p.on.at), At({ p.on.at.x + 7.0f * p.on.nx, p.on.at.y + 7.0f * p.on.ny, p.on.at.z }) }, p.on.wall ? hud::Nodes::Line::Hold : hud::Nodes::Line::HoldFree, 1.0f });
                }
                int gaps  = 0;
                out.holds = static_cast<int>(holds.size()), out.spots = static_cast<int>(spots.size());
                for (std::size_t i = 0; i < holds.size(); ++i) {
                    const bool hangs = 2 * free[i].first > free[i].second;
                    out.holdsFree += hangs;
                    if (std::none_of(holds[i].points.begin(), holds[i].points.end(), [&](const lc::LipPoint& p) { return close(p.at); })) continue;
                    std::vector<ph::Vec3> line;
                    const auto            kind = hangs ? hud::Nodes::Line::HoldFree : hud::Nodes::Line::Hold;
                    for (std::size_t n = 0; n < holds[i].points.size(); ++n) {
                        const lc::LipPoint& p = holds[i].points[n];
                        line.push_back(p.at);
                        if (!p.air || n + 1 == holds[i].points.size()) continue;
                        /// @note What a hand goes over within one hold is drawn as what it goes over between two.
                        out.lines.push_back({ Pieces(line), kind, 1.0f });
                        out.lines.push_back({ { At(p.at), At(holds[i].points[n + 1].at) }, hud::Nodes::Line::HoldReach, 1.0f });
                        line.clear(), ++gaps;
                    }
                    if (line.size() > 1) out.lines.push_back({ Pieces(line), kind, 1.0f });
                }
                for (const lc::HoldReach& r : s.now->reaches)
                    if (close(r.a.at)) out.lines.push_back({ { At(r.a.at), At(r.b.at) }, hud::Nodes::Line::HoldReach, 1.0f });
                out.reaches = static_cast<int>(s.now->reaches.size()) + gaps;
            }
            /// @note No ledge to hold: what is no higher than a step her feet go up on (the user's, 2026-12-15).
            constexpr float kStep = 45.0f;
            for (const lc::LowEdge& e : s.now->graph.Lows())
                if (e.on.drop > kStep && std::hypot(e.on.at.x - feet.x, e.on.at.y - feet.y) < kTicks) out.lines.push_back({ { At(e.on.at), At(e.top) }, hud::Nodes::Line::Low, 1.0f });
            out.lows = static_cast<int>(s.now->graph.Lows().size());
            /// @note Jump's own: the link a press takes, and the rest of the chain it was chosen for.
            if (jump) {
                std::vector<const lc::RouteLeg*> chain{ &*jump };
                for (const lc::RouteLeg& o : jump->on) chain.push_back(&o);
                for (std::size_t i = 0; i < chain.size(); ++i) {
                    const lc::RouteLeg& o = *chain[i];
                    /// @note A step up has the next link's line on the end of its own.
                    std::vector<ph::Vec3> line = o.line;
                    if (i == 0 && o.then && !o.on.empty() && line.size() > o.on.front().line.size()) line.resize(line.size() - o.on.front().line.size());
                    if (o.spot >= 0 && !o.climbs) line.push_back(s.now->graph.Spots()[static_cast<std::size_t>(o.spot)].on.at);
                    out.lines.push_back({ Pieces(line), i == 0 ? hud::Nodes::Line::Jump : hud::Nodes::Line::JumpOn, o.spare });
                    hud::Nodes::Node h;
                    h.at = At(lc::EndOf(s.now->graph, o)), h.choice = true, h.goal = i + 1 == chain.size();
                    h.kind = o.spot >= 0 && !o.climbs ? hud::Nodes::Kind::Hold : hud::Nodes::Kind::Post;
                    h.jump = i == 0 ? std::format("Jump: {}", lc::Name(o)) : std::format("{}: {}", i + 1, lc::Name(o));
                    out.nodes.push_back(std::move(h));
                }
                out.jump = lc::Words(s.now->graph, *jump), out.jumpScore = jump->score;
                const lc::RouteLeg& goal = jump->on.empty() ? *jump : jump->on.back();
                if (goal.to >= 0 || goal.spot >= 0) out.jump += " = " + lc::Text(goal.to >= 0 ? s.now->graph.Id(lc::PlaceType::Node, goal.to) : s.now->graph.Id(lc::PlaceType::Hold, goal.spot));
            }
            out.jumpMs = s.jumpMs;
            out.lastFoot = s.trail.empty() ? "" : lc::Name(s.trail.back().limb), out.asked = s.asked, out.got = s.got;
            out.links = static_cast<int>(links.size());
            for (const lc::GraphLink& l : links) {
                if (std::none_of(l.points.begin(), l.points.end(), [&](const lc::RailPoint& p) { return close(p.at); })) continue;
                std::vector<ph::Vec3> line;
                for (const lc::RailPoint& p : l.points) line.push_back(p.at);
                out.lines.push_back({ Pieces(line), hud::Nodes::Line::Link, 1.0f });
            }
            /// @note The tops close by, a dot to a column: what the field knows she could stand on.
            for (int y = lc::ColumnOf(feet.y - kTops); y <= lc::ColumnOf(feet.y + kTops); ++y)
                for (int x = lc::ColumnOf(feet.x - kTops); x <= lc::ColumnOf(feet.x + kTops); ++x)
                    for (int i = 0, n = s.now->field.Count(x, y); i < n && out.tops.size() < 1600; ++i) {
                        const lc::Stretch t = s.now->field.Get(x, y, i);
                        if (t.stands && !t.ground && std::fabs(t.top - feet.z) < 160.0f) out.tops.push_back(At({ t.x, t.y, t.top }));
                    }
            const lc::BlockKey here = lc::BlockAt(feet.x, feet.y);
            for (int i = -1; i <= 2; ++i)
                for (const bool x : { true, false }) {
                    const float           at = static_cast<float>((x ? here.x : here.y) + i) * lc::kBlockSize, from = static_cast<float>((x ? here.y : here.x) - 1) * lc::kBlockSize;
                    std::vector<ph::Vec3> line;
                    for (const float u : { 0.0f, 3.0f * lc::kBlockSize }) line.push_back(x ? ph::Vec3{ at, from + u, feet.z + 2.0f } : ph::Vec3{ from + u, at, feet.z + 2.0f });
                    out.lines.push_back({ Pieces(line), hud::Nodes::Line::Border, 1.0f });
                }

            std::size_t bytes = 0;
            for (const auto& [key, block] : s.now->field.Blocks()) bytes += block->Bytes();
            out.blocks = static_cast<int>(s.now->field.Blocks().size()), out.kilobytes = static_cast<int>(bytes / 1024);
            out.readMs = s.readMs, out.worstMs = s.worstMs, out.fieldMs = s.fieldMs, out.graphMs = s.graphMs;
            out.cellsLeft = static_cast<int>(std::count_if(s.cells.begin(), s.cells.end(), [](const auto& c) { return !c.second.pending.empty(); }));
            if (const double now = Now(); now - s.toldAt > 5.0 && !nodes.empty()) {
                s.toldAt = now;
                LOG_INFO("nodes at ({:.0f}, {:.0f}, {:.0f}): {} crossings, {} ends, {} posts, {} lips, {} links, {} holds ({} free, {} places along them, {} within a hand of one another), out of {} blocks of {} KB; {} places up over low edges; Jump: {}; a block read in {:.2f} ms (worst {:.2f}), "
                         "the field {:.1f} and the nodes {:.1f} on the worker, Jump's {:.2f}",
                         feet.x, feet.y, feet.z, out.crossings, out.ends, out.posts, out.lips, out.links, out.holds, out.holdsFree, out.spots, out.reaches, out.blocks, out.kilobytes, out.lows, out.jump.empty() ? "no place" : out.jump, out.readMs, out.worstMs,
                         out.fieldMs, out.graphMs, out.jumpMs);
            }
            hud::Publish(std::move(out));
        }

        /// @brief The foot the next node asks for: the other one than the last came down on.
        lc::Limb Wanted(const State& s) { return s.trail.empty() ? lc::Limb::Both : lc::Other(s.trail.back().limb); }

        /// @brief Fills a node in with the foot she comes to it on, by the clip's own plants.
        void Step(State& s, const ph::Vec3& feet, float speed, double now)
        {
            constexpr float       kAt = 16.0f, kAway = 40.0f;
            constexpr double      kWait = 0.2;    ///< seconds for one foot to be down alone; after that it was both
            constexpr std::size_t kKeep = 16;
            const auto*           player = RE::PlayerCharacter::GetSingleton();
            if (!player) return;
            if (player->IsInMidair()) {
                s.flew = true, s.coming.reset();
                return;
            }
            const auto nodes = s.now->graph.Nodes();
            if (!s.trail.empty() && std::hypot(s.trail.back().at.x - feet.x, s.trail.back().at.y - feet.y) > kAway) s.away = true;
            if (!s.coming) {
                const lc::GraphNode* at   = nullptr;
                float                most = kAt;
                for (const lc::GraphNode& n : nodes)
                    if (const float d = std::hypot(n.at.x - feet.x, n.at.y - feet.y); d < most && std::fabs(n.at.z - feet.z) < kAt) most = d, at = &n;
                /// @note A leap's own flag lasts until she is at a node or well past where she came down.
                if (!at) return;
                if (!s.trail.empty() && s.trail.back().node == at->id && !s.away && !s.flew) return;
                s.coming = State::Visit{ at->id, at->kind, lc::Limb::None, at->at, speed, std::exchange(s.flew, false), now };
            }
            lc::FeetPlaying playing;
            if (motion::PlayerFeet(playing) && playing.feet && playing.feet->Has()) {
                const auto frame = static_cast<std::size_t>(std::clamp(static_cast<int>(std::lround(playing.time / playing.dt)), 0, playing.feet->Frames() - 1));
                const bool left = playing.feet->planted[0][frame] != 0, right = playing.feet->planted[1][frame] != 0;
                if (left != right) s.coming->limb = left ? lc::Limb::Left : lc::Limb::Right;
                else if (now - s.coming->t > kWait) s.coming->limb = left ? lc::Limb::Both : lc::Limb::None;
                else return;
            } else if (now - s.coming->t <= kWait) return;
            const lc::Limb wanted = Wanted(s);
            const bool     counts = s.coming->leapt && (wanted == lc::Limb::Left || wanted == lc::Limb::Right);
            s.asked += counts, s.got += counts && s.coming->limb == wanted;
            LOG_INFO("trail: at a {} {}, {:.0f}/s, on the {} foot (asked for the {}); {} of {} leaps came down on the one asked for", lc::Name(s.coming->kind), s.coming->leapt ? "by a leap" : "on foot",
                     s.coming->speed, lc::Name(s.coming->limb), lc::Name(wanted), s.got, s.asked);
            s.trail.push_back(*std::exchange(s.coming, std::nullopt)), s.away = false;
            if (s.trail.size() > kKeep) s.trail.erase(s.trail.begin());
        }

        lc::BlockKey CellOf(const State& s, const lc::BlockKey& block)
        {
            if (s.cells.size() == 1 && s.cells.begin()->second.seen.interior) return s.cells.begin()->first;
            const auto down = [](int v) { return v >= 0 ? v / kCell : -((-v + kCell - 1) / kCell); };
            return { down(block.x), down(block.y) };
        }

        /// @brief The z range a cell's blocks are read through: its navmeshes', widened; with none, round her feet.
        std::pair<float, float> RangeOf(const Cell& c, const ph::Vec3& feet)
        {
            return c.seen.bounded ? std::pair{ c.seen.low, c.seen.high } : std::pair{ feet.z - kHalf, feet.z + kHalf };
        }

        /// @brief An attached cell's blocks: the grid square's 8 x 8, or for an interior those over its navmeshes.
        std::vector<lc::BlockKey> BlocksOf(const Seen& seen, const ph::Vec3& feet)
        {
            std::vector<lc::BlockKey> out;
            if (!seen.interior) {
                for (int y = 0; y < kCell; ++y)
                    for (int x = 0; x < kCell; ++x) out.push_back({ seen.key.x * kCell + x, seen.key.y * kCell + y });
                return out;
            }
            const lc::BlockKey from = seen.bounded ? lc::BlockAt(seen.xmin - kAround, seen.ymin - kAround) : lc::BlockAt(feet.x - kHalf, feet.y - kHalf);
            const lc::BlockKey to   = seen.bounded ? lc::BlockAt(seen.xmax + kAround, seen.ymax + kAround) : lc::BlockAt(feet.x + kHalf, feet.y + kHalf);
            for (int y = from.y; y <= to.y; ++y)
                for (int x = from.x; x <= to.x; ++x) out.push_back({ x, y });
            return out;
        }

        struct Pick {
            lc::BlockKey key;
            float        low = 0.0f, high = 0.0f;
        };

        /// @brief The block to read this step; none when there is nothing to do now.
        std::optional<Pick> Next(State& s, const ph::Vec3& feet, double now)
        {
            for (auto& [key, c] : s.cells)
                if (!c.late && c.pending.empty() && now - c.attachedAt > kLate) c.late = true, c.pending = c.blocks;
            const lc::BlockKey here = lc::BlockAt(feet.x, feet.y);
            Cell*              best = nullptr;
            std::size_t        at   = 0;
            float              most = 1.0e18f;
            for (auto& [key, c] : s.cells)
                for (std::size_t i = 0; i < c.pending.size(); ++i) {
                    const float dx = (static_cast<float>(c.pending[i].x) + 0.5f) * lc::kBlockSize - feet.x, dy = (static_cast<float>(c.pending[i].y) + 0.5f) * lc::kBlockSize - feet.y;
                    if (const float d = dx * dx + dy * dy; d < most) most = d, best = &c, at = i;
                }
            const auto take = [&](Cell& c, lc::BlockKey key) {
                const auto [low, high] = RangeOf(c, feet);
                return Pick{ key, low, high };
            };
            /// @note What is further off every other step: what has changed near her goes on being looked at.
            if (best) {
                const lc::BlockKey key = best->pending[at];
                if ((std::max)(std::abs(key.x - here.x), std::abs(key.y - here.y)) <= kNear || s.step % 2) {
                    best->pending.erase(best->pending.begin() + static_cast<std::ptrdiff_t>(at));
                    return take(*best, key);
                }
            }
            if (now - s.againAt > kAgain) {
                s.againAt = now;
                std::optional<lc::BlockKey> oldest;
                double                      when = 1.0e300;
                for (int y = here.y - 1; y <= here.y + 1; ++y)
                    for (int x = here.x - 1; x <= here.x + 1; ++x) {
                        if (!s.cells.contains(CellOf(s, { x, y }))) continue;
                        if (const BlockRead& n = s.known[{ x, y }]; n.at < when) when = n.at, oldest = lc::BlockKey{ x, y };
                    }
                if (oldest) return take(s.cells[CellOf(s, *oldest)], *oldest);
            }
            return std::nullopt;
        }

        /// @brief Everything let go: another physics world, or another worldspace or interior.
        void Reset(State& s)
        {
            World empty;
            empty.graph.SetSpace(SpaceOf(RE::PlayerCharacter::GetSingleton()));
            s.store = {}, s.store.world = empty, s.now = std::make_shared<const World>(std::move(empty));
            s.cells.clear(), s.known.clear(), s.reads.clear(), s.orders = {}, s.memory = {};
            s.trail.clear(), s.coming.reset(), s.flew = false, s.away = true;
            Publish(nullptr);
            ++s.turn;
        }

        /// @brief What the main thread found since the last look: cells to read and navmeshes to add, cells to let go.
        void TakeMail(State& s, const ph::Vec3& feet, double now)
        {
            Mailbox&                  box = M();
            std::vector<Seen>         attached;
            std::vector<lc::BlockKey> detached;
            bool                      moved = false, interior = false;
            {
                std::scoped_lock lock(box.lock);
                moved = std::exchange(box.moved, false), s.space = box.space, interior = box.interior;
                attached.swap(box.attached), detached.swap(box.detached);
            }
            if (moved) {
                Reset(s);
                s.store.interior = interior;
                s.store.nav      = std::make_shared<hn::NavWorld>(hn::WorldDesc{ .interior = s.store.interior });
            }
            for (const lc::BlockKey& key : detached) {
                const auto it = s.cells.find(key);
                if (it == s.cells.end()) continue;
                /// @note A navmesh not yet handed on would come back after its cell went.
                std::erase_if(s.orders.navAdd, [&](const hn::CellSource& c) { return c.x == key.x && c.y == key.y; });
                s.orders.gone.push_back(key);
                s.orders.drop.insert(s.orders.drop.end(), it->second.blocks.begin(), it->second.blocks.end());
                for (const lc::BlockKey& b : it->second.blocks) s.known.erase(b);
                std::erase_if(s.reads, [&](const Read& r) { return CellOf(s, r.key) == key; });
                LOG_INFO("cells: ({}, {}) detached, its {} blocks let go", key.x, key.y, it->second.blocks.size());
                s.cells.erase(it);
            }
            for (Seen& seen : attached) {
                Cell c;
                c.blocks = BlocksOf(seen, feet), c.pending = c.blocks, c.attachedAt = now;
                if (!seen.nav.meshes.empty()) s.orders.navAdd.push_back(std::move(seen.nav));
                seen.nav = {};
                LOG_INFO("cells: {} ({}, {}) attached, form {:08X}: {} blocks to read{}", seen.interior ? "interior" : "exterior", seen.key.x, seen.key.y, seen.form, c.blocks.size(),
                         seen.bounded ? std::format(" from {:.0f} to {:.0f} high", seen.low, seen.high) : ", no navmesh: round her feet");
                c.seen = std::move(seen);
                s.cells[c.seen.key] = std::move(c);
            }
        }
    }

    bool On() { return g_on.load(std::memory_order_relaxed); }
    void SetOn(bool on)
    {
        if (g_on.exchange(on, std::memory_order_relaxed) != on) LOG_INFO("config: the node graph test view is {} for this session", on ? "on" : "off");
    }

    std::shared_ptr<const World> Known()
    {
        std::scoped_lock lock(g_knownLock);
        return g_known;
    }

    void Look(const Hull& hull, const affordance::Wish& wish, float facing)
    {
        if ((!On() && !rail::On()) || !hull.valid || !hull.world || !hull.collidable) return;
        State&         s   = S();
        const double   now = Now();
        const ph::Vec3 feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        /// @note The cells are the main thread's to look at: asked there, and read back here.
        if (now - s.polledAt > kPoll && !M().asked.exchange(true, std::memory_order_acq_rel)) {
            s.polledAt = now;
            if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask([] { Poll(); });
            else M().asked.store(false, std::memory_order_release);
        }
        if (s.world != hull.world) s.world = hull.world, Reset(s), M().resend.store(true, std::memory_order_release);
        TakeMail(s, feet, now);
        ++s.step;
        travel::Her(feet, rail::Riding() || hang::Holding() || (moves::New() && moves::On()));

        if (s.job.valid() && s.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            Done d = s.job.get();
            if (s.job_ == s.turn) {
                s.store = std::move(d.store);
                for (const auto& [key, r] : d.tiles)
                    LOG_INFO("cells: ({}, {}) navmesh {}: {} meshes, {} triangles, {} kept, {} joined, {} on its sides, {} shared by more than two, {} deleted, {} under the world, {} bad, "
                             "{} degenerate{}{}",
                             key.x, key.y, r.error.empty() ? "in Detour" : "REFUSED", r.meshes, r.triangles, r.kept, r.joined, r.border, r.crowded, r.deletedTriangles, r.belowWorld,
                             r.badIndex, r.degenerate, r.error.empty() ? "" : ": ", r.error);
                if (!d.tiles.empty()) LOG_INFO("cells: {} navmesh tile(s) made in {:.1f} ms on the worker", d.tiles.size(), d.navMs);
                if (d.same) LOG_INFO("cells: {} cell(s) asked again with the same solids: their own tiles kept", d.same);
                if (d.chainsAsked)
                    LOG_INFO("cells: climbs by holds: {} asked, {} opened, {} still to ask, in {:.0f} ms", d.chainsAsked, d.chainsOpened, d.chainsWaiting, d.chainMs);
                for (const auto& [key, r] : d.baked)
                    LOG_INFO("cells: ({}, {}) our tile {}: {} polygons, {} sections ({} stand, {} crouch, {} low), {} links of {} candidates ({} walked, {} refused; "
                             "leaps {} of {}, {} refused; climbs {} of {}, {} refused, {} by holds to ask; drops {} of {}, {} refused), {} spans, in {:.0f} ms{}{}",
                             key.x, key.y, r.error.empty() ? "built" : "REFUSED", r.polygons, r.sections, r.stand, r.crouch, r.low, r.links, r.candidates, r.walked, r.refused,
                             r.kindKept[0], r.kindCandidates[0], r.kindRefused[0], r.kindKept[1], r.kindCandidates[1], r.kindRefused[1], r.chainsDeferred, r.kindKept[2], r.kindCandidates[2],
                             r.kindRefused[2], r.spans, r.ms, r.error.empty() ? "" : ": ", r.error);
                for (const auto& [key, w, gone] : d.walled)
                    if (const auto it = s.store.holds.find(key); it != s.store.holds.end())
                        LOG_INFO("cells: ({}, {}) holds: {} of {} lips, {} reaches between them, {} stances, in {:.1f} ms", key.x, key.y, it->second.holds.size(), it->second.lips,
                                 it->second.reaches.size(), it->second.stances, it->second.ms);
                for (const auto& [key, w, gone] : d.walled)
                    LOG_INFO("cells: ({}, {}) walls: {} kept of {} found ({} shut in or over nothing), from {} faces, {} strips ({} with a floor at the foot, {} with a top at the head), in {:.1f} ms",
                             key.x, key.y, w.walls - gone, w.walls, gone, w.faces, w.strips, w.base, w.apex, w.ms);
                if (d.world) {
                    s.now = d.world, Publish(std::move(d.world));
                    const bool all = std::none_of(s.cells.begin(), s.cells.end(), [](const auto& c) { return !c.second.pending.empty(); });
                    /// @note Once for each world she comes to, when all of it is in.
                    if (all && s.toldWorld != s.turn) {
                        s.toldWorld = s.turn;
                        LOG_INFO("nodes: all {} loaded cells are known now, {} blocks: {} nodes, {} ways, {} places along holds, {} links between sections; put together in {:.0f} ms", s.cells.size(),
                                 s.now->field.Blocks().size(), s.now->graph.Nodes().size(), s.now->graph.Links().size(), s.now->graph.Spots().size(), s.now->links.size(), d.stitchMs);
                    }
                }
                if (d.blocks) s.fieldMs = d.fieldMs / static_cast<float>(d.blocks);
                if (d.graphs) s.graphMs = d.graphMs;
                if (d.stitchMs > 0.0f) s.stitchMs = d.stitchMs;
            }
        }

        /// @note The worker behind, reading waits: what is read is memory until it is done with.
        if (g_work.load(std::memory_order_relaxed) && s.reads.size() < 16)
            if (const auto next = Next(s, feet, now)) {
                platform::physics::TriangleReport report;
                Read                              r     = ReadBlock(s, hull, next->key, next->low, next->high, report);
                const std::uint64_t               hash  = HashOf(r.triangles);
                BlockRead&                        known = s.known[r.key];
                if (known.at < -1.0e8 || known.hash != hash) {
                    /// @note A block on a cell's edge is in the seam of the cells beside it too.
                    const lc::BlockKey cell = CellOf(s, r.key);
                    const bool         edge = r.key.x - cell.x * kCell == 0 || r.key.x - cell.x * kCell == kCell - 1 || r.key.y - cell.y * kCell == 0 || r.key.y - cell.y * kCell == kCell - 1;
                    for (int y = edge ? -1 : 0; y <= (edge ? 1 : 0); ++y)
                        for (int x = edge ? -1 : 0; x <= (edge ? 1 : 0); ++x)
                            if (const auto it = s.cells.find({ cell.x + x, cell.y + y }); it != s.cells.end()) it->second.dirty = true;
                    s.reads.push_back(std::move(r));
                }
                known.hash = hash, known.at = now;
            }
        if (!s.job.valid() && g_work.load(std::memory_order_relaxed)) {
            const bool last   = std::none_of(s.cells.begin(), s.cells.end(), [](const auto& c) { return !c.second.pending.empty(); });
            for (auto& [key, c] : s.cells) {
                if (!c.dirty || c.seen.interior || !c.pending.empty()) continue;
                bool ready = true;
                for (int y = -1; y <= 1 && ready; ++y)
                    for (int x = -1; x <= 1 && ready; ++x)
                        if (const auto it = s.cells.find({ key.x + x, key.y + y }); it != s.cells.end()) ready = it->second.pending.empty();
                if (!ready) continue;
                c.dirty = false;
                s.orders.bake.emplace_back(key, RangeOf(c, feet));
            }
            const bool orders = !s.orders.navAdd.empty() || !s.orders.gone.empty() || !s.orders.drop.empty() || !s.orders.bake.empty();
            if (!s.reads.empty() || orders || (last && s.store.fresh)) {
                s.job_ = s.turn;
                s.job  = std::async(std::launch::async, Work, std::move(s.store), std::exchange(s.reads, {}), std::exchange(s.orders, {}), lc::BlockAt(feet.x, feet.y), last);
            }
        }

        Step(s, feet, std::hypot(wish.vx, wish.vy), now);
        if (!On() || !hud::On() || now - s.shownAt < kShow) return;
        s.shownAt = now;
        lc::RouteAsk ask;
        ask.feet = feet, ask.pushing = wish.pushing, ask.heading = wish.pushing ? wish.stick : facing, ask.speed = std::hypot(wish.vx, wish.vy);
        ask.launch = rail::Launch(), ask.places = rail::Rules(), ask.tilt = rail::LookTilt();
        std::vector<ph::Vec3> others;
        travel::Taken(move::kPlayerId, others), ask.taken = &others;
        /// @note What Jump really does is settled at the press (hang::Offer), by the same question.
        static lc::LeapMemory jumpMemory;
        std::optional<lc::RouteLeg> jump;
        const bool hangs = hang::Holding();
        if (hangs) ask.hanging = true, ask.speed = 0.0f;
        ask.flow = rail::Flow();
        const auto asked = std::chrono::steady_clock::now();
        if (hangs || !hang::Busy()) jump = lc::FindLeap(s.now->field, s.now->graph, ask, true, jumpMemory);
        s.jumpMs = Ms(asked);
        Show(s, feet, jump);
    }

}  // namespace CB::feature::controller::nodes
