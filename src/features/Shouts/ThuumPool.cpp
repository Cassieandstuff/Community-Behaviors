#include "PCH.h"

#include "ThuumPool.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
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

        constexpr std::string_view kSection = "Shouts";
        /// @brief Seconds between reads of the dragon soul count.
        constexpr double kSoulsEvery = 1.0;
        /// @brief How far voiceRecoveryTime must rise over what the tick wrote to count as a shout's release.
        constexpr float kRise = 0.01f;

        int ReadInt(std::string_view key, int def)
        {
            const std::string v = dbg::Value(kSection, key);
            if (v.empty()) return def;
            char*      end = nullptr;
            const long n   = std::strtol(v.c_str(), &end, 10);
            return end != v.c_str() ? static_cast<int>(n) : def;
        }

        float ReadFloat(std::string_view key, float def)
        {
            const std::string v = dbg::Value(kSection, key);
            if (v.empty()) return def;
            char*       end = nullptr;
            const float f   = std::strtof(v.c_str(), &end);
            return end != v.c_str() && std::isfinite(f) ? f : def;
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        std::atomic<int>   g_slots{ 0 };
        std::atomic<float> g_points{ 0.0f };
        std::atomic<bool>  g_reset{ true };   ///< refill at the next tick: a new game or a loaded save
        float              g_written  = -1.0f;   ///< the voiceRecoveryTime the tick last wrote; < 0 = none yet
        double             g_soulsAt  = -1.0e9;
        int                g_souls    = 0;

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
                LOG_WARN("thu'um slots: no \"Dragon Souls Collected\" stat on this runtime; counting unspent souls instead");
            }
            return static_cast<int>(player.AsActorValueOwner()->GetActorValue(RE::ActorValue::kDragonSouls));
        }

        float SlotTime(RE::PlayerCharacter& player)
        {
            const float mult = player.AsActorValueOwner()->GetActorValue(RE::ActorValue::kShoutRecoveryMult);
            return Tune().slotTime * std::clamp(std::isfinite(mult) ? mult : 1.0f, 0.01f, 100.0f);
        }

        /// @brief Words a released shout used: its variation's index + 1, 1 when the process holds none.
        int WordsOf(const RE::HighProcessData& high)
        {
            const auto v = static_cast<std::int32_t>(high.currentShoutVariation);
            return v >= 0 && v <= 2 ? v + 1 : 1;
        }

        void Tick()
        {
            if (!On()) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->Is3DLoaded()) return;
            auto* process = player->GetActorRuntimeData().currentProcess;
            auto* high    = process ? process->high : nullptr;
            if (!high) return;

            const Tunables& k     = Tune();
            const bool      reset = g_reset.exchange(false, std::memory_order_relaxed);
            if (const double now = Now(); reset || now - g_soulsAt >= kSoulsEvery) {
                g_soulsAt = now;
                g_souls   = (std::max)(0, SoulsCollected(*player));
            }
            const int slots = std::clamp(k.base + g_souls / k.perSlot, 0, k.max);
            const int was   = g_slots.exchange(slots, std::memory_order_relaxed);
            float     points = g_points.load(std::memory_order_relaxed);
            if (reset) {
                points    = static_cast<float>(slots);
                g_written = -1.0f;
                LOG_INFO("thu'um slots: {} ({} dragon souls collected), all full", slots, g_souls);
            } else if (slots != was) {
                if (slots > was) points += static_cast<float>(slots - was);
                LOG_INFO("thu'um slots: {} -> {} ({} dragon souls collected)", was, slots, g_souls);
            }

            const float slotTime = SlotTime(*player);
            auto*       ui       = RE::UI::GetSingleton();
            const float dt       = ui && ui->GameIsPaused() ? 0.0f : RE::GetSecondsSinceLastFrame();
            points = std::clamp(points + dt / slotTime, 0.0f, static_cast<float>(slots));
            g_points.store(points, std::memory_order_relaxed);

            if (g_written >= 0.0f && high->voiceRecoveryTime > g_written + kRise) {
                const int words = WordsOf(*high);
                const int full  = Full();
                Spend(words);
                LOG_INFO("thu'um slots: a {}-word shout spent {} of {} full slots{}", words, (std::min)(words, full), full,
                         words > full ? " (short: the pool is empty)" : "");
            }
            points = g_points.load(std::memory_order_relaxed);
            const float want = points >= 1.0f ? 0.0f : (1.0f - points) * slotTime;
            high->voiceRecoveryTime = want;
            g_written               = want;
        }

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
            LOG_INFO("thu'um slots: {} + 1 per {} dragon souls, up to {}; {:.1f} s per slot", k.base, k.perSlot, k.max, k.slotTime);
        }

        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Tick, "Thu'um slots", "thuum_pool");
        [[maybe_unused]] const bool s_connect  = platform::startup::OnDataLoaded(&Connect, "thu'um slots");

    }  // namespace

    const Tunables& Tune()
    {
        static const Tunables t = [] {
            Tunables j;
            j.base     = std::clamp(ReadInt("iThuumSlotsBase", j.base), 0, 100);
            j.perSlot  = std::clamp(ReadInt("iThuumSoulsPerSlot", j.perSlot), 1, 1000);
            j.max      = std::clamp(ReadInt("iThuumSlotsMax", j.max), 1, 100);
            j.slotTime = std::clamp(ReadFloat("fThuumSlotTime", j.slotTime), 0.1f, 3600.0f);
            return j;
        }();
        return t;
    }

    bool On()
    {
        static const bool on = dbg::FlagOn("shout_movement") && dbg::FlagOn("thuum_pool");
        return on;
    }

    int Slots() { return g_slots.load(std::memory_order_relaxed); }

    float Points() { return g_points.load(std::memory_order_relaxed); }

    int Full() { return static_cast<int>(std::floor(Points())); }

    bool Spend(int n)
    {
        const float points = Points();
        const bool  enough = static_cast<float>(n) <= std::floor(points);
        g_points.store((std::max)(0.0f, points - static_cast<float>(n)), std::memory_order_relaxed);
        return enough;
    }

}  // namespace CB::feature::shouts::pool
