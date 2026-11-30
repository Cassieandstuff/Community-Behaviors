#include "PCH.h"

#include "ThuumPool.h"

#include <platform/hooks/VirtualSlot.h>

#include <cmath>

/// @file
/// @brief The thu'um slots on the compass: vanilla's shout meter shows the slot refilling, and a row of diamonds under
///        the compass shows the full slots.
/// @note  Vanilla's shout meter is the compass frame itself (hudmenu.swf: CompassShoutMeterHolder.ShoutMeterInstance,
///        lines along the frame that fill in from both ends). Its HUD object, ShoutMeter, reports its fill through
///        GetFillPct, which the HUD turns into SetShoutMeterPercent: overriding that one value redraws vanilla's meter, and
///        any HUD that keeps that callback, with no change to the movie.
/// @note  The diamonds are an empty movie clip CB creates inside the compass holder and draws into, so they move and fade
///        with the compass. A HUD without that holder gets no diamonds (logged once); the meter still works.

namespace CB::feature::shouts::meter {

    namespace {

        namespace hooks = platform::hooks;

        constexpr const char* kHolder = "_root.HUDMovieBaseInstance.CompassShoutMeterHolder";
        constexpr const char* kClip   = "CB_ThuumSlots";
        constexpr const char* kMeter  = "ShoutMeterInstance";

        /// @brief Diamond geometry, as shares of the meter's (the compass frame's) height.
        constexpr double kRadius = 0.17;
        constexpr double kStep   = 0.45;   ///< centre to centre
        constexpr double kBelow  = 0.30;   ///< from the frame's bottom edge to a diamond's centre

        constexpr double kFullColor  = static_cast<double>(0xE8E8E8);
        constexpr double kEmptyColor = static_cast<double>(0x000000);
        constexpr double kEdgeColor  = static_cast<double>(0xBFBFBF);

        /// @brief What the clip shows; redrawn only when it changes or the clip is new (a new HUD movie).
        struct Shown {
            int slots = -1;
            int full  = -1;
        };
        Shown g_shown;
        bool  g_missingLogged = false;

        double Member(const RE::GFxValue& obj, const char* name)
        {
            RE::GFxValue v;
            return obj.GetMember(name, &v) && v.IsNumber() ? v.GetNumber() : 0.0;
        }

        void Call(RE::GFxValue& clip, const char* fn, std::initializer_list<double> args)
        {
            RE::GFxValue argv[4];
            std::size_t  n = 0;
            for (const double a : args) argv[n++] = RE::GFxValue(a);
            clip.Invoke(fn, nullptr, argv, n);
        }

        void Diamond(RE::GFxValue& clip, double cx, double cy, double r, bool full)
        {
            Call(clip, "lineStyle", { 1.0, full ? 0.0 : kEdgeColor, full ? 60.0 : 70.0 });
            Call(clip, "beginFill", { full ? kFullColor : kEmptyColor, full ? 95.0 : 40.0 });
            Call(clip, "moveTo", { cx, cy - r });
            Call(clip, "lineTo", { cx + r, cy });
            Call(clip, "lineTo", { cx, cy + r });
            Call(clip, "lineTo", { cx - r, cy });
            Call(clip, "lineTo", { cx, cy - r });
            clip.Invoke("endFill");
        }

        /// @pre The HUD movie's thread (ShoutMeter's update).
        void DrawSlots(RE::GFxMovieView& view, int slots, int full)
        {
            RE::GFxValue holder, meter;
            if (!view.GetVariable(&holder, kHolder) || !holder.IsDisplayObject() || !holder.GetMember(kMeter, &meter) ||
                !meter.IsDisplayObject()) {
                if (!g_missingLogged) {
                    g_missingLogged = true;
                    LOG_WARN("thu'um slots: the HUD has no {}.{}; no slot diamonds (the shout meter still shows the refill)",
                             kHolder, kMeter);
                }
                return;
            }

            RE::GFxValue clip;
            if (!holder.GetMember(kClip, &clip) || !clip.IsDisplayObject()) {
                RE::GFxValue depth;
                holder.Invoke("getNextHighestDepth", &depth);
                const RE::GFxValue args[2] = { RE::GFxValue(kClip), depth };
                if (!holder.Invoke("createEmptyMovieClip", &clip, args, 2) || !clip.IsDisplayObject()) return;
                g_shown = {};
            }
            if (slots == g_shown.slots && full == g_shown.full) return;

            RE::GFxValue bounds;
            if (!meter.Invoke("getBounds", &bounds, &holder, 1)) return;
            const double x0 = Member(bounds, "xMin"), x1 = Member(bounds, "xMax");
            const double y1 = Member(bounds, "yMax"), h = y1 - Member(bounds, "yMin");
            if (h <= 0.0 || x1 <= x0) return;

            clip.Invoke("clear");
            const double r    = h * kRadius;
            const double step = h * kStep;
            const double cy   = y1 + h * kBelow;
            const double left = (x0 + x1) / 2.0 - step * (slots - 1) / 2.0;
            for (int i = 0; i < slots; ++i) Diamond(clip, left + step * i, cy, r, i < full);
            g_shown = { slots, full };
        }

        struct FillSlot {
            static constexpr const char* name = "ShoutMeter::GetFillPct";
            static REL::VariantID        Table() { return RE::VTABLE_ShoutMeter[0]; }
            static std::size_t           Index() { return 5; }
        };
        using Fill = hooks::VirtualSlot<FillSlot, float(RE::ShoutMeter*)>;

        /// @brief With the pool on: 100 while every slot is full, else the refilling slot's share; the diamonds follow.
        float OnFill(Fill::Next next, RE::ShoutMeter* meter)
        {
            const float vanilla = next(meter);
            const int   slots   = pool::Slots();
            if (!pool::On() || slots <= 0) return vanilla;
            const float points = pool::Points();
            const int   full   = static_cast<int>(std::floor(points));
            if (meter && meter->view) DrawSlots(*meter->view, slots, full);
            return full >= slots ? 100.0f : (points - static_cast<float>(full)) * 100.0f;
        }

        [[maybe_unused]] const bool s_fill = Fill::Subscribe(&OnFill, hooks::Priority::Normal, "Thu'um slots", "thuum_pool");

    }  // namespace

}  // namespace CB::feature::shouts::meter
