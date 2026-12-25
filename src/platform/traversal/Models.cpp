#include "PCH.h"

#include "platform/traversal/Traversal.h"

#include "core/debug/Settings.h"
#include "platform/physics/Triangles.h"

#include <hky/locomotion/BakeCache.h>
#include <hky/locomotion/ModelProvider.h>

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace CB::platform::traversal {

    namespace {
        namespace lc = hky::locomotion;
        namespace ph = hky::physics;
        namespace wd = CB::platform::world;
        using Clock  = std::chrono::steady_clock;

        ph::Quat Mul(const ph::Quat& a, const ph::Quat& b)
        {
            return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                     a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
        }
        ph::Quat Conj(const ph::Quat& q) { return { -q.x, -q.y, -q.z, q.w }; }
        ph::Vec3 Turn(const ph::Quat& q, const ph::Vec3& v)
        {
            const ph::Quat p = Mul(Mul(q, ph::Quat{ v.x, v.y, v.z, 0.0f }), Conj(q));
            return { p.x, p.y, p.z };
        }
        /// @brief A world point into `frame`'s own space: what a placement by that frame takes back to the world.
        ph::Vec3 Into(const ph::Transform& frame, const ph::Vec3& p)
        {
            const ph::Vec3 d     = { p.x - frame.position.x, p.y - frame.position.y, p.z - frame.position.z };
            const ph::Vec3 local = Turn(Conj(frame.rotation), d);
            const float    s     = frame.scale != 0.0f ? 1.0f / frame.scale : 1.0f;
            return { local.x * s, local.y * s, local.z * s };
        }
        void Into(const ph::Transform& frame, std::vector<lc::MeshTriangle>& tris)
        {
            for (lc::MeshTriangle& t : tris) t = { Into(frame, t.a), Into(frame, t.b), Into(frame, t.c) };
        }

        /// @brief A reference's fixed bodies' collision gathered in its root frame, until its model is offered.
        struct Gathered {
            std::string                   model;
            RE::FormID                    cell = 0;
            std::vector<lc::MeshTriangle> triangles;
            std::vector<std::uint32_t>    materials;   ///< one per triangle, what it is made of
            bool                          closed = true;
            int                           bodies = 0;
            Clock::time_point             last;
        };

        /// @brief How many workers read and make models: settings.ini [Traversal] iModelWorkers; absent or 0, a quarter of the machine's
        ///        threads, at least one. They run below normal, so the game's own threads come first.
        unsigned Workers()
        {
            const unsigned set = static_cast<unsigned>(std::atoi(CB::core::debug::Value("Traversal", "iModelWorkers").c_str()));
            return set ? set : (std::max)(1u, std::thread::hardware_concurrency() / 4);
        }

        /// @brief The models kept at rest, in bytes: settings.ini [Traversal] iModelCacheMB, 64 when absent. nav-ai's builder holds models
        ///        only while a cell builds; a model let go reads back from the cache in milliseconds.
        std::size_t ModelCacheBytes()
        {
            const int mb = std::atoi(CB::core::debug::Value("Traversal", "iModelCacheMB", "64").c_str());
            return static_cast<std::size_t>((std::max)(mb, 0)) << 20;
        }

        struct State {
            lc::ModelProvider provider{ { std::filesystem::path("Data") / lc::kBakeCacheFolder,
                                          ModelCacheBytes(), false, true } };
            std::mutex                                     mutex;
            std::unordered_map<wd::BodyId, lc::OrientedBox> boxes;
            std::unordered_map<RE::FormID, Gathered>       gathering;   ///< by reference
            std::unordered_map<std::string, std::vector<RE::FormID>> refsOf;   ///< by BakeIndex::ModelKey: the references gathering it
            std::unordered_set<std::string>                offered;     ///< (model key, part) offered once
            std::unordered_set<RE::FormID>                 settled;     ///< cells whose first burst of bodies is in
            std::function<void()>                          changed;
            std::condition_variable                        wake;
            bool                                           work = false, started = false;
        };
        /// @note Leaked on purpose: the hook's thread and the workers can outlive static destruction at exit.
        State& S()
        {
            static auto* s = new State;
            return *s;
        }

        std::string Key(std::string_view model, std::string_view part) { return lc::BakeIndex::ModelKey(model) + '\n' + std::string(part); }

        void Start()
        {
            State& s = S();
            {
                std::scoped_lock lock(s.mutex);
                if (s.started) return;
                s.started = true;
            }
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path("Data") / lc::kBakeCacheFolder, ec);
            std::string why;
            if (!s.provider.Open(&why)) LOG_WARN("traversal: the bake cache's index doesn't read ({}): every model is made from its collision", why);
            else LOG_INFO("traversal: the bake cache holds {} model part(s)", s.provider.Indexed());
            s.provider.OnWork([] {
                State& st = S();
                {
                    std::scoped_lock lock(st.mutex);
                    st.work = true;
                }
                st.wake.notify_all();
            });
            s.provider.OnReady([](const std::string&, const std::string&) {
                std::function<void()> fn;
                {
                    std::scoped_lock lock(S().mutex);
                    fn = S().changed;
                }
                if (fn) fn();
            });
            const unsigned n = Workers();
            for (unsigned i = 0; i < n; ++i)
                std::thread([] {
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                    State& st = S();
                    for (;;) {
                        {
                            std::unique_lock lock(st.mutex);
                            st.wake.wait(lock, [&] { return st.work; });
                            st.work = false;
                        }
                        while (st.provider.RunNext()) {
                            for (const std::string& line : st.provider.TakeLog()) LOG_INFO("traversal: {}", line);
                        }
                        for (const std::string& line : st.provider.TakeLog()) LOG_INFO("traversal: {}", line);
                    }
                }).detach();
            LOG_INFO("traversal: models are read and made on {} worker(s) (settings.ini [Traversal] iModelWorkers)", n);
        }

        /// @brief Copies what the builder will ask of each body as it enters a world: its box, and, with no bake for it, its collision.
        class Listener final : public wd::Listener {
        public:
            void CellSettled(RE::FormID cell) override
            {
                std::scoped_lock lock(S().mutex);
                S().settled.insert(cell);
            }
            void CellDetaching(const wd::CellInfo& cell) override
            {
                std::scoped_lock lock(S().mutex);
                S().settled.erase(cell.cell);
            }
            void BodyAdded(const wd::Body& body) override
            {
                Start();
                State&      s = S();
                ph::Transform frame;
                ph::Vec3      lo, hi;
                if (CB::platform::physics::ReadBodyBox(static_cast<const ::hkpEntity*>(body.entity), static_cast<const ::hkpWorld*>(body.world), frame, lo, hi)) {
                    lc::OrientedBox box;
                    const ph::Vec3  mid = { 0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z) };
                    const ph::Vec3  at  = Turn(frame.rotation, mid);
                    box.place    = { { frame.position.x + at.x, frame.position.y + at.y, frame.position.z + at.z }, frame.rotation, 1.0f };
                    box.half     = { 0.5f * (hi.x - lo.x), 0.5f * (hi.y - lo.y), 0.5f * (hi.z - lo.z) };
                    std::scoped_lock lock(s.mutex);
                    s.boxes[body.id] = box;
                }
                if (body.model.empty()) return;
                const bool        fixed = body.motion == wd::Motion::Fixed;
                const std::string part  = fixed ? std::string() : body.part;
                const std::string key   = Key(body.model, part);
                {
                    std::scoped_lock lock(s.mutex);
                    if (s.offered.contains(key)) return;
                }
                /// @note Only a model with no bake needs its collision: a bake, or nothing to hold, answers without it.
                if (s.provider.Get(body.model, part).state != lc::ModelProvider::State::Missing) return;
                std::vector<lc::MeshTriangle> tris;
                std::vector<std::uint32_t>    materials;
                bool                          closed = false;
                CB::platform::physics::ReadBodyTriangles(static_cast<const ::hkpEntity*>(body.entity), static_cast<const ::hkpWorld*>(body.world), tris, closed,
                                                         &materials);
                if (!fixed) {
                    Into(body.place, tris);
                    {
                        std::scoped_lock lock(s.mutex);
                        if (!s.offered.insert(key).second) return;
                    }
                    s.provider.Offer(body.model, part, std::move(tris), closed, 0.0f, std::move(materials));
                    return;
                }
                Into(body.root, tris);
                std::scoped_lock lock(s.mutex);
                Gathered& g = s.gathering[body.ref];
                if (g.bodies == 0) g.model = body.model, g.cell = body.cell, s.refsOf[lc::BakeIndex::ModelKey(body.model)].push_back(body.ref);
                g.materials.resize(g.triangles.size(), 0u);
                g.triangles.insert(g.triangles.end(), tris.begin(), tris.end());
                g.materials.insert(g.materials.end(), materials.begin(), materials.end());
                g.materials.resize(g.triangles.size(), 0u);
                g.closed = g.closed && closed, ++g.bodies, g.last = Clock::now();
            }
            void BodyRemoved(wd::BodyId id) override
            {
                std::scoped_lock lock(S().mutex);
                S().boxes.erase(id);
            }
        };

        Listener   g_listener;
        [[maybe_unused]] const bool g_subscribed = wd::Subscribe(&g_listener);
    }  // namespace

    void TrimModels() { S().provider.Trim(); }

    std::size_t ModelsKeptBytes() { return S().provider.KeptBytes(); }

    ModelAnswer ModelFor(std::string_view model, std::string_view part, float weight)
    {
        Start();
        State&     s = S();
        const auto a = s.provider.Get(model, part, weight);
        switch (a.state) {
            case lc::ModelProvider::State::Ready: return { a.mesh, false };
            case lc::ModelProvider::State::NotReady: return { nullptr, true };
            case lc::ModelProvider::State::None: return { nullptr, false };
            case lc::ModelProvider::State::Missing: break;
        }
        /// @note A part's collision is offered at its BodyAdded.
        if (!part.empty()) return { nullptr, true };
        /// @note The first reference of the model whose fixed bodies are all in: its cell settled, or a second with no body more of it.
        Gathered g;
        bool     found = false;
        {
            std::scoped_lock lock(s.mutex);
            const std::string key = Key(model, part);
            if (s.offered.contains(key)) return { nullptr, true };
            const auto refs = s.refsOf.find(lc::BakeIndex::ModelKey(model));
            if (refs == s.refsOf.end()) return { nullptr, true };
            for (const RE::FormID ref : refs->second) {
                const auto it = s.gathering.find(ref);
                if (it == s.gathering.end()) continue;
                if (!s.settled.contains(it->second.cell) && Clock::now() - it->second.last < std::chrono::seconds(1)) continue;
                g = std::move(it->second);
                s.gathering.erase(it);
                found = true;
                break;
            }
            if (!found) return { nullptr, true };
            s.offered.insert(key);
            for (const RE::FormID ref : refs->second) s.gathering.erase(ref);
            s.refsOf.erase(refs);
        }
        s.provider.Offer(model, part, std::move(g.triangles), g.closed, weight, std::move(g.materials));
        const auto now = s.provider.Get(model, part, weight);
        if (now.state == lc::ModelProvider::State::Ready) return { now.mesh, false };
        return { nullptr, now.state == lc::ModelProvider::State::NotReady };
    }

    std::optional<lc::OrientedBox> BodyBox(wd::BodyId id)
    {
        std::scoped_lock lock(S().mutex);
        const auto       it = S().boxes.find(id);
        if (it == S().boxes.end()) return std::nullopt;
        return it->second;
    }

    void OnSourcesChanged(std::function<void()> fn)
    {
        std::scoped_lock lock(S().mutex);
        S().changed = std::move(fn);
    }

    void detail::SourcesChangedNow()
    {
        std::function<void()> fn;
        {
            std::scoped_lock lock(S().mutex);
            fn = S().changed;
        }
        if (fn) fn();
    }

}  // namespace CB::platform::traversal
