#include "PCH.h"

#include "TargetMarkers.h"

/// @note TrueHUD's header is vendored as published; its inline RequestPluginAPI calls GetModuleHandle with a narrow
///       string, which CB's UNICODE build maps to the wide function. The macro is pointed at the narrow one for it alone.
#pragma push_macro("GetModuleHandle")
#undef GetModuleHandle
#define GetModuleHandle GetModuleHandleA
#include <external/TrueHUD/TrueHUDAPI.h>
#pragma pop_macro("GetModuleHandle")

#include <platform/startup/Startup.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace CB::feature::camera::markers {

    namespace {

        /// @brief CB's widget type with TrueHUD ('CBTM'); unique within this plugin's widgets.
        constexpr std::uint32_t kWidgetType = 0x4342544D;
        /// @brief Relative to Data/Interface, where BUILDER stages swf/CB_TargetMarkers.
        constexpr std::string_view kSwf    = "CommunityBehaviors/CB_TargetMarkers.swf";
        constexpr std::string_view kSymbol = "CB_TargetMarker";
        /// @brief Seconds without a Show before every marker counts as gone.
        constexpr double kStale = 0.25;
        /// @brief Game units between the top of the actor's bounds and the chevron's tip.
        constexpr float kAbove = 20.0f;
        /// @brief Markers added without one ever attaching before the swf counts as broken (logged once, markers off).
        constexpr int kAttachTries = 8;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        TRUEHUD_API::IVTrueHUD1* g_api = nullptr;
        SKSE::PluginHandle       g_handle = static_cast<SKSE::PluginHandle>(-1);   ///< SKSE's invalid handle until Connect
        bool                     g_ownsTarget = false;   ///< TrueHUD's target control was ours to take
        std::atomic<bool>        g_ready{ false };       ///< the swf loaded and the widget type registered
        std::atomic<bool>        g_attached{ false };    ///< a marker reached Initialize: the symbol exists
        RE::ActorHandle          g_target;               ///< what TrueHUD's target was last set to (main thread)
        std::uint32_t            g_nextId = 0;           ///< widget IDs never repeat: a fading marker keeps its own
        int                      g_unattached = 0;

        class Marker;

        /// @brief What the main thread (Show) and TrueHUD's widget updates share.
        struct Shared {
            std::mutex                                           lock;
            std::unordered_set<std::uint32_t>                    wanted;   ///< actor handles to mark
            std::uint32_t                                        primary = 0;
            double                                               shownAt = -1.0;
            std::unordered_map<std::uint32_t, std::weak_ptr<Marker>> live;   ///< the marker of each actor handle
        };
        Shared& Sh()
        {
            static Shared s;
            return s;
        }

        /// @brief One actor's marker. TrueHUD owns it from AddWidget on and runs Update each HUD frame.
        /// @note  It retires itself: when its actor is no longer wanted it fades out (CB.TargetMarker.leave), then reports
        ///        kRemoved, which TrueHUD removes. Wanted again before that, it fades back in.
        class Marker final : public TRUEHUD_API::WidgetBase {
        public:
            Marker(std::uint32_t id, RE::ActorHandle actor) :
                WidgetBase(id), _actor(actor), _key(actor.native_handle()), _keyText(std::to_string(_key))
            {}

            /// @note TrueHUD runs this again when its settings change: only the AS state is re-sent.
            void Initialize() override
            {
                g_attached.store(true, std::memory_order_relaxed);
                if (!_retired) SetWidgetState(WidgetState::kActive);
                _shownPrimary = -1;
                _shownLeaving = -1;
            }

            void Dispose() override { Forget(); }

            void Update(float) override
            {
                if (_retired) return;
                bool wanted = false, primary = false;
                {
                    Shared&          s = Sh();
                    std::scoped_lock guard(s.lock);
                    wanted  = Now() - s.shownAt < kStale && s.wanted.contains(_key);
                    primary = s.primary == _key;
                }
                const RE::NiPointer<RE::Actor> ptr   = _actor.get();
                RE::Actor*                     actor = ptr.get();
                if (!actor || actor->IsDead()) wanted = false;

                const int leaving = wanted ? 0 : 1;
                if (leaving != _shownLeaving) {
                    RE::GFxValue arg(leaving == 1);
                    _object.Invoke("leave", nullptr, &arg, 1);
                    _shownLeaving = leaving;
                }
                const int isPrimary = primary ? 1 : 0;
                if (isPrimary != _shownPrimary) {
                    RE::GFxValue arg(primary);
                    _object.Invoke("setPrimary", nullptr, &arg, 1);
                    _shownPrimary = isPrimary;
                }
                if (leaving == 1) {
                    RE::GFxValue ready;
                    _object.Invoke("isReadyToRemove", &ready);
                    if (ready.IsBool() && ready.GetBool()) {
                        Forget();
                        _retired     = true;
                        _widgetState = WidgetState::kRemoved;
                        return;
                    }
                }
                if (actor) Place(*actor);
            }

        private:
            /// @brief Projects the point above the actor's head into the HUD movie; the AS side lifts it over the actor's
            ///        TrueHUD info bar when one is showing.
            /// @note  NiCamera::WorldPtToScreenPt3 gives the camera port's 0-1 (y up); Flash's y runs down.
            void Place(RE::Actor& actor)
            {
                RE::NiCamera* const camera = RE::Main::WorldRootCamera();
                RE::NiPoint3        at     = actor.GetPosition();
                at.z += actor.GetHeight() + kAbove;
                float x = 0.0f, y = 0.0f, z = 0.0f;
                if (!camera || !camera->WorldPtToScreenPt3(at, x, y, z, 1.0e-5f) || z <= 0.0f) {
                    _object.Invoke("hide");
                    return;
                }
                const RE::GRectF   rect = _view->GetVisibleFrameRect();
                const RE::GFxValue args[3] = {
                    RE::GFxValue(static_cast<double>(rect.left + (rect.right - rect.left) * x)),
                    RE::GFxValue(static_cast<double>(rect.top + (rect.bottom - rect.top) * (1.0f - y))),
                    RE::GFxValue(_keyText.c_str()),
                };
                _object.Invoke("place", nullptr, args, 3);
            }

            /// @brief Drops this marker from the live map, so the next Show adds a fresh one for its actor.
            void Forget()
            {
                Shared&          s = Sh();
                std::scoped_lock guard(s.lock);
                const auto       it = s.live.find(_key);
                if (it == s.live.end()) return;
                const std::shared_ptr<Marker> held = it->second.lock();
                if (!held || held.get() == this) s.live.erase(it);
            }

            RE::ActorHandle _actor;
            std::uint32_t   _key;
            std::string     _keyText;   ///< _key as TrueHUD's AS keys its info bars
            bool            _retired      = false;
            int             _shownPrimary = -1;   ///< -1: not sent yet
            int             _shownLeaving = -1;
        };

        /// @brief kDataLoaded: TrueHUD's API, its target control, and CB's widget library. Absent TrueHUD, nothing.
        void Connect()
        {
            if (!::GetModuleHandleW(L"TrueHUD.dll")) {
                LOG_INFO("target markers: TrueHUD is not installed; off");
                return;
            }
            g_api = static_cast<TRUEHUD_API::IVTrueHUD1*>(TRUEHUD_API::RequestPluginAPI(TRUEHUD_API::InterfaceVersion::V1));
            if (!g_api) {
                LOG_WARN("target markers: TrueHUD.dll is loaded but gave no API; off");
                return;
            }
            g_handle = SKSE::GetPluginHandle();
            const TRUEHUD_API::APIResult control = g_api->RequestTargetControl(g_handle);
            g_ownsTarget = control == TRUEHUD_API::APIResult::OK || control == TRUEHUD_API::APIResult::AlreadyGiven;
            if (!g_ownsTarget)
                LOG_INFO("target markers: another plugin controls TrueHUD's target; CB marks targets but leaves it alone");
            g_api->LoadCustomWidgets(g_handle, kSwf, [](TRUEHUD_API::APIResult result) {
                if (result != TRUEHUD_API::APIResult::OK) {
                    LOG_WARN("target markers: TrueHUD could not load Interface/{}; off", kSwf);
                    return;
                }
                g_api->RegisterNewWidgetType(g_handle, kWidgetType);
                g_ready.store(true, std::memory_order_release);
                LOG_INFO("target markers: TrueHUD loaded Interface/{}", kSwf);
            });
        }

        [[maybe_unused]] const bool s_connect = platform::startup::OnDataLoaded(&Connect, "target markers");

    }  // namespace

    void Show(const lock::Frame& frame)
    {
        if (!g_api) return;
        const bool on = frame.engaged && lock::Current().markers;

        if (g_ownsTarget) {
            const RE::ActorHandle want = frame.engaged ? frame.primary : RE::ActorHandle{};
            if (want != g_target) {
                g_api->SetTarget(g_handle, want);
                g_target = want;
            }
        }
        if (!g_ready.load(std::memory_order_acquire)) return;

        std::vector<std::shared_ptr<Marker>> added;
        {
            Shared&          s = Sh();
            std::scoped_lock guard(s.lock);
            s.wanted.clear();
            s.primary = on ? frame.primary.native_handle() : 0;
            s.shownAt = Now();
            if (on) {
                for (const lock::Candidate& c : frame.candidates) {
                    const std::uint32_t key = c.actor.native_handle();
                    if (!c.actor || !s.wanted.insert(key).second) continue;
                    const auto it = s.live.find(key);
                    if (it != s.live.end() && !it->second.expired()) continue;
                    auto marker = std::make_shared<Marker>(++g_nextId, c.actor);
                    s.live[key] = marker;
                    added.push_back(std::move(marker));
                }
            }
        }
        for (const std::shared_ptr<Marker>& m : added) {
            if (!g_attached.load(std::memory_order_relaxed) && ++g_unattached > kAttachTries) {
                g_ready.store(false, std::memory_order_relaxed);
                LOG_ERROR("target markers: TrueHUD never attached '{}' from Interface/{}; off", kSymbol, kSwf);
                return;
            }
            g_api->AddWidget(g_handle, kWidgetType, m->_widgetID, kSymbol, m);
        }
    }

}  // namespace CB::feature::camera::markers
