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
#include <unordered_map>
#include <utility>
#include <vector>

/// @file
/// @brief Face tracks: a clip's float tracks `Face:<shape>` (0 to 1) shape the actor's head, with shapes of our own beside
///        the game's phonemes, modifiers and expressions.
/// @note  The category (the shapes' names) and the tris that hold them are data (FaceFiles.h). A tri is read once, on the
///        first head that needs it, and stays.
/// @note  Nothing can stay on a face. The engine shapes a head anew from its unshaped points in every pass, a pass happens
///        when the head asks for one, and as long as our shapes are on it, it asks for the next. That pass adds what the
///        tracks write then, which is nothing once they have stopped.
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

        using Tris = std::vector<const Tri*>;

        /// @note `category`, `index`, `extensions` and `partTris` are filled at kDataLoaded and constant afterwards. `tris` and
        ///       `parts` only grow, on the game thread, so what they point to may be used without the lock.
        struct State {
            std::vector<std::string>                                        category;
            std::unordered_map<std::string, int, FoldedHash, FoldedEqual>   index;
            Extensions                                                      extensions;
            std::unordered_map<const char*, std::string>                    partTris;  ///< a head part's (interned) name to its tri

            std::mutex                                                      lock;
            std::unordered_map<std::string, std::unique_ptr<const Tri>>     tris;      ///< by path; null = could not be read
            std::unordered_map<const char*, Tris>                           parts;     ///< by geometry name; empty = nothing to add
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

        std::vector<std::uint8_t> ReadGameFile(const std::string& path)
        {
            RE::BSResourceNiBinaryStream stream(path);
            if (!stream.good() || !stream.stream) return {};
            std::vector<std::uint8_t> bytes(stream.stream->totalSize);
            if (bytes.empty() || !stream.read(bytes.data(), static_cast<std::uint32_t>(bytes.size()))) return {};
            return bytes;
        }

        /// @brief The tri at `path` (below meshes), read on first use; null when it is not there or not a tri.
        /// @pre   On the game thread.
        const Tri* TriAt(State& s, const std::string& path)
        {
            if (const auto it = s.tris.find(path); it != s.tris.end()) return it->second.get();
            std::unique_ptr<Tri> tri;
            if (const auto bytes = ReadGameFile("meshes\\" + path); !bytes.empty()) {
                std::string why;
                tri = std::make_unique<Tri>();
                if (!ReadTri(bytes, s.category, *tri, why)) {
                    LOG_WARN("face tracks: '{}' is left out: {}", path, why);
                    tri.reset();
                }
            }
            std::scoped_lock lock(s.lock);
            return s.tris.emplace(path, std::move(tri)).first->second.get();
        }

        /// @brief The tris that fit a part of `points` points: those made for exactly that many, else those with fewer, which
        ///        the engine takes too (a mesh may have more points than its tri).
        template <class Fn>
        void EachFitting(const Tris& tris, std::uint32_t points, Fn&& fn)
        {
            const bool exact = std::ranges::any_of(tris, [&](const Tri* t) { return t->points == points; });
            for (const Tri* t : tris)
                if (exact ? t->points == points : t->points < points) fn(*t);
        }

        /// @brief Says once per actor what was found for its head.
        void Tell(RE::Actor& actor, RE::BSFaceGenNiNode& head, const State& s)
        {
            std::vector<char> found(s.category.size(), 0);
            std::string       with, without;
            EachPart(head, [&](RE::BSGeometry& part) {
                auto* const tri    = part.AsTriShape();
                const auto  points = tri ? tri->GetTrishapeRuntimeData().vertexCount : 0u;
                int         count  = 0;
                if (const auto it = s.parts.find(part.name.data()); it != s.parts.end())
                    EachFitting(it->second, points, [&](const Tri& fit) {
                        for (std::size_t i = 0; i < fit.shapes.size(); ++i)
                            if (!fit.shapes[i].offsets.empty()) found[i] = 1, ++count;
                    });
                auto& list = count ? with : without;
                list += std::format("{}{} ({} points{})", list.empty() ? "" : ", ", part.name.c_str(), points,
                                    count ? std::format(", {} shapes", count) : std::string{});
            });
            LOG_INFO("face tracks: {} ({:08X}) is driven by a clip: {} of the {} shapes are on this head; with shapes: {}; without: {}",
                     actor.GetName(), actor.GetFormID(), std::ranges::count(found, char{ 1 }), found.size(), with.empty() ? "none" : with,
                     without.empty() ? "none" : without);
        }

        /// @brief Looks up the parts of every driven head that has not been shaped lately, and asks for a pass.
        /// @note  On the game thread, and the only writer of `tris` and `parts`: it reads files outside the lock, which the
        ///        graph threads wait for.
        void Prepare()
        {
            State&                                             s = S();
            std::vector<std::pair<RE::FormID, RE::ActorHandle>> todo;
            {
                const auto       now = Clock::now();
                std::scoped_lock lock(s.lock);
                s.queued = false;
                for (auto& [id, face] : s.faces) {
                    if (!face.missing && now - face.shaped < std::chrono::milliseconds(100)) continue;
                    face.missing = false;
                    todo.emplace_back(id, face.actor);
                }
            }
            for (const auto& [id, handle] : todo) {
                const auto  actor = handle.get();
                auto* const head  = actor ? actor->GetFaceNodeSkinned() : nullptr;
                if (!head) continue;
                EachPart(*head, [&](RE::BSGeometry& part) {
                    const char* name = part.name.data();
                    if (!name || s.parts.contains(name)) return;
                    Tris tris;
                    if (const auto it = s.partTris.find(name); it != s.partTris.end())
                        for (const auto& path : s.extensions.at(it->second))
                            if (const Tri* tri = TriAt(s, path)) tris.push_back(tri);
                    s.names.push_back(part.name);
                    std::scoped_lock lock(s.lock);
                    s.parts.emplace(name, std::move(tris));
                });
                bool tell = false;
                {
                    std::scoped_lock lock(s.lock);
                    if (const auto it = s.faces.find(id); it != s.faces.end()) tell = !std::exchange(it->second.told, true);
                }
                if (tell) Tell(*actor, *head, s);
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
            const bool idle = now - face.shaped > std::chrono::milliseconds(100) && now - face.asked > std::chrono::milliseconds(100);
            if ((idle || face.missing) && !s.queued) {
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

        void AddShapes(RE::BSGeometry& part, const Tris& tris, const std::vector<float>& weights)
        {
            auto* const shape = part.AsDynamicTriShape();
            if (!shape || !EngineShapes(part)) return;
            auto& data = shape->GetDynamicTrishapeRuntimeData();
            data.lock.Lock();
            if (float* const points = PointsOf(*shape))
                EachFitting(tris, shape->GetTrishapeRuntimeData().vertexCount, [&](const Tri& tri) {
                    for (std::size_t key = 0; key < weights.size(); ++key)
                        if (weights[key] > 0.0f) AddShape(points, tri.shapes[key], weights[key]);
                });
            data.lock.Unlock();
        }

        /// @brief The game's pass with its own values at `share`, for the call only: the engine keeps them between frames, so
        ///        anything written into them for longer would stay after the clip.
        void PassWithShare(ApplyMorphs::Next next, RE::BSFaceGenNiNode* head, bool reset, float share)
        {
            auto* const data = share < 1.0f ? head->GetRuntimeData().animationData.get() : nullptr;
            if (!data) return next(head, reset);
            const std::array<RE::BSFaceGenKeyframeMultiple*, 3> frames{ &data->expression3, &data->modifier3, &data->phoneme3 };
            std::array<std::vector<float>, 3>                   kept;
            for (std::size_t i = 0; i < frames.size(); ++i) {
                float* const values = frames[i]->values;
                if (!values) continue;
                kept[i].assign(values, values + frames[i]->count);
                for (std::uint32_t v = 0; v < frames[i]->count; ++v) values[v] *= share;
            }
            next(head, reset);
            for (std::size_t i = 0; i < frames.size(); ++i)
                if (frames[i]->values) std::copy_n(kept[i].begin(), (std::min)(kept[i].size(), std::size_t{ frames[i]->count }), frames[i]->values);
        }

        /// @brief The game's shapes, then ours: for every name of the category, the value of the track of that name.
        void OnApplyMorphs(ApplyMorphs::Next next, RE::BSFaceGenNiNode* head, bool reset)
        {
            if (!head || g_faces.load(std::memory_order_acquire) == 0) return next(head, reset);
            const auto* const owner = head->GetUserData();
            if (!owner) return next(head, reset);

            const auto                                         from = Clock::now();
            std::vector<float>                                 weights;
            std::vector<std::pair<RE::BSGeometry*, const Tris*>> parts;
            float                                              share = 1.0f;
            bool                                               ours  = false;
            /// @note Adding to a head that was not started over would add on top of the last pass.
            const bool fresh = reset || (head->GetRuntimeData().flags & kShapeNow) != 0;
            {
                State&           s = S();
                std::scoped_lock lock(s.lock);
                const auto       it = s.faces.find(owner->GetFormID());
                if (it != s.faces.end()) {
                    Face&       face   = it->second;
                    const auto* ui     = RE::UI::GetSingleton();
                    const bool  paused = ui && ui->numPausesGame > 0;
                    const float passed = paused ? 0.0f : (std::min)(std::chrono::duration<float>(from - face.shaped).count(), 0.1f);
                    face.shaped        = from;
                    weights.reserve(face.shapes.size());
                    for (Value& each : face.shapes) {
                        weights.push_back(Weight(each.value, each.age += passed));
                        ours |= Left(each.age) > 0.0f;
                    }
                    share = GameShare(face.game.value, face.game.age += passed);
                    ours |= Left(face.game.age) > 0.0f;
                    if (ours) {
                        EachPart(*head, [&](RE::BSGeometry& part) {
                            const auto known = s.parts.find(part.name.data());
                            if (known == s.parts.end()) face.missing = true;
                            else if (!known->second.empty()) parts.emplace_back(&part, &known->second);
                        });
                    } else if (fresh) {
                        s.faces.erase(it);
                        g_faces.store(static_cast<int>(s.faces.size()), std::memory_order_release);
                    } else {
                        ours = true;  ///< this pass left our last shapes on the head: ask for one that takes them off
                        std::ranges::fill(weights, 0.0f);
                    }
                }
            }

            PassWithShare(next, head, reset, share);
            if (!ours) return;
            const auto shaping = Clock::now();
            if (fresh)
                for (const auto& [part, tris] : parts) AddShapes(*part, *tris, weights);
            AskForPass(*head);
            if (LogOn()) LogCost(*head, weights, Clock::now() - shaping);
        }

        std::string TextOf(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            return { std::istreambuf_iterator<char>(in), {} };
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

            int targets = 0, absent = 0;
            for (auto& [main, extras] : s.extensions) {
                targets += static_cast<int>(extras.size());
                absent += static_cast<int>(std::erase_if(extras, [&](const std::string& path) {
                    std::error_code error;
                    if (std::filesystem::exists(data / "meshes" / path, error)) return false;
                    return !RE::BSResourceNiBinaryStream("meshes\\" + path).good();
                }));
            }
            std::erase_if(s.extensions, [](const auto& each) { return each.second.empty(); });

            if (auto* const forms = RE::TESDataHandler::GetSingleton())
                for (auto* const part : forms->GetFormArray<RE::BGSHeadPart>()) {
                    const char* tri = part ? part->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].GetModel() : nullptr;
                    if (!tri || !*tri || part->formEditorID.empty()) continue;
                    if (auto key = TriKey(tri); s.extensions.contains(key)) s.partTris.emplace(part->formEditorID.data(), std::move(key));
                }

            for (std::size_t i = 0; i < names.size(); ++i) s.index.emplace(names[i], static_cast<int>(i));
            s.category = std::move(names);
            g_on.store(true, std::memory_order_release);
            LOG_INFO("face tracks: {} shape names, {} head parts with shapes; {} of the {} tri files named are not there and are left out",
                     s.category.size(), s.partTris.size(), absent, targets);
        }

        [[maybe_unused]] const bool s_attached = (pa::ReadSlotScope(kScope, &OnFace), platform::startup::OnDataLoaded(&OnData, "Face Tracks"),
                                                  ApplyMorphs::Subscribe(&OnApplyMorphs, hooks::Priority::Normal, "Face Tracks"));

    }  // namespace

}  // namespace CB::feature::face
