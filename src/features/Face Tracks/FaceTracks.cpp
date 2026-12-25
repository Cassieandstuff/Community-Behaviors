#include "PCH.h"

#include "FaceFiles.h"
#include "FaceShapes.h"
#include "FaceValues.h"

#include <core/debug/Settings.h>
#include <platform/anim/FloatSlots.h>
#include <platform/game/Face.h>
#include <platform/hooks/hookslib.h>
#include <platform/startup/Startup.h>
#include <platform/thread/Thread.h>

#include <PluginLogger.h>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

/// @file
/// @brief Face tracks: a clip's float tracks `Face:<shape>` (0 to 1) shape the actor's head, with shapes of our own beside
///        the game's phonemes, modifiers and expressions.
/// @note  The category (the shapes' names) and the tris that hold them are data (FaceFiles.h). A tri is read once, on a thread
///        of its own when the first head needs it, and shared by every head; until it is there, nothing is added.
/// @note  Nothing can stay on a face. The engine shapes a head anew from its unshaped points in every pass, a pass happens
///        when the head asks for one, and as long as our shapes are on it, it asks for the next. That pass adds what the
///        tracks write then, which is nothing once they have stopped.
/// @note  Several clips at once are one value here: the graph has blended their slots by weight before this reads them.
/// @note  `Face:Game` is not a shape: it is the share of the game's own face (blink, lip sync, mood) left while it is
///        written, 1 = all of it. Unwritten is 1, so the two add up unless the clip says otherwise.

namespace CB::feature::face {

    namespace {

        namespace pa     = platform::anim;
        namespace hooks  = platform::hooks;
        namespace engine = platform::hooks::engine;
        using Clock      = std::chrono::steady_clock;

        constexpr std::string_view kScope     = "Face";
        constexpr std::string_view kGameShare = "Game";

        /// @brief BSFaceGenNiNode's flag that asks for a pass from the unshaped points: the update queues a pass for a head
        ///        that has it, and only a finished pass clears it.
        constexpr std::uint16_t kShapeNow = 0x100;

        using ApplyMorphs = hooks::Override<&platform::game::BSFaceGenNiNode_ApplyMorphs>;

        /// @brief A track's last value and how long ago it was written, in seconds the game ran.
        struct Value {
            float value = 0.0f;
            float age   = kHoldSeconds + kEaseSeconds;
        };

        struct Face {
            RE::ActorHandle    actor;
            std::vector<Value> shapes;            ///< one per name of the category
            Value              game;              ///< Face:Game
            Clock::time_point  written{};         ///< the last frame a clip wrote any of it
            Clock::time_point  shaped{};          ///< the head's last pass
            Clock::time_point  asked{};           ///< the last request for one from outside a pass
            bool               missing = false;   ///< a part of the head has not been looked up yet
            bool               told    = false;
            int                passes  = 0;       ///< the first passes, measured for the log
            Clock::duration    cost{};
            Clock::duration    longest{};
        };

        struct FoldedHash {
            using is_transparent = void;
            std::size_t operator()(std::string_view text) const
            {
                std::uint64_t hash = 14695981039346656037ull;
                for (const char c : text) hash = (hash ^ static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)))) * 1099511628211ull;
                return static_cast<std::size_t>(hash);
            }
        };
        struct FoldedEqual {
            using is_transparent = void;
            bool operator()(std::string_view a, std::string_view b) const
            {
                return a.size() == b.size() && ::_strnicmp(a.data(), b.data(), a.size()) == 0;
            }
        };

        /// @brief A tri file. `tri` is set before `done`, once: null then means that there is none or that it is broken.
        struct File {
            std::string                path;  ///< TriKey
            std::unique_ptr<const Tri> tri;
            std::atomic<bool>          done{ false };

            [[nodiscard]] const Tri* Loaded() const { return done.load(std::memory_order_acquire) ? tri.get() : nullptr; }
        };
        using Files = std::vector<const File*>;

        /// @note `category`, `index`, `extensions` and `partTris` are filled at kDataLoaded and constant afterwards. `files` and
        ///       `parts` only grow, on the game thread, so what they point to may be used without the lock.
        struct State {
            std::vector<std::string>                                        category;
            std::unordered_map<std::string, int, FoldedHash, FoldedEqual>   index;
            Extensions                                                      extensions;
            std::unordered_map<const char*, std::string>                    partTris;  ///< a head part's (interned) name to its tri

            std::mutex                                                      lock;
            std::unordered_map<std::string, std::unique_ptr<File>>          files;     ///< by path
            std::vector<File*>                                              toRead;    ///< for the reading thread
            bool                                                            reading = false;
            std::unordered_map<const char*, Files>                          parts;     ///< by geometry name; empty = nothing to add
            std::vector<RE::BSFixedString>                                  names;     ///< holds the names `parts` is keyed by
            std::unordered_map<RE::FormID, Face>                            faces;
            std::unordered_map<std::string, bool, FoldedHash, FoldedEqual>  unknown;   ///< track names the log has complained about
            bool                                                            queued = false;
        };
        /// @note Never destroyed: a graph may still run during static destruction at exit.
        State& S()
        {
            static State* s = new State;
            return *s;
        }

        /// @brief Whether OnData found shapes: what it fills is complete once this is set.
        std::atomic<bool> g_on{ false };

        /// @brief How many faces are driven: 0 for nearly every frame, read before any lock.
        std::atomic<int> g_faces{ 0 };

        /// @brief Asks for a pass over `head`.
        void AskForPass(RE::BSFaceGenNiNode& head)
        {
            std::atomic_ref(head.GetRuntimeData().flags).fetch_or(kShapeNow, std::memory_order_acq_rel);
        }

        /// @return whether the engine shapes `part`, so whether a pass starts it over: the same two conditions as its own.
        bool EngineShapes(RE::BSGeometry& part)
        {
            using Fn             = void* (*)(RE::BSGeometry*);
            static const auto fn = reinterpret_cast<Fn>(engine::Resolve(engine::BSFaceGen_HeadMorphsOf));
            static const RE::BSFixedString base("FOD");
            return fn(&part) && part.GetExtraData(base);
        }

        /// @brief Calls `fn(part)` for every geometry right below the head.
        template <class Fn>
        void EachPart(RE::BSFaceGenNiNode& head, Fn&& fn)
        {
            for (const auto& child : head.GetChildren())
                if (auto* part = child ? child->AsGeometry() : nullptr) fn(*part);
        }

        /// @brief How much of a face the game shows at this distance, by the settings its own pass goes by.
        struct Reach {
            bool talking = true;  ///< within fTalkingDistance:LOD: phonemes, and our shapes
            bool close   = true;  ///< within fLodDistance:LOD: modifiers and expressions
        };
        /// @note The same test as the game's: from the face manager's camera, 10 units of slack, and everything counts as near
        ///       in a menu that pauses the game or for a head with flag 0x40. A head with flag 0x80 gets no shapes. Ours, because the request flag lifts all of these.
        Reach ReachOf(RE::BSFaceGenNiNode& head)
        {
            constexpr std::uint16_t kAlwaysNear = 0x40, kNoShapes = 0x80;
            static const auto       setting     = [](const char* name, float otherwise) {
                auto* const ini   = RE::INISettingCollection::GetSingleton();
                auto* const value = ini ? ini->GetSetting(name) : nullptr;
                return value ? value->GetFloat() : otherwise;
            };
            static const float talking = setting("fTalkingDistance:LOD", 2000.0f), close = setting("fLodDistance:LOD", 500.0f);

            if (head.GetRuntimeData().flags & kNoShapes) return { false, false };
            const auto* const ui      = RE::UI::GetSingleton();
            const auto* const manager = RE::BSFaceGenManager::GetSingleton();
            const auto* const camera  = manager ? reinterpret_cast<const RE::NiAVObject*>(manager->unk10) : nullptr;
            if (!camera || (ui && ui->numPausesGame != 0) || (head.GetRuntimeData().flags & kAlwaysNear)) return {};
            const float distance = camera->world.translate.GetDistance(head.world.translate);
            return { distance <= talking + 10.0f, distance <= close + 10.0f };
        }

        /// @brief The bytes of `path` below Data/meshes, from a loose file or an archive; empty when there is none.
        std::vector<std::uint8_t> ReadMesh(const std::string& path)
        {
            if (std::ifstream loose(std::filesystem::path("Data/meshes") / path, std::ios::binary | std::ios::ate); loose) {
                std::vector<std::uint8_t> bytes(static_cast<std::size_t>(loose.tellg()));
                loose.seekg(0);
                if (loose.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return bytes;
                return {};
            }
            RE::BSResourceNiBinaryStream stream("meshes\\" + path);
            if (!stream.good() || !stream.stream) return {};
            std::vector<std::uint8_t> bytes(stream.stream->totalSize);
            if (bytes.empty() || !stream.read(bytes.data(), static_cast<std::uint32_t>(bytes.size()))) return {};
            return bytes;
        }

        /// @brief Reads the files asked for, one after the other, on a thread of its own that ends when there are no more.
        void ReadFiles()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            State& s = S();
            for (;;) {
                File* file = nullptr;
                {
                    std::scoped_lock lock(s.lock);
                    if (s.toRead.empty()) {
                        s.reading = false;
                        return;
                    }
                    file = s.toRead.back();
                    s.toRead.pop_back();
                }
                try {
                    const auto from  = Clock::now();
                    const auto bytes = ReadMesh(file->path);
                    auto       tri   = std::make_unique<Tri>();
                    std::string why;
                    if (bytes.empty()) {
                        /// @note Counted at the start (CountFiles), not told again.
                    } else if (!ReadTri(bytes, s.category, *tri, why)) {
                        LOG_WARN("face tracks: '{}' is left out: {}", file->path, why);
                    } else {
                        std::size_t kept = 0;
                        for (const Shape& shape : tri->shapes) kept += shape.offsets.size() * sizeof(Offset);
                        LOG_INFO("face tracks: read '{}': {} points, {:.1f} MB, {:.1f} MB of it kept, {:.0f} ms", file->path, tri->points,
                                 static_cast<double>(bytes.size()) / 1e6, static_cast<double>(kept) / 1e6,
                                 std::chrono::duration<double, std::milli>(Clock::now() - from).count());
                        file->tri = std::move(tri);
                    }
                } catch (const std::exception& e) {
                    LOG_WARN("face tracks: '{}' is left out: {}", file->path, e.what());
                }
                file->done.store(true, std::memory_order_release);
            }
        }

        /// @brief The file at `path`, asked for on first use.
        /// @pre   On the game thread.
        const File* FileAt(State& s, const std::string& path)
        {
            if (const auto it = s.files.find(path); it != s.files.end()) return it->second.get();
            auto file  = std::make_unique<File>();
            file->path = path;
            std::scoped_lock lock(s.lock);
            File* const      asked = s.files.emplace(path, std::move(file)).first->second.get();
            s.toRead.push_back(asked);
            if (!std::exchange(s.reading, true)) std::thread(&ReadFiles).detach();
            return asked;
        }

        /// @brief The tris made for a part of exactly `points` points: on any other the offsets would move the wrong ones.
        template <class Fn>
        void EachFitting(const Files& files, std::uint32_t points, Fn&& fn)
        {
            for (const File* file : files)
                if (const Tri* tri = file->Loaded(); tri && tri->points == points) fn(*tri);
        }

        /// @brief Says once per actor what was found for its head.
        /// @return false while a file of it is still being read
        bool Tell(RE::Actor& actor, RE::BSFaceGenNiNode& head, const State& s)
        {
            std::vector<char> found(s.category.size(), 0);
            std::string       with, without, unfit;
            bool              complete = true;
            const auto        add      = [](std::string& list, const std::string& each) { list += (list.empty() ? "" : ", ") + each; };
            EachPart(head, [&](RE::BSGeometry& part) {
                auto* const   tri    = part.AsTriShape();
                std::uint32_t points = tri ? tri->GetTrishapeRuntimeData().vertexCount : 0u;
                int           count  = 0;
                std::string   others;
                if (const auto it = s.parts.find(part.name.data()); it != s.parts.end()) {
                    EachFitting(it->second, points, [&](const Tri& fit) {
                        for (std::size_t i = 0; i < fit.shapes.size(); ++i)
                            if (!fit.shapes[i].offsets.empty()) found[i] = 1, ++count;
                    });
                    for (const File* file : it->second) {
                        complete &= file->done.load(std::memory_order_acquire);
                        if (const Tri* other = file->Loaded(); other && other->points != points) add(others, std::to_string(other->points));
                    }
                }
                if (count) add(with, std::format("{} ({} points, {} shapes)", part.name.c_str(), points, count));
                else if (!others.empty()) add(unfit, std::format("{} ({} points, its tri {})", part.name.c_str(), points, others));
                else add(without, part.name.c_str());
            });
            if (!complete) return false;
            LOG_INFO("face tracks: {} ({:08X}) is driven by a clip: {} of the {} shapes are on this head; with shapes: {}; without: {}{}{}",
                     actor.GetName(), actor.GetFormID(), std::ranges::count(found, char{ 1 }), found.size(), with.empty() ? "none" : with,
                     without.empty() ? "none" : without, unfit.empty() ? "" : "; left out, made for another point count: ", unfit);
            return true;
        }

        /// @brief Looks up the parts of every driven head that is new or has not been shaped lately, and asks for a pass.
        /// @note  On the game thread, and the only writer of `files` and `parts`.
        void Prepare()
        {
            State&                       s = S();
            std::vector<RE::ActorHandle> todo;
            {
                const auto       now = Clock::now();
                std::scoped_lock lock(s.lock);
                s.queued = false;
                for (auto& [id, face] : s.faces) {
                    if (face.told && !face.missing && now - face.shaped < std::chrono::milliseconds(100)) continue;
                    face.missing = false;
                    todo.push_back(face.actor);
                }
            }
            for (const auto& handle : todo) {
                const auto  actor = handle.get();
                auto* const head  = actor ? actor->GetFaceNodeSkinned() : nullptr;
                if (!head || !ReachOf(*head).talking) continue;
                EachPart(*head, [&](RE::BSGeometry& part) {
                    const char* name = part.name.data();
                    if (!name || s.parts.contains(name)) return;
                    Files files;
                    if (const auto it = s.partTris.find(name); it != s.partTris.end())
                        for (const auto& path : s.extensions.at(it->second)) files.push_back(FileAt(s, path));
                    s.names.push_back(part.name);
                    std::scoped_lock lock(s.lock);
                    s.parts.emplace(name, std::move(files));
                });
                const auto told = [&](bool set) {
                    std::scoped_lock lock(s.lock);
                    const auto       it = s.faces.find(actor->GetFormID());
                    return it == s.faces.end() || (set ? it->second.told = true : it->second.told);
                };
                if (!told(false) && Tell(*actor, *head, s)) told(true);
                AskForPass(*head);
            }
        }

        /// @note On the actor's graph thread: it only notes what was written. What is no longer written ages in OnApplyMorphs.
        void OnFace(RE::Actor& actor, std::span<const pa::ScopedFloat> written)
        {
            if (written.empty() || !g_on.load(std::memory_order_acquire)) return;
            State&           s = S();
            const auto       now = Clock::now();
            std::scoped_lock lock(s.lock);
            auto             it = s.faces.find(actor.GetFormID());
            if (it == s.faces.end()) {
                /// @note Actors whose head went away before its last pass.
                std::erase_if(s.faces, [&](const auto& each) { return now - each.second.written > std::chrono::seconds(10); });
                it = s.faces.try_emplace(actor.GetFormID()).first;
                it->second.shapes.resize(s.category.size());
                g_faces.store(static_cast<int>(s.faces.size()), std::memory_order_release);
            }
            Face& face   = it->second;
            face.actor   = actor.GetHandle();
            face.written = now;
            for (const auto& [name, value] : written) {
                if (name == kGameShare) {
                    face.game = { value, 0.0f };
                } else if (const auto at = s.index.find(name); at != s.index.end()) {
                    face.shapes[static_cast<std::size_t>(at->second)] = { value, 0.0f };
                } else if (!s.unknown.contains(name)) {
                    s.unknown.emplace(std::string(name), true);
                    LOG_WARN("face tracks: a clip writes 'Face:{}', which no category names", name);
                }
            }
            const bool wanted = !face.told || face.missing || now - face.shaped > std::chrono::milliseconds(100);
            if (wanted && now - face.asked > std::chrono::milliseconds(100) && !s.queued) {
                face.asked = now;
                s.queued   = platform::thread::OnGameThread(&Prepare);
            }
        }

        bool LogOn()
        {
            static const bool on = core::debug::On("logs.face-tracks");
            return on;
        }

        void LogCost(const RE::BSFaceGenNiNode& head, const std::vector<float>& weights, Clock::duration cost)
        {
            static std::mutex        lock;
            static Clock::time_point last{};
            static Clock::duration   sum{};
            static int               passes = 0;
            std::scoped_lock         held(lock);
            sum += cost;
            ++passes;
            const auto now = Clock::now();
            if (now - last < std::chrono::seconds(1)) return;
            last = now;
            const auto strongest = std::ranges::max_element(weights);
            LOG_INFO("face tracks: {} face(s), {} passes, {:.0f} us each; '{}' has {} shapes, the strongest {} at {:.2f}", g_faces.load(), passes,
                     std::chrono::duration<double, std::micro>(sum).count() / passes, head.name.c_str(),
                     std::ranges::count_if(weights, [](float w) { return w > 0.0f; }),
                     strongest == weights.end() ? "-" : S().category[static_cast<std::size_t>(strongest - weights.begin())].c_str(),
                     strongest == weights.end() ? 0.0f : *strongest);
            sum    = {};
            passes = 0;
        }

        /// @return a dynamic mesh's points, four floats each, or null when they are laid out otherwise
        float* PointsOf(RE::BSDynamicTriShape& shape)
        {
            std::uint64_t layout = 0;
            std::memcpy(&layout, &shape.GetGeometryRuntimeData().vertexDesc, sizeof(layout));
            const auto bytes = (layout >> 2) & 0x3C;
            return bytes == 16 ? static_cast<float*>(shape.GetDynamicTrishapeRuntimeData().dynamicData) : nullptr;
        }

        void AddShapes(RE::BSGeometry& part, const Files& files, const std::vector<float>& weights)
        {
            auto* const shape = part.AsDynamicTriShape();
            if (!shape || !EngineShapes(part)) return;
            auto& data = shape->GetDynamicTrishapeRuntimeData();
            data.lock.Lock();
            if (float* const points = PointsOf(*shape))
                EachFitting(files, shape->GetTrishapeRuntimeData().vertexCount, [&](const Tri& tri) {
                    for (std::size_t key = 0; key < weights.size(); ++key)
                        if (weights[key] > 0.0f) AddShape(points, tri.shapes[key], weights[key]);
                });
            data.lock.Unlock();
        }

        /// @brief How much is left of each of the game's own final values.
        struct Shares {
            float expressions = 1.0f, modifiers = 1.0f, phonemes = 1.0f, custom = 1.0f;

            [[nodiscard]] bool All() const { return expressions >= 1.0f && modifiers >= 1.0f && phonemes >= 1.0f && custom >= 1.0f; }
        };

        /// @brief The game's pass with its own values cut down, for the call only: the engine keeps them between frames, so
        ///        anything written into them for longer would stay after the clip.
        /// @note  Under the lock their writers take, so that putting them back can't undo a reset from another thread. The same
        ///        thread may take it again.
        void PassWithShares(ApplyMorphs::Next next, RE::BSFaceGenNiNode* head, bool reset, const Shares& shares)
        {
            auto* const data = head->GetRuntimeData().animationData.get();
            if (!data || shares.All()) return next(head, reset);
            const std::array<std::pair<RE::BSFaceGenKeyframeMultiple*, float>, 4> frames{ { { &data->expression3, shares.expressions },
                                                                                            { &data->modifier3, shares.modifiers },
                                                                                            { &data->phoneme3, shares.phonemes },
                                                                                            { &data->custom3, shares.custom } } };
            std::array<std::vector<float>, 4> kept;
            RE::BSSpinLockGuard               lock(data->lock);
            for (std::size_t i = 0; i < frames.size(); ++i) {
                const auto& [frame, share] = frames[i];
                if (!frame->values || share >= 1.0f) continue;
                kept[i].assign(frame->values, frame->values + frame->count);
                for (std::uint32_t v = 0; v < frame->count; ++v) frame->values[v] *= share;
            }
            next(head, reset);
            for (std::size_t i = 0; i < frames.size(); ++i)
                if (auto* const frame = frames[i].first; frame->values)
                    std::copy_n(kept[i].begin(), (std::min)(kept[i].size(), std::size_t{ frame->count }), frame->values);
        }

        /// @brief The first seconds' cost of an actor's shapes, once, without a setting.
        void NoteCost(RE::FormID id, Clock::duration cost)
        {
            constexpr int    kPasses = 300;
            State&           s       = S();
            std::scoped_lock lock(s.lock);
            const auto       it = s.faces.find(id);
            if (it == s.faces.end() || it->second.passes >= kPasses) return;
            Face& face = it->second;
            face.cost += cost;
            face.longest = (std::max)(face.longest, cost);
            if (++face.passes == kPasses)
                LOG_INFO("face tracks: {:08X}: our shapes took {:.0f} us a frame over {} frames, {:.0f} us at most", id,
                         std::chrono::duration<double, std::micro>(face.cost).count() / kPasses, kPasses,
                         std::chrono::duration<double, std::micro>(face.longest).count());
        }

        /// @brief The game's shapes, then ours: for every name of the category, the value of the track of that name.
        void OnApplyMorphs(ApplyMorphs::Next next, RE::BSFaceGenNiNode* head, bool reset)
        {
            if (!head || g_faces.load(std::memory_order_acquire) == 0) return next(head, reset);
            const auto* const owner = head->GetUserData();
            if (!owner) return next(head, reset);

            const RE::FormID                                      id   = owner->GetFormID();
            const auto                                            from = Clock::now();
            std::vector<float>                                    weights;
            std::vector<std::pair<RE::BSGeometry*, const Files*>> parts;
            float                                                 share = 1.0f;
            bool                                                  known = false;
            bool                                                  again = false;  ///< the head has to be shaped once more after this
            Reach                                                 reach;
            /// @note Adding to a head that was not started over would add on top of the last pass.
            const bool asked = (head->GetRuntimeData().flags & kShapeNow) != 0;
            const bool fresh = reset || asked;
            /// @note The game's pass never runs under our lock: every other head's would wait for it.
            {
                State&           s = S();
                std::scoped_lock lock(s.lock);
                const auto       it = s.faces.find(id);
                known = it != s.faces.end();
                if (known) {
                    Face& face         = it->second;
                    reach              = ReachOf(*head);
                    const auto* ui     = RE::UI::GetSingleton();
                    const bool  paused = ui && ui->numPausesGame > 0;
                    const float passed = paused ? 0.0f : (std::min)(std::chrono::duration<float>(from - face.shaped).count(), 0.1f);
                    face.shaped        = from;
                    bool alive         = false;
                    weights.reserve(face.shapes.size());
                    for (Value& each : face.shapes) {
                        weights.push_back(Weight(each.value, each.age += passed));
                        alive |= Left(each.age) > 0.0f;
                    }
                    share = GameShare(face.game.value, face.game.age += passed);
                    alive |= Left(face.game.age) > 0.0f;
                    again = !fresh || (alive && reach.talking);
                    if (alive && reach.talking && fresh)
                        EachPart(*head, [&](RE::BSGeometry& part) {
                            const auto found = part.name.data() ? s.parts.find(part.name.data()) : s.parts.end();
                            if (found == s.parts.end()) face.missing |= part.name.data() != nullptr;
                            else if (!found->second.empty()) parts.emplace_back(&part, &found->second);
                        });
                    /// @note Out of reach nothing of ours shows, so what is old there is over: it must not show on the way back.
                    const bool over = !alive || (!reach.talking && std::chrono::duration<float>(from - face.written).count() > kHoldSeconds + kEaseSeconds);
                    if (over && fresh) {
                        s.faces.erase(it);
                        g_faces.store(static_cast<int>(s.faces.size()), std::memory_order_release);
                    }
                }
            }

            if (!known) return next(head, reset);

            /// @note Without the request flag the game keeps to its own limits, and clears the face itself out of reach.
            if (!asked && !reach.talking) next(head, reset);
            else {
                const float close = !asked || reach.close ? share : 0.0f, talking = !asked || reach.talking ? share : 0.0f;
                PassWithShares(next, head, reset, { close, close, talking, asked && !reach.close ? 0.0f : 1.0f });
            }
            if (!parts.empty()) {
                const auto shaping = Clock::now();
                for (const auto& [part, files] : parts) AddShapes(*part, *files, weights);
                const auto cost = Clock::now() - shaping;
                NoteCost(id, cost);
                if (LogOn()) LogCost(*head, weights, cost);
            }
            if (again) AskForPass(*head);
        }

        std::string TextOf(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            return { std::istreambuf_iterator<char>(in), {} };
        }

        /// @brief Says how many of the listed files are not there, on a thread of its own: there are hundreds.
        void CountFiles()
        {
            int files = 0, absent = 0;
            for (const auto& [main, extras] : S().extensions)
                for (const auto& path : extras) {
                    std::error_code error;
                    ++files;
                    if (!std::filesystem::exists(std::filesystem::path("Data/meshes") / path, error) &&
                        !RE::BSResourceNiBinaryStream("meshes\\" + path).good())
                        ++absent;
                }
            if (absent) LOG_INFO("face tracks: {} of the {} tri files listed are not there; their heads go without", absent, files);
        }

        /// @brief Reads the category, the extensions and which head part has which tri. No tri is read yet.
        /// @note  Without both functions on this runtime nothing here is switched on.
        void OnData()
        {
            if (!ApplyMorphs::Installed() || !engine::Available(engine::BSFaceGen_HeadMorphsOf)) {
                LOG_INFO("face tracks: off, the face functions are not known for this version of the game");
                return;
            }
            State&                      s    = S();
            const std::filesystem::path data = "Data";
            ReadExtensions(TextOf(data / kExtensionsFile), s.extensions);
            std::vector<std::filesystem::path> files;
            std::error_code                    none;
            for (const auto& each : std::filesystem::directory_iterator(data / kCategoryFolder, none))
                if (Folded(each.path().extension().string()) == ".ini") files.push_back(each.path());
            std::ranges::sort(files);
            std::vector<std::string> names;
            for (const auto& file : files) ReadShapeNames(TextOf(file), names);
            if (names.empty() || s.extensions.empty()) {
                LOG_INFO("face tracks: off, no shapes: {} names in Data/{}, {} head tris in Data/{}", names.size(), kCategoryFolder, s.extensions.size(),
                         kExtensionsFile);
                return;
            }

            if (auto* const forms = RE::TESDataHandler::GetSingleton())
                for (auto* const part : forms->GetFormArray<RE::BGSHeadPart>()) {
                    const char* tri = part ? part->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].GetModel() : nullptr;
                    if (!tri || !*tri || part->formEditorID.empty()) continue;
                    if (auto key = TriKey(tri); s.extensions.contains(key)) s.partTris.emplace(part->formEditorID.data(), std::move(key));
                }

            for (std::size_t i = 0; i < names.size(); ++i) s.index.emplace(names[i], static_cast<int>(i));
            s.category = std::move(names);
            g_on.store(true, std::memory_order_release);
            LOG_INFO("face tracks: {} shape names, {} head parts have a tri listed", s.category.size(), s.partTris.size());
            std::thread(&CountFiles).detach();
        }

        [[maybe_unused]] const bool s_attached = (pa::ReadSlotScope(kScope, &OnFace), platform::startup::OnDataLoaded(&OnData, "Face Tracks"),
                                                  ApplyMorphs::Subscribe(&OnApplyMorphs, hooks::Priority::Normal, "Face Tracks"));

    }  // namespace

}  // namespace CB::feature::face
