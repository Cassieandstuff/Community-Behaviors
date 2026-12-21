#include "PCH.h"

#include "ThuumPool.h"

#include <platform/hooks/VirtualSlot.h>

/// @file
/// @brief The thu'um pool on the compass: vanilla's shout meter shows what is left of the pool.
/// @note  Vanilla's shout meter is the compass frame itself (hudmenu.swf: CompassShoutMeterHolder.ShoutMeterInstance,
///        lines along the frame that fill in from both ends). Its HUD object, ShoutMeter, reports its fill through
///        GetFillPct (vtable slot 5), which the HUD turns into SetShoutMeterPercent: overriding that one value redraws
///        vanilla's meter, and that of any HUD that keeps the callback, with no change to the movie. Vanilla measures
///        the timer against the last shout's cooldown; the pool measures the debt against its capacity.

namespace CB::feature::shouts::meter {

    namespace {

        namespace hooks = platform::hooks;

        struct FillSlot {
            static constexpr const char* name = "ShoutMeter::GetFillPct";
            static REL::VariantID        Table() { return RE::VTABLE_ShoutMeter[0]; }
            static std::size_t           Index() { return 5; }
        };
        using Fill = hooks::VirtualSlot<FillSlot, float(RE::ShoutMeter*)>;

        float OnFill(Fill::Next next, RE::ShoutMeter* meter)
        {
            const float vanilla = next(meter);
            if (!pool::On() || pool::Capacity() <= 0.0f) return vanilla;
            return pool::Debt() <= 0.0f ? 100.0f : pool::Fill() * 100.0f;
        }

        [[maybe_unused]] const bool s_fill = Fill::Subscribe(&OnFill, hooks::Priority::Normal, "Thu'um pool", "thuum_pool");

    }  // namespace

}  // namespace CB::feature::shouts::meter
