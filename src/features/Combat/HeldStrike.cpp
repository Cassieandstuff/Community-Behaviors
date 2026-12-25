#include "PCH.h"

#include "features/Advanced Controller/CharGraph.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <platform/game/Combat.h>
#include <platform/game/Player.h>
#include <platform/hooks/Override.h>

#include <PluginLogger.h>

/// @note The dragon climb is the controller topic's and not in every tree this compiles in; without it no strike has a dragon to land on.
#if __has_include(<features/Advanced Controller/CharDragon.h>)
#    include <features/Advanced Controller/CharDragon.h>
#    define CB_STRIKE_HAS_DRAGONS 1
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

/// @file
/// @brief The strike from a hold (strike-from-a-hold.md): while she holds on with one hand's weapon out, the attack key's action sends our
///        `attack` to her graph in place of the game's own, and the clip the pose search picks for it takes the dragon's health. The debug
///        list's combat.held-strike, off by default: off, every press is the game's, untouched.
/// @note  The hit is the game's own code. The clip's HitFrame reaches the game's handler as any attack's does (stamina, noise, one target),
///        and Precision, where it is installed, may land one of its own. The game's pick wants a target within reach and angle, or takes what
///        a ray from her eyes along her look meets; lying on a dragon's skin both can miss the dragon under her. So when neither has landed
///        kPickTime after the HitFrame, the hit is handed to the dragon she is on, through the function both picks end in.
/// @note  Not the game's attack state: nothing here sets it, so nothing has to end it. The attack data is set, since the HitFrame reads
///        the stamina's cost and the damage from it, and put back when the strike is over.

namespace CB::feature::combat {

    namespace {

        namespace game  = platform::game;
        namespace hooks = platform::hooks;
        using DoAction  = hooks::Override<&game::PlayerControls_DoAction>;

        constexpr std::string_view kEntry = "combat.held-strike";

        /// @brief The actions a right hand's attack runs (BGSDefaultObjectManager indices, VanillaActions.cpp's table).
        constexpr std::int32_t kRightAttack = 49, kDualAttack = 53, kRightPowerAttack = 70, kDualPowerAttack = 71;

        constexpr double kAnswerTime = 0.5;    ///< s from the press to a clip playing: past the pose search's own wait for an event
        constexpr double kPickTime   = 0.1;    ///< s after the HitFrame for the game's pick, or Precision, to have landed
        constexpr double kLinger     = 0.15;   ///< s after a landed hit in which another is taken for the same swing's

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        enum class Stage { None, Asked, Plays };

        /// @brief The strike there is. @note The main thread's.
        struct Strike {
            Stage                            stage  = Stage::None;
            double                           asked  = 0.0;
            double                           from   = 0.0;     ///< hits after this are this swing's
            std::uint32_t                    frames = 0;       ///< the HitFrames settled
            bool                             swung  = false;   ///< a HitFrame came
            bool                             handed = false;   ///< the last HitFrame's hit was handed over
            std::uint32_t                    hits   = 0;       ///< the dragon's hits by then
            RE::NiPointer<RE::BGSAttackData> ours, before;
        };
        Strike g_strike;

        /// @brief Written by the sinks, on whichever thread an event is sent.
        std::atomic<bool>          g_listen{ false };
        std::atomic<std::uint32_t> g_hitFrames{ 0 };
        std::atomic<double>        g_hitFrameAt{ 0.0 };
        std::atomic<double>        g_landedAt{ 0.0 };
        std::atomic<std::uint32_t> g_hits{ 0 };
        std::atomic<std::uint32_t> g_dragon{ 0 };   ///< the handle of the dragon she is on, 0 for none
        std::atomic<RE::FormID>    g_weapon{ 0 };   ///< the weapon in her right hand: a spell's hit, or an arrow's still in flight, is no strike's

        /// @return the living dragon she is on, null off one
        RE::ActorPtr Dragon()
        {
#ifdef CB_STRIKE_HAS_DRAGONS
            controller::dragon::Frame frame;
            if (controller::dragon::On() && controller::dragon::Framing(frame) && frame.holds && frame.on) {
                auto* ref   = RE::TESObjectREFR::FindReferenceFor3D(frame.on.get());
                auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
                if (actor && !actor->IsDead()) return RE::ActorPtr(actor);
            }
#endif
            return {};
        }

        class Sinks final : public RE::BSTEventSink<RE::BSAnimationGraphEvent>, public RE::BSTEventSink<RE::TESHitEvent> {
        public:
            static Sinks& Get()
            {
                static Sinks k;
                return k;
            }
            /// @brief Listens on her graph and on the hits. @pre The main thread.
            /// @note  Afresh at every press: a rebuilt graph's manager may sit at the old one's address, so that can't tell whether this one hears us.
            void Attach(RE::PlayerCharacter& player)
            {
                if (!m_hits) {
                    if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) events->AddEventSink<RE::TESHitEvent>(this), m_hits = true;
                }
                player.RemoveAnimationGraphEventSink(this);
                player.AddAnimationGraphEventSink(this);
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* e, RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
            {
                if (g_listen.load(std::memory_order_acquire) && e && e->tag == "HitFrame") {
                    g_hitFrameAt.store(Now(), std::memory_order_relaxed);
                    g_hitFrames.fetch_add(1, std::memory_order_release);
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* e, RE::BSTEventSource<RE::TESHitEvent>*) override
            {
                if (!g_listen.load(std::memory_order_acquire) || !e || !e->cause || !e->cause->IsPlayerRef() || !e->target ||
                    e->source != g_weapon.load(std::memory_order_relaxed))
                    return RE::BSEventNotifyControl::kContinue;
                auto* target = e->target->As<RE::Actor>();
                if (target && target->GetHandle().native_handle() == g_dragon.load(std::memory_order_relaxed)) {
                    g_hits.fetch_add(1, std::memory_order_relaxed);
                    g_landedAt.store(Now(), std::memory_order_release);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            bool m_hits = false;
        };

        /// @brief Whether she rides a dragon, on her way from one hold to the next as well.
        bool Riding()
        {
#ifdef CB_STRIKE_HAS_DRAGONS
            return controller::dragon::On();
#else
            return false;
#endif
        }

        /// @brief Whether an attack now is ours: she holds on, one hand's weapon is out, and her graph has the Combat bundle's layer.
        /// @note  During a reach on a dragon as well, where TR_Holding is 0: the pose search keeps the press until she holds again, and the game's own
        ///        attack there would be the other side of the comparison.
        /// @note  Only while the layer is awake: asleep (no DebugOn in this build, an older bundle) it hears no press, and neither attack would come.
        bool Ours(RE::PlayerCharacter* player)
        {
            if (!player || !player->Is3DLoaded() || !player->AsActorState()->IsWeaponDrawn() || !core::debug::On(kEntry)) return false;
            std::int32_t holding = 0, weapon = 0;
            float        awake = 0.0f;
            return controller::GetGraphFloat(player, "AT_HeldAwake", awake) && awake > 0.0f && controller::GetGraphInt(player, "TR_Holding", holding) && (holding != 0 || Riding()) &&
                   controller::GetGraphInt(player, "iRightHandType", weapon) && weapon >= 1 && weapon <= 4;
        }

        RE::HighProcessData* High(RE::PlayerCharacter* player)
        {
            auto* process = player->GetActorRuntimeData().currentProcess;
            return process ? process->high : nullptr;
        }

        /// @brief The race's data of the game's plain attack, for the HitFrame to read.
        void TakeAttackData(RE::PlayerCharacter* player)
        {
            auto* high = High(player);
            auto* race = player->GetRace();
            if (!high || !race || !race->attackDataMap || (g_strike.ours && high->attackData == g_strike.ours)) return;
            const auto& map = race->attackDataMap->attackDataMap;
            const auto  it  = map.find(RE::BSFixedString("attackStart"));
            if (it == map.end() || !it->second) return;
            g_strike.before  = high->attackData;
            g_strike.ours    = it->second;
            high->attackData = it->second;
        }

        /// @brief Tells when a swing whose hit was handed over landed another by itself, later than kPickTime (Precision's blade may): two for one.
        void TellSecond()
        {
            if (!g_strike.handed) return;
            g_strike.handed = false;
            if (const std::uint32_t since = g_hits.load(std::memory_order_acquire) - g_strike.hits; since > 1)
                LOG_INFO("held strike: the dragon took {} hits from that swing, ours and {} later", since, since - 1);
        }

        void End(RE::PlayerCharacter* player)
        {
            TellSecond();
            g_listen.store(false, std::memory_order_release);
            auto* high = High(player);
            if (high && g_strike.ours && high->attackData == g_strike.ours) high->attackData = g_strike.before;
            g_strike = {};
        }

        /// @note Late, so inside Advanced Input's buffer: an action of ours is one the graph took, to it and to her history.
        /// @note A power attack is swallowed as well, or the game's own would start over our strike; no clip of a hold answers it yet.
        bool OnDoAction(DoAction::Next next, RE::PlayerControls* controls, std::int32_t defaultObject, std::int32_t priority)
        {
            const bool power  = defaultObject == kRightPowerAttack || defaultObject == kDualPowerAttack;
            auto*      player = RE::PlayerCharacter::GetSingleton();
            if ((!power && defaultObject != kRightAttack && defaultObject != kDualAttack) || !Ours(player)) return next(controls, defaultObject, priority);
            platform::physics::GameGraph graph(player);
            if (power) {
                graph.SendEvent("powerAttack");
                return true;
            }
            Sinks::Get().Attach(*player);
            const double now = Now();
            if (g_strike.stage == Stage::None) {
                g_strike.stage  = Stage::Asked;
                g_strike.from   = now;
                g_strike.frames = g_hitFrames.load(std::memory_order_acquire);
            }
            g_strike.asked = now;
            TakeAttackData(player);
            const RE::ActorPtr dragon = Dragon();
            g_dragon.store(dragon ? dragon->GetHandle().native_handle() : 0, std::memory_order_relaxed);
            const auto* weapon = player->GetEquippedObject(false);
            g_weapon.store(weapon ? weapon->GetFormID() : 0, std::memory_order_relaxed);
            g_listen.store(true, std::memory_order_release);
            graph.SendEvent("attack");
            return true;
        }
        [[maybe_unused]] const bool s_action = DoAction::Subscribe(&OnDoAction, hooks::Priority::Late, "Held strike");

        /// @brief One HitFrame of ours: landed by the game or Precision, or handed to the dragon once they had their time.
        void Settle(RE::PlayerCharacter* player, double now)
        {
            const std::uint32_t frames = g_hitFrames.load(std::memory_order_acquire);
            if (frames == g_strike.frames) return;
            g_strike.swung            = true;
            const double       at     = g_hitFrameAt.load(std::memory_order_relaxed);
            const bool         landed = g_landedAt.load(std::memory_order_acquire) > g_strike.from;
            const RE::ActorPtr dragon = Dragon();
            if (!landed && dragon && now - at < kPickTime) return;
            TellSecond();
            g_strike.frames = frames;
            g_strike.from   = now + kLinger;
            if (landed) LOG_INFO("held strike: it hit the dragon by the game's own pick, or Precision's");
            else if (!dragon) LOG_INFO("held strike: its HitFrame came with no dragon under her; the game's own pick is all it has");
            else {
                LOG_INFO("held strike: nothing had hit {:.2f} s after its HitFrame; handed to the dragon she is on", now - at);
                g_strike.handed = true;
                g_strike.hits   = g_hits.load(std::memory_order_acquire);
                game::Actor_DeliverWeaponHit(player, dragon.get(), nullptr, false);
            }
        }

        void Tick()
        {
            if (g_strike.stage == Stage::None) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* ui     = RE::UI::GetSingleton();
            if (!player || (ui && ui->GameIsPaused())) return;
            const double now   = Now();
            bool         plays = false;
            controller::GetGraphBool(player, "AT_HeldStrike", plays);
            if (g_strike.stage == Stage::Asked) {
                if (plays) {
                    g_strike.stage = Stage::Plays;
                    LOG_INFO("held strike: ours plays, {:.2f} s after the press", now - g_strike.asked);
                } else if (now - g_strike.asked > kAnswerTime) {
                    LOG_INFO("held strike: no clip played for the attack: none lets her in, or she reached for longer than a press waits");
                    return End(player);
                } else return;
            }
            Settle(player, now);
            const bool open = g_hitFrames.load(std::memory_order_acquire) != g_strike.frames;
            if (plays || open) return;
            if (!g_strike.swung) LOG_INFO("held strike: over with no HitFrame");
            End(player);
        }
        [[maybe_unused]] const bool s_tick = core::ui::AfterInputDispatch(&Tick, "Held strike");

    }  // namespace

}  // namespace CB::feature::combat
