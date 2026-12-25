#include "PCH.h"

#include "CharDragon.h"

#include "CharMotionMatching.h"
#include "CharGraph.h"

#include <core/debug/Settings.h>
#include <hky/locomotion/HoldClimb.h>
#include <hky/locomotion/SkinHolds.h>
#include <hky/locomotion/SkinUnder.h>
#include <platform/physics/GameGraph.h>
#include <platform/physics/GameWorld.h>
#include <platform/thread/Thread.h>

#include <BSHavok/bhkCharacterController.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

/// @note Declared here, not by CharHang.h and CharRail.h: those bring Holds.h, whose Hold clashes with Hop.h's, which SkinHolds.h brings.
namespace CB::feature::controller::hang {
    std::uint32_t JumpPresses();
    std::uint32_t SneakPresses();
}
namespace CB::feature::controller::rail {
    bool Stick(bool& pushing, float& heading);
    bool StickAxes(float& x, float& y);
}
/// @note Declared here as the two above (Advanced Input/Timeline.h): game seconds, which stand still while the game is paused.
namespace CB::feature::input {
    double GameClock();
}

namespace CB::feature::controller::dragon {

    namespace {

        namespace hp = hky::physics;
        namespace lc = hky::locomotion;

        constexpr float k = 69.99125f;   ///< game units per Havok unit

        /// @brief How near a dragon has to be for any of this to wake (units), and how often the game thread looks for one (seconds).
        constexpr float  kNear = 4000.0f;
        constexpr double kScanEvery = 0.5;
        /// @brief A catch within this long of her hands meeting the hold is taken (seconds); a longer one waits for a later step.
        constexpr float kCatchWithin = 0.35f;
        /// @brief Off by Jump: up and along the stick on top of the hold's own speed (units/s).
        constexpr float kJumpUp = 350.0f, kJumpOn = 200.0f;
        /// @brief Her hands, from her feet in flight, for the catch: this far up.
        constexpr float kHands = 130.0f;
        /// @brief A hold whose skin faces up at least this much is one the attach key may put her on.
        constexpr float kBack = 0.5f;
        /// @brief After she is off, the climb is updated this long still (seconds): it brings her upright and tells the graph it is over
        ///        (TR_MovesEnd, sent again while a climbing clip plays on, for up to 1.5 s), HoldClimbTunables::release and that.
        constexpr double kTail = 2.3;
        /// @brief A hold whose skin faces down more than this is a ceiling now: never caught (moving-holds.md).
        constexpr float kCeiling = 0.5f;
        /// @brief Her body further than this from where the climb has her for kStuckFor (units, seconds): something holds it, and she lets go.
        constexpr float kStuckOff = 150.0f, kStuckFor = 0.25f;
        /// @brief How often the room under the hold she is on is looked at (step seconds); how far down her feet find ground to step off onto;
        ///        how far another hold may be to move on to when the room goes (a reach, SkinHoldTunables::reach).
        constexpr double kRoomEvery = 0.1;
        /// @brief How long the room has to be gone, without a break, before she acts on it (step seconds): a branch or a roof crossing the ray
        ///        for a step is no loss of room. And how slow the hold must be for her to step off onto the ground (units/s).
        constexpr float  kNoRoomFor = 0.3f, kStepOffBelow = 300.0f;
        /// @brief Below this the stick asks no move on a dragon: a centred stick's drift.
        constexpr float  kStickDead = 0.35f;
        /// @brief Room is looked for from this far above a hold down: a hold just under the ground's surface is under the ground, not over it.
        constexpr float  kRoomAbove = 60.0f;
        constexpr float  kStepDown = 200.0f, kRoomReach = 130.0f;
        /// @brief Further than this off, she is let go in the same step: her step came back after a gap (a ragdoll, a load, a script moved
        ///        her) and the next velocity would be the whole way at once. Flying or catching, kLostFlying: the first word from the full
        ///        range peaks near 8,700 units/s, some 430 a step at 20 fps, and her body may be a step or two behind.
        constexpr float kLost = 600.0f, kLostFlying = 2000.0f;
        /// @brief How much more than her last speed times the step's time a gap must be, on top of kLost: a dragon speeding up in a hitch.
        constexpr float kGapSlack = 1.5f;
        /// @brief The camera's goal: a new one is taken after it has been wanted this long (seconds), so a hold on the line doesn't flip it;
        ///        at the head within kAtHead of its bone, back to the head past kAtHeadOut.
        constexpr double kGoalMargin = 0.4;
        constexpr float  kAtHead = 250.0f, kAtHeadOut = 350.0f;
        constexpr double kGapSince = 0.5;
        constexpr double kStopEvery = 0.15;
        /// @brief The most her velocity closes on where the climb has her, beyond the climb's own (units/s).
        constexpr float kCorrect = 2000.0f;
        constexpr std::uint32_t kNoCharacterCollisions = 1u << 27;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        hp::Vec3 Add(hp::Vec3 a, hp::Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
        hp::Vec3 Sub(hp::Vec3 a, hp::Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
        hp::Vec3 Mul(hp::Vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
        float    Len(hp::Vec3 a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }

        /// @brief `m` (p' = m p, NiMatrix3's rows) as a quaternion.
        hp::Quat QuatOf(const RE::NiMatrix3& m)
        {
            const auto& e     = m.entry;
            const float trace = e[0][0] + e[1][1] + e[2][2];
            hp::Quat    q;
            if (trace > 0.0f) {
                const float s = std::sqrt(trace + 1.0f) * 2.0f;
                q             = { (e[2][1] - e[1][2]) / s, (e[0][2] - e[2][0]) / s, (e[1][0] - e[0][1]) / s, 0.25f * s };
            } else if (e[0][0] > e[1][1] && e[0][0] > e[2][2]) {
                const float s = std::sqrt(1.0f + e[0][0] - e[1][1] - e[2][2]) * 2.0f;
                q             = { 0.25f * s, (e[0][1] + e[1][0]) / s, (e[0][2] + e[2][0]) / s, (e[2][1] - e[1][2]) / s };
            } else if (e[1][1] > e[2][2]) {
                const float s = std::sqrt(1.0f + e[1][1] - e[0][0] - e[2][2]) * 2.0f;
                q             = { (e[0][1] + e[1][0]) / s, 0.25f * s, (e[1][2] + e[2][1]) / s, (e[0][2] - e[2][0]) / s };
            } else {
                const float s = std::sqrt(1.0f + e[2][2] - e[0][0] - e[1][1]) * 2.0f;
                q             = { (e[0][2] + e[2][0]) / s, (e[1][2] + e[2][1]) / s, 0.25f * s, (e[1][0] - e[0][1]) / s };
            }
            const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            return n > 0.0f ? hp::Quat{ q.x / n, q.y / n, q.z / n, q.w / n } : hp::Quat{};
        }

        /// @brief The holds of one dragon model, found once on a worker thread.
        /// @brief What one model's mesh gives, found together so the two never come from different meshes: its holds, and the skin near each
        ///        (moves' SkinUnder, by the holds' numbers; none when it failed, and she lies on the hold's own plane).
        struct Body {
            std::shared_ptr<const lc::SkinHolds> holds;
            std::shared_ptr<const lc::SkinUnder> under;
        };
        struct Model {
            std::shared_future<Body> holds;
        };

        /// @brief The nearest dragon, as the game thread last saw it.
        struct Seen {
            RE::ActorHandle dragon;
            std::string     path;    ///< its body's .nif, under meshes
            const char*     source = "";   ///< where that came from (BodyPath)
            float           distance = 0.0f;
        };

        struct State {
            std::mutex lock;
            std::optional<Seen>          seen;
            double                       scannedAt = -1.0e9;
            std::atomic<bool>            scanning{ false };
            std::map<std::string, Model> models;

            /// @brief The dragon she is on or near: its bones by SkinHolds::bones, their pose now and before.
            RE::ActorHandle                     dragon;
            RE::NiPointer<RE::NiAVObject>        root;
            std::shared_ptr<const lc::SkinHolds> holds;
            std::shared_ptr<const lc::SkinUnder> under;   ///< the skin near `holds`' holds, by their numbers: swapped with them
            std::vector<RE::NiPointer<RE::NiAVObject>> bones;   ///< held, so one taken out of the tree is never read freed
            std::vector<hp::Transform>          pose, posePrev;
            double                              poseAt = -1.0, posePrevAt = -1.0;
            float                               frame = 1.0f / 60.0f;   ///< seconds between the last two distinct poses

            /// @brief Moves' climb (HoldClimb): where her body is, how it lies, her hands and the graph's words, from the holds in this step.
            std::optional<lc::HoldClimb> climb;
            double                       clock = 0.0;      ///< seconds of her steps: a paused game loses nothing
            bool                         on = false;       ///< she is on it, or on her way to it
            double                       freedAt = -1.0e9; ///< `clock` when she was last off it
            int                          hold = -1;        ///< the climb's `on`
            int                          target = -1;      ///< the hold the last order went to (Put, Catch, Fly, Go): the log's while she gets there
            int                          headBone = -1, spineBone = -1;   ///< SkinHolds::bones' NPC Head and NPC Spine2, for the camera
            /// @brief The scene's hold on her (Hold): who, and the step clock it was last renewed at. It lapses unless renewed.
            std::string                  claimBy;
            double                       claimAt = -1.0;
            bool                         claimed = false;   ///< as the last step found it: for the log of its lapse
            /// @brief A throw asked for (Throw): by whom, and the push on top of the hold's own speed (zero: away from its middle and up).
            bool                         throwAsked = false;
            std::string                  throwBy;
            hp::Vec3                     throwPush;
            /// @brief What the frame and the graph read of the climb, under their own lock: the graph's update reads them every frame.
            std::mutex                   shownLock;
            bool                         shownOn = false;   ///< she is on, or in the tail
            double                       shownAt = -1.0;    ///< when a step last showed it (steady seconds)
            float                        heading = 0.0f;    ///< hers while `on`
            hp::Quat                     tilt;              ///< how she is drawn, about her feet (RootOffset's Incline)
            std::array<lc::HandAnswer, 2> hands{};          ///< for CharHands, 0 the left
            bool                         putting = false;   ///< the attach key put her on, and her body isn't there yet
            /// @brief For the camera (Framing): the bone she holds by and the one ahead of her, read by it in its own frame. Shown under
            ///        shownLock; let go of only on the game thread.
            RE::NiPointer<RE::NiAVObject> shownOnBone, shownAhead;
            /// @brief For the camera's facing (Frame::goal): the dragon's 3D root, its head and its spine, and the goal now; a goal wanted
            ///        holds kGoalMargin before it is taken. Under shownLock.
            RE::NiPointer<RE::NiAVObject> shownBody, shownHead, shownSpine;
            int                          goal = -1, goalWant = -1;
            double                       goalWantAt = 0.0;
            float                        stuck = 0.0f;      ///< seconds her body has been far from where the climb has her: something holds it
            /// @brief Where the last step asked her feet to be: what is left of that once the step has moved her is how far off she really is
            ///        (the step's own way, the hold's speed times a step, is not).
            hp::Vec3                     lastWant;
            bool                         haveWant = false;
            /// @brief Her speed as the climb had it at the last step, and when that was (game seconds): what a hitch's jump is judged by.
            float                        lastSpeed = 0.0f;
            double                       lastStepAt = -1.0;
            double                       roomAt = 0.0;      ///< when the room under the hold she is on is next looked at (step clock)
            float                        noRoom = 0.0f;     ///< seconds in a row it has had none: acted on only past kNoRoomFor
            bool                         noRoomTold = false;   ///< the log has said she stays on with nowhere better
            /// @brief shoutStop is sent again every kStopEvery till this (steady seconds), till a traversal clip plays: a graph in a blend
            ///        drops an event, and nothing else leaves the shout state.
            double                       stopUntil = -1.0, stopNext = -1.0;
            /// @brief The pull TakesShout decided as it held the dash back: which word, to which hold, when (steady seconds; < 0: none).
            int                          pullWord = -1, pullHold = -1;
            RE::ActorHandle              pullDragon;   ///< the dragon whose hold `pullHold` is
            float                        pullSeconds = 0.0f;
            double                       pullAt = -1.0;
            double                       putAt = 0.0;
            std::uint32_t jumps = 0, sneaks = 0;
            bool     hadNoCollide = false;
            double   loggedAt = -1.0e9;
            int      lines = 0;
        };

        /// @note Never destroyed: at exit the engine is down before statics go, and the dragon's 3D must not be let go of then.
        State& S()
        {
            static State* s = new State;
            return *s;
        }

        std::atomic<bool> g_on{ false };
        /// @brief The collision group whose contacts her controller drops (CharDragonContacts.cpp), 0 for none; after she is off, kept till
        ///        her capsule is clear of the dragon for kClearCalls callbacks in a row, or till g_clearBy (steady seconds) at the latest.
        std::atomic<std::uint32_t> g_group{ 0 };
        std::atomic<double>        g_clearBy{ 0.0 };
        std::atomic<int>           g_clearCalls{ 0 };
        std::atomic<std::uint64_t> g_droppedCount{ 0 };
        constexpr int              kClearCalls = 8;
        /// @brief The throw's own air, which ends with it: on landing, on catching a hold, or when her controller is no longer ours to step
        ///        (water, a load, a ragdoll: the air step stops asking for kThrowUnseen); kThrowLast only as the last resort. Her steering is
        ///        off till g_throwSteer, and no fall counts while g_thrown. All on the game clock (input::GameClock): a menu held open in
        ///        mid-air ends nothing.
        std::atomic<bool>          g_thrown{ false };
        std::atomic<double>        g_throwSteer{ 0.0 }, g_throwEnd{ 0.0 }, g_throwSeen{ 0.0 };
        constexpr double           kThrowSteerOff = 0.5, kThrowUnseen = 1.0, kThrowLast = 120.0;
        /// @brief A throw's default push (units/s): away from the dragon's middle, level, and up; and what its landing costs her (the user's:
        ///        hurt a little, never a death): kThrowHurt of her health, never more than leaves her 1. The game's fall damage doesn't count
        ///        (mods may raise it): her fall is rebased to nothing all the way down.
        constexpr float            kThrowOut = 500.0f, kThrowUp = 400.0f, kThrowHurt = 20.0f;

        /// @brief The throw is over (`why`, for the log). @return whether one was going on
        bool EndThrow(const char* why)
        {
            if (!g_thrown.exchange(false)) return false;
            LOG_INFO("dragon: the throw ends: {}", why);
            return true;
        }
        /// @brief Whether the throw goes on now; it ends when the air step hasn't asked for kThrowUnseen, or at kThrowLast.
        bool ThrowGoesOn()
        {
            if (!g_thrown.load(std::memory_order_relaxed)) return false;
            const double now = input::GameClock();
            if (now - g_throwSeen.load() > kThrowUnseen) {
                EndThrow("her controller wasn't ours to step (water, a load, a ragdoll?)");
                return false;
            }
            if (now >= g_throwEnd.load()) {
                EndThrow("its time is up");
                return false;
            }
            return true;
        }
        /// @brief A scene's hold not renewed for this long (steps' seconds) has lapsed: she is an ordinary climber again.
        constexpr double           kClaimLapse = 0.2;
        constexpr double           kClearFor   = 1.0;

        /// @brief settings `[Dragon] iAttachKey`, a DirectInput scan code; 0x25 (K) by default, 0 off. It does nothing with no dragon near.
        class AttachKey final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            static AttachKey& Get()
            {
                static AttachKey a;
                return a;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* devices  = RE::BSInputDeviceManager::GetSingleton();
                bool  expected = false;
                if (devices && m_registered.compare_exchange_strong(expected, true)) {
                    m_key = static_cast<std::uint32_t>(std::strtoul(core::debug::Value("Dragon", "iAttachKey", "37").c_str(), nullptr, 0));
                    m_throwKey = static_cast<std::uint32_t>(std::strtoul(core::debug::Value("Dragon", "iThrowKey", "21").c_str(), nullptr, 0));
                    devices->AddEventSink(this);
                    LOG_INFO("dragon: the key that puts her on the nearest dragon is scan code {:#x}", m_key);
                }
            }
            /// @return a press of it within the last 0.2 s: one kept longer (made while the game was paused) is dropped
            bool Take()
            {
                const double at = m_at.exchange(-1.0, std::memory_order_relaxed);
                return at >= 0.0 && Now() - at <= 0.2;
            }
            /// @return a press of the throw key (settings `[Dragon] iThrowKey`, 0x15 Y by default) within the last 0.2 s
            bool TakeThrow()
            {
                const double at = m_throwAt.exchange(-1.0, std::memory_order_relaxed);
                return at >= 0.0 && Now() - at <= 0.2;
            }
            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                /// @note Not in a menu that pauses the game or takes text: the console, a name being typed.
                auto* ui = RE::UI::GetSingleton();
                if (!m_key || !ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::Console::MENU_NAME)) return RE::BSEventNotifyControl::kContinue;
                for (RE::InputEvent* e = a_event ? *a_event : nullptr; e; e = e->next) {
                    const RE::ButtonEvent* b = e->AsButtonEvent();
                    if (!b || !b->IsDown() || b->GetDevice() != RE::INPUT_DEVICE::kKeyboard) continue;
                    if (b->GetIDCode() == m_key) m_at.store(Now(), std::memory_order_relaxed);
                    if (m_throwKey && b->GetIDCode() == m_throwKey) m_throwAt.store(Now(), std::memory_order_relaxed);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool>   m_registered{ false };
            std::atomic<double> m_at{ -1.0 }, m_throwAt{ -1.0 };
            std::uint32_t     m_key = 0, m_throwKey = 0;
        };

        /// @brief Whirlwind Sprint, cast by the player: logged only. Its spells are VoiceWhirlwindSprint1..3 (re-shouts.md); the pull is
        ///        decided where the dash's graph event is held back (TakesShout), so a shout with no hold in reach stays vanilla's.
        class ShoutCast final : public RE::BSTEventSink<RE::TESSpellCastEvent> {
        public:
            static ShoutCast& Get()
            {
                static ShoutCast c;
                return c;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* events   = RE::ScriptEventSourceHolder::GetSingleton();
                bool  expected = false;
                if (events && m_registered.compare_exchange_strong(expected, true)) events->AddEventSink<RE::TESSpellCastEvent>(this);
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* e, RE::BSTEventSource<RE::TESSpellCastEvent>*) override
            {
                if (!e || !e->object || !e->object->IsPlayerRef()) return RE::BSEventNotifyControl::kContinue;
                /// @note Skyrim.esm's VoiceWhirlwindSprint1, 2 and 3.
                static const RE::FormID kWords[] = { 0x0002F7BE, 0x0002F7BF, 0x0002F7C0 };
                for (int i = 0; i < 3; ++i)
                    if (e->spell == kWords[i]) LOG_INFO("dragon: Whirlwind Sprint, word {}", i + 1);
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool> m_registered{ false };
        };

        /// @brief A save loaded ends a throw going on: the game clock stands still behind the loading screen, so the loaded game would carry it.
        class LoadEnds final : public RE::BSTEventSink<RE::TESLoadGameEvent> {
        public:
            static LoadEnds& Get()
            {
                static LoadEnds l;
                return l;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* events   = RE::ScriptEventSourceHolder::GetSingleton();
                bool  expected = false;
                if (events && m_registered.compare_exchange_strong(expected, true)) events->AddEventSink<RE::TESLoadGameEvent>(this);
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::TESLoadGameEvent*, RE::BSTEventSource<RE::TESLoadGameEvent>*) override
            {
                EndThrow("a save was loaded");
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool> m_registered{ false };
        };

        /// @brief The .nif of the body `actor` is drawn with, under meshes, and where that came from (for the log).
        /// @note  First what it wears now: the biped's body object, its part model, else its addon's for its sex. Vanilla's dragon script
        ///        equips the snow, tundra, forest and boss bodies as armor (SkinDragonTundra ...), and a mod replaces those, so the race's
        ///        skin is not what is seen (the user's GoT Dragons). Then the base's skin, the race's, and dragon.nif last.
        std::string BodyPath(RE::Actor& actor, const char*& source)
        {
            const auto model = [](const char* m) { return m && *m ? std::string(m) : std::string(); };
            std::string path;
            const int   sex = actor.GetActorBase() ? static_cast<int>(actor.GetActorBase()->GetSex()) & 1 : 0;
            if (const auto& biped = actor.GetBiped(false)) {
                const RE::BIPOBJECT& body = biped->objects[RE::BIPED_OBJECTS::kBody];
                if (body.part) path = model(body.part->GetModel()), source = "the body it wears";
                if (path.empty() && body.addon) path = model(body.addon->bipedModels[sex].GetModel()), source = "the body addon it wears";
            }
            const auto fromSkin = [&](RE::TESObjectARMO* skin, const char* where) {
                if (!path.empty() || !skin) return;
                /// @note The addon for her race's body, as the game picks it: a skin's first addon may be another body (the generic Dragon's
                ///       base skin gave Underskin.nif, not what is drawn).
                if (auto* race = actor.GetRace()) {
                    RE::TESObjectARMA* addon = skin->GetArmorAddonByMask(race, RE::BGSBipedObjectForm::BipedObjectSlot::kBody);
                    if (!addon) addon = skin->GetArmorAddon(race);
                    if (addon && !(path = model(addon->bipedModels[sex].GetModel())).empty()) {
                        source = where;
                        return;
                    }
                }
                for (auto* addon : skin->armorAddons)
                    if (addon && !(path = model(addon->bipedModels[sex].GetModel())).empty()) {
                        source = where;
                        return;
                    }
            };
            auto* base = actor.GetActorBase();
            fromSkin(base ? base->skin : nullptr, "its base's skin");
            fromSkin(actor.GetRace() ? actor.GetRace()->skin : nullptr, "its race's skin");
            if (path.empty()) path = "Actors\\Dragon\\Character Assets\\Dragon.nif", source = "none named: dragon.nif";
            return "meshes\\" + path;
        }

        /// @brief Her strikes at the dragon she rides (the user's "Shadow of the Colossus moment": wanted, dragon-takedown.md, "Striking the
        ///        dragon while riding it"): logged only, never steered. Her attack events while she is on it, and every hit it takes from her,
        ///        with the hold she has. Which way the game finds the hit (its melee pick, or Precision's bodies) the next flight's log shows.
        std::optional<lc::ClimbHold> HoldNow(const State& s, int id);

        void LogStrike(const char* what, float health)
        {
            State&           s = S();
            std::scoped_lock lock(s.lock);
            static float     last  = -1.0f;
            const int        hold  = s.hold;
            const auto       h     = HoldNow(s, hold);
            const char*      bone  = hold >= 0 && s.holds && hold < static_cast<int>(s.holds->holds.size()) ? s.holds->bones[s.holds->holds[hold].bone].c_str() : "-";
            std::string line = std::format("dragon: strike: {} on hold {} '{}'", what, hold, bone);
            if (h) line += std::format(" (at {:.0f}, {:.0f}, {:.0f})", h->at.x, h->at.y, h->at.z);
            if (health >= 0.0f) line += std::format("; its health {:.0f}", health);
            if (health >= 0.0f && last >= 0.0f) line += std::format(", {:+.0f} since the last hit", health - last);
            LOG_INFO("{}", line);
            if (health >= 0.0f) last = health;
        }

        class Strikes final : public RE::BSTEventSink<RE::BSAnimationGraphEvent>, public RE::BSTEventSink<RE::TESHitEvent> {
        public:
            static Strikes& Get()
            {
                static Strikes k;
                return k;
            }
            /// @brief Listens on the player's graph, again whenever it is rebuilt, and on the hits. @pre The game thread.
            void Attach(RE::PlayerCharacter& player)
            {
                if (!m_hits) {
                    if (auto* events = RE::ScriptEventSourceHolder::GetSingleton())
                        events->AddEventSink<RE::TESHitEvent>(this), m_hits = true;
                }
                RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
                if (!player.GetAnimationGraphManager(manager) || !manager || manager.get() == m_graph) return;
                player.RemoveAnimationGraphEventSink(this);
                if (player.AddAnimationGraphEventSink(this)) m_graph = manager.get();
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* e, RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
            {
                if (!On() || !e || !e->tag.c_str()) return RE::BSEventNotifyControl::kContinue;
                const std::string_view tag = e->tag.c_str();
                if (tag.find("weapon") != std::string_view::npos || tag.find("ttack") != std::string_view::npos)
                    LogStrike(std::format("her graph's {}", tag).c_str(), -1.0f);
                return RE::BSEventNotifyControl::kContinue;
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* e, RE::BSTEventSource<RE::TESHitEvent>*) override
            {
                if (!On() || !e || !e->cause || !e->cause->IsPlayerRef() || !e->target) return RE::BSEventNotifyControl::kContinue;
                auto* target = e->target->As<RE::Actor>();
                if (!target) return RE::BSEventNotifyControl::kContinue;
                {
                    State&           s = S();
                    std::scoped_lock lock(s.lock);
                    const auto       on = s.dragon.get();
                    if (!on || on.get() != target) return RE::BSEventNotifyControl::kContinue;
                }
                const auto* source = RE::TESForm::LookupByID(e->source);
                LogStrike(std::format("a hit by {:08X} '{}' (flags {:#x})", e->source, source ? source->GetName() : "", static_cast<std::uint32_t>(e->flags.underlying())).c_str(),
                          target->AsActorValueOwner()->GetActorValue(RE::ActorValue::kHealth));
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            bool        m_hits  = false;
            const void* m_graph = nullptr;
        };

        /// @brief On the game thread: the nearest living dragon within kNear of the player.
        void Scan()
        {
            std::optional<Seen> best;
            auto*               player = RE::PlayerCharacter::GetSingleton();
            auto*               lists  = RE::ProcessLists::GetSingleton();
            if (player) Strikes::Get().Attach(*player);
            static auto*        key    = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ActorTypeDragon");
            if (player && lists && key) {
                const RE::NiPoint3 at = player->GetPosition();
                for (const RE::ActorHandle& handle : lists->highActorHandles) {
                    const auto actor = handle.get();
                    if (!actor || actor->IsDead() || !actor->Get3D() || !actor->HasKeyword(key)) continue;
                    const float d = actor->GetPosition().GetDistance(at);
                    if (d < kNear && (!best || d < best->distance)) {
                        const char* source = "";
                        std::string path = BodyPath(*actor, source);
                        best             = Seen{ handle, std::move(path), source, d };
                    }
                }
            }
            State& s   = S();
            bool   known = true;
            {
                std::scoped_lock lock(s.lock);
                if (best && (!s.seen || s.seen->dragon != best->dragon || s.seen->path != best->path))
                    LOG_INFO("dragon: {} is drawn with '{}' ({})", best->dragon.get() ? best->dragon.get()->GetDisplayFullName() : "?", best->path, best->source);
                if (best) known = s.models.contains(best->path);
                /// @note A dragon no longer near, and she isn't on it: its 3D is let go of here, on the game thread.
                if (!s.on && s.root && (!best || best->dragon != s.dragon)) {
                    s.root.reset(), s.bones.clear(), s.pose.clear(), s.posePrev.clear(), s.holds.reset(), s.dragon = {};
                    LOG_INFO("dragon: let go of the last one");
                }
                if (known) {
                    s.seen = best;
                    return;
                }
            }
            {
                const std::string path = best->path;
                /// @note Read here, on the game thread, the way the game reads a file, and without the lock: the physics step waits on it.
                std::vector<std::byte> bytes;
                RE::BSResourceNiBinaryStream stream(path);
                if (stream.good()) {
                    char chunk[65536];
                    for (;;) {
                        const std::uint32_t before = stream.tell();
                        stream.read(chunk, sizeof(chunk));
                        const std::uint32_t got = stream.tell() - before;
                        bytes.insert(bytes.end(), reinterpret_cast<const std::byte*>(chunk), reinterpret_cast<const std::byte*>(chunk) + got);
                        if (got < sizeof(chunk)) break;
                    }
                }
                LOG_INFO("dragon: {} is {:.0f} away; its body '{}' is {} bytes", best->dragon.get() ? best->dragon.get()->GetDisplayFullName() : "?", best->distance, path, bytes.size());
                auto holds = std::async(std::launch::async, [path, bytes = std::move(bytes)]() -> Body {
                                           if (bytes.empty()) return {};
                                           try {
                                           lc::SkinMesh mesh;
                                           std::string  error;
                                           if (!lc::SkinMeshFromNif(bytes, mesh, &error)) {
                                               LOG_WARN("dragon: '{}' gave no skin: {}", path, error);
                                               return {};
                                           }
                                           auto holds = std::make_shared<lc::SkinHolds>(lc::FindSkinHolds(mesh));
                                           LOG_INFO("dragon: '{}': {} points, {} bones, {} holds; its points centre {:.0f} from their bones (a few hundred: the holds are off the body)", path,
                                                    mesh.points.size(), holds->bones.size(), holds->holds.size(), lc::SkinBoneSpread(mesh));
                                           Body body{ holds, nullptr };
                                           try {
                                               std::vector<lc::SkinSpot> spots;
                                               spots.reserve(holds->holds.size());
                                               for (const auto& h : holds->holds) spots.push_back({ h.bone, h.at, h.skin });
                                               body.under = std::make_shared<const lc::SkinUnder>(
                                                   lc::SkinSurface{ mesh.points, mesh.bones, mesh.weights, mesh.triangles, mesh.skinToBone }, spots);
                                           } catch (const std::exception& e) {
                                               LOG_WARN("dragon: '{}': no skin near its holds ({}): she lies on their own planes", path, e.what());
                                           }
                                           return body;
                                           } catch (const std::exception& e) {
                                               LOG_WARN("dragon: '{}' failed: {}", path, e.what());
                                           } catch (...) {
                                               LOG_WARN("dragon: '{}' failed", path);
                                           }
                                           return {};
                                       }).share();
                std::scoped_lock lock(s.lock);
                s.models[path].holds = std::move(holds);
                s.seen               = best;
            }
        }

        /// @brief Takes `s.seen`'s dragon as the one: its 3D, its holds once found, its bones by name. @pre The lock is held.
        bool Bind(State& s)
        {
            if (s.on) {
                const auto on = s.dragon.get();
                return on && s.root && on->Get3D() == s.root.get();
            }
            if (!s.seen) return false;
            const auto actor = s.seen->dragon.get();
            if (!actor) return false;
            auto* root = actor->Get3D();
            auto  m    = s.models.find(s.seen->path);
            if (!root || m == s.models.end() || !m->second.holds.valid() ||
                m->second.holds.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return false;
            const Body& body  = m->second.holds.get();
            const auto  holds = body.holds;
            if (!holds || holds->holds.empty()) return false;
            if (s.dragon == s.seen->dragon && s.root.get() == root && s.holds == holds) return true;
            if (s.root)
                platform::thread::OnGameThread([old = std::move(s.root), bones = std::move(s.bones)]() mutable {
                    bones.clear();
                    old.reset();
                });
            s.bones.clear();
            s.dragon = s.seen->dragon, s.root.reset(root), s.holds = holds, s.under = body.under;
            s.bones.assign(holds->bones.size(), RE::NiPointer<RE::NiAVObject>{});
            int missing = 0;
            for (std::size_t i = 0; i < holds->bones.size(); ++i)
                if (s.bones[i].reset(root->GetObjectByName(holds->bones[i].c_str())), !s.bones[i]) ++missing;
            s.pose.clear(), s.posePrev.clear(), s.poseAt = s.posePrevAt = -1.0;
            s.headBone = s.spineBone = -1;
            for (int i = 0; i < static_cast<int>(holds->bones.size()); ++i) {
                if (holds->bones[i] == "NPC Head") s.headBone = i;
                if (holds->bones[i] == "NPC Spine2") s.spineBone = i;
            }
            LOG_INFO("dragon: bound, {} holds on {} bones ({} not in its 3D)", holds->holds.size(), holds->bones.size(), missing);
            return true;
        }

        /// @brief Reads the bones' drawn pose; when it has moved since the last read, the last one becomes the one before. @pre The lock is held.
        void ReadPose(State& s)
        {
            std::vector<hp::Transform> now(s.bones.size());
            for (std::size_t i = 0; i < s.bones.size(); ++i) {
                /// @note A bone her 3D lacks stands where its root is, not at the world's origin: a hold blends all its point's bones
                ///       (PlaceSkinHold), and one at the origin would drag it across the world.
                const RE::NiAVObject* bone = s.bones[i] ? s.bones[i].get() : s.root.get();
                if (!bone) continue;
                const RE::NiTransform& w = bone->world;
                now[i]                   = { { w.translate.x, w.translate.y, w.translate.z }, QuatOf(w.rotate), w.scale };
            }
            const double t = Now();
            if (s.pose.empty()) {
                s.pose = s.posePrev = now, s.poseAt = s.posePrevAt = t;
                return;
            }
            bool moved = false;
            for (std::size_t i = 0; i < now.size() && !moved; ++i) moved = !(now[i] == s.pose[i]);
            if (!moved) return;
            s.posePrev = std::move(s.pose), s.posePrevAt = s.poseAt;
            s.pose = std::move(now), s.poseAt = t;
            s.frame = std::clamp(static_cast<float>(s.poseAt - s.posePrevAt), 1.0f / 240.0f, 0.1f);
        }

        /// @brief Hold `i` now, led on by its own velocity for `lead` seconds; `velocity` is that velocity. @pre The lock is held.
        lc::SkinHoldNow Lead(const State& s, int i, float lead, hp::Vec3& velocity)
        {
            const lc::SkinHoldNow now  = lc::PlaceSkinHold(s.holds->holds[i], s.pose);
            const lc::SkinHoldNow prev = lc::PlaceSkinHold(s.holds->holds[i], s.posePrev);
            velocity                   = Mul(Sub(now.at, prev.at), 1.0f / s.frame);
            lc::SkinHoldNow led        = now;
            led.at                     = Add(now.at, Mul(velocity, lead));
            return led;
        }

        /// @brief The collision group of `actor`'s controller (the upper 16 bits of its filter info), 0 when it has none to read.
        std::uint32_t GroupOf(RE::Actor& actor)
        {
            auto* ctrl = reinterpret_cast<::bhkCharacterController*>(actor.GetCharController());
            if (!ctrl || !IsProxy(*ctrl)) return 0;
            const Hull hull = GetHull(*ctrl);
            return hull.collidable ? hull.collidable->getCollisionFilterInfo() >> 16 : 0;
        }

        /// @brief She is on the dragon (or on her way), or off it: her capsule ignores characters, and her contacts with the dragon's group
        ///        are dropped from now (CharDragonContacts.cpp) till she is clear of it after she is off.
        void Collide(::bhkCharacterController& c, State& s, bool on)
        {
            if (on) s.hadNoCollide = (c.m_flags & kNoCharacterCollisions) != 0, c.m_flags |= kNoCharacterCollisions;
            else if (!s.hadNoCollide) c.m_flags &= ~kNoCharacterCollisions;
            if (on) {
                EndThrow("she has a hold again");
                const auto          dragon = s.dragon.get();
                const std::uint32_t group  = dragon ? GroupOf(*dragon) : 0;
                g_clearCalls.store(0), g_droppedCount.store(0), g_group.store(group);
                if (group) LOG_INFO("dragon: her contacts with {} (collision group {}) are dropped while she is on it", dragon->GetDisplayFullName(), group);
                else LOG_INFO("dragon: its collision group can't be read; her contacts with it stay");
            } else
                g_clearBy.store(Now() + kClearFor);
        }

        /// @brief The hold `id` in this step, for the climb; none for a hold on a bone her 3D lacks. @pre The lock is held.
        std::optional<lc::ClimbHold> HoldNow(const State& s, int id)
        {
            if (!s.holds || id < 0 || id >= static_cast<int>(s.holds->holds.size())) return std::nullopt;
            const int bone = s.holds->holds[id].bone;
            if (bone < 0 || bone >= static_cast<int>(s.bones.size()) || !s.bones[bone] || bone >= static_cast<int>(s.pose.size())) return std::nullopt;
            hp::Vec3              v;
            const lc::SkinHoldNow h = Lead(s, id, s.frame, v);
            /// @note The spine's way to the head where the hold is near the spine (moves' crawl: her head goes that way); moves tests the facing.
            const lc::SkinSpinePlace spine = lc::SpinePlace(*s.holds, s.pose, h);
            return lc::ClimbHold{ h.at, h.skin, s.pose[bone].rotation, v, spine.off <= lc::SkinHoldTunables{}.spineNear ? spine.ahead : hp::Vec3{} };
        }

        /// @brief `slot` to `to`, the one it held let go of on the game thread: it may be the last hold on a dragon's 3D.
        void SetShown(RE::NiPointer<RE::NiAVObject>& slot, RE::NiAVObject* to)
        {
            if (slot.get() == to) return;
            if (slot) platform::thread::OnGameThread([old = std::move(slot)]() mutable { old.reset(); });
            slot.reset(to);
        }

        /// @brief The bone of the hold she has or goes to, and the part of the dragon ahead of her for the camera: the head while she is on its
        ///        back (the neck and head ahead), its spine while she is on a flank. On its back is traversal's one answer to it
        ///        (SpinePlace's crawl). @pre The lock and shownLock are held.
        void ShowBones(State& s, int hold)
        {
            RE::NiAVObject* on = nullptr;
            RE::NiAVObject* ahead = nullptr;
            int             want  = -1;
            const auto      bone_ = [&](int i) { return i >= 0 && i < static_cast<int>(s.bones.size()) ? s.bones[i].get() : nullptr; };
            if (s.holds && hold >= 0 && hold < static_cast<int>(s.holds->holds.size())) {
                const int bone = s.holds->holds[hold].bone;
                on             = bone_(bone);
                const lc::SkinHoldNow placed = s.pose.empty() ? lc::SkinHoldNow{} : lc::PlaceSkinHold(s.holds->holds[hold], s.pose);
                const lc::SkinSpinePlace place = s.pose.empty() ? lc::SkinSpinePlace{} : lc::SpinePlace(*s.holds, s.pose, placed);
                const bool back = place.crawl;
                const int  pick = back ? s.headBone : s.spineBone;
                ahead           = bone_(pick);
                /// @note The camera's goal: near the spine's line the head (at the head, with a margin out, on along the neck); off it, on
                ///       a flank, a leg, a wing, the spine. By her place, not by which way the skin faces (`crawl`): a steep climb or a bank
                ///       turns its back away from up, and the top of a wing or a thigh faces up (the review). `off` is 0 with no spine found.
                /// @note A hold on the head's own bone counts as on the line, however far out (a horn, the jaw, the snout): else the view
                ///       turned back to the body from it.
                const bool line = (place.along >= 0.0f && place.off <= lc::SkinHoldTunables{}.spineNear) || (bone >= 0 && bone == s.headBone);
                want            = static_cast<int>(dragon::Goal::Spine);
                if (line) {
                    const bool  head = s.headBone >= 0 && s.headBone < static_cast<int>(s.pose.size());
                    const float near_ = head ? Len(Sub(placed.at, s.pose[s.headBone].position)) : 1.0e9f;
                    const float atHead = s.goal == static_cast<int>(dragon::Goal::Forward) ? kAtHeadOut : kAtHead;
                    want = static_cast<int>(near_ < atHead ? dragon::Goal::Forward : dragon::Goal::Head);
                }
            }
            SetShown(s.shownOnBone, on);
            SetShown(s.shownAhead, ahead ? ahead : on);
            SetShown(s.shownBody, s.root.get());
            SetShown(s.shownHead, bone_(s.headBone));
            SetShown(s.shownSpine, bone_(s.spineBone));
            if (want < 0) return;
            const double now = Now();
            if (want != s.goalWant) s.goalWant = want, s.goalWantAt = now;
            if (want != s.goal && (s.goal < 0 || now - s.goalWantAt >= kGoalMargin)) {
                static constexpr const char* kNames[] = { "the spine", "the head", "on along the neck" };
                LOG_INFO("dragon: the camera faces {} (was {}), from hold {} on '{}'", kNames[want], s.goal >= 0 ? kNames[s.goal] : "nothing", hold,
                         s.holds->bones[s.holds->holds[hold].bone]);
                s.goal = want;
            }
        }

        /// @brief What the frame and the graph read of the climb this step. @pre The lock is held.
        void Show(State& s, const lc::HoldClimbOut& o, bool on)
        {
            std::scoped_lock shown(s.shownLock);
            s.shownOn = on, s.tilt = o.tilt, s.hands = o.hands, s.heading = o.heading, s.shownAt = Now();
            ShowBones(s, o.on >= 0 ? o.on : s.target);
        }

        /// @brief Off it and past the tail: nothing of the climb is shown any more. @pre The lock is held.
        void Hide(State& s)
        {
            std::scoped_lock shown(s.shownLock);
            if (!s.shownOn) return;
            s.shownOn = false, s.tilt = {}, s.hands = {}, s.goal = s.goalWant = -1;
            SetShown(s.shownOnBone, nullptr), SetShown(s.shownAhead, nullptr);
            SetShown(s.shownBody, nullptr), SetShown(s.shownHead, nullptr), SetShown(s.shownSpine, nullptr);
        }

        /// @brief settings `[Dragon] fPullRange`: how near a dragon has to be for Whirlwind Sprint to pull her onto it; half a cell by default.
        float PullRange()
        {
            static const float range = std::strtof(core::debug::Value("Dragon", "fPullRange", "2048").c_str(), nullptr);
            return range;
        }

        platform::physics::QueryTag kDragonTag{ "char.dragon" };
        /// @brief How far under a hold her hanging body needs room (units): her hands to below her feet.
        constexpr float kRoomUnder = 160.0f;

        /// @brief The climb's words to the graph, on the game thread in the order they came: every variable, then the events.
        void Tell(lc::SeqOut words)
        {
            if (words.sets.empty() && words.events.empty()) return;
            platform::thread::OnGameThread([words = std::move(words)] {
                RE::Actor* player = RE::PlayerCharacter::GetSingleton();
                if (!player) return;
                for (const auto& [variable, value] : words.sets) {
                    if (const auto* f = std::get_if<float>(&value)) SetGraphFloat(player, variable, *f);
                    else if (const auto* i = std::get_if<std::int32_t>(&value)) SetGraphInt(player, variable, *i);
                    else if (const auto* b = std::get_if<bool>(&value)) SetGraphBool(player, variable, *b);
                    else if (const auto* v = std::get_if<std::array<float, 4>>(&value)) SetGraphPoint(player, variable, RE::NiPoint3{ (*v)[0], (*v)[1], (*v)[2] });
                }
                platform::physics::GameGraph graph(player);
                for (const auto& e : words.events) graph.SendEvent(e);
                static int lines = 0;
                if (!words.events.empty() && lines++ < 400) LOG_INFO("dragon: told the graph {}", words.events.front());
            });
        }

    }  // namespace

    bool On() { return g_on.load(std::memory_order_relaxed); }

    void Lose(::bhkCharacterController& c, const char* why)
    {
        if (!On()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.on) return;
        if (s.climb) {
            s.climb->Cancel();
            const lc::HoldClimbOut done = s.climb->Update({ .now = s.clock, .dt = 0.0f });
            Show(s, done, true);
            Tell(done.graph);
        }
        s.on = false, s.putting = false, s.throwAsked = false, s.freedAt = s.clock, g_on.store(false), Collide(c, s, false);
        LOG_INFO("dragon: she loses her hold: {}", why);
    }

    std::uint32_t DropGroup() { return g_group.load(std::memory_order_relaxed); }

    void Hold(const char* who)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.claimBy = who ? who : "?", s.claimAt = s.clock;
    }

    bool Throw(const char* who, const hky::physics::Vec3& push)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.on) return false;
        s.throwAsked = true, s.throwBy = who ? who : "?", s.throwPush = push;
        return true;
    }

    bool Thrown() { return ThrowGoesOn() && input::GameClock() < g_throwSteer.load(); }

    bool ThrownFall(float& drop)
    {
        if (!ThrowGoesOn()) return false;
        g_throwSeen.store(input::GameClock());
        drop = 0.0f;
        return true;
    }

    void Caught()
    {
        if (g_thrown.load(std::memory_order_relaxed)) EndThrow("she caught a ledge");
    }

    void Landed()
    {
        if (!ThrowGoesOn() || !EndThrow("she landed")) return;
        /// @note The landing's own cost, on the game thread: a little, never her last health.
        platform::thread::OnGameThread([] {
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* values = player ? player->AsActorValueOwner() : nullptr;
            if (!values || player->IsDead()) return;
            const float health = values->GetActorValue(RE::ActorValue::kHealth);
            const float hurt   = (std::min)(kThrowHurt, health - 1.0f);
            if (hurt > 0.0f) values->DamageActorValue(RE::ActorValue::kHealth, hurt);
            LOG_INFO("dragon: the throw's landing costs her {:.0f} of {:.0f} health", (std::max)(hurt, 0.0f), health);
        });
    }

    void Dropped(int contacts)
    {
        g_droppedCount.fetch_add(static_cast<std::uint64_t>((std::max)(contacts, 0)), std::memory_order_relaxed);
        if (On()) return;
        const int clear = contacts > 0 ? (g_clearCalls.store(0), 0) : g_clearCalls.fetch_add(1) + 1;
        if (clear < kClearCalls && Now() < g_clearBy.load()) return;
        if (const std::uint32_t was = g_group.exchange(0); was != 0)
            LOG_INFO("dragon: her contacts with the dragon are back ({}; {} dropped)", clear >= kClearCalls ? "clear of it" : "after the time limit",
                     g_droppedCount.exchange(0));
    }

    namespace {
        /// @brief Her room test under a hold (traversal's SkinRoom), for a hull: one ray down kRoomUnder against the scenery, people left
        ///        out, so the dragon's own bodies are never in the way of it. Empty without the hull's world. @pre `world` and `scenery`
        ///        outlive it.
        lc::SkinRoom RoomFor(const platform::physics::GameWorld& world, const hp::QueryFilter& scenery, bool valid)
        {
            if (!valid) return {};
            return [&world, &scenery](const hp::Vec3& at) {
                return !world.CastRay({ at.x, at.y, at.z + kRoomAbove }, { at.x, at.y, at.z - kRoomUnder }, scenery).has_value();
            };
        }

        /// @brief Traversal's cheapest hold for Whirlwind Sprint's `word` from her hands and speed, the pose as last read. @pre The lock is held.
        lc::SkinWarp WarpFor(const State& s, int word, const hp::Vec3& hands, const hp::Vec3& velocity, const lc::SkinRoom& room)
        {
            static constexpr float kPullTime[] = { 0.5f, 0.7f, 0.9f };
            lc::SkinWarpAsk w;
            w.pose = s.pose, w.posePrev = s.posePrev, w.dt = s.frame;
            w.hands = hands, w.velocity = velocity;
            w.seconds = kPullTime[std::clamp(word, 0, 2)], w.range = PullRange();
            w.room = room;
            return lc::WarpSkinHold(*s.holds, w);
        }
    }  // namespace

    bool TakesShout(const char* name)
    {
        /// @note The idle tree's dash events by word (re-shouts.md): the first word sends Medium, the second Long, the third Longest.
        static const RE::BSFixedString kDash[] = { "ShoutSprintMediumStart", "ShoutSprintLongStart", "ShoutSprintLongestStart" };
        int word = -1;
        for (int i = 0; i < 3; ++i)
            if (kDash[i].c_str() == name) word = i;
        if (word < 0) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        auto*            player = RE::PlayerCharacter::GetSingleton();
        const auto       dragon = s.seen ? s.seen->dragon.get() : RE::NiPointer<RE::Actor>{};
        /// @note The holds and pose are s.dragon's till the next Bind: only for the one seen is the hold the right dragon's.
        if (s.on || !player || !dragon || !s.holds || s.pose.empty() || s.dragon != s.seen->dragon ||
            dragon->GetPosition().GetDistance(player->GetPosition()) > PullRange())
            return false;
        /// @note Decided here, before the dash is held back: with no hold in reach the shout stays vanilla's (the user's), not spent for nothing.
        auto* ctrl = reinterpret_cast<::bhkCharacterController*>(player->GetCharController());
        if (!ctrl || !IsProxy(*ctrl)) return false;
        const Hull                         hull = GetHull(*ctrl);
        const platform::physics::GameWorld world(hull.world, kDragonTag);
        const hp::QueryFilter              scenery = hull.collidable ? SceneryFilter(*hull.collidable) : hp::QueryFilter{};
        const lc::SkinRoom                 room    = RoomFor(world, scenery, hull.valid && hull.world && hull.collidable);
        ::hkVector4                        v;
        ctrl->GetLinearVelocityImpl(v);
        const RE::NiPoint3   at = player->GetPosition();
        const lc::SkinWarp   r  = WarpFor(s, word, { at.x, at.y, at.z + kHands }, { v(0) * k, v(1) * k, v(2) * k }, room);
        if (r.hold < 0) {
            LOG_INFO("dragon: Whirlwind Sprint ({}), but none of its {} holds can be reached from here: vanilla's dash", name, s.holds->holds.size());
            return false;
        }
        s.pullWord = word, s.pullHold = r.hold, s.pullSeconds = r.seconds, s.pullAt = Now(), s.pullDragon = s.dragon;
        s.stopUntil = Now() + 1.5, s.stopNext = Now() + kStopEvery;
        LOG_INFO("dragon: Whirlwind Sprint's dash ({}) is the pull onto the dragon, not vanilla's: word {} to hold {} in {:.2f} s (cost {:.2f}), coming in along ({:.2f}, {:.2f}, {:.2f})",
                 name, word + 1, r.hold, r.seconds, r.cost, r.side.x, r.side.y, r.side.z);
        /// @note The shout state is left only by shoutStop, which the dash clip would have sent at its end: without it her graph stays
        ///       there, beside walking and the moves, and no climbing clip shows (moves). Sent after this send, on the game thread.
        platform::thread::OnGameThread([] {
            if (auto* player = RE::PlayerCharacter::GetSingleton()) platform::physics::GameGraph(player).SendEvent("shoutStop");
        });
        return true;
    }

    bool Framing(Frame& out)
    {
        State&           s = S();
        std::scoped_lock lock(s.shownLock);
        if (!s.shownOn || !s.shownOnBone || !s.shownAhead) return false;
        /// @note Only while her step shows it: when the step stops running with her on (a ragdoll, a death), the camera eases out by itself.
        out.on = s.shownOnBone, out.ahead = s.shownAhead, out.holds = On() && Now() - s.shownAt < 0.25;
        out.body = s.shownBody, out.head = s.shownHead, out.spine = s.shownSpine;
        out.goal = s.goal >= 0 ? static_cast<Goal>(s.goal) : Goal::None;
        return true;
    }

    bool Heading(float& heading)
    {
        if (!On()) return false;
        State&           s = S();
        std::scoped_lock lock(s.shownLock);
        heading = s.heading;
        return true;
    }

    hky::physics::Quat Tilt()
    {
        State&           s = S();
        std::scoped_lock lock(s.shownLock);
        return s.tilt;
    }

    bool Hands(std::array<hky::locomotion::HandAnswer, 2>& out)
    {
        State&           s = S();
        std::scoped_lock lock(s.shownLock);
        if (!s.shownOn) return false;
        out = s.hands;
        return true;
    }

    Out Step(::bhkCharacterController& c, const Hull& hull, const hp::Vec3& velocity, bool falling, float dt)
    {
        State& s = S();
        AttachKey::Get().Register();
        ShoutCast::Get().Register();
        LoadEnds::Get().Register();
        {
            /// @note The look for a dragon runs on the game thread, every kScanEvery: the process lists are its.
            const double now = Now();
            bool         idle = false;
            {
                std::scoped_lock lock(s.lock);
                idle = now - s.scannedAt >= kScanEvery && !s.scanning.load();
                if (idle) s.scannedAt = now, s.scanning.store(true);
            }
            if (idle && !platform::thread::OnGameThread([] {
                    Scan();
                    S().scanning.store(false);
                }))
                s.scanning.store(false);
        }
        std::scoped_lock lock(s.lock);
        if (const double now = Now(); now < s.stopUntil && now >= s.stopNext) {
            s.stopNext = now + kStopEvery;
            motion::Playing p;
            const bool      moves = motion::PlayingOf(RE::PlayerCharacter::GetSingleton()->GetFormID(), p) && p.traversal;
            if (moves) s.stopUntil = -1.0;
            else
                platform::thread::OnGameThread([] {
                    if (auto* player = RE::PlayerCharacter::GetSingleton()) platform::physics::GameGraph(player).SendEvent("shoutStop");
                });
        }
        const bool          attach = AttachKey::Get().Take();
        if (AttachKey::Get().TakeThrow() && core::debug::On("tools.dragon-throw")) {
            if (s.on) s.throwAsked = true, s.throwBy = "the throw key", s.throwPush = {};
            else LOG_INFO("dragon: the throw key, but she is on no dragon");
        }
        /// @note The scene's hold, claimed anew every step: one not renewed lapses, and she is an ordinary climber again.
        const bool held = s.on && s.claimAt >= 0.0 && s.clock - s.claimAt <= kClaimLapse;
        if (s.claimed != held) {
            if (held) LOG_INFO("dragon: {} holds her on", s.claimBy);
            else LOG_INFO("dragon: {}'s hold on her {}", s.claimBy, s.on ? "lapsed: she climbs as she likes again" : "ends: she is off");
            s.claimed = held;
        }
        /// @brief The pull TakesShout decided, taken once within 0.3 s of it.
        const int word = s.pullAt >= 0.0 && Now() - s.pullAt <= 0.3 ? s.pullWord : -1;
        s.pullAt       = -1.0;
        const std::uint32_t jumps = hang::JumpPresses(), sneaks = hang::SneakPresses();
        const bool          jump = jumps != std::exchange(s.jumps, jumps), sneak = sneaks != std::exchange(s.sneaks, sneaks);
        s.clock += dt;
        const bool tail = s.climb && !s.on && s.clock - s.freedAt < kTail;
        if (!s.on && !tail) Hide(s);
        if (!s.on && !tail && (!s.seen || !hull.valid)) {
            if (attach) LOG_INFO("dragon: the attach key, but no dragon within {:.0f}", kNear);
            return {};
        }
        if (!Bind(s)) {
            if (attach) LOG_INFO("dragon: the attach key, but its holds aren't found yet");
            if (s.on || tail) {
                if (s.on) s.climb->Cancel();
                lc::HoldClimbAsk last{ .now = s.clock, .dt = dt };
                if (RE::Actor* player = RE::PlayerCharacter::GetSingleton()) last.plays = motion::Plays(player->GetFormID());
                const lc::HoldClimbOut o = s.climb->Update(last);
                Show(s, o, s.clock - s.freedAt < kTail || s.on);
                Tell(o.graph);
            }
            if (s.on) {
                s.on = false, s.throwAsked = false, s.freedAt = s.clock, g_on.store(false), Collide(c, s, false);
                LOG_INFO("dragon: lost it (gone, or its 3D changed); she falls");
                return { Does::Off, velocity };
            }
            return {};
        }
        ReadPose(s);
        /// @note The skin near a hold (moves' SkinUnder), led on by the hold's own lead: else she lies off it by the dragon's speed times a frame.
        if (!s.climb)
            s.climb.emplace([&s](int id) { return HoldNow(s, id); }, lc::HoldClimbTunables{}, [&s](int id, std::vector<hp::Vec3>& points) {
                if (!s.under || !s.holds || id < 0 || id >= static_cast<int>(s.holds->holds.size()) || s.pose.empty()) return;
                s.under->Near(id, s.pose, points);
                hp::Vec3       v;
                const hp::Vec3 led = Sub(Lead(s, id, s.frame, v).at, lc::PlaceSkinHold(s.holds->holds[id], s.pose).at);
                for (hp::Vec3& p : points) p = Add(p, led);
            });

        const hp::Vec3 feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        /// @note Room for her hanging body under a hold (traversal's SkinRoom): one ray down kRoomUnder from it against the scenery, people
        ///       left out, so the dragon's own bodies are never in the way of it (the second try's toe hold, her feet under the floor).
        const platform::physics::GameWorld world(hull.world, kDragonTag);
        const hp::QueryFilter              scenery = hull.collidable ? SceneryFilter(*hull.collidable) : hp::QueryFilter{};
        const lc::SkinRoom                 room    = RoomFor(world, scenery, hull.world && hull.collidable);
        lc::SkinAsk    ask;
        ask.pose = s.pose, ask.posePrev = s.posePrev, ask.dt = s.frame;
        ask.room = room;
        ask.hands = Add(feet, { 0.0f, 0.0f, kHands }), ask.velocity = velocity;
        {
            /// @note With its length, as SkinAsk::stick has it, under a dead zone: a nearly centred or drifting stick moved her by whole
            ///       reaches, left and right in turn, as a full push (the fourth try between the shoulders).
            float      x = 0.0f, y = 0.0f;
            const bool pushing = rail::StickAxes(x, y);
            const float l      = std::hypot(x, y);
            ask.stick          = pushing && l >= kStickDead ? hp::Vec3{ x / (std::max)(l, 1.0f), y / (std::max)(l, 1.0f), 0.0f } : hp::Vec3{};
        }
        lc::HoldClimbAsk a;
        a.now = s.clock, a.dt = dt, a.feet = feet, a.velocity = velocity;
        if (RE::Actor* player = RE::PlayerCharacter::GetSingleton()) {
            a.heading = player->GetAngleZ();
            a.plays   = motion::Plays(player->GetFormID());
            if (motion::Playing p; motion::PlayingOf(player->GetFormID(), p)) a.hands = p.hands;
        }

        bool put = false;
        if (!s.on) {
            if (attach) {
                int   best  = -1;
                float near_ = 1.0e9f;
                for (int i = 0; i < static_cast<int>(s.holds->holds.size()); ++i) {
                    const auto h = HoldNow(s, i);
                    if (!h || h->skin.z < kBack || (room && !room(h->at))) continue;
                    if (const float d = Len(Sub(h->at, feet)); d < near_) near_ = d, best = i;
                }
                if (best < 0) LOG_INFO("dragon: the attach key, but none of its {} holds faces up with room under it", s.holds->holds.size());
                else a.order = lc::ClimbOrder::Put, a.to = best, put = true;
            } else if (word >= 0 && s.pullDragon == s.dragon && s.pullHold >= 0 && s.pullHold < static_cast<int>(s.holds->holds.size())) {
                /// @note Whirlwind Sprint pulls her onto it (the user's, 2026-12-24), to the hold TakesShout found as it held the dash back
                ///       (traversal's WarpSkinHold: where it will be then, never a ceiling then, room under it, her way clear of the body), by
                ///       moves' Fly over the word's time. Shortcut: the nearest dragon, not the one nearest the crosshair.
                s.climb->tunables.catches = lc::HoldClimbTunables{}.catches;
                s.climb->tunables.flyLeast = s.climb->tunables.flyMost = (std::max)(s.pullSeconds, 0.5f);   ///< exactly the word's time
                a.order = lc::ClimbOrder::Fly, a.to = s.pullHold;
            } else if (falling && jump && velocity.z < 0.0f) {
                const lc::SkinPick pick = lc::CatchSkinHold(*s.holds, ask);
                LOG_INFO("dragon: Jump falling at ({:.0f}, {:.0f}, {:.0f}), {:.0f} from it: {}", velocity.x, velocity.y, velocity.z, s.seen ? s.seen->distance : 0.0f,
                         pick.hold < 0 ? std::string("no hold in reach") : std::format("hold {} in {:.2f} s at {:.0f}/s", pick.hold, pick.seconds, pick.speed));
                if (pick.hold >= 0 && pick.seconds <= kCatchWithin) {
                    s.climb->tunables.catches = std::clamp(pick.seconds, 0.12f, 0.4f);
                    a.order = lc::ClimbOrder::Catch, a.to = pick.hold;
                }
            }
            if (a.order != lc::ClimbOrder::None) {
                const auto& h = s.holds->holds[a.to];
                LOG_INFO("dragon: {} hold {} on '{}' (in the bone at ({:.1f}, {:.1f}, {:.1f}), size {:.0f}, weight {:.2f}); her feet at ({:.0f}, {:.0f}, {:.0f})",
                         put ? "the attach key puts her on" : word >= 0 ? "the shout takes her to" : "she catches", a.to, s.holds->bones[h.bone], h.at.x, h.at.y, h.at.z, h.size, h.weight, feet.x, feet.y, feet.z);
                s.on = true, s.throwAsked = false, g_on.store(true), Collide(c, s, true);
                s.putting = put, s.putAt = s.clock, s.stuck = 0.0f, s.haveWant = false, s.noRoom = 0.0f, s.noRoomTold = false, s.lastSpeed = 0.0f, s.lastStepAt = -1.0;
            }
        /// @note Her attack is never taken here, nor its events: on a dragon she strikes it while riding (the user's "Shadow of the Colossus
        ///       moment", wanted; dragon-takedown.md, "Striking the dragon while riding it"). Only Jump, Sneak and the stick are the climb's.
        } else if (s.throwAsked) {
            a.order = lc::ClimbOrder::LetGo;
        } else if (!held && (jump || sneak)) {
            a.order = lc::ClimbOrder::LetGo;
        } else if (const auto on = s.climb->Stage() == lc::ClimbStage::Holds && !held && room && s.clock >= s.roomAt ? HoldNow(s, s.hold) : std::nullopt;
                   on && (s.roomAt = s.clock + kRoomEvery, s.noRoom = room(on->at) ? 0.0f : s.noRoom + static_cast<float>(kRoomEvery)) >= kNoRoomFor) {
            /// @note The room under her hold gone for kNoRoomFor without a break (the dragon came down on something): onto the ground under
            ///       her feet if there is one and the hold is slow, else on to the nearest hold in reach that has room; with neither she stays on
            ///       (the stuck check lets her go if something really holds her).
            const bool ground = Len(on->velocity) < kStepOffBelow &&
                                world.CastRay({ feet.x, feet.y, feet.z + 50.0f }, { feet.x, feet.y, feet.z - kStepDown }, scenery).has_value();
            int   best  = -1;
            float near_ = kRoomReach;
            if (!ground)
                for (int i = 0; i < static_cast<int>(s.holds->holds.size()); ++i) {
                    if (i == s.hold) continue;
                    const auto h = HoldNow(s, i);
                    if (!h || h->skin.z < -kCeiling) continue;
                    if (const float d = Len(Sub(h->at, on->at)); d < near_ && room(h->at)) near_ = d, best = i;
                }
            if (ground) {
                a.order = lc::ClimbOrder::LetGo, s.noRoom = 0.0f;
                LOG_INFO("dragon: no room under hold {} for {:.1f} s; she steps off onto the ground", s.hold, kNoRoomFor);
            } else if (best >= 0) {
                a.order = lc::ClimbOrder::Go, a.to = best, s.noRoom = 0.0f, s.noRoomTold = false;
                LOG_INFO("dragon: no room under hold {} for {:.1f} s; on to hold {} on '{}', {:.0f} away", s.hold, kNoRoomFor, best, s.holds->bones[s.holds->holds[best].bone], near_);
            } else if (!std::exchange(s.noRoomTold, true)) {
                LOG_INFO("dragon: no room under hold {}, and no hold near has room: she stays on", s.hold);
            }
        } else if (!held && s.climb->Stage() == lc::ClimbStage::Holds && Len(ask.stick) > 0.0f) {
            ask.on                  = s.hold;
            const lc::SkinPick pick = lc::NextSkinHold(*s.holds, ask);
            if (pick.hold >= 0 && pick.hold != s.hold) {
                a.order = lc::ClimbOrder::Go, a.to = pick.hold, s.noRoom = 0.0f, s.noRoomTold = false;
                const auto from = lc::SpinePlace(*s.holds, s.pose, lc::PlaceSkinHold(s.holds->holds[s.hold], s.pose));
                const auto to   = lc::SpinePlace(*s.holds, s.pose, lc::PlaceSkinHold(s.holds->holds[pick.hold], s.pose));
                LOG_INFO("dragon: on from hold {} to hold {} on '{}', {:.0f} away{}; stick ({:.2f}, {:.2f}) |{:.2f}|; along {:.2f} -> {:.2f}, on the spine {} -> {}", s.hold,
                         pick.hold, s.holds->bones[s.holds->holds[pick.hold].bone], Len(Sub(pick.now.at, ask.hands)), pick.leap ? ", a leap" : "", ask.stick.x,
                         ask.stick.y, Len(ask.stick), from.along, to.along, from.onSpine ? "yes" : "no", to.onSpine ? "yes" : "no");
            }
        }

        /// @note Near a dragon but not on it, and not just off it: the climb isn't asked, so nothing reaches her graph, hands or body.
        if (!s.on && !tail) return {};
        if (a.order != lc::ClimbOrder::None && a.order != lc::ClimbOrder::LetGo) s.target = a.to;
        const lc::HoldClimbOut o = s.climb->Update(a);
        s.hold = o.on;
        Show(s, o, s.on || tail);
        Tell(o.graph);
        if (o.caught || o.arrived) LOG_INFO("dragon: {} hold {}", o.caught ? "caught" : "arrived at", o.on);
        if (!s.on) return {};   // the tail: she comes upright, and the graph hears the end
        if (o.freed || !o.has) {
            Out out{ Does::Off, o.freed ? o.velocity : velocity };
            if (s.throwAsked) {
                /// @note Thrown clear: the hold's own speed and the push; her steering off for kThrowSteerOff, her fall capped till she lands.
                hp::Vec3 push = s.throwPush;
                if (Len(push) <= 0.0f) {
                    const auto   dragon = s.dragon.get();
                    const auto   mid    = dragon ? dragon->GetPosition() : RE::NiPoint3{ feet.x, feet.y, feet.z };
                    const float  dx = feet.x - mid.x, dy = feet.y - mid.y, l = std::hypot(dx, dy);
                    push = { l > 1.0f ? dx / l * kThrowOut : 0.0f, l > 1.0f ? dy / l * kThrowOut : kThrowOut, kThrowUp };
                }
                out.velocity = Add(out.velocity, push);
                const double now = input::GameClock();
                g_throwSteer.store(now + kThrowSteerOff), g_throwEnd.store(now + kThrowLast), g_throwSeen.store(now), g_thrown.store(true);
                LOG_INFO("dragon: {} throws her clear at ({:.0f}, {:.0f}, {:.0f}), the push ({:.0f}, {:.0f}, {:.0f})", s.throwBy, out.velocity.x, out.velocity.y,
                         out.velocity.z, push.x, push.y, push.z);
                s.throwAsked = false;
            } else if (jump) out.velocity = Add(out.velocity, Add(Mul(ask.stick, kJumpOn), { 0.0f, 0.0f, kJumpUp }));
            LOG_INFO("dragon: off hold {} ({}) at ({:.0f}, {:.0f}, {:.0f})", o.on, o.freed ? o.why : "the climb has her no more", out.velocity.x, out.velocity.y, out.velocity.z);
            s.on = false, s.putting = false, s.freedAt = s.clock, g_on.store(false), Collide(c, s, false);
            return out;
        }
        Out out{ Does::Holds, Mul(Sub(o.feet, feet), 1.0f / (std::max)(dt, 1.0e-4f)) };
        {
            /// @note What closes on where the climb has her is at most kCorrect beyond the climb's own velocity for her: held off it (a floor
            ///       under her, the dragon landing on her hold), she presses at that, never at the whole way over one step (the first try:
            ///       20,000 units/s and more into the floor). Then the stuck check lets her go.
            const hp::Vec3 extra = Sub(out.velocity, o.velocity);
            if (const float l = Len(extra); l > kCorrect) out.velocity = Add(o.velocity, Mul(extra, kCorrect / l));
        }
        if (put) {
            /// @note Put at once: moved where the climb has her on the game thread; till her body is there, she only goes with the hold.
            const hp::Vec3 there = o.feet;
            platform::thread::OnGameThread([there] {
                if (auto* player = RE::PlayerCharacter::GetSingleton()) player->SetPosition({ there.x, there.y, there.z + 2.0f }, true);
            });
        }
        if (s.putting) {
            /// @brief Near enough to follow by her own steps (units), and how long the move there may take before she lets go (seconds).
            constexpr float  kThere = 50.0f;
            constexpr double kPutFor = 0.5;
            if (Len(Sub(o.feet, feet)) <= kThere) {
                s.putting = false;
                LOG_INFO("dragon: she is where the key put her");
            } else if (s.clock - s.putAt > kPutFor) {
                LOG_INFO("dragon: the key's move never got her there ({:.0f} off); she lets go", Len(Sub(o.feet, feet)));
                s.climb->Cancel();
                const lc::HoldClimbOut done = s.climb->Update({ .now = s.clock, .dt = dt });
                Show(s, done, true);
                Tell(done.graph);
                s.on = false, s.putting = false, s.freedAt = s.clock, g_on.store(false), Collide(c, s, false);
                return { Does::Off, velocity };
            } else
                out.velocity = o.velocity;
        }
        if (!s.putting) {
            /// @note Flying she goes up to 4,000 units/s, and her body may follow a step or two behind: twice the play then.
            const auto  stage = s.climb->Stage();
            const bool  flying = stage == lc::ClimbStage::Flying || stage == lc::ClimbStage::Catching;
            const float most   = flying ? 2.0f * kStuckOff : kStuckOff;
            /// @note Stuck by what the last step left (her feet against where it asked); a gap by the whole way this step asks.
            const float off    = s.haveWant ? Len(Sub(feet, s.lastWant)) : Len(Sub(o.feet, feet));
            /// @note A gap is a jump past what her own speed explains over the step's real time: the dragon's bones move once a frame, so after a
            ///       hitch (a video being recorded) the whole hitch's way comes in one step, at 2,000/s some 600 in 0.3 s; a teleport comes at the
            ///       speed it had before. The game clock, so a pause explains nothing. Whether the game caps a step's time isn't known here.
            /// @note At least the step's own time (the clock may move after the physics step), at most kGapSince: steps stopped a while with
            ///       the game running would otherwise allow a pull of any length in one step, which is what the check is there to stop.
            const double clock   = s.lastStepAt >= 0.0 ? input::GameClock() - s.lastStepAt : 0.0;
            const double since   = std::clamp((std::max)(clock, static_cast<double>(dt)), 0.0, kGapSince);
            const float  allowed = (flying ? kLostFlying : kLost) + kGapSlack * s.lastSpeed * static_cast<float>(since);
            const bool   gap     = Len(Sub(o.feet, feet)) > allowed;
            s.stuck            = off > most ? s.stuck + dt : 0.0f;
            if (s.stuck > kStuckFor || gap) {
                if (gap)
                    LOG_INFO("dragon: her step came back {:.0f} off where the climb has her, past the {:.0f} her speed {:.0f}/s explains over {:.2f} s (a teleport, a ragdoll, "
                             "a load, a script?); she lets go",
                             Len(Sub(o.feet, feet)), allowed, s.lastSpeed, since);
                else LOG_INFO("dragon: something holds her {:.0f} off where the climb has her (a wall, the dragon's body?); she lets go", off);
                s.climb->Cancel();
                const lc::HoldClimbOut done = s.climb->Update({ .now = s.clock, .dt = dt });
                Show(s, done, true);
                Tell(done.graph);
                s.on = false, s.stuck = 0.0f, s.freedAt = s.clock, g_on.store(false), Collide(c, s, false);
                return { Does::Off, velocity };
            }
        }
        if (const double now = Now(); now - s.loggedAt >= 0.1 && s.lines < 3000) {
            s.loggedAt = now, ++s.lines;
            const auto  stage = s.climb->Stage();
            /// @note Flying or catching she has no hold yet (`on` is -1): the one she goes to is shown.
            const int   shown = stage == lc::ClimbStage::Flying || stage == lc::ClimbStage::Catching ? s.target : o.on;
            const auto  h     = HoldNow(s, shown);
            const auto  actor = s.dragon.get();
            LOG_INFO("dragon: {} hold {} '{}' at ({:.0f}, {:.0f}, {:.0f}) skin z {:.2f}, {:.0f}/s, led {:.3f} s; feet ({:.0f}, {:.0f}, {:.0f}) want ({:.0f}, {:.0f}, {:.0f}), "
                     "{:.0f} off after the last step ({:.0f} this one goes); her v ({:.0f}, {:.0f}, {:.0f}), heading {:.2f}; tilt ({:.3f}, {:.3f}, {:.3f}, {:.3f}); hands {:.2f} {:.2f}; the dragon {:.0f} from her",
                     s.climb->Stage() == lc::ClimbStage::Moving ? "moving from" : s.climb->Stage() == lc::ClimbStage::Catching ? "catching"
                     : s.climb->Stage() == lc::ClimbStage::Flying                                                     ? "flying to"
                                                                                                                       : "on", shown,
                     shown >= 0 && shown < static_cast<int>(s.holds->holds.size()) ? s.holds->bones[s.holds->holds[shown].bone] : std::string("-"), h ? h->at.x : 0.0f, h ? h->at.y : 0.0f, h ? h->at.z : 0.0f,
                     h ? h->skin.z : 0.0f, h ? Len(h->velocity) : 0.0f, s.frame, feet.x, feet.y, feet.z, o.feet.x, o.feet.y, o.feet.z, s.haveWant ? Len(Sub(feet, s.lastWant)) : -1.0f, Len(Sub(o.feet, feet)),
                     out.velocity.x, out.velocity.y, out.velocity.z, o.heading, o.tilt.x, o.tilt.y, o.tilt.z, o.tilt.w, o.hands[0].weight, o.hands[1].weight,
                     actor ? actor->GetPosition().GetDistance({ feet.x, feet.y, feet.z }) : -1.0f);
        }
        s.lastWant = o.feet, s.haveWant = true;
        s.lastSpeed = Len(o.velocity), s.lastStepAt = input::GameClock();
        return out;
    }

}  // namespace CB::feature::controller::dragon
