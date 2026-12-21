#include "PCH.h"

#include "ShoutLayer.h"

#include "ShoutFire.h"
#include "ShoutVoice.h"
#include "ThuumPool.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>

namespace CB::feature::shouts::layer {

    namespace {

        namespace dbg = CB::core::debug;

        constexpr RE::FormID kWhirlwindSprint = 0x0002F7BA;

        std::atomic<std::int32_t> g_shout{ 0 };
        /// @brief Main thread: the weights' targets and where they are.
        float g_upperTarget = 0.0f, g_legsTarget = 0.0f, g_upper = 0.0f, g_legs = 0.0f;
        bool  g_written     = false;

        bool On()
        {
            static const bool on = dbg::FlagOn("shout_movement");
            return on;
        }

        float BlendTime()
        {
            static const float t = [] {
                const std::string v = dbg::Value("Shouts", "fShoutBlendTime");
                char*             end = nullptr;
                const float       f   = v.empty() ? 0.15f : std::strtof(v.c_str(), &end);
                return std::isfinite(f) && end != v.c_str() ? std::clamp(f, 0.0f, 5.0f) : 0.15f;
            }();
            return t;
        }

        /// @brief The shout the layer's child plays.
        RE::TESShout* PlayingShout(RE::PlayerCharacter& player)
        {
            if (static_cast<Shout>(g_shout.load(std::memory_order_relaxed)) == Shout::WhirlwindCharge)
                return RE::TESForm::LookupByID<RE::TESShout>(kWhirlwindSprint);
            auto* power = player.GetActorRuntimeData().selectedPower;
            return power ? power->As<RE::TESShout>() : nullptr;
        }

        bool MomentOf(std::string_view name, voice::Moment& out)
        {
            if (name == "StartShort") out = voice::Moment::StartShort;
            else if (name == "StartLong") out = voice::Moment::StartLong;
            else if (name == "EndShort") out = voice::Moment::EndShort;
            else if (name == "EndLong") out = voice::Moment::EndLong;
            else return false;
            return true;
        }

        /// @brief `CB_ShoutRelease.<word>`: the word's spell for its effects, and its cooldown into the pool.
        void Release(RE::PlayerCharacter& player, RE::TESShout& shout, int word)
        {
            word        = std::clamp(word, 0, 2);
            auto& v = shout.variations[word];
            if (v.spell) Fire(player, *v.spell);
            if (pool::On()) {
                const float mult = player.AsActorValueOwner()->GetActorValue(RE::ActorValue::kShoutRecoveryMult);
                pool::AddDebt(v.recoveryTime * (std::isfinite(mult) ? mult : 1.0f));
            }
        }

        /// @brief Splits an annotation into its event and payload: the engine hands `name.payload` over as tag and
        ///        payload; a tag that still holds the dot is split here.
        void Split(const RE::BSAnimationGraphEvent& e, std::string& tag, std::string& payload)
        {
            tag     = e.tag.c_str() ? e.tag.c_str() : "";
            payload = e.payload.c_str() ? e.payload.c_str() : "";
            if (const auto dot = tag.find('.'); payload.empty() && dot != std::string::npos) {
                payload = tag.substr(dot + 1);
                tag.resize(dot);
            }
        }

        class AnnotationSink final : public RE::BSTEventSink<RE::BSAnimationGraphEvent> {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* e, RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
            {
                if (!e) return RE::BSEventNotifyControl::kContinue;
                std::string tag, payload;
                Split(*e, tag, payload);
                if (tag != "CB_ShoutSpeak" && tag != "CB_ShoutRelease") return RE::BSEventNotifyControl::kContinue;
                auto* tasks = SKSE::GetTaskInterface();
                if (!tasks) return RE::BSEventNotifyControl::kContinue;
                tasks->AddTask([tag, payload] {
                    auto* player = RE::PlayerCharacter::GetSingleton();
                    auto* shout  = player ? PlayingShout(*player) : nullptr;
                    if (!shout) {
                        LOG_WARN("shout layer: {}.{} with no shout playing", tag, payload);
                        return;
                    }
                    voice::Moment moment;
                    if (tag == "CB_ShoutSpeak" && MomentOf(payload, moment)) voice::Speak(*player, *shout, moment);
                    else if (tag == "CB_ShoutRelease") Release(*player, *shout, std::atoi(payload.c_str()));
                    else LOG_WARN("shout layer: unknown {} payload '{}'", tag, payload);
                });
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        AnnotationSink g_sink;

        /// @brief Keeps the sink on the player's current graph manager: a new manager (a load, a race change) drops it.
        void Attach(RE::PlayerCharacter& player)
        {
            static const void* attached = nullptr;
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!player.GetAnimationGraphManager(manager) || !manager || manager.get() == attached) return;
            player.RemoveAnimationGraphEventSink(&g_sink);
            if (player.AddAnimationGraphEventSink(&g_sink)) {
                attached = manager.get();
                LOG_INFO("shout layer: listening for CB_ShoutSpeak / CB_ShoutRelease on the player's graph");
            }
        }

        float Toward(float at, float target, float step) { return at < target ? (std::min)(target, at + step) : (std::max)(target, at - step); }

        void Tick()
        {
            if (!On()) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->Is3DLoaded()) return;
            Attach(*player);

            auto*       ui   = RE::UI::GetSingleton();
            const float dt   = ui && ui->GameIsPaused() ? 0.0f : RE::GetSecondsSinceLastFrame();
            const float time = BlendTime();
            const float step = time > 0.0f ? dt / time : 1.0f;
            const float was0 = g_upper, was1 = g_legs;
            g_upper          = Toward(g_upper, g_upperTarget, step);
            g_legs           = Toward(g_legs, g_legsTarget, step);
            if (g_written && g_upper == was0 && g_legs == was1) return;

            static const RE::BSFixedString shoutName("iCBShout");
            static const RE::BSFixedString upperName("fShoutUpper");
            static const RE::BSFixedString legsName("fShoutLegs");
            player->SetGraphVariableInt(shoutName, g_shout.load(std::memory_order_relaxed));
            player->SetGraphVariableFloat(upperName, g_upper);
            player->SetGraphVariableFloat(legsName, g_legs);
            g_written = true;
        }

        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Tick, "Shout layer", "shout_movement");

    }  // namespace

    void Begin(Shout shout, bool legs)
    {
        g_shout.store(static_cast<std::int32_t>(shout), std::memory_order_relaxed);
        g_upperTarget = 1.0f;
        g_legsTarget  = legs ? 1.0f : 0.0f;
        g_written     = false;
    }

    void End()
    {
        g_upperTarget = 0.0f;
        g_legsTarget  = 0.0f;
    }

}  // namespace CB::feature::shouts::layer
