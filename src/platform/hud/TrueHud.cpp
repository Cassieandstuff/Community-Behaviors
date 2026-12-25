#include "PCH.h"

#include "TrueHud.h"

#include <PluginLogger.h>

#include <atomic>

namespace CB::platform::hud {

    namespace {

        std::atomic<bool> g_ready{ false };

        TRUEHUD_API::IVTrueHUD1* Connect()
        {
            if (!::GetModuleHandleW(L"TrueHUD.dll")) {
                LOG_INFO("TrueHUD: not installed; CB's widgets are off");
                return nullptr;
            }
            auto* api = static_cast<TRUEHUD_API::IVTrueHUD1*>(TRUEHUD_API::RequestPluginAPI(TRUEHUD_API::InterfaceVersion::V1));
            if (!api) {
                LOG_WARN("TrueHUD: TrueHUD.dll is loaded but gave no API; CB's widgets are off");
                return nullptr;
            }
            api->LoadCustomWidgets(SKSE::GetPluginHandle(), kWidgetsSwf, [api](TRUEHUD_API::APIResult result) {
                if (result != TRUEHUD_API::APIResult::OK) {
                    LOG_WARN("TrueHUD: could not load Interface/{}; CB's widgets are off", kWidgetsSwf);
                    return;
                }
                api->RegisterNewWidgetType(SKSE::GetPluginHandle(), kTargetMarker);
                api->RegisterNewWidgetType(SKSE::GetPluginHandle(), kPrompt);
                g_ready.store(true, std::memory_order_release);
                LOG_INFO("TrueHUD: loaded Interface/{}", kWidgetsSwf);
            });
            return api;
        }

    }  // namespace

    TRUEHUD_API::IVTrueHUD1* Api()
    {
        static TRUEHUD_API::IVTrueHUD1* const api = Connect();
        return api;
    }

    SKSE::PluginHandle Handle() { return SKSE::GetPluginHandle(); }

    bool WidgetsReady() { return g_ready.load(std::memory_order_acquire); }

}  // namespace CB::platform::hud
