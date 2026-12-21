#include "PCH.h"

#include "CameraTracks.h"
#include "TrackSmoothing.h"

#include <core/debug/Settings.h>
#include <platform/anim/FloatSlots.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <mutex>
#include <string>

namespace CB::feature::camera::tracks {

    namespace {

        namespace pa = platform::anim;

        constexpr std::string_view kSection = "Camera";

        const pa::FloatSlotId s_boom      = pa::AskFloatSlot("Camera:Boom");
        const pa::FloatSlotId s_fov       = pa::AskFloatSlot("Camera:Fov");
        const pa::FloatSlotId s_shoulderX = pa::AskFloatSlot("Camera:ShoulderX");
        const pa::FloatSlotId s_shoulderZ = pa::AskFloatSlot("Camera:ShoulderZ");

        struct Store {
            std::mutex lock;
            Settings   settings;
            bool       loaded = false;
        };
        Store& S()
        {
            static Store s;
            return s;
        }

        float ReadFloat(std::string_view key, float def)
        {
            const std::string text = core::debug::Value(kSection, key);
            float             v    = 0.0f;
            const auto [end, ec]   = std::from_chars(text.data(), text.data() + text.size(), v);
            return text.empty() || ec != std::errc{} ? def : v;
        }

        bool ReadBool(std::string_view key, bool def)
        {
            const std::string text = core::debug::Value(kSection, key);
            if (text == "true" || text == "1") return true;
            if (text == "false" || text == "0") return false;
            return def;
        }

        /// @pre `s.lock` held.
        void LoadOnce(Store& s)
        {
            if (s.loaded) return;
            s.loaded = true;
            const Settings d;
            s.settings.boom     = ReadBool("bAuthoredBoom", d.boom);
            s.settings.fov      = ReadBool("bAuthoredFov", d.fov);
            s.settings.shoulder = ReadBool("bAuthoredShoulder", d.shoulder);
            s.settings.settle   = (std::max)(0.0f, ReadFloat("fAuthoredSettle", d.settle));
            LOG_INFO("camera tracks: boom {}, fov {}, shoulder {}, settle {:.2f} s (settings.ini [Camera])", s.settings.boom, s.settings.fov,
                     s.settings.shoulder, s.settings.settle);
        }

        /// @brief The fastest an authored curve is expected to move, per second: past it a frame's change is a jump.
        constexpr float kBoomRate     = 3.0f;
        constexpr float kFovRate      = 150.0f;
        constexpr float kShoulderRate = 300.0f;

        struct States {
            SmoothState boom, fov, shoulderX, shoulderZ;
        };
        States g_states;

    }  // namespace

    Settings Current()
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        LoadOnce(s);
        return s.settings;
    }

    void Set(const Settings& settings)
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        s.loaded   = true;
        s.settings = settings;
    }

    bool Save()
    {
        const Settings now = Current();
        bool           ok  = core::debug::SetValue(kSection, "bAuthoredBoom", now.boom ? "true" : "false");
        ok = core::debug::SetValue(kSection, "bAuthoredFov", now.fov ? "true" : "false") && ok;
        ok = core::debug::SetValue(kSection, "bAuthoredShoulder", now.shoulder ? "true" : "false") && ok;
        ok = core::debug::SetValue(kSection, "fAuthoredSettle", std::format("{:g}", now.settle)) && ok;
        LOG_INFO("camera tracks: saved to settings.ini [Camera]{}", ok ? "" : " (with errors)");
        return ok;
    }

    Values Step(float dt, bool restart)
    {
        const Settings s = Current();
        if (restart) g_states = {};
        const auto step = [&](SmoothState& state, bool on, pa::FloatSlotId id, float maxRate) {
            return StepSmooth({ s.settle, maxRate }, state, on ? pa::PlayerFloat(id) : std::nullopt, dt);
        };
        Values v;
        v.boom      = step(g_states.boom, s.boom, s_boom, kBoomRate);
        v.fov       = step(g_states.fov, s.fov, s_fov, kFovRate);
        v.shoulderX = step(g_states.shoulderX, s.shoulder, s_shoulderX, kShoulderRate);
        v.shoulderZ = step(g_states.shoulderZ, s.shoulder, s_shoulderZ, kShoulderRate);
        return v;
    }

}  // namespace CB::feature::camera::tracks
