#include "PCH.h"

#include "ThuumPool.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <platform/hooks/CallSite.h>
#include <platform/hooks/VirtualSlot.h>
#include <platform/hooks/registry/Registry.h>
#include <platform/startup/Startup.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace CB::feature::shouts::pool {

    namespace {

        namespace dbg    = CB::core::debug;
        namespace engine = CB::platform::hooks::engine;
        namespace hooks  = CB::platform::hooks;

        constexpr std::string_view kSection = "Shouts";
        /// @brief Seconds between reads of the dragon soul count.
        constexpr double kSoulsEvery = 1.0;

        float ReadFloat(std::string_view key, float def)
        {
            const std::string v = dbg::Value(kSection, key);
            if (v.empty()) return def;
            char*       end = nullptr;
            const float f   = std::strtof(v.c_str(), &end);
            return end != v.c_str() && std::isfinite(f) ? f : def;
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        std::atomic<float> g_capacity{ 0.0f };
        std::atomic<float> g_debt{ 0.0f };
        std::atomic<bool>  g_reset{ true };   ///< empty the debt at the next tick: a new game or a loaded save
        /// @brief Main thread: the drain's extra speed (grows by the ramp, reset by a shout), and whether the pool has
        ///        emptied since it was last full.
        float  g_bonus    = 0.0f;
        bool   g_depleted = false;
        float  g_hold     = 0.0f;   ///< seconds the emptied pool stays empty before it starts to refill
        double g_soulsAt  = -1.0e9;
        int    g_souls    = 0;

        RE::AIProcess* PlayerProcess()
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            return player ? player->GetActorRuntimeData().currentProcess : nullptr;
        }

        /// @brief Writes the debt into vanilla's timer, where the meter and every other reader see it.
        void WriteTimer(float debt)
        {
            auto* process = PlayerProcess();
            if (process && process->high) process->high->voiceRecoveryTime = debt;
        }

        void NoteDepleted(float debt)
        {
            if (!g_depleted && debt >= Capacity()) {
                g_depleted = true;
                g_hold     = Tune().depletedHold;
                LOG_INFO("thu'um pool: empty ({:.1f} of {:.1f} s owed); held empty {:.1f} s, then the refill's ramp slows by {:.2f}x",
                         debt, Capacity(), g_hold, Tune().depletedPenalty);
            }
        }

        /// @brief Dragon souls collected over the whole game: the misc stat, else (no verified pin, or no such stat)
        ///        the unspent souls, logged once.
        int SoulsCollected(RE::PlayerCharacter& player)
        {
            static const RE::BSFixedString name("Dragon Souls Collected");
            if (engine::Available(engine::MiscStats_GetValue)) {
                using Fn             = bool (*)(const RE::BSFixedString*, std::uint32_t*);
                static const auto fn = reinterpret_cast<Fn>(engine::Resolve(engine::MiscStats_GetValue));
                std::uint32_t     v  = 0;
                if (fn(&name, &v)) return static_cast<int>(v);
            }
            static bool logged = false;
            if (!logged) {
                logged = true;
                LOG_WARN("thu'um pool: no \"Dragon Souls Collected\" stat on this runtime; counting unspent souls instead");
            }
            return static_cast<int>(player.AsActorValueOwner()->GetActorValue(RE::ActorValue::kDragonSouls));
        }

        void Tick()
        {
            if (!On()) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->Is3DLoaded()) return;

            const Tunables& k     = Tune();
            const bool      reset = g_reset.exchange(false, std::memory_order_relaxed);
            if (const double now = Now(); reset || now - g_soulsAt >= kSoulsEvery) {
                g_soulsAt     = now;
                const int was = g_souls;
                g_souls       = (std::max)(0, SoulsCollected(*player));
                const float capacity = std::clamp(k.capacityBase + k.capacityPerSoul * static_cast<float>(g_souls), 1.0f, k.capacityMax);
                g_capacity.store(capacity, std::memory_order_relaxed);
                if (reset || g_souls != was)
                    LOG_INFO("thu'um pool: {:.0f} s ({} dragon souls collected)", capacity, g_souls);
            }

            float debt = g_debt.load(std::memory_order_relaxed);
            if (reset) {
                debt       = 0.0f;
                g_bonus    = 0.0f;
                g_depleted = false;
                g_hold     = 0.0f;
            }
            auto*       ui = RE::UI::GetSingleton();
            const float dt = ui && ui->GameIsPaused() ? 0.0f : RE::GetSecondsSinceLastFrame();
            if (debt > 0.0f && g_hold > 0.0f) {
                g_hold -= dt;
            } else if (debt > 0.0f) {
                g_bonus += k.ramp * (g_depleted ? k.depletedPenalty : 1.0f) * dt;
                debt = (std::max)(0.0f, debt - (1.0f + g_bonus) * dt);
                if (debt <= 0.0f) {
                    g_depleted = false;
                    LOG_INFO("thu'um pool: full again (refill speed reached {:.2f}x)", 1.0f + g_bonus);
                }
            }
            g_debt.store(debt, std::memory_order_relaxed);
            WriteTimer(debt);
        }

        /// @brief A released shout: its cooldown joins the debt, and the timer holds the debt.
        /// @warning Only this call, not the setter: vanilla's per-frame countdown writes the timer back through the same
        ///          setter (Actor::SetVoiceRecoveryTime tail-jumps into it), so hooking the setter counted every frame's
        ///          countdown as a new shout and the debt refilled itself.
        using SetRecovery = hooks::CallSite<engine::VoiceSpellFire_SetVoiceRecoveryTimeCall, void(RE::AIProcess*, float)>;

        void OnSetRecovery(SetRecovery::Next next, RE::AIProcess* process, float seconds)
        {
            if (!On() || !process || process != PlayerProcess() || !(seconds > 0.0f)) return next(process, seconds);
            AddDebt(seconds);
            next(process, Debt());
        }

        [[maybe_unused]] const bool s_setRecovery = SetRecovery::Subscribe(&OnSetRecovery, hooks::Priority::Normal, "Thu'um pool", "thuum_pool");

        struct CheckCastSlot {
            static constexpr const char* name = "ActorMagicCaster::CheckCast";
            static REL::VariantID        Table() { return RE::VTABLE_ActorMagicCaster[0]; }
            static std::size_t           Index() { return 0x0A; }
        };
        using CheckCast = hooks::VirtualSlot<CheckCastSlot, bool(RE::ActorMagicCaster*, RE::MagicItem*, bool, float*,
                                                                 RE::MagicSystem::CannotCastReason*, bool)>;

        /// @brief Vanilla refuses a voice power while the timer runs; with the pool, the timer is the debt, so the check
        ///        runs on a zero timer while the debt is under capacity, and vanilla's own refusal (and the meter's flash)
        ///        stands once the pool is empty.
        bool OnCheckCast(CheckCast::Next next, RE::ActorMagicCaster* caster, RE::MagicItem* spell, bool dual, float* strength,
                         RE::MagicSystem::CannotCastReason* reason, bool baseCost)
        {
            if (!On() || !caster || !spell || caster->GetCasterAsActor() != RE::PlayerCharacter::GetSingleton() ||
                spell->GetSpellType() != RE::MagicSystem::SpellType::kVoicePower || !CanShout())
                return next(caster, spell, dual, strength, reason, baseCost);
            auto* process = PlayerProcess();
            auto* high    = process ? process->high : nullptr;
            if (!high) return next(caster, spell, dual, strength, reason, baseCost);
            const float held        = high->voiceRecoveryTime;
            high->voiceRecoveryTime = 0.0f;
            const bool ok           = next(caster, spell, dual, strength, reason, baseCost);
            high->voiceRecoveryTime = held;
            return ok;
        }

        [[maybe_unused]] const bool s_checkCast = CheckCast::Subscribe(&OnCheckCast, hooks::Priority::Normal, "Thu'um pool", "thuum_pool");

        class LoadSink final : public RE::BSTEventSink<RE::TESLoadGameEvent> {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::TESLoadGameEvent*, RE::BSTEventSource<RE::TESLoadGameEvent>*) override
            {
                g_reset.store(true, std::memory_order_relaxed);
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        void Connect()
        {
            if (!On()) return;
            static LoadSink sink;
            if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) events->AddEventSink<RE::TESLoadGameEvent>(&sink);
            const Tunables& k = Tune();
            LOG_INFO("thu'um pool: {:.0f} s + {:.0f} s per dragon soul, up to {:.0f} s; refill ramp {:.3f}/s^2; once emptied, held {:.1f} s and the ramp x{:.2f}",
                     k.capacityBase, k.capacityPerSoul, k.capacityMax, k.ramp, k.depletedHold, k.depletedPenalty);
        }

        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Tick, "Thu'um pool", "thuum_pool");
        [[maybe_unused]] const bool s_connect  = platform::startup::OnDataLoaded(&Connect, "thu'um pool");

    }  // namespace

    const Tunables& Tune()
    {
        static const Tunables t = [] {
            Tunables j;
            j.capacityBase    = std::clamp(ReadFloat("fThuumCapacityBase", j.capacityBase), 1.0f, 36000.0f);
            j.capacityPerSoul = std::clamp(ReadFloat("fThuumCapacityPerSoul", j.capacityPerSoul), 0.0f, 3600.0f);
            j.capacityMax     = std::clamp(ReadFloat("fThuumCapacityMax", j.capacityMax), 1.0f, 36000.0f);
            j.ramp            = std::clamp(ReadFloat("fThuumRegenRamp", j.ramp), 0.0f, 100.0f);
            j.depletedPenalty = std::clamp(ReadFloat("fThuumDepletedPenalty", j.depletedPenalty), 0.0f, 100.0f);
            j.depletedHold    = std::clamp(ReadFloat("fThuumDepletedHold", j.depletedHold), 0.0f, 600.0f);
            return j;
        }();
        return t;
    }

    bool On()
    {
        static const bool on = dbg::FlagOn("shout_movement") && dbg::FlagOn("thuum_pool");
        return on;
    }

    float Capacity() { return g_capacity.load(std::memory_order_relaxed); }

    float Debt() { return g_debt.load(std::memory_order_relaxed); }

    float Fill()
    {
        const float capacity = Capacity();
        return capacity > 0.0f ? std::clamp(1.0f - Debt() / capacity, 0.0f, 1.0f) : 1.0f;
    }

    bool CanShout() { return Debt() < Capacity(); }

    void AddDebt(float seconds)
    {
        if (!(seconds > 0.0f)) return;
        const float capacity = Capacity();
        const float was      = Debt();
        /// @note The debt never passes the capacity: the meter cannot show an overdraft, so one beyond it reads as a
        ///       meter stuck at empty while the refill pays it off out of sight.
        const float debt = capacity > 0.0f ? (std::min)(was + seconds, capacity) : was + seconds;
        LOG_INFO("thu'um pool: +{:.1f} s ({:.1f} -> {:.1f} of {:.1f} s owed)", seconds, was, debt, capacity);
        g_debt.store(debt, std::memory_order_relaxed);
        g_bonus = 0.0f;
        NoteDepleted(debt);
        WriteTimer(debt);
    }

}  // namespace CB::feature::shouts::pool
