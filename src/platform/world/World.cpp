#include "PCH.h"

#include "platform/world/World.h"

#include "core/debug/Settings.h"
#include <platform/game/SaveLoad.h>
#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <BSHavok/bhkWorld.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>
#include <Physics/Dynamics/Entity/hkpEntityListener.h>
#include <Physics/Dynamics/Entity/hkpRigidBody.h>
#include <Physics/Dynamics/World/hkpSimulationIsland.h>
#include <Physics/Dynamics/World/hkpWorld.h>

#include <RE/T/TESHavokUtilities.h>
#include <RE/T/TESObjectREFR.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

/// @brief Havok's island activation listener, which the SDK export only forward-declares. Its vtable as the exe has it (AE 1.6.1170, read off
///        hkpSuspendInactiveAgentsUtil's at 0x1419efb78, which the exe adds through hkpWorld::addIslandActivationListener): the destructor, then
///        islandActivatedCallback, then islandDeactivatedCallback.
/// @warning A second definition of this class anywhere in the plugin breaks the one-definition rule; if the export ever ships the header,
///          include it and delete this.
class hkpIslandActivationListener {
public:
    virtual ~hkpIslandActivationListener() {}
    virtual void islandActivatedCallback(hkpSimulationIsland* island)   = 0;
    virtual void islandDeactivatedCallback(hkpSimulationIsland* island) = 0;
};

/// @brief Havok's world deletion listener, which the SDK export only forward-declares. Its vtable as the exe has it (AE 1.6.1170, read off
///        hkpSuspendInactiveAgentsUtil's at 0x1419efb98, which the exe adds through hkpWorld::addWorldDeletionListener): the destructor, then
///        worldDeletedCallback, then worldRemoveAllCallback.
/// @warning As for hkpIslandActivationListener.
class hkpWorldDeletionListener {
public:
    virtual ~hkpWorldDeletionListener() {}
    virtual void worldDeletedCallback(hkpWorld* world) = 0;
    virtual void worldRemoveAllCallback(hkpWorld* world) {}
};

namespace CB::platform::world {

    namespace {

        namespace ph = hky::physics;
        namespace lc = hky::locomotion;
        using LinkId = lc::HandleChain::LinkId;

        constexpr float  kCellSize   = 4096.0f;   ///< an exterior grid square, game units
        constexpr double kHoldFor    = 2.0;       ///< seconds a body waits for its square's cell before it goes out with cell 0
        constexpr double kQuietFor   = 1.0;       ///< seconds with no body added that settle a cell
        constexpr double kSettleBy   = 5.0;       ///< seconds after its CellAttached a cell is settled at the latest

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief A node's world transform, as HKY's placement. NiTransform maps a point p to rotate * (scale * p) + translate.
        ph::Transform Of(const RE::NiTransform& t)
        {
            const auto& m = t.rotate.entry;
            ph::Quat    q;
            const float trace = m[0][0] + m[1][1] + m[2][2];
            if (trace > 0.0f) {
                const float s = std::sqrt(trace + 1.0f) * 2.0f;
                q             = { (m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s, 0.25f * s };
            } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
                const float s = std::sqrt(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
                q             = { 0.25f * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s, (m[2][1] - m[1][2]) / s };
            } else if (m[1][1] > m[2][2]) {
                const float s = std::sqrt(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
                q             = { (m[0][1] + m[1][0]) / s, 0.25f * s, (m[1][2] + m[2][1]) / s, (m[0][2] - m[2][0]) / s };
            } else {
                const float s = std::sqrt(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
                q             = { (m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25f * s, (m[1][0] - m[0][1]) / s };
            }
            const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (n > 0.0f) q = { q.x / n, q.y / n, q.z / n, q.w / n };
            return { { t.translate.x, t.translate.y, t.translate.z }, q, t.scale };
        }

        /// @brief What keeps an added body's entity and world alive until every listener's BodyAdded has returned: a Havok reference on the
        ///        entity and on its hkpWorld, and one on the bhkWorld that owns that world (bhkWorldLock reads it through the hkpWorld).
        /// @note  Raw pointers on purpose, never NiPointer or a destructor: the last release frees through the calling thread's
        ///        hkMemoryRouter (the delivery thread has none: TlsGetValue of its index is null there), so every hold is dropped by Let, on
        ///        the main thread. Taken in Snap, under the world's lock. A hold with no entity holds nothing.
        struct Hold {
            const ::hkpEntity* entity = nullptr;
            const ::hkpWorld*  world  = nullptr;
            RE::NiRefObject*   owner  = nullptr;
        };

        /// @brief Drops a hold on the main thread: the entity first, then its world, then the world's owner, so nothing outlives what it
        ///        points into.
        void Let(Hold& h)
        {
            if (h.entity) h.entity->removeReference();
            if (h.world) h.world->removeReference();
            if (h.owner) h.owner->DecRefCount();
            h = {};
        }

        Motion MotionOf(const ::hkpEntity& e)
        {
            switch (static_cast<const ::hkpRigidBody&>(e).getMotionType()) {
            case ::hkpMotion::MOTION_FIXED:     return Motion::Fixed;
            case ::hkpMotion::MOTION_KEYFRAMED: return Motion::Keyframed;
            default:                            return Motion::Dynamic;
            }
        }

        const char* NameOf(Motion m) { return m == Motion::Fixed ? "fixed" : m == Motion::Keyframed ? "keyframed" : "dynamic"; }

        /// @brief What a Havok callback leaves for the main thread.
        struct Raw {
            enum class Kind : std::uint8_t { Added, Removed, MotionChanged, Awake, WorldGone } kind = Kind::Added;
            BodyId                        id     = 0;
            Motion                        motion = Motion::Fixed;
            bool                          awake  = false;
            std::vector<BodyId>           ids;
            Body                          body;
            RE::NiPointer<RE::NiAVObject> node;
            WorldKey                      world = nullptr;
            Hold                          hold;
        };

        /// @brief What the delivery thread hands the listeners.
        struct Event {
            enum class Kind : std::uint8_t { Added, Removed, MotionChanged, Awake, Settled, Detaching } kind = Kind::Added;
            Body                body;
            BodyId              id     = 0;
            Motion              motion = Motion::Fixed;
            bool                awake  = false;
            std::vector<BodyId> ids;
            CellInfo            cell;
            Hold                hold;   ///< an Added event's, dropped on the main thread once every listener has heard it
        };

        /// @brief The bodies the callbacks have reported, and what they left for the main thread.
        /// @note  Taken inside Havok's callbacks, under the world's lock: never take a world's lock while holding it.
        struct Entities {
            struct Known {
                BodyId   id     = 0;
                WorldKey world  = nullptr;
                Motion   motion = Motion::Fixed;
            };
            std::mutex                                     lock;
            std::unordered_map<const ::hkpEntity*, Known> known;
            std::vector<Raw>                               inbox;
            BodyId                                         serial = 0;
        };

        /// @brief A world's chain, and which body each link is.
        struct Chain {
            lc::HandleChain                    chain;
            std::unordered_map<LinkId, BodyId> bodyOf;
            ph::Vec3                           gravity{ 0.0f, 0.0f, 0.0f };
        };

        /// @brief What the main thread publishes for the readers.
        struct View {
            struct Entry {
                WorldKey      world = nullptr;
                LinkId        link  = lc::HandleChain::kRoot;
                ph::Transform place;   ///< a fixed body's placement when added
            };
            std::mutex                                       lock;
            std::unordered_map<WorldKey, Chain>              chains;
            std::unordered_map<BodyId, Entry>                entries;
            std::map<std::pair<std::int32_t, std::int32_t>, RE::FormID> squares;
            RE::FormID                                       interior = 0;
        };

        /// @brief The delivery thread's queue.
        struct Queue {
            std::mutex              lock;
            std::condition_variable wake;
            std::deque<Event>       events;
            std::vector<Hold>       heard;   ///< the holds of the Added events every listener has heard, for the main thread to drop
        };

        /// @brief The main thread's own state.
        struct Main {
            struct Cell {
                CellInfo info;
                double   attachedAt = 0.0;
                double   lastAddAt  = 0.0;
                bool     settled    = false;
            };
            struct Rec {
                Body                          body;
                RE::NiPointer<RE::NiAVObject> node;
                bool                          awake = false;
                bool                          held  = false;   ///< waiting for its cell's CellAttached
                double                        since = 0.0;
                std::vector<Raw>              later;           ///< its events while held, in order
                Hold                          hold;            ///< until it goes out, when its Added event takes it
            };
            bool                                                         started = false, inert = false;
            std::unordered_map<const ::hkpWorld*, ::bhkWorld*>          worlds;     ///< the worlds our listeners are on
            std::unordered_map<RE::FormID, Cell>                        cells;      ///< the cells announced
            std::map<std::pair<std::int32_t, std::int32_t>, RE::FormID> squares;
            std::unordered_map<WorldKey, RE::FormID>                    interiorOf;
            std::unordered_map<BodyId, Rec>                             recs;
            std::vector<BodyId>                                         held;
            double                                                      loggedAt = 0.0;
        };

        /// @note Leaked on purpose: Havok's callbacks and the delivery thread can outlive static destruction at exit.
        Entities& E() { static auto* e = new Entities; return *e; }
        View&     V() { static auto* v = new View; return *v; }
        Queue&    Q() { static auto* q = new Queue; return *q; }
        Main&     M() { static auto* m = new Main; return *m; }

        std::vector<Listener*>& Listeners() { static auto* l = new std::vector<Listener*>; return *l; }
        std::atomic<bool>&      Closed() { static std::atomic<bool> c{ false }; return c; }

        /// @brief One body copied as it enters a world, under that world's lock (a callback, or our own walk of a world we join).
        /// @note  The land is left out by the exe's own test in FindCollidableObject (the collision filter's high half 0x10000), which would
        ///        otherwise ask TES for the land's cell.
        void Snap(::hkpEntity* e, ::hkpWorld* w, bool awake)
        {
            if (!e || !w) return;
            const ::hkpCollidable* c = e->getCollidable();
            if (!c) return;
            const ::hkUint32 filter = c->getCollisionFilterInfo();
            if ((filter & 0xffff0000u) == 0x10000u) return;
            const auto&          rc  = *reinterpret_cast<const RE::hkpCollidable*>(c);
            RE::TESObjectREFR*   ref = RE::TESHavokUtilities::FindCollidableRef(rc);
            if (!ref || ref->GetFormType() == RE::FormType::ActorCharacter) return;
            RE::NiAVObject* node = RE::TESHavokUtilities::FindCollidableObject(rc);
            if (!node) return;

            Raw r;
            r.kind  = Raw::Kind::Added;
            r.world = w;
            r.awake = awake;
            r.node  = RE::NiPointer<RE::NiAVObject>(node);
            Body& b = r.body;
            b.ref   = ref->GetFormID();
            if (auto* base = ref->GetBaseObject())
                if (auto* model = base->As<RE::TESModel>())
                    if (const char* path = model->GetModel()) b.model = path;
            RE::NiAVObject* const top = ref->Get3D();
            if (node != top)
                if (const char* name = node->name.c_str()) b.part = name;
            b.place  = Of(node->world);
            b.root   = top ? Of(top->world) : b.place;
            b.motion = MotionOf(*e);
            b.layer  = static_cast<std::uint8_t>(filter & 0x7f);
            b.world  = w;
            b.entity = e;

            Entities&        s = E();
            std::scoped_lock lock(s.lock);
            auto [it, fresh] = s.known.try_emplace(e);
            if (!fresh) return;
            it->second = { ++s.serial, w, b.motion };
            b.id = r.id = it->second.id;
            /// @note addReference and removeReference take Havok's own reference lock (a critical section) while its lock mode is 1, which
            ///       hkCpuJobThreadPool's constructor sets (AE 1.6.1170: addReference 0x140a882e0, removeReference 0x140a883a0, the pool
            ///       0x140f1ef10; 1.7.104's addReference 0x140aa26b0 is the same code), so they are safe on any thread. The world's lock keeps
            ///       the entity in the world while the hold is taken.
            ///       An entity or world read in from packfile data (m_memSizeAndFlags 0) is not reference counted (addReference returns at
            ///       once for it): its life is its data's, which the hook cannot hold, so its hold stays empty and the body is never delivered.
            auto* const owner = reinterpret_cast<RE::NiRefObject*>(static_cast<::ahkpWorld*>(w)->m_bhkWorld);
            if (e->m_memSizeAndFlags != 0 && w->m_memSizeAndFlags != 0 && owner) {
                e->addReference();
                w->addReference();
                owner->IncRefCount();
                r.hold = { e, w, owner };
            }
            s.inbox.push_back(std::move(r));
        }

        void Drop(const ::hkpEntity* e)
        {
            Entities&        s = E();
            std::scoped_lock lock(s.lock);
            const auto       it = s.known.find(e);
            if (it == s.known.end()) return;
            Raw r;
            r.kind = Raw::Kind::Removed;
            r.id   = it->second.id;
            s.known.erase(it);
            s.inbox.push_back(std::move(r));
        }

        class EntityListener final : public ::hkpEntityListener {
        public:
            void entityAddedCallback(::hkpEntity* entity) override
            {
                const ::hkpSimulationIsland* island = entity ? entity->getSimulationIsland() : nullptr;
                Snap(entity, entity ? entity->getWorld() : nullptr, !island || (!island->isFixed() && island->wasActiveLastFrame()));
            }
            void entityRemovedCallback(::hkpEntity* entity) override { Drop(entity); }
            /// @note Havok calls this whether or not the type changed (hkpRigidBody::setMotionType calls its listeners regardless), so
            ///       only a real change is passed on.
            void entitySetMotionTypeCallback(::hkpEntity* entity) override
            {
                if (!entity) return;
                const Motion     now = MotionOf(*entity);
                Entities&        s   = E();
                std::scoped_lock lock(s.lock);
                const auto       it = s.known.find(entity);
                if (it == s.known.end() || it->second.motion == now) return;
                it->second.motion = now;
                Raw r;
                r.kind   = Raw::Kind::MotionChanged;
                r.id     = it->second.id;
                r.motion = now;
                s.inbox.push_back(std::move(r));
            }
        };

        class IslandListener final : public ::hkpIslandActivationListener {
        public:
            void islandActivatedCallback(::hkpSimulationIsland* island) override { Island(island, true); }
            void islandDeactivatedCallback(::hkpSimulationIsland* island) override { Island(island, false); }

        private:
            static void Island(const ::hkpSimulationIsland* island, bool awake)
            {
                if (!island) return;
                Raw r;
                r.kind  = Raw::Kind::Awake;
                r.awake = awake;
                Entities&        s = E();
                std::scoped_lock lock(s.lock);
                const auto&      list = island->getEntities();
                for (int i = 0; i < list.getSize(); ++i)
                    if (const auto it = s.known.find(list[i]); it != s.known.end()) r.ids.push_back(it->second.id);
                if (!r.ids.empty()) s.inbox.push_back(std::move(r));
            }
        };

        EntityListener& EntityHook() { static auto* l = new EntityListener; return *l; }
        IslandListener& IslandHook() { static auto* l = new IslandListener; return *l; }

        class DeletionListener final : public ::hkpWorldDeletionListener {
        public:
            /// @note Our three listeners come off the world here, before its arrays go. Only a world we joined has this listener, so we never
            ///       remove a listener that was never added (which writes to slot -1). The bodies we still hold there are removed by us.
            void worldDeletedCallback(::hkpWorld* world) override
            {
                if (!world) return;
                world->removeEntityListener(&EntityHook());
                world->removeIslandActivationListener(&IslandHook());
                world->removeWorldDeletionListener(this);
                Entities&        s = E();
                std::scoped_lock lock(s.lock);
                for (auto it = s.known.begin(); it != s.known.end();) {
                    if (it->second.world != world) {
                        ++it;
                        continue;
                    }
                    Raw r;
                    r.kind = Raw::Kind::Removed;
                    r.id   = it->second.id;
                    s.inbox.push_back(std::move(r));
                    it = s.known.erase(it);
                }
                Raw gone;
                gone.kind  = Raw::Kind::WorldGone;
                gone.world = world;
                s.inbox.push_back(std::move(gone));
            }
        };

        DeletionListener& DeletionHook() { static auto* l = new DeletionListener; return *l; }

        /// @brief An interior's bodies, removed by us when it detaches. Its world can outlive the cell, and whether the game takes the bodies
        ///        out of it at detach is not checked; removing them here keeps every add paired with one removal either way. Our listeners stay on
        ///        the world (it is not touched here: it may be going on another thread). A later real removal of one of these is of a body no
        ///        longer known, and is ignored; the cell's next attach copies its bodies again.
        std::vector<Raw> LetGo(WorldKey world)
        {
            std::vector<Raw> out;
            Entities&        s = E();
            std::scoped_lock lock(s.lock);
            for (auto it = s.known.begin(); it != s.known.end();) {
                if (it->second.world != world) {
                    ++it;
                    continue;
                }
                Raw r;
                r.kind = Raw::Kind::Removed;
                r.id   = it->second.id;
                out.push_back(std::move(r));
                it = s.known.erase(it);
            }
            return out;
        }

        std::vector<Raw> TakeInbox()
        {
            Entities&        s = E();
            std::scoped_lock lock(s.lock);
            return std::exchange(s.inbox, {});
        }

        void Push(Event e)
        {
            Queue&           q = Q();
            std::scoped_lock lock(q.lock);
            q.events.push_back(std::move(e));
        }

        /// @brief Whether a body is still in its world as the hook knows it: not removed, its world not deleted, its interior not let go.
        /// @note  A body still known when BodyAdded starts can be removed during it: its hold keeps the entity and world readable, and its
        ///        BodyRemoved comes next.
        bool Known(const Body& b)
        {
            Entities&        s = E();
            std::scoped_lock lock(s.lock);
            const auto       it = s.known.find(static_cast<const ::hkpEntity*>(b.entity));
            return it != s.known.end() && it->second.id == b.id;
        }

        void Deliver()
        {
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            Queue&                     q = Q();
            std::unordered_set<BodyId> skipped;   ///< bodies whose BodyAdded was skipped: their later events are dropped, their Removed too
            for (;;) {
                std::deque<Event> batch;
                {
                    std::unique_lock lock(q.lock);
                    q.wake.wait(lock, [&] { return !q.events.empty(); });
                    batch.swap(q.events);
                }
                std::vector<Hold> heard;
                for (Event& e : batch) {
                    if (e.kind == Event::Kind::Added && (!e.hold.entity || !Known(e.body))) {
                        if (e.hold.entity) heard.push_back(std::exchange(e.hold, {}));
                        skipped.insert(e.body.id);
                        continue;
                    }
                    if (e.kind == Event::Kind::Removed && skipped.erase(e.id)) continue;
                    if (e.kind == Event::Kind::MotionChanged && skipped.contains(e.id)) continue;
                    if (e.kind == Event::Kind::Awake && !skipped.empty()) {
                        std::erase_if(e.ids, [&](BodyId id) { return skipped.contains(id); });
                        if (e.ids.empty()) continue;
                    }
                    for (Listener* l : Listeners()) {
                        switch (e.kind) {
                        case Event::Kind::Added:         l->BodyAdded(e.body); break;
                        case Event::Kind::Removed:       l->BodyRemoved(e.id); break;
                        case Event::Kind::MotionChanged: l->MotionChanged(e.id, e.motion); break;
                        case Event::Kind::Awake:         l->Awake(e.ids, e.awake); break;
                        case Event::Kind::Settled:       l->CellSettled(e.cell.cell); break;
                        case Event::Kind::Detaching:     l->CellDetaching(e.cell); break;
                        }
                    }
                    if (e.kind == Event::Kind::Added) heard.push_back(std::exchange(e.hold, {}));
                }
                if (heard.empty()) continue;
                std::scoped_lock lock(q.lock);
                q.heard.insert(q.heard.end(), heard.begin(), heard.end());
            }
        }

        /// @brief Drops the holds the listeners are done with, on the main thread.
        void LetHeard()
        {
            std::vector<Hold> heard;
            {
                Queue&           q = Q();
                std::scoped_lock lock(q.lock);
                heard.swap(q.heard);
            }
            for (Hold& h : heard) Let(h);
        }

        /// @brief Joins `bw`'s world: our listeners on, under its write lock (Bethesda's own pattern for its listeners), and every body already
        ///        in it copied under the same lock, so none slips between.
        /// @param rescan copy the bodies of a world already joined again (an interior attached anew: its bodies were let go at its detach;
        ///        the ones still known are skipped)
        /// @return the world, or null when the cell has none yet
        ::hkpWorld* Join(Main& m, RE::bhkWorld* reWorld, bool rescan)
        {
            auto*             bw = reinterpret_cast<::bhkWorld*>(reWorld);
            ::hkpWorld* const w  = bw ? static_cast<::hkpWorld*>(bw->GetWorld2()) : nullptr;
            if (!w) return nullptr;
            const bool joined = m.worlds.contains(w);
            if (joined && !rescan) return w;
            {
                const ::bhkWorldLock lock(bw, 1);
                if (!joined) {
                    w->addEntityListener(&EntityHook());
                    w->addIslandActivationListener(&IslandHook());
                    w->addWorldDeletionListener(&DeletionHook());
                }
                const auto take = [&](const ::hkpSimulationIsland* island, bool awake) {
                    if (!island) return;
                    const auto& list = island->getEntities();
                    for (int i = 0; i < list.getSize(); ++i) Snap(list[i], w, awake);
                };
                take(w->getFixedIsland(), false);
                const auto& active = w->getActiveSimulationIslands();
                for (int i = 0; i < active.getSize(); ++i) take(active[i], true);
                const auto& inactive = w->getInactiveSimulationIslands();
                for (int i = 0; i < inactive.getSize(); ++i) take(inactive[i], false);
            }
            m.worlds[w] = bw;
            return w;
        }

        RE::FormID CellFor(const Main& m, const Body& b)
        {
            if (const auto it = m.interiorOf.find(b.world); it != m.interiorOf.end()) return it->second;
            const std::pair<std::int32_t, std::int32_t> square{ static_cast<std::int32_t>(std::floor(b.place.position.x / kCellSize)),
                                                                static_cast<std::int32_t>(std::floor(b.place.position.y / kCellSize)) };
            const auto it = m.squares.find(square);
            return it != m.squares.end() ? it->second : 0;
        }

        /// @brief The cells attached now against the ones announced: new ones announced (their world joined first), gone ones returned.
        std::vector<CellInfo> LookAtCells(Main& m, double now)
        {
            auto* const                                        tes    = RE::TES::GetSingleton();
            auto* const                                        player = RE::PlayerCharacter::GetSingleton();
            std::unordered_map<RE::FormID, RE::TESObjectCELL*> seen;
            if (tes && player) {
                if (RE::TESObjectCELL* cell = tes->interiorCell) {
                    if (cell->IsAttached()) seen[cell->GetFormID()] = cell;
                } else if (tes->gridCells) {
                    const std::uint32_t n = tes->gridCells->length;
                    for (std::uint32_t x = 0; x < n; ++x)
                        for (std::uint32_t y = 0; y < n; ++y)
                            if (RE::TESObjectCELL* cell = tes->gridCells->GetCell(x, y); cell && cell->IsAttached() && !cell->IsInteriorCell())
                                seen[cell->GetFormID()] = cell;
                }
            }
            std::vector<CellInfo> gone;
            for (auto it = m.cells.begin(); it != m.cells.end();) {
                if (seen.contains(it->first)) {
                    ++it;
                    continue;
                }
                const CellInfo& info = it->second.info;
                if (info.interior) m.interiorOf.erase(info.world);
                else m.squares.erase({ info.x, info.y });
                gone.push_back(info);
                it = m.cells.erase(it);
            }
            for (const auto& [id, cell] : seen) {
                if (m.cells.contains(id)) continue;
                ::hkpWorld* const w = Join(m, cell->GetbhkWorld(), cell->IsInteriorCell());
                if (!w) continue;
                CellInfo info;
                info.cell     = id;
                info.interior = cell->IsInteriorCell();
                info.world    = w;
                constexpr float kAll = 1.0e9f;
                if (info.interior) {
                    info.bounds = { { -kAll, -kAll, -kAll }, { kAll, kAll, kAll } };
                    m.interiorOf[w] = id;
                } else {
                    if (const auto* c = cell->GetCoordinates()) info.x = c->cellX, info.y = c->cellY;
                    if (const auto* space = player->GetWorldspace()) info.space = space->GetFormID();
                    info.bounds = { { info.x * kCellSize, info.y * kCellSize, -kAll }, { (info.x + 1) * kCellSize, (info.y + 1) * kCellSize, kAll } };
                    m.squares[{ info.x, info.y }] = id;
                }
                m.cells[id] = { info, now, now, false };
                for (Listener* l : Listeners()) l->CellAttached(info);
            }
            View&            v = V();
            std::scoped_lock lock(v.lock);
            v.squares  = m.squares;
            v.interior = m.interiorOf.empty() ? 0 : m.interiorOf.begin()->second;
            return gone;
        }

        void Handle(Main& m, Raw&& r, double now);

        /// @brief A body goes out: its chain entry made (a link of its own if it moves), then its BodyAdded, then what it heard while held.
        void Release(Main& m, BodyId id, Main::Rec& rec, double now)
        {
            rec.held = false;
            {
                View&            v = V();
                std::scoped_lock lock(v.lock);
                const auto cit = v.chains.try_emplace(rec.body.world).first;
                View::Entry entry{ rec.body.world, lc::HandleChain::kRoot, rec.body.place };
                if (rec.body.motion != Motion::Fixed) {
                    entry.link = cit->second.chain.Add(lc::HandleChain::kRoot, rec.body.place);
                    cit->second.chain.SetAwake(entry.link, rec.awake);
                    cit->second.bodyOf[entry.link] = id;
                }
                v.entries[id] = entry;
            }
            if (const auto it = m.cells.find(rec.body.cell); it != m.cells.end()) it->second.lastAddAt = now;
            Event e;
            e.kind = Event::Kind::Added;
            e.body = rec.body;
            e.hold = std::exchange(rec.hold, {});
            Push(std::move(e));
            std::vector<Raw> later = std::exchange(rec.later, {});
            for (Raw& raw : later) Handle(m, std::move(raw), now);
        }

        /// @brief A body's link follows its motion: a body that starts moving gets one, a body that stops goes back to the root.
        void Restate(BodyId id, Main::Rec& rec, Motion motion)
        {
            rec.body.motion = motion;
            View&            v  = V();
            std::scoped_lock lock(v.lock);
            const auto       it = v.entries.find(id);
            if (it == v.entries.end()) return;
            View::Entry& entry = it->second;
            Chain&       ch    = v.chains[entry.world];
            const auto   place = rec.node ? Of(rec.node->world) : entry.place;
            if (motion != Motion::Fixed && entry.link == lc::HandleChain::kRoot) {
                entry.link = ch.chain.Add(lc::HandleChain::kRoot, place);
                ch.chain.SetAwake(entry.link, true);
                ch.bodyOf[entry.link] = id;
            } else if (motion == Motion::Fixed && entry.link != lc::HandleChain::kRoot) {
                ch.chain.Remove(entry.link);
                ch.bodyOf.erase(entry.link);
                entry.link  = lc::HandleChain::kRoot;
                entry.place = place;
            }
        }

        void Unchain(BodyId id)
        {
            View&            v  = V();
            std::scoped_lock lock(v.lock);
            const auto       it = v.entries.find(id);
            if (it == v.entries.end()) return;
            if (it->second.link != lc::HandleChain::kRoot)
                if (const auto c = v.chains.find(it->second.world); c != v.chains.end()) {
                    c->second.chain.Remove(it->second.link);
                    c->second.bodyOf.erase(it->second.link);
                }
            v.entries.erase(it);
        }

        void Handle(Main& m, Raw&& r, double now)
        {
            switch (r.kind) {
            case Raw::Kind::Added: {
                Main::Rec rec;
                rec.body      = std::move(r.body);
                rec.node      = std::move(r.node);
                rec.awake     = r.awake;
                rec.hold      = r.hold;
                rec.since     = now;
                rec.body.cell = CellFor(m, rec.body);
                Main::Rec& slot = m.recs[r.id] = std::move(rec);
                if (slot.body.cell != 0) Release(m, r.id, slot, now);
                else slot.held = true, m.held.push_back(r.id);
                break;
            }
            case Raw::Kind::Removed: {
                const auto it = m.recs.find(r.id);
                if (it == m.recs.end()) break;
                if (!it->second.held) {
                    Unchain(r.id);
                    Event e;
                    e.kind = Event::Kind::Removed;
                    e.id   = r.id;
                    Push(std::move(e));
                }
                Let(it->second.hold);
                m.recs.erase(it);
                break;
            }
            case Raw::Kind::MotionChanged: {
                const auto it = m.recs.find(r.id);
                if (it == m.recs.end()) break;
                if (it->second.held) {
                    it->second.later.push_back(std::move(r));
                    break;
                }
                Restate(r.id, it->second, r.motion);
                Event e;
                e.kind   = Event::Kind::MotionChanged;
                e.id     = r.id;
                e.motion = r.motion;
                Push(std::move(e));
                break;
            }
            case Raw::Kind::Awake: {
                std::vector<BodyId> out;
                View&               v = V();
                for (const BodyId id : r.ids) {
                    const auto it = m.recs.find(id);
                    if (it == m.recs.end()) continue;
                    it->second.awake = r.awake;
                    if (it->second.held) {
                        Raw one;
                        one.kind  = Raw::Kind::Awake;
                        one.awake = r.awake;
                        one.ids   = { id };
                        it->second.later.push_back(std::move(one));
                        continue;
                    }
                    out.push_back(id);
                    std::scoped_lock lock(v.lock);
                    if (const auto e = v.entries.find(id); e != v.entries.end() && e->second.link != lc::HandleChain::kRoot)
                        if (const auto c = v.chains.find(e->second.world); c != v.chains.end()) c->second.chain.SetAwake(e->second.link, r.awake);
                }
                if (out.empty()) break;
                Event e;
                e.kind  = Event::Kind::Awake;
                e.awake = r.awake;
                e.ids   = std::move(out);
                Push(std::move(e));
                break;
            }
            case Raw::Kind::WorldGone: {
                View&            v = V();
                std::scoped_lock lock(v.lock);
                v.chains.erase(r.world);
                break;
            }
            }
        }

        /// @brief Every moving body that is awake or pinned read from its node, and each world's gravity, in game units.
        void ReadChains(Main& m)
        {
            const float                                  toGame = RE::bhkWorld::GetWorldScaleInverse();
            std::vector<std::pair<WorldKey, ph::Vec3>> gravity;
            gravity.reserve(m.worlds.size());
            for (const auto& [w, bw] : m.worlds) {
                const ::bhkWorldLock lock(bw, 0);
                const ::hkVector4&   g = w->getGravity();
                gravity.push_back({ w, { g(0) * toGame, g(1) * toGame, g(2) * toGame } });
            }
            View&            v = V();
            std::scoped_lock lock(v.lock);
            for (const auto& [w, g] : gravity)
                if (const auto c = v.chains.find(w); c != v.chains.end() && !(c->second.gravity == g)) {
                    c->second.gravity = g;
                    c->second.chain.SetWorldGravity(g);
                }
            for (auto& [w, ch] : v.chains) {
                for (const LinkId link : ch.chain.ToRead()) {
                    const auto b = ch.bodyOf.find(link);
                    if (b == ch.bodyOf.end()) continue;
                    const auto r = m.recs.find(b->second);
                    if (r == m.recs.end() || !r->second.node) continue;
                    ch.chain.SetLocal(link, Of(r->second.node->world));
                }
                ch.chain.Update();
            }
        }

        /// @brief The debug list's tests.world: what the hook hears, logged.
        class TestLog final : public Listener {
        public:
            void CellAttached(const CellInfo& cell) override
            {
                LOG_INFO("world: cell {:08X} attached ({}{}, {})", cell.cell, cell.interior ? "interior, " : "", cell.x, cell.y);
            }
            void CellSettled(RE::FormID cell) override
            {
                const Count& c = m_cells[cell];
                LOG_INFO("world: cell {:08X} settled with {} bodies, {} of them moving", cell, c.bodies, c.moving);
            }
            void CellDetaching(const CellInfo& cell) override
            {
                LOG_INFO("world: cell {:08X} detached; {} bodies held in all", cell.cell, m_live.load());
                m_cells.erase(cell.cell);
            }
            void BodyAdded(const Body& b) override
            {
                ++m_live, ++m_added;
                Count& c = m_cells[b.cell];
                ++c.bodies;
                if (b.motion == Motion::Fixed) return;
                ++c.moving;
                LOG_INFO("world: moving body #{} ref {:08X} '{}' part '{}' {} layer {} in cell {:08X}", b.id, b.ref, b.model, b.part, NameOf(b.motion), b.layer, b.cell);
            }
            void BodyRemoved(BodyId) override { --m_live, ++m_removed; }
            void MotionChanged(BodyId id, Motion motion) override { LOG_INFO("world: body #{} is {} now", id, NameOf(motion)); }
            void Awake(std::span<const BodyId> ids, bool awake) override { (awake ? m_woke : m_slept) += static_cast<long long>(ids.size()); }

            void Summary()
            {
                LOG_INFO("world: {} bodies held; {} added, {} removed, {} woke, {} slept since the last line", m_live.load(), m_added.exchange(0),
                         m_removed.exchange(0), m_woke.exchange(0), m_slept.exchange(0));
            }

        private:
            struct Count {
                int bodies = 0, moving = 0;
            };
            std::unordered_map<RE::FormID, Count> m_cells;   ///< the delivery thread's
            std::atomic<long long>                m_live{ 0 }, m_added{ 0 }, m_removed{ 0 }, m_woke{ 0 }, m_slept{ 0 };
        };

        TestLog*& Test() { static TestLog* t = nullptr; return t; }

        /// @brief Every 5 s under tests.world: the summary, and up to three awake moving bodies with where they are and the gravity they feel.
        void LogChains(Main& m, double now)
        {
            if (!Test() || now - m.loggedAt < 5.0) return;
            m.loggedAt = now;
            Test()->Summary();
            int        shown = 0, links = 0;
            View&      v     = V();
            std::scoped_lock lock(v.lock);
            for (auto& [w, ch] : v.chains) {
                links += static_cast<int>(ch.bodyOf.size());
                for (const LinkId link : ch.chain.ToRead()) {
                    if (shown == 3) break;
                    const auto b = ch.bodyOf.find(link);
                    if (b == ch.bodyOf.end()) continue;
                    const ph::Transform at = ch.chain.World(link);
                    const ph::Vec3      g  = ch.chain.Gravity(link);
                    LOG_INFO("world: body #{} at ({:.0f} {:.0f} {:.0f}), gravity in its frame ({:.0f} {:.0f} {:.0f})", b->second, at.position.x,
                             at.position.y, at.position.z, g.x, g.y, g.z);
                    ++shown;
                }
            }
            LOG_INFO("world: {} moving links in {} worlds", links, v.chains.size());
        }

        /// @brief Once a frame, on the main thread, after the save/load manager's own work.
        /// @note  tests.world is read at the first frame, not while the DLL loads: reading a setting then would load every setting before the
        ///        log is open and before the compatibility check.
        void Tick()
        {
            Main& m = M();
            if (m.inert) return;
            if (!m.started) {
                Closed().store(true);
                if (core::debug::On("tests.world")) {
                    Test() = new TestLog;
                    Listeners().push_back(Test());
                }
                if (Listeners().empty()) {
                    m.inert = true;
                    return;
                }
                m.started = true;
                std::thread(Deliver).detach();
                LOG_INFO("world: the hook is on for {} listener(s)", Listeners().size());
            }
            const double now = Now();

            std::vector<Raw> raws = TakeInbox();
            for (const Raw& r : raws)
                if (r.kind == Raw::Kind::WorldGone) m.worlds.erase(static_cast<const ::hkpWorld*>(r.world));
            const std::vector<CellInfo> gone = LookAtCells(m, now);
            for (Raw& r : TakeInbox()) raws.push_back(std::move(r));

            for (Raw& r : raws) Handle(m, std::move(r), now);

            for (auto it = m.held.begin(); it != m.held.end();) {
                const auto rec = m.recs.find(*it);
                if (rec == m.recs.end() || !rec->second.held) {
                    it = m.held.erase(it);
                    continue;
                }
                rec->second.body.cell = CellFor(m, rec->second.body);
                if (rec->second.body.cell == 0 && now - rec->second.since < kHoldFor) {
                    ++it;
                    continue;
                }
                const BodyId id = *it;
                it              = m.held.erase(it);
                Release(m, id, rec->second, now);
            }

            for (const CellInfo& info : gone) {
                if (info.interior)
                    for (Raw& r : LetGo(info.world)) Handle(m, std::move(r), now);
                Event e;
                e.kind = Event::Kind::Detaching;
                e.cell = info;
                Push(std::move(e));
            }
            for (auto& [id, cell] : m.cells) {
                if (cell.settled) continue;
                const bool quiet = now - cell.lastAddAt >= kQuietFor && now - cell.attachedAt >= kQuietFor;
                if (!quiet && now - cell.attachedAt < kSettleBy) continue;
                cell.settled = true;
                Event e;
                e.kind = Event::Kind::Settled;
                e.cell = cell.info;
                Push(std::move(e));
            }

            ReadChains(m);
            LogChains(m, now);
            LetHeard();
            Q().wake.notify_one();
        }

        using ProcessNext = hooks::Override<&game::BGSSaveLoadManager_ProcessEvents>::Next;

        void OnProcessEvents(ProcessNext next, RE::BGSSaveLoadManager* manager)
        {
            next(manager);
            Tick();
        }

        [[maybe_unused]] const bool s_subscribed =
            (hooks::Override<&game::BGSSaveLoadManager_ProcessEvents>::Subscribe(&OnProcessEvents, hooks::Priority::Late, "World"), true);

    }  // namespace

    bool Subscribe(Listener* listener)
    {
        if (!listener) return false;
        if (Closed().load()) {
            LOG_ERROR("world: a listener subscribed after the hook started; it will hear nothing");
            return false;
        }
        Listeners().push_back(listener);
        return true;
    }

    RE::FormID CellAt(const hky::physics::Vec3& point)
    {
        View&            v = V();
        std::scoped_lock lock(v.lock);
        if (v.interior) return v.interior;
        const auto it = v.squares.find({ static_cast<std::int32_t>(std::floor(point.x / kCellSize)), static_cast<std::int32_t>(std::floor(point.y / kCellSize)) });
        return it != v.squares.end() ? it->second : 0;
    }

    lc::HandleChain::LinkId LinkOf(BodyId id)
    {
        View&            v = V();
        std::scoped_lock lock(v.lock);
        const auto       it = v.entries.find(id);
        return it != v.entries.end() ? it->second.link : lc::HandleChain::kRoot;
    }

    std::optional<hky::physics::Transform> World(BodyId id)
    {
        View&            v = V();
        std::scoped_lock lock(v.lock);
        const auto       it = v.entries.find(id);
        if (it == v.entries.end()) return std::nullopt;
        if (it->second.link == lc::HandleChain::kRoot) return it->second.place;
        const auto c = v.chains.find(it->second.world);
        if (c == v.chains.end()) return std::nullopt;
        return c->second.chain.World(it->second.link);
    }

    std::optional<hky::physics::Vec3> Gravity(BodyId id)
    {
        View&            v = V();
        std::scoped_lock lock(v.lock);
        const auto       it = v.entries.find(id);
        if (it == v.entries.end()) return std::nullopt;
        const auto c = v.chains.find(it->second.world);
        if (c == v.chains.end()) return std::nullopt;
        if (it->second.link != lc::HandleChain::kRoot) return c->second.chain.Gravity(it->second.link);
        /// @note A fixed body is the root's: the world's gravity turned into the body's own frame.
        const ph::Quat q = it->second.place.rotation;
        const ph::Vec3 g = c->second.gravity;
        const ph::Vec3 u{ -q.x, -q.y, -q.z };
        const ph::Vec3 t{ 2.0f * (u.y * g.z - u.z * g.y), 2.0f * (u.z * g.x - u.x * g.z), 2.0f * (u.x * g.y - u.y * g.x) };
        return ph::Vec3{ g.x + q.w * t.x + (u.y * t.z - u.z * t.y), g.y + q.w * t.y + (u.z * t.x - u.x * t.z), g.z + q.w * t.z + (u.x * t.y - u.y * t.x) };
    }

    void Pin(BodyId id)
    {
        View&            v = V();
        std::scoped_lock lock(v.lock);
        if (const auto it = v.entries.find(id); it != v.entries.end() && it->second.link != lc::HandleChain::kRoot)
            if (const auto c = v.chains.find(it->second.world); c != v.chains.end()) c->second.chain.Pin(it->second.link);
    }

    void Unpin(BodyId id)
    {
        View&            v = V();
        std::scoped_lock lock(v.lock);
        if (const auto it = v.entries.find(id); it != v.entries.end() && it->second.link != lc::HandleChain::kRoot)
            if (const auto c = v.chains.find(it->second.world); c != v.chains.end()) c->second.chain.Unpin(it->second.link);
    }

}  // namespace CB::platform::world
