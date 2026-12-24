#include "PCH.h"

#include "DoorOverlay.h"

#include <core/debug/Settings.h>
#include <core/ui/UiHost.h>

#include <imgui.h>

#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <utility>

namespace CB::feature::doors {

    namespace {

        using Clock = std::chrono::steady_clock;

        constexpr std::string_view kFlag = "door_handles";

        constexpr double kStale       = 0.25;   ///< seconds: nothing published for this long (paused, no doors) draws nothing
        constexpr float  kRingRadius  = 4.0f;   ///< game units
        constexpr float  kDegrees     = 57.2957795f;
        const ImU32      kHandleColor = IM_COL32(60, 220, 90, 255);
        const ImU32      kAxisColor   = IM_COL32(255, 200, 40, 255);
        const ImU32      kTextColor   = IM_COL32(255, 255, 255, 255);

        struct Store {
            std::mutex               lock;
            std::vector<DoorDrawing> doors;
            Clock::time_point        at;
        };
        Store& S()
        {
            static Store s;
            return s;
        }

        /// @brief World (game units) to screen pixels through the world root camera.
        /// @note  NiCamera::WorldPtToScreenPt3 returns the point in the camera's port (0-1, y up); a point behind the camera
        ///        is skipped.
        struct Projector {
            RE::NiCamera* camera = nullptr;
            ImVec2        size;

            bool operator()(const RE::NiPoint3& p, ImVec2& out) const
            {
                float x = 0, y = 0, z = 0;
                if (!camera->WorldPtToScreenPt3(p, x, y, z, 1.0e-5f) || z <= 0.0f) return false;
                out = ImVec2(x * size.x, (1.0f - y) * size.y);
                return true;
            }
        };

        void Line(ImDrawList* dl, const Projector& proj, const RE::NiPoint3& a, const RE::NiPoint3& b, ImU32 color, float thickness)
        {
            ImVec2 sa, sb;
            if (proj(a, sa) && proj(b, sb)) dl->AddLine(sa, sb, color, thickness);
        }

        /// @brief A level ring of `radius` round `c`, with a dot at its centre.
        void Ring(ImDrawList* dl, const Projector& proj, const RE::NiPoint3& c, float radius, ImU32 color)
        {
            constexpr int kSegments = 16;
            RE::NiPoint3  prev{ c.x + radius, c.y, c.z };
            for (int i = 1; i <= kSegments; i++) {
                const float        a = 6.2831853f * static_cast<float>(i) / kSegments;
                const RE::NiPoint3 p{ c.x + radius * std::cos(a), c.y + radius * std::sin(a), c.z };
                Line(dl, proj, prev, p, color, 1.5f);
                prev = p;
            }
            if (ImVec2 at; proj(c, at)) dl->AddCircleFilled(at, 2.5f, color);
        }

        bool Active()
        {
            if (!DrawingOn()) return false;
            auto* const ui = RE::UI::GetSingleton();
            if (!ui || ui->GameIsPaused() || !RE::Main::WorldRootCamera()) return false;
            Store&           s = S();
            std::scoped_lock lock(s.lock);
            return !s.doors.empty() && std::chrono::duration<double>(Clock::now() - s.at).count() < kStale;
        }

        void Draw()
        {
            std::vector<DoorDrawing> doors;
            {
                Store&           s = S();
                std::scoped_lock lock(s.lock);
                doors = s.doors;
            }
            const Projector   proj{ RE::Main::WorldRootCamera(), ImGui::GetIO().DisplaySize };
            ImDrawList* const dl = ImGui::GetBackgroundDrawList();
            for (const DoorDrawing& d : doors) {
                const RE::NiPoint3 top    = d.pivot + d.axis * d.reach;
                const RE::NiPoint3 bottom = d.pivot - d.axis * d.reach;
                Line(dl, proj, bottom, top, kAxisColor, 2.0f);
                for (const RE::NiPoint3& h : d.handles) Ring(dl, proj, h, kRingRadius, kHandleColor);
                if (ImVec2 at; proj(top, at)) {
                    const std::string text = std::format("{:.0f} of {:.0f} deg", d.angle * kDegrees, d.maxAngle * kDegrees);
                    dl->AddText(ImVec2(at.x + 6.0f, at.y - 8.0f), kTextColor, text.c_str());
                }
            }
        }

        [[maybe_unused]] const bool s_registered = [] {
            core::ui::RegisterOverlay({ "DoorHandles", &Active, &Draw });
            return true;
        }();

    }  // namespace

    bool DrawingOn()
    {
        static const bool on = core::debug::FlagOn(kFlag);
        return on;
    }

    void PublishDoors(std::vector<DoorDrawing> doors)
    {
        Store&           s = S();
        std::scoped_lock lock(s.lock);
        s.doors = std::move(doors);
        s.at    = Clock::now();
    }

}  // namespace CB::feature::doors
