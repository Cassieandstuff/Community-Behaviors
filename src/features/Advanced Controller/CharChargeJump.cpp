#include "PCH.h"

#include "CharChargeJump.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <features/Shouts/ShoutFire.h>
#include <features/Shouts/ShoutLayer.h>
#include <features/Shouts/ShoutVoice.h>
#include <features/Shouts/ThuumPool.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

/// @file
/// @brief The charge jump's main-thread half (CharChargeJump.h): the word gate, the graph's read-back, and the signals and
///        values the physics step leaves for the graph.

namespace CB::feature::controller::charge {

    namespace {

        namespace dbg = CB::core::debug;

        constexpr std::string_view kSection = "Shouts";
        /// @brief Skyrim.esm's Whirlwind Sprint (WhirlwindSprint 0002F7BA) and its spells VoiceWhirlwindSprint1-3, whose
        ///        effects (VoiceSprintEffect1-3) carry the shout's imagespace (MAGShoutSprint03) and no script.
        constexpr RE::FormID kShout     = 0x0002F7BA;
        constexpr RE::FormID kSpells[3] = { 0x0002F7BE, 0x0002F7BF, 0x0002F7C0 };
        /// @brief The word form flag vanilla's shout start (TryShout, AE 0x1407455c0) counts as a usable word: unlocked.
        constexpr std::uint32_t kWordUnlocked = 1u << 16;

        float ReadFloat(std::string_view key, float def)
        {
            const std::string v = dbg::Value(kSection, key);
            if (v.empty()) return def;
            char*       end = nullptr;
            const float f   = std::strtof(v.c_str(), &end);
            return end != v.c_str() && std::isfinite(f) ? f : def;
        }

        namespace pool  = CB::feature::shouts::pool;
        namespace voice = CB::feature::shouts::voice;
        namespace layer = CB::feature::shouts::layer;

        std::atomic<int>   g_wordMax{ 0 };
        std::atomic<float> g_scale{ 1.0f };
        /// @brief Main thread, with the thu'um pool on: a charge is running. The gate stays open while it does, so the
        ///        physics step's WordMax stays put until the launch pays for the words reached.
        bool g_charging = false;

        struct Values {
            float meter  = 0.0f;
            int   word   = 0;
            float vz     = 0.0f;
            bool  apex   = false;
            float toApex = 0.0f;
        };

        std::mutex                            g_lock;
        std::vector<std::pair<Signal, int>>   g_queue;
        Values                                g_values;

        const char* EventOf(Signal s)
        {
            switch (s) {
                case Signal::Start:  return "JumpChargeStart";
                case Signal::Lock:   return "JumpChargeLock";
                case Signal::Launch: return "JumpChargeLaunch";
                case Signal::Cancel: return "JumpChargeCancel";
                case Signal::Apex:   return "JumpChargeApex";
            }
            return "";
        }

        /// @brief How many of Whirlwind Sprint's words the player has unlocked, counted in order from the first.
        int UnlockedWords()
        {
            static RE::TESShout* const shout = RE::TESForm::LookupByID<RE::TESShout>(kShout);
            if (!shout) return 0;
            int n = 0;
            for (const auto& v : shout->variations) {
                if (!v.word || !(v.word->GetFormFlags() & kWordUnlocked)) break;
                ++n;
            }
            return n;
        }

        /// @brief Seconds of cooldown a release of Whirlwind Sprint's words up to `word` costs, as vanilla charges it:
        ///        the variation's recovery time times ShoutRecoveryMult (VoiceSpellFireHandler). 0 below word 0.
        float WordCost(RE::PlayerCharacter& player, int word)
        {
            static RE::TESShout* const shout = RE::TESForm::LookupByID<RE::TESShout>(kShout);
            if (!shout || word < 0) return 0.0f;
            const float mult = player.AsActorValueOwner()->GetActorValue(RE::ActorValue::kShoutRecoveryMult);
            return shout->variations[std::clamp(word, 0, 2)].recoveryTime * (std::isfinite(mult) ? mult : 1.0f);
        }

        /// @brief Fires word `word`'s spell on the player with its release sound and imagespace (ShoutFire.h): no voice,
        ///        no shout timer.
        void CastWord(RE::PlayerCharacter* player, int word)
        {
            if (auto* spell = RE::TESForm::LookupByID<RE::SpellItem>(kSpells[std::clamp(word, 0, 2)])) shouts::Fire(*player, *spell);
        }

        void Tick()
        {
            if (!On()) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->Is3DLoaded()) return;

            std::vector<std::pair<Signal, int>> signals;
            Values                              v;
            {
                std::scoped_lock lock(g_lock);
                signals.swap(g_queue);
                v = g_values;
            }

            const bool pooled = pool::On();
            if (pooled) {
                for (const auto& [s, word] : signals) {
                    if (s == Signal::Start) g_charging = true;
                    if (s == Signal::Launch) pool::AddDebt(WordCost(*player, word));
                    if (s == Signal::Launch || s == Signal::Cancel) g_charging = false;
                }
            }

            const int  words = UnlockedWords();
            const int  gate  = words >= 3 ? 2 : words == 2 ? 1 : 0;
            const bool open  = !pooled || g_charging || pool::CanShout();
            const int  max   = open ? gate : 0;
            if (const int was = g_wordMax.exchange(max, std::memory_order_relaxed); was != max)
                LOG_INFO("charge jump: {} of Whirlwind Sprint's words unlocked{} - {}", words,
                         open ? std::string() : std::string(", the thu'um pool is empty"),
                         max == 0 ? "no charge" : max == 1 ? "charges to Nah (half launch)" : "charges to Kest (full launch)");

            static const RE::BSFixedString scaleName("fJumpChargeScale");
            float scale = 1.0f;
            if (!player->GetGraphVariableFloat(scaleName, scale) || !std::isfinite(scale) || scale < 0.0f) scale = 1.0f;
            g_scale.store(scale, std::memory_order_relaxed);

            static const RE::BSFixedString meterName("fJumpChargeMeter");
            static const RE::BSFixedString wordName("iJumpChargeWord");
            static const RE::BSFixedString wordMaxName("iJumpChargeWordMax");
            static const RE::BSFixedString apexName("bJumpChargeApex");
            static const RE::BSFixedString toApexName("fJumpTimeToApex");
            static const RE::BSFixedString vzName("fJumpVelocityZ");
            player->SetGraphVariableFloat(meterName, v.meter);
            player->SetGraphVariableInt(wordName, v.word);
            player->SetGraphVariableInt(wordMaxName, max);
            player->SetGraphVariableBool(apexName, v.apex);
            player->SetGraphVariableFloat(toApexName, v.toApex);
            player->SetGraphVariableFloat(vzName, v.vz);

            static RE::TESShout* const shout = RE::TESForm::LookupByID<RE::TESShout>(kShout);
            for (const auto& [s, word] : signals) {
                const bool answered = player->NotifyAnimationGraph(RE::BSFixedString(EventOf(s)));
                if (s == Signal::Start) CastWord(player, 0);
                if (s == Signal::Lock) CastWord(player, word);
                if (s == Signal::Start) layer::Begin(layer::Shout::WhirlwindCharge, true);
                if (s == Signal::Launch || s == Signal::Cancel) layer::End();
                if (shout && s == Signal::Start) voice::Speak(*player, *shout, voice::Moment::StartLong);
                if (shout && s == Signal::Launch && word >= 1)
                    voice::Speak(*player, *shout, word >= 2 ? voice::Moment::EndLong : voice::Moment::EndShort);
                LOG_INFO("charge jump: {} (word {}){}", EventOf(s), word, answered ? "" : " - no graph answered");
            }
        }

        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Tick, "Charge Jump", "shout_charge_jump");

    }  // namespace

    const Tunables& Tune()
    {
        static const Tunables t = [] {
            Tunables j;
            j.time    = std::clamp(ReadFloat("fChargeJumpTime", j.time), 0.05f, 10.0f);
            j.lock1   = std::clamp(ReadFloat("fChargeJumpLock1", j.lock1), 0.05f, 0.95f);
            j.height  = std::clamp(ReadFloat("fChargeJumpHeight", j.height), 0.0f, 20000.0f);
            j.holdMin = std::clamp(ReadFloat("fChargeJumpHoldMin", j.holdMin), 0.0f, 1.0f);
            LOG_INFO("charge jump: {:.2f} s to Kest, Nah at {:.2f} of it, full launch {:.0f} game units, Nah launch {:.2f}-1 of half",
                     j.time, j.lock1, j.height, j.holdMin);
            return j;
        }();
        return t;
    }

    bool On()
    {
        static const bool on = dbg::FlagOn("shout_movement") && dbg::FlagOn("shout_charge_jump") && dbg::FlagOn("char_ground_states");
        return on;
    }

    int WordMax() { return g_wordMax.load(std::memory_order_relaxed); }

    float GraphScale() { return g_scale.load(std::memory_order_relaxed); }

    void Post(Signal s, int word)
    {
        std::scoped_lock lock(g_lock);
        g_queue.emplace_back(s, word);
    }

    void Publish(float meter, int word, float vz, bool apex, float toApex)
    {
        std::scoped_lock lock(g_lock);
        g_values = { meter, word, vz, apex, toApex };
    }

}  // namespace CB::feature::controller::charge
