#include "PCH.h"

#include "FaceValues.h"

#include <external/MFEE/MfeeApi.h>

#include <core/debug/Settings.h>
#include <platform/anim/FloatSlots.h>
#include <platform/game/Face.h>
#include <platform/hooks/hookslib.h>
#include <platform/startup/Startup.h>
#include <platform/thread/Thread.h>

#include <PluginLogger.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// @file
/// @brief Face tracks: a clip's float tracks `Face:<shape>` (0 to 1) drive the actor's face shapes of those names.
/// @note  The category is data twice over: a bundle adds the slots to the skeleton, and Mu Facial Expression Extended
///        (MFEE) loads the shapes from its own config and applies them after the game's own morphs. CB reads the tracks
///        and hands the values over; a shape a head lacks does nothing there.
/// @note  A shape's value is this frame's track and nothing else. What is kept is which shapes an actor was last given,
///        so that they go back to 0 when no clip writes them.
/// @note  `Face:Game` is not a shape: it is the share of the game's own face (blink, lip sync, mood) left while it is
///        written, 1 = all of it. Unwritten is 1, so the two add up unless the clip says otherwise.

namespace CB::feature::face {

    namespace {

        namespace pa    = platform::anim;
        namespace hooks = platform::hooks;
        namespace mfee  = external::mfee;

        constexpr std::string_view kScope     = "Face";
        constexpr std::string_view kGameShare = "Game";

        using ApplyMorphs = hooks::Override<&platform::game::BSFaceGenNiNode_ApplyMorphs>;

        /// @brief A shape name the tracks use, and where MFEE keeps it.
        struct Shape {
            std::string  name;
            std::int32_t category = -1;  ///< -1 = MFEE has no shape of this name
            std::int32_t number   = -1;
            bool         asked    = false;
        };

        struct Value {
            int   shape = 0;
            float value = 0.0f;
        };

        struct Face {
            RE::ActorHandle    actor;
            std::vector<Value> values;        ///< the last generated frame's written shapes
            std::vector<int>   given;         ///< the shapes MFEE was last handed a value for
            float              game = 1.0f;   ///< the share of the game's own face left
        };

        struct State {
            std::mutex                            lock;
            std::vector<Shape>                    shapes;
            std::unordered_map<RE::FormID, Face>  faces;
            std::unordered_set<RE::FormID>        told;  ///< the actors the log has said what it found for
            bool                                  queued = false;
        };
        /// @note Never destroyed: a graph may still run during static destruction at exit.
        State& S()
        {
            static State* s = new State;
            return *s;
        }

        /// @brief How many faces are driven: 0 for nearly every frame, read before any lock.
        std::atomic<int> g_faces{ 0 };

        /// @brief The heads whose game face is turned down, by their animation data.
        struct Shares {
            std::mutex                                                 lock;
            std::unordered_map<const RE::BSFaceGenAnimationData*, float> byFace;
            std::atomic<int>                                           count{ 0 };
        };
        Shares& Turned()
        {
            static Shares* s = new Shares;
            return *s;
        }

        int ShapeIndex(State& s, std::string_view name)
        {
            for (std::size_t i = 0; i < s.shapes.size(); ++i)
                if (s.shapes[i].name == name) return static_cast<int>(i);
            s.shapes.push_back({ std::string(name) });
            return static_cast<int>(s.shapes.size()) - 1;
        }

        /// @brief MFEE's interface, asked for once, on the first face a clip drives; null without MFEE.
        mfee::IFaces* Mfee()
        {
            static mfee::IFaces* const faces = []() -> mfee::IFaces* {
                const auto* messaging = SKSE::GetMessagingInterface();
                if (!messaging || !::GetModuleHandleW(L"MuFacialExpressionExtended.dll")) {
                    LOG_WARN("face tracks: a clip drives a face, but Mu Facial Expression Extended is not installed - faces stay as they are");
                    return nullptr;
                }
                mfee::Exchange exchange;
                messaging->Dispatch(mfee::kExchangeMessage, &exchange, 0, mfee::kPlugin);
                if (!exchange.plugin) {
                    LOG_WARN("face tracks: Mu Facial Expression Extended did not hand over its interface - faces stay as they are");
                    return nullptr;
                }
                const auto version = exchange.plugin->GetVersion();
                if (version < mfee::kVersion) {
                    LOG_WARN("face tracks: Mu Facial Expression Extended's interface is version {}, CB needs {} - faces stay as they are",
                             version, mfee::kVersion);
                    return nullptr;
                }
                LOG_INFO("face tracks: using Mu Facial Expression Extended (interface {})", version);
                return static_cast<mfee::IFaces*>(exchange.plugin);
            }();
            return faces;
        }

        class Text final : public mfee::IFaces::IString {
        public:
            void        String(const char* text) override { value = text ? text : ""; }
            std::string value;
        };

        /// @brief Finds every shape not asked for yet among MFEE's categories.
        /// @note  All categories, not one: MFEE keeps a name in the first category that brought it, so two of the 52
        ///        ARKit names (mouthPucker, tongueOut) sit in its own Mouth and Tongue.
        /// @note  MFEE's names fold case (its own rule, in its config and tris), so its list is compared that way.
        void Ask(mfee::IFaces& faces, std::vector<Shape>& shapes)
        {
            if (std::ranges::all_of(shapes, &Shape::asked)) return;
            Text       text;
            const auto categories = static_cast<std::int32_t>(faces.GetExpressionCategorySize());
            for (std::int32_t c = 0; c < categories; ++c) {
                const auto count = static_cast<std::int32_t>(faces.GetExpressionMorphSize(c));
                for (std::int32_t n = 0; n < count; ++n) {
                    faces.GetExpressionMorph(c, n, text);
                    for (Shape& shape : shapes) {
                        if (shape.asked || shape.category >= 0 || ::_stricmp(shape.name.c_str(), text.value.c_str()) != 0) continue;
                        shape.category = c;
                        shape.number   = n;
                    }
                }
            }
            for (Shape& shape : shapes) shape.asked = true;
        }

        void Give(mfee::IFaces& faces, RE::Actor& actor, const Shape& shape, int percent)
        {
            if (shape.category < 0) return;
            faces.SetExpression(&actor, static_cast<std::uint32_t>(shape.category), static_cast<std::uint32_t>(shape.number), percent, 0);
        }

        /// @brief The tris of the actor's head parts: the files MFEE's log lists the shapes of.
        std::string HeadTris(RE::Actor& actor)
        {
            std::string out;
            const auto  add = [&](const RE::BGSHeadPart* part) {
                const char* tri = part ? part->morphs[RE::BGSHeadPart::MorphIndices::kDefaultMorph].GetModel() : nullptr;
                if (tri && *tri) out += std::format("{}{}", out.empty() ? "" : ", ", tri);
            };
            const auto* base = actor.GetActorBase();
            if (!base || !base->headParts) return "the race's own";
            for (int i = 0; i < base->numHeadParts; ++i) {
                const auto* part = base->headParts[i];
                add(part);
                if (part)
                    for (const auto* extra : part->extraParts) add(extra);
            }
            return out.empty() ? "the race's own" : out;
        }

        void Tell(RE::Actor& actor, const Face& face, const std::vector<Shape>& shapes)
        {
            int         found = 0;
            std::string missing;
            for (const Value& v : face.values) {
                const Shape& shape = shapes[static_cast<std::size_t>(v.shape)];
                if (shape.category >= 0) ++found;
                else missing += std::format("{}{}", missing.empty() ? "" : ", ", shape.name);
            }
            LOG_INFO("face tracks: {} ({:08X}) is driven by a clip: {} of its {} shapes are known to MFEE{}{}; the game's own face at {:.2f}; "
                     "head part tris: {}",
                     actor.GetName(), actor.GetFormID(), found, face.values.size(), missing.empty() ? "" : ", unknown: ", missing, face.game,
                     HeadTris(actor));
        }

        bool LogOn()
        {
            static const bool on = core::debug::On("logs.face-tracks");
            return on;
        }

        void LogFaces(const State& s, std::chrono::steady_clock::duration cost)
        {
            using Clock = std::chrono::steady_clock;
            static Clock::time_point last{};
            const auto               now = Clock::now();
            if (s.faces.empty() || now - last < std::chrono::seconds(1)) return;
            last = now;

            auto        values = s.faces.begin()->second.values;
            std::string strongest;
            std::ranges::sort(values, std::ranges::greater{}, &Value::value);
            for (std::size_t i = 0; i < (std::min)(values.size(), std::size_t{ 3 }); ++i)
                strongest += std::format(" {} {:.2f}", s.shapes[static_cast<std::size_t>(values[i].shape)].name, values[i].value);
            LOG_INFO("face tracks: {} face(s) in {} us; {:08X}, {} shapes:{}", s.faces.size(),
                     std::chrono::duration_cast<std::chrono::microseconds>(cost).count(), s.faces.begin()->first, values.size(), strongest);
        }

        void Turn(const RE::BSFaceGenAnimationData* face, float share)
        {
            Shares&          t = Turned();
            std::scoped_lock lock(t.lock);
            if (face && share < 1.0f) t.byFace[face] = share;
            t.count.store(static_cast<int>(t.byFace.size()), std::memory_order_release);
        }

        void TurnNone()
        {
            Shares&          t = Turned();
            std::scoped_lock lock(t.lock);
            t.byFace.clear();
            t.count.store(0, std::memory_order_release);
        }

        /// @brief Hands every driven face's values to MFEE, on the game thread.
        void Flush()
        {
            State&           s = S();
            std::scoped_lock lock(s.lock);
            s.queued          = false;
            const auto  from  = std::chrono::steady_clock::now();
            auto* const mfees = Mfee();
            if (mfees) Ask(*mfees, s.shapes);

            /// @note Rebuilt every time: a head rebuilt in between has other animation data.
            TurnNone();
            for (auto it = s.faces.begin(); it != s.faces.end();) {
                Face&      face  = it->second;
                const auto actor = face.actor.get();
                if (!actor || !mfees) {
                    it = s.faces.erase(it);
                    continue;
                }
                for (const int shape : face.given)
                    if (std::ranges::find(face.values, shape, &Value::shape) == face.values.end())
                        Give(*mfees, *actor, s.shapes[static_cast<std::size_t>(shape)], 0);
                face.given.clear();
                for (const Value& v : face.values) {
                    Give(*mfees, *actor, s.shapes[static_cast<std::size_t>(v.shape)], Percent(v.value));
                    face.given.push_back(v.shape);
                }
                if (face.values.empty() && face.game >= 1.0f) {
                    it = s.faces.erase(it);
                    continue;
                }
                Turn(actor->GetFaceGenAnimationData(), face.game);
                if (s.told.insert(it->first).second) Tell(*actor, face, s.shapes);
                ++it;
            }
            g_faces.store(static_cast<int>(s.faces.size()), std::memory_order_release);
            if (LogOn()) LogFaces(s, std::chrono::steady_clock::now() - from);
        }

        /// @pre `s.lock` held.
        void Queue(State& s)
        {
            if (!s.queued) s.queued = platform::thread::OnGameThread(&Flush);
        }

        /// @note On the actor's graph thread: it only notes the values, since MFEE promises nothing about threads.
        void OnFace(RE::Actor& actor, std::span<const pa::ScopedFloat> written)
        {
            if (written.empty() && g_faces.load(std::memory_order_acquire) == 0) return;
            State&           s = S();
            std::scoped_lock lock(s.lock);
            auto             it = s.faces.find(actor.GetFormID());
            if (it == s.faces.end()) {
                if (written.empty()) return;
                it = s.faces.try_emplace(actor.GetFormID()).first;
                g_faces.store(static_cast<int>(s.faces.size()), std::memory_order_release);
            }
            Face& face = it->second;
            face.actor = actor.GetHandle();
            face.game  = 1.0f;
            face.values.clear();
            for (const auto& [name, value] : written) {
                if (name == kGameShare) face.game = std::clamp(value, 0.0f, 1.0f);
                else face.values.push_back({ ShapeIndex(s, name), value });
            }
            Queue(s);
        }

        /// @brief Takes the driven shapes back to 0 while a save is written: MFEE keeps its values in the save, and a face
        ///        saved in the middle of a clip would load with them. The next frame gives them again.
        void OnSave()
        {
            State&           s = S();
            std::scoped_lock lock(s.lock);
            if (s.faces.empty()) return;
            auto* const mfees = Mfee();
            if (!mfees) return;
            for (auto& [id, face] : s.faces) {
                const auto actor = face.actor.get();
                if (!actor) continue;
                for (const int shape : face.given) Give(*mfees, *actor, s.shapes[static_cast<std::size_t>(shape)], 0);
            }
            Queue(s);
        }

        /// @brief A head's shapes with the game's own values turned down for the call only: the engine keeps its values
        ///        between frames, so anything written into them for longer would stay after the clip.
        void OnApplyMorphs(ApplyMorphs::Next next, RE::BSFaceGenNiNode* head, bool reset)
        {
            Shares& t    = Turned();
            auto*   data = head && t.count.load(std::memory_order_acquire) > 0 ? head->GetRuntimeData().animationData.get() : nullptr;
            float   share = 1.0f;
            if (data) {
                std::scoped_lock lock(t.lock);
                if (const auto it = t.byFace.find(data); it != t.byFace.end()) share = it->second;
            }
            if (share >= 1.0f) return next(head, reset);

            const std::array<RE::BSFaceGenKeyframeMultiple*, 3> frames{ &data->expression3, &data->modifier3, &data->phoneme3 };
            std::array<std::vector<float>, 3>                   kept;
            for (std::size_t i = 0; i < frames.size(); ++i) {
                float* const values = frames[i]->values;
                if (!values) continue;
                kept[i].assign(values, values + frames[i]->count);
                for (std::uint32_t v = 0; v < frames[i]->count; ++v) values[v] = Shared(values[v], share);
            }
            next(head, reset);
            for (std::size_t i = 0; i < frames.size(); ++i)
                if (frames[i]->values) std::copy_n(kept[i].begin(), (std::min)(kept[i].size(), std::size_t{ frames[i]->count }), frames[i]->values);
        }

        [[maybe_unused]] const bool s_attached =
            (pa::ReadSlotScope(kScope, &OnFace), platform::startup::OnSaving(&OnSave),
             ApplyMorphs::Subscribe(&OnApplyMorphs, hooks::Priority::Normal, "Face Tracks"));

    }  // namespace

}  // namespace CB::feature::face
