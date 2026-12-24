#include "PCH.h"

#include "CharDebugHud.h"
#include "CharFacing.h"
#include "CharMoveRules.h"
#include "CharSprint.h"

#include <core/debug/DebugFlags.h>
#include <core/debug/Settings.h>
#include <core/ui/UiHost.h>

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <vector>

/// @file
/// @brief The character debug HUD (its entries in debug.json, each on its own): the controlled character's (IsControlled: the player, or the
///        horse it rides) collision shape, floor rays, pogo spring, velocity arrows, predicted trajectory
///        and a text panel, drawn on the UI host's ImGui (core/ui) over the finished frame.
/// @note Publishers run on the physics thread and the draw on the render thread, so each part is copied under one
///       lock and stamped; a part older than kStale seconds is not drawn (a load, a menu, a feature switched off).

namespace CB::feature::controller::hud {

    namespace {

        constexpr float  kGameUnitsPerHavok = 69.99125f;
        constexpr double kStale             = 0.5;
        constexpr double kItemStale         = 0.15;  ///< the selected item changes at once, unlike a controller's part
        constexpr float  kArrowSeconds      = 0.5f;   ///< an arrow is where its velocity reaches in this time

        struct Store {
            std::mutex lock;
            Controller ctrl;
            Prediction pred;
            Movement   move;
            Matching   match;
            Parkour     parkour;
            Affordances affordances;
            HandTargets handTargets;
            Body        body;
            double      bodyAt = -1.0e9;
            Places      places;
            MeshEdges   meshEdges;
            double     meshEdgesAt = -1.0e9;
            Spots      spots;
            Nodes      nodes;
            double     nodesAt = -1.0e9;
            double     spotsAt = -1.0e9;
            Feet       feet;
            double     feetAt = -1.0e9;
            RootOffset rootOffset;
            double     rootOffsetAt = -1.0e9;
            ItemReach   itemReach;
            double     itemReachAt = -1.0e9;
            double     handTargetsAt = -1.0e9, placesAt = -1.0e9;
            double     ctrlAt = -1.0e9, predAt = -1.0e9, moveAt = -1.0e9, matchAt = -1.0e9, parkourAt = -1.0e9, affordancesAt = -1.0e9;
        };

        Store& S()
        {
            static Store s;
            return s;
        }

        double Now()
        {
            return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        /// @brief Walkable ground: teal, kept off kReachable's green.
        const ImU32 kWalkable = IM_COL32(40, 220, 190, 255);
        /// @brief Ground that holds nothing: amber, kept off kParkour's orange.
        const ImU32 kSteep    = IM_COL32(235, 200, 50, 255);
        /// @brief Parkour's three colours (the user's rule, 2026-12-11), unnatural so none blends into the scenery:
        ///        kParkour everything the ring knows (edges, rails, contact points); kUnreachable a contact found but out
        ///        of use (a ledge refused, a hold past reach); kReachable what can be acted on now (a launch that clears and
        ///        its arc, the hold the hands take, the prediction while anything is on offer).
        const ImU32 kParkour     = IM_COL32(255, 120, 0, 255);
        const ImU32 kUnreachable = IM_COL32(255, 0, 0, 255);
        const ImU32 kReachable   = IM_COL32(0, 255, 128, 255);
        /// @brief What the graph solves toward, read back after it ran (HandTargets).
        const ImU32 kTarget      = IM_COL32(255, 230, 0, 255);
        /// @brief The selected item (ItemReach): its box and its line of text.
        const ImU32 kItem        = IM_COL32(255, 90, 200, 255);
        /// @brief How far past the arm (game units) a place on an item shows fully red.
        constexpr float kItemFar = 60.0f;

        /// @brief Edges read out of the collision's triangles: magenta, nothing else's.
        const ImU32 kMesh        = IM_COL32(255, 60, 255, 255);

        /// @brief kUnreachable through kReachable by `w` (0..1): a hold the hands only partly reach.
        ImU32 ReachColor(float w)
        {
            const float s = std::clamp(w, 0.0f, 1.0f);
            return IM_COL32(static_cast<int>(255.0f * (1.0f - s)), static_cast<int>(255.0f * s), static_cast<int>(128.0f * s), 255);
        }
        const ImU32 kWall     = IM_COL32(240, 60, 60, 255);
        const ImU32 kMiss     = IM_COL32(150, 150, 150, 160);
        const ImU32 kVelocity = IM_COL32(255, 255, 255, 255);
        const ImU32 kDesired  = IM_COL32(60, 200, 255, 255);
        const ImU32 kAirborne = IM_COL32(120, 140, 255, 255);
        const ImU32 kStick      = IM_COL32(255, 220, 40, 255);
        const ImU32 kFacingTick = IM_COL32(255, 255, 255, 255);
        const ImU32 kWantFacing = IM_COL32(230, 90, 230, 255);   ///< the desired facing (locomotion::State::desiredYaw)
        const ImU32 kPast       = IM_COL32(210, 30, 30, 255);   ///< where the player was (the query's past)
        constexpr float kRadToDeg = 57.29578f;

        /// @brief Airborne blue; on the ground, amber (holds nothing) through teal (full support).
        ImU32 GroundColor(Ground g, float support)
        {
            if (g == Ground::Airborne) return kAirborne;
            const float s = std::clamp(support, 0.0f, 1.0f);
            const auto  mix = [s](int lo, int hi) { return static_cast<int>(static_cast<float>(lo) + static_cast<float>(hi - lo) * s); };
            return IM_COL32(mix(235, 40), mix(200, 220), mix(50, 190), 255);
        }

        /// @brief World (Havok units) to screen pixels through the world root camera.
        /// @note NiCamera::WorldPtToScreenPt3 returns the point in the camera's port (0-1, y up); a point behind the
        ///       camera is skipped.
        struct Projector {
            RE::NiCamera* camera = nullptr;
            ImVec2        size;

            bool operator()(const Point& p, ImVec2& out) const
            {
                const RE::NiPoint3 world(p.x * kGameUnitsPerHavok, p.y * kGameUnitsPerHavok, p.z * kGameUnitsPerHavok);
                float x = 0, y = 0, z = 0;
                if (!camera->WorldPtToScreenPt3(world, x, y, z, 1.0e-5f) || z <= 0.0f) return false;
                out = ImVec2(x * size.x, (1.0f - y) * size.y);
                return true;
            }
        };

        void Line(ImDrawList* dl, const Projector& proj, const Point& a, const Point& b, ImU32 color, float thickness)
        {
            ImVec2 sa, sb;
            if (proj(a, sa) && proj(b, sb)) dl->AddLine(sa, sb, color, thickness);
        }

        /// @brief An arrow's head at `sb` (screen), pointing from `sa`.
        void ArrowHead(ImDrawList* dl, const ImVec2& sa, const ImVec2& sb, ImU32 color)
        {
            const float dx = sb.x - sa.x, dy = sb.y - sa.y, len = std::sqrt(dx * dx + dy * dy);
            if (len < 4.0f) return;
            const float ux = dx / len, uy = dy / len, head = (std::min)(14.0f, len * 0.4f);
            dl->AddTriangleFilled(sb, ImVec2(sb.x - ux * head - uy * head * 0.5f, sb.y - uy * head + ux * head * 0.5f),
                                  ImVec2(sb.x - ux * head + uy * head * 0.5f, sb.y - uy * head - ux * head * 0.5f), color);
        }

        /// @brief Blocks of text beside points of the world, on a dark ground so they read over anything. A block that would
        ///        cover an earlier one moves down under it.
        class Labels {
        public:
            struct TextLine {
                std::string text;
                ImU32       color;
            };
            void Add(ImDrawList* dl, const Projector& proj, const Point& at, const std::vector<TextLine>& lines)
            {
                ImVec2 sa;
                if (lines.empty() || !proj(at, sa)) return;
                constexpr float kPad = 4.0f, kAside = 18.0f;
                const float     step = ImGui::GetTextLineHeight();
                ImVec2          size(0.0f, step * static_cast<float>(lines.size()));
                for (const TextLine& l : lines) size.x = (std::max)(size.x, ImGui::CalcTextSize(l.text.c_str()).x);
                Box b{ sa.x + kAside, sa.y - 0.5f * size.y - kPad, sa.x + kAside + size.x + 2.0f * kPad, sa.y + 0.5f * size.y + kPad };
                for (bool moved = true; moved;) {
                    moved = false;
                    for (const Box& o : m_boxes)
                        if (b.x0 < o.x1 && b.x1 > o.x0 && b.y0 < o.y1 && b.y1 > o.y0) {
                            const float down = o.y1 + 1.0f - b.y0;
                            b.y0 += down, b.y1 += down;
                            moved = true;
                        }
                }
                m_boxes.push_back(b);
                dl->AddRectFilled(ImVec2(b.x0, b.y0), ImVec2(b.x1, b.y1), IM_COL32(0, 0, 0, 170), 3.0f);
                float y = b.y0 + kPad;
                for (const TextLine& l : lines) {
                    dl->AddText(ImVec2(b.x0 + kPad, y), l.color, l.text.c_str());
                    y += step;
                }
            }

        private:
            struct Box {
                float x0, y0, x1, y1;
            };
            std::vector<Box> m_boxes;
        };

        void Arrow(ImDrawList* dl, const Projector& proj, const Point& from, const Point& velocity, ImU32 color)
        {
            const Point to{ from.x + velocity.x * kArrowSeconds, from.y + velocity.y * kArrowSeconds, from.z + velocity.z * kArrowSeconds };
            ImVec2 sa, sb;
            if (!proj(from, sa) || !proj(to, sb)) return;
            dl->AddLine(sa, sb, color, 3.0f);
            ArrowHead(dl, sa, sb, color);
        }

        /// @brief Gravity as she feels it, from her middle: at rest it ends between her feet, and off them she is out of balance by as much.
        /// @note  Black, with a light edge to be seen by at night. No longer than three times her weight, however hard she lands.
        void DrawWeight(ImDrawList* dl, const Projector& proj, const Controller& c)
        {
            constexpr float kMiddle = 68.0f / kGameUnitsPerHavok, kMost = 3.0f;
            const float     pull    = std::sqrt(c.weight.x * c.weight.x + c.weight.y * c.weight.y + c.weight.z * c.weight.z);
            const float     reach   = pull > kMost ? kMiddle * kMost / pull : kMiddle;
            const Point     from{ c.feet.x, c.feet.y, c.feet.z + kMiddle };
            const Point     to{ from.x + c.weight.x * reach, from.y + c.weight.y * reach, from.z + c.weight.z * reach };
            ImVec2          sa, sb;
            if (!proj(from, sa) || !proj(to, sb)) return;
            dl->AddLine(sa, sb, IM_COL32(235, 235, 235, 200), 7.0f);
            dl->AddCircleFilled(sb, 8.0f, IM_COL32(235, 235, 235, 200));
            dl->AddLine(sa, sb, IM_COL32(0, 0, 0, 255), 4.0f);
            dl->AddCircleFilled(sb, 6.0f, IM_COL32(0, 0, 0, 255));
        }

        void Ring(ImDrawList* dl, const Projector& proj, const Point& c, float radius, ImU32 color)
        {
            constexpr int kSegments = 24;
            Point prev{ c.x + radius, c.y, c.z };
            for (int i = 1; i <= kSegments; i++) {
                const float a = 6.2831853f * static_cast<float>(i) / kSegments;
                const Point p{ c.x + radius * std::cos(a), c.y + radius * std::sin(a), c.z };
                Line(dl, proj, prev, p, color, 1.5f);
                prev = p;
            }
        }

        const ImU32 kShape    = IM_COL32(0, 210, 210, 200);
        const ImU32 kBody     = IM_COL32(255, 120, 190, 255);   ///< the room her body takes up
        const ImU32 kPogoPush = IM_COL32(170, 120, 255, 255);  ///< violet (Box3D's lime green is kReachable's): the spring pushes the feet up
        const ImU32 kPogoPull = IM_COL32(0, 191, 255, 255);    ///< Box3D's deep sky blue: it pulls them down
        const ImU32 kPogoIdle = IM_COL32(211, 211, 211, 255);
        const ImU32 kPogoRest = IM_COL32(255, 255, 255, 255);
        /// @brief Below this rate (Havok units/s, about 1 game unit/s) the spring reads as at rest.
        constexpr float kPogoIdleRate = 0.015f;

        Point Add(const Point& p, const Point& d, float s) { return { p.x + d.x * s, p.y + d.y * s, p.z + d.z * s }; }

        /// @brief A circle of `radius` round `c` in the plane of the unit vectors `u`, `v`, from angle `from` to `to`.
        void Arc(ImDrawList* dl, const Projector& proj, const Point& c, const Point& u, const Point& v, float radius, float from, float to,
                 int segments, ImU32 color)
        {
            Point prev = Add(Add(c, u, radius * std::cos(from)), v, radius * std::sin(from));
            for (int i = 1; i <= segments; i++) {
                const float a = from + (to - from) * static_cast<float>(i) / segments;
                const Point p = Add(Add(c, u, radius * std::cos(a)), v, radius * std::sin(a));
                Line(dl, proj, prev, p, color, 1.5f);
                prev = p;
            }
        }

        /// @brief A capsule as a wireframe: a ring at each end of its segment, four side lines, and two half circles over
        ///        each end's cap.
        void DrawCapsule(ImDrawList* dl, const Projector& proj, const Capsule& c, ImU32 color)
        {
            constexpr float kPi = 3.14159265f;
            Point       axis{ c.b.x - c.a.x, c.b.y - c.a.y, c.b.z - c.a.z };
            const float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
            axis            = len > 1.0e-5f ? Point{ axis.x / len, axis.y / len, axis.z / len } : Point{ 0.0f, 0.0f, 1.0f };
            const Point helper = std::fabs(axis.z) < 0.9f ? Point{ 0.0f, 0.0f, 1.0f } : Point{ 1.0f, 0.0f, 0.0f };
            Point       u{ axis.y * helper.z - axis.z * helper.y, axis.z * helper.x - axis.x * helper.z, axis.x * helper.y - axis.y * helper.x };
            const float ul = std::sqrt(u.x * u.x + u.y * u.y + u.z * u.z);
            u              = { u.x / ul, u.y / ul, u.z / ul };
            const Point v{ axis.y * u.z - axis.z * u.y, axis.z * u.x - axis.x * u.z, axis.x * u.y - axis.y * u.x };
            Arc(dl, proj, c.a, u, v, c.radius, 0.0f, 2.0f * kPi, 20, color);
            Arc(dl, proj, c.b, u, v, c.radius, 0.0f, 2.0f * kPi, 20, color);
            for (const Point& side : { u, v, Point{ -u.x, -u.y, -u.z }, Point{ -v.x, -v.y, -v.z } })
                Line(dl, proj, Add(c.a, side, c.radius), Add(c.b, side, c.radius), color, 1.5f);
            const Point down{ -axis.x, -axis.y, -axis.z };
            Arc(dl, proj, c.b, u, axis, c.radius, 0.0f, kPi, 10, color);
            Arc(dl, proj, c.b, v, axis, c.radius, 0.0f, kPi, 10, color);
            Arc(dl, proj, c.a, u, down, c.radius, 0.0f, kPi, 10, color);
            Arc(dl, proj, c.a, v, down, c.radius, 0.0f, kPi, 10, color);
        }

        void DrawBox(ImDrawList* dl, const Projector& proj, const Point& lo, const Point& hi, ImU32 color)
        {
            auto corner = [&](int i) { return Point{ i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z }; };
            for (int i = 0; i < 8; i++)
                for (int bit = 1; bit < 8; bit <<= 1)
                    if (!(i & bit)) Line(dl, proj, corner(i), corner(i | bit), color, 1.5f);
        }

        /// @brief The selected item: its box, the line from the shoulder that would reach, and the place the palm would go,
        ///        green where the arm alone reaches, redder the more the body would have to make up; a cross with no hand.
        void DrawItemReach(ImDrawList* dl, const Projector& proj, const ItemReach& r)
        {
            if (r.hasBox)
                for (std::size_t i = 0; i < r.box.size(); i++)
                    for (std::size_t bit = 1; bit < r.box.size(); bit <<= 1)
                        if (!(i & bit)) Line(dl, proj, r.box[i], r.box[i | bit], kItem, 1.5f);
            const ImU32 color = r.hasHand ? ReachColor(1.0f - r.armShort / kItemFar) : kMiss;
            Line(dl, proj, r.shoulder, r.at, color, 2.0f);
            ImVec2 at;
            if (!proj(r.at, at)) return;
            if (r.hasHand) {
                dl->AddCircleFilled(at, 7.0f, color);
                dl->AddCircle(at, 8.5f, IM_COL32(0, 0, 0, 200), 16, 1.5f);
            } else {
                dl->AddLine(ImVec2(at.x - 7, at.y - 7), ImVec2(at.x + 7, at.y + 7), kUnreachable, 3.0f);
                dl->AddLine(ImVec2(at.x - 7, at.y + 7), ImVec2(at.x + 7, at.y - 7), kUnreachable, 3.0f);
            }
        }

        /// @brief The pogo as Box3D draws its joint: a zigzag spring from the floating shape's bottom down to the floor it
        ///        holds the feet to, coloured by what it does, and a white cross at its rest point (the feet).
        void DrawPogo(ImDrawList* dl, const Projector& proj, const Controller& c)
        {
            const Ray&  ray   = c.rays[c.pogoRay];
            const Point top{ ray.top.x, ray.top.y, c.feet.z + c.lift };
            const Point floor{ ray.top.x, ray.top.y, ray.hitZ };
            const Point rest{ ray.top.x, ray.top.y, c.feet.z };
            const ImU32 color = c.pogoRate > kPogoIdleRate ? kPogoPush : c.pogoRate < -kPogoIdleRate ? kPogoPull : kPogoIdle;
            ImVec2      st, sf;
            if (!proj(top, st) || !proj(floor, sf)) return;
            const float dx = sf.x - st.x, dy = sf.y - st.y, len = std::sqrt(dx * dx + dy * dy);
            if (len > 1.0f) {
                constexpr int   kSegments = 12;
                constexpr float kWidth    = 6.0f;
                const float     nx = -dy / len, ny = dx / len;
                ImVec2          prev = st;
                for (int i = 1; i <= kSegments; i++) {
                    const float  side = i == kSegments ? 0.0f : (i & 1) ? kWidth : -kWidth;
                    const float  f    = static_cast<float>(i) / kSegments;
                    const ImVec2 p(st.x + dx * f + nx * side, st.y + dy * f + ny * side);
                    dl->AddLine(prev, p, color, 2.0f);
                    prev = p;
                }
            }
            dl->AddCircleFilled(st, 4.0f, color);
            dl->AddCircleFilled(sf, 4.0f, color);
            ImVec2 sr;
            if (proj(rest, sr)) {
                dl->AddLine(ImVec2(sr.x - 7, sr.y), ImVec2(sr.x + 7, sr.y), kPogoRest, 2.0f);
                dl->AddLine(ImVec2(sr.x, sr.y - 7), ImVec2(sr.x, sr.y + 7), kPogoRest, 2.0f);
            }
        }

        /// @brief The horizontal unit direction of a Skyrim heading (radians clockwise from +y).
        Point Direction(float heading) { return { std::sin(heading), std::cos(heading), 0.0f }; }

        /// @brief A short tick across the ring at `heading`: the body's facing.
        void Tick(ImDrawList* dl, const Projector& proj, const Point& c, float radius, float heading, ImU32 color)
        {
            const Point d = Direction(heading);
            Line(dl, proj, { c.x + d.x * radius * 0.7f, c.y + d.y * radius * 0.7f, c.z },
                 { c.x + d.x * radius * 1.3f, c.y + d.y * radius * 1.3f, c.z }, color, 3.0f);
        }

        /// @brief A small arrowhead on the ring pointing out at `heading`: where the stick asks to go.
        void RingArrow(ImDrawList* dl, const Projector& proj, const Point& c, float radius, float heading, ImU32 color)
        {
            const Point d = Direction(heading);
            const Point n{ -d.y, d.x, 0.0f };
            const Point tip{ c.x + d.x * radius * 1.45f, c.y + d.y * radius * 1.45f, c.z };
            const Point left{ c.x + d.x * radius + n.x * radius * 0.25f, c.y + d.y * radius + n.y * radius * 0.25f, c.z };
            const Point right{ c.x + d.x * radius - n.x * radius * 0.25f, c.y + d.y * radius - n.y * radius * 0.25f, c.z };
            ImVec2 st, sl, sr;
            if (proj(tip, st) && proj(left, sl) && proj(right, sr)) dl->AddTriangleFilled(st, sl, sr, color);
        }

        float HorizontalSpeed(const Point& v) { return std::sqrt(v.x * v.x + v.y * v.y) * kGameUnitsPerHavok; }

        /// @brief A ledge as a bar along its edge (across `normal`), `half` each way, with a post down `height` at its middle.
        void Ledge(ImDrawList* dl, const Projector& proj, const Point& at, const Point& normal, float half, float height, ImU32 color, float thickness)
        {
            const Point along{ -normal.y, normal.x, 0.0f };
            Line(dl, proj, Add(at, along, -half), Add(at, along, half), color, thickness);
            Line(dl, proj, at, { at.x, at.y, at.z - height }, color, thickness * 0.5f);
        }

        /// @brief The ring's records: each front edge, a fence's back edge and the rails between, a top's rails as far
        ///        as it was seen to run; faded toward expiry.
        void DrawAffordances(ImDrawList* dl, const Projector& proj, const Affordances& a)
        {
            if (!core::debug::On("parkour.affordances")) return;
            for (int i = 0; i < a.postCount && i < Affordances::kMax; i++) {
                ImVec2 post;
                if (proj(a.posts[static_cast<std::size_t>(i)], post)) dl->AddNgon(post, 8.0f, kParkour, 4, 2.5f);
            }
            for (int i = 0; i < a.count && i < Affordances::kMax; i++) {
                const Affordances::Edge& e = a.edges[static_cast<std::size_t>(i)];
                const int   alpha = 70 + static_cast<int>(185.0f * std::clamp(e.fresh, 0.0f, 1.0f));
                const ImU32 color = (kParkour & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
                /// @note Along the path: the front edge, the back one behind it, and rails across its ends. A gap (a step
                ///       between sections, a post) is a thin line; an end still being followed has a dot.
                const auto back = [&](const Affordances::EdgePoint& p) { return Add(p.at, Point{ -p.normal.x, -p.normal.y, 0.0f }, e.depth); };
                const int  last = (std::min)(e.first + e.count, a.pointCount) - 1;
                if (last < e.first) continue;
                const Affordances::EdgePoint *from = &a.points[static_cast<std::size_t>(e.first)], *to = &a.points[static_cast<std::size_t>(last)];
                for (const Affordances::EdgePoint* p = from + 1; p <= to; p++) {
                    Line(dl, proj, p[-1].at, p->at, color, p->gap ? 1.0f : 3.0f);
                    if (e.fence && !p->gap) Line(dl, proj, back(p[-1]), back(*p), color, 2.0f);
                }
                Line(dl, proj, from->at, back(*from), color, 1.5f);
                Line(dl, proj, to->at, back(*to), color, 1.5f);
                ImVec2 end;
                if (!e.fromEnds && proj(from->at, end)) dl->AddCircle(end, 4.0f, color, 8, 1.5f);
                if (!e.toEnds && proj(to->at, end)) dl->AddCircle(end, 4.0f, color, 8, 1.5f);
            }
        }

        /// @brief A spot she fits on and cannot get to from here: a soft blue, between the greens and the red.
        const ImU32 kLater = IM_COL32(130, 160, 255, 255);
        ImU32       ColorOf(Spots::Kind k) { return k == Spots::Kind::Red ? kWall : k == Spots::Kind::Later ? kLater : k == Spots::Kind::Waiting ? kMiss : kReachable; }

        /// @brief Every spot as a ring at her feet, and the nearest as her whole body: green where she can go (the pick thick), blue where she fits
        ///        but cannot get to from here, red where she does not fit, crossed where something is in her way. Each but a plain green says why.
        void DrawSpots(ImDrawList* dl, const Projector& proj, const Spots& p)
        {
            if (!core::debug::On("parkour.spots")) return;
            const auto faint = [](ImU32 c, unsigned alpha) { return (c & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT); };
            for (const Spots::Ring& r : p.rings) Ring(dl, proj, r.at, 0.09f, faint(ColorOf(r.kind), r.kind == Spots::Kind::Waiting ? 90u : 190u));
            Labels labels;
            for (const Spots::Body& b : p.bodies) {
                const bool  pick  = b.kind == Spots::Kind::Pick, red = b.kind == Spots::Kind::Red;
                const ImU32 color = faint(ColorOf(b.kind), pick ? 255u : red ? 220u : b.kind == Spots::Kind::Now ? 170u : 120u);
                for (int i = 0; i < p.shapeCount; ++i) {
                    const Capsule& c = p.shape[static_cast<std::size_t>(i)];
                    Capsule        there{ { c.a.x + b.at.x, c.a.y + b.at.y, c.a.z + b.at.z }, { c.b.x + b.at.x, c.b.y + b.at.y, c.b.z + b.at.z }, c.radius };
                    DrawCapsule(dl, proj, there, color);
                    if (pick) there.radius *= 1.04f, DrawCapsule(dl, proj, there, color);
                }
                if (p.boxed) {
                    const auto there = [&](const Point& q) { return Point{ q.x + b.at.x, q.y + b.at.y, q.z + b.at.z }; };
                    DrawBox(dl, proj, there(p.boxMin), there(p.boxMax), color);
                    if (pick) DrawBox(dl, proj, Add(there(p.boxMin), { -1.0f, -1.0f, 0.0f }, 0.02f), Add(there(p.boxMax), { 1.0f, 1.0f, 0.0f }, 0.02f), color);
                }
                ImVec2 at;
                if (b.touched && proj(b.hit, at)) {
                    dl->AddLine(ImVec2(at.x - 8, at.y - 8), ImVec2(at.x + 8, at.y + 8), kWall, 3.5f);
                    dl->AddLine(ImVec2(at.x - 8, at.y + 8), ImVec2(at.x + 8, at.y - 8), kWall, 3.5f);
                }
                if (!*b.why && !pick) continue;
                std::vector<Labels::TextLine> lines;
                if (*b.move) lines.push_back({ b.move, ColorOf(b.kind) });
                if (*b.why) lines.push_back({ b.touched ? std::format("{}, {:.0f} up", b.why, b.hitUp) : std::string(b.why), red ? kWall : kMiss });
                labels.Add(dl, proj, b.touched ? b.hit : Point{ b.at.x, b.at.y, b.at.z + 0.9f }, lines);
            }
        }

        /// @brief The nodes: dim links, the way in white over them, leaps as arcs by what she has to spare; a ring for a crossing, a dot for an
        ///        end, a small square for a post. Violet along the lips her hands can hold, paler where she would hang free, a tick out from each;
        ///        thin pink between two she could get from one to the other of without a leap. Green is Jump's: thick what a press does now, thin
        ///        what that leads to, numbered, with a ring round the place it was chosen for.
        void DrawNodes(ImDrawList* dl, const Projector& proj, const Nodes& p)
        {
            if (!core::debug::On("parkour.nodes")) return;
            constexpr ImU32 kDim = IM_COL32(120, 160, 200, 130), kBorder = IM_COL32(160, 160, 160, 60), kTop = IM_COL32(190, 190, 190, 90);
            constexpr ImU32 kHold = IM_COL32(205, 110, 255, 235), kHoldFree = IM_COL32(225, 190, 255, 170);
            const auto      spare = [](float s, unsigned alpha) { return s > 0.3f ? IM_COL32(90, 230, 120, alpha) : s > 0.12f ? IM_COL32(240, 220, 70, alpha) : IM_COL32(255, 140, 40, alpha); };
            for (const Point& t : p.tops)
                if (ImVec2 at; proj(t, at)) dl->AddRectFilled(ImVec2(at.x - 1.0f, at.y - 1.0f), ImVec2(at.x + 1.0f, at.y + 1.0f), kTop);
            for (const bool way : { false, true })
                for (const Nodes::Line& l : p.lines) {
                    const bool jump = l.kind == Nodes::Line::Jump || l.kind == Nodes::Line::JumpOn;
                    if ((jump || l.kind == Nodes::Line::Way || l.kind == Nodes::Line::Leap) != way) continue;
                    if (l.kind == Nodes::Line::Low) {
                        Line(dl, proj, l.points.front(), l.points.back(), kParkour, 2.0f);
                        continue;
                    }
                    if (jump) {
                        for (std::size_t i = 1; i < l.points.size(); ++i) Line(dl, proj, l.points[i - 1], l.points[i], kReachable, l.kind == Nodes::Line::Jump ? 6.0f : 3.0f);
                        continue;
                    }
                    const ImU32 color = l.kind == Nodes::Line::SectionLeap ? IM_COL32(80, 220, 255, 230) : l.kind == Nodes::Line::SectionClimb ? IM_COL32(120, 255, 120, 230) : l.kind == Nodes::Line::SectionDrop ? IM_COL32(255, 170, 60, 230) : l.kind == Nodes::Line::WallApex ? IM_COL32(255, 230, 80, 240) : l.kind == Nodes::Line::WallTop ? IM_COL32(200, 200, 200, 160) : l.kind == Nodes::Line::WallFoot ? IM_COL32(160, 120, 255, 170) : l.kind == Nodes::Line::Border ? kBorder : l.kind == Nodes::Line::Hold ? kHold : l.kind == Nodes::Line::HoldFree ? kHoldFree : l.kind == Nodes::Line::HoldReach ? IM_COL32(255, 120, 190, 255) : l.kind == Nodes::Line::Link ? kDim : l.kind == Nodes::Line::Other ? IM_COL32(170, 200, 230, 200)
                                      : l.kind == Nodes::Line::OtherLeap ? spare(l.spare, 130) : l.kind == Nodes::Line::Leap ? spare(l.spare, 255) : kVelocity;
                    const float thick = l.kind == Nodes::Line::SectionLeap || l.kind == Nodes::Line::SectionClimb || l.kind == Nodes::Line::SectionDrop || l.kind == Nodes::Line::WallApex ? 3.0f : l.kind == Nodes::Line::WallTop || l.kind == Nodes::Line::WallFoot ? 1.5f : l.kind == Nodes::Line::Border ? 1.0f : l.kind == Nodes::Line::Link || l.kind == Nodes::Line::OtherLeap || l.kind == Nodes::Line::HoldReach ? 2.0f : l.kind == Nodes::Line::Other ? 3.0f : 5.0f;
                    for (std::size_t i = 1; i < l.points.size(); ++i) {
                        Line(dl, proj, l.points[i - 1], l.points[i], color, thick);
                        /// @note The way's leaps are white too, inside their colour.
                        if (l.kind == Nodes::Line::Leap) Line(dl, proj, l.points[i - 1], l.points[i], kVelocity, 2.0f);
                    }
                }
            Labels labels;
            for (const Nodes::Node& n : p.nodes) {
                ImVec2 at;
                if (!proj(n.at, at)) continue;
                const ImU32 color = !n.fits ? kWall : n.choice ? kVelocity : kDim | IM_COL32_A_MASK;
                switch (n.kind) {
                case Nodes::Kind::Crossing: dl->AddCircle(at, n.choice ? 10.0f : 8.0f, color, 18, 3.0f); break;
                case Nodes::Kind::End: dl->AddCircleFilled(at, n.choice ? 7.0f : 5.0f, color, 12); break;
                case Nodes::Kind::Post: dl->AddRect(ImVec2(at.x - 6.0f, at.y - 6.0f), ImVec2(at.x + 6.0f, at.y + 6.0f), color, 0.0f, 0, 2.5f); break;
                case Nodes::Kind::Hold: dl->AddNgon(at, n.choice ? 9.0f : 6.0f, n.choice ? kVelocity : kHold, 4, 3.0f); break;
                default: dl->AddCircle(at, 3.0f, color, 8, 1.5f); break;
                }
                if (!n.jump.empty()) {
                    if (n.goal) dl->AddCircle(at, 15.0f, kReachable, 20, 3.0f);
                    labels.Add(dl, proj, n.at, { { n.jump, kReachable } });
                } else if (*n.foot) labels.Add(dl, proj, n.at, { { n.foot, kTarget } });
                else if (n.kind == Nodes::Kind::Crossing) labels.Add(dl, proj, n.at, { { std::format("crossing, {} ways", n.arms), color } });
                else if (n.choice && *n.end) labels.Add(dl, proj, n.at, { { n.end, color } });
            }
        }

        /// @brief A footprint where each foot comes down next: yellow, filled in as it nears; a thin line from where the clip alone would put it
        ///        when it was moved to fit, and red there when there is no place for it.
        void DrawFeet(ImDrawList* dl, const Projector& proj, const Feet& f)
        {
            if (!core::debug::On("feet.next-footsteps")) return;
            constexpr float kUnit = 1.0f / kGameUnitsPerHavok;
            for (std::size_t i = 0; i < 2; ++i) {
                const Feet::Foot& foot = f.feet[i];
                if (!foot.found) continue;
                const float s = std::sin(foot.yaw), c = std::cos(foot.yaw), nz = (std::max)(foot.normal.z, 0.2f);
                /// @brief The sole's outline: across (+ her right) and ahead of the bone, game units, a little narrower at the heel.
                constexpr float kSole[8][2] = { { -2.5f, -5.0f }, { -3.2f, 2.0f }, { -4.5f, 9.0f }, { -2.5f, 15.0f }, { 2.0f, 15.0f }, { 4.2f, 9.0f }, { 3.2f, 2.0f }, { 2.5f, -5.0f } };
                ImVec2 print[8];
                bool   seen = true;
                for (int p = 0; p < 8; ++p) {
                    const float x = kSole[p][0] * c + kSole[p][1] * s, y = -kSole[p][0] * s + kSole[p][1] * c;
                    const float up = foot.fits ? -(foot.normal.x * x + foot.normal.y * y) / nz : 0.0f;
                    seen = seen && proj({ foot.place.x + x * kUnit, foot.place.y + y * kUnit, foot.place.z + (up + 0.8f) * kUnit }, print[p]);
                }
                if (!seen) continue;
                const ImU32 color = foot.fits ? kTarget : kWall;
                const int   fill  = static_cast<int>(150.0f * std::clamp(1.0f - foot.in / 0.6f, 0.1f, 1.0f));
                dl->AddConvexPolyFilled(print, 8, (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(fill) << IM_COL32_A_SHIFT));
                dl->AddPolyline(print, 8, color, ImDrawFlags_Closed, 2.5f);
                if (foot.fits && foot.moved > 0.0f) {
                    const Point from{ foot.clip.x, foot.clip.y, foot.place.z };
                    Line(dl, proj, from, foot.place, kMiss, 2.0f);
                    ImVec2 at;
                    if (proj(from, at)) dl->AddCircle(at, 4.0f, kMiss, 10, 2.0f);
                }
                ImVec2 at;
                if (proj(foot.place, at)) dl->AddText(ImVec2(at.x + 10.0f, at.y - 6.0f), color, std::format("{} {:.1f}", i ? "R" : "L", foot.in).c_str());
            }
        }

        /// @brief The place query: the shape underfoot (teal where it runs, amber to a drop, red to a wall), and a green arrow
        ///        to everything she could do, its move and score written beside its head with why it lost. The pick is solid
        ///        (white for a leap to no place), the rest brighter the higher they score, and thin when her body cannot as she
        ///        goes now.
        void DrawPlaces(ImDrawList* dl, const Projector& proj, const Places& p)
        {
            if (!core::debug::On("parkour.next-move")) return;
            for (int i = 0; i < p.wayCount && i < Places::kWays; i++) {
                const Places::Way& w = p.ways[static_cast<std::size_t>(i)];
                const ImU32        c = w.drop ? kSteep : w.wall ? kWall : kWalkable;
                Line(dl, proj, p.at, w.at, c, 1.5f);
                ImVec2 end;
                if (proj(w.at, end)) dl->AddCircleFilled(end, 3.0f, c);
            }
            Labels labels;
            /// @note The beam she is on: white, a ring at each end, and what it ends in.
            for (int i = 1; i < p.railCount && i < Places::kRail; i++)
                Line(dl, proj, p.rail[static_cast<std::size_t>(i - 1)], p.rail[static_cast<std::size_t>(i)], kVelocity, 5.0f);
            if (p.railCount > 1)
                for (const bool last : { false, true }) {
                    const Point& tip = p.rail[static_cast<std::size_t>(last ? p.railCount - 1 : 0)];
                    ImVec2       st;
                    if (proj(tip, st)) dl->AddCircle(st, 9.0f, kVelocity, 16, 3.0f);
                    labels.Add(dl, proj, tip, { { std::string(last ? p.railTo : p.railFrom), kVelocity } });
                }
            /// @note The pick last, over the rest; its label first, so it is the one that stays put.
            for (const bool text : { false, true })
                for (const bool picked : { text, !text })
                    for (int i = 0; i < p.optionCount && i < Places::kOptions; i++) {
                        const Places::Option& o = p.options[static_cast<std::size_t>(i)];
                        if (o.picked != picked) continue;
                        const int   alpha = o.picked ? 255 : o.possible ? 70 + static_cast<int>(150.0f * std::clamp(o.score, 0.0f, 1.0f)) : 70;
                        const ImU32 base  = o.picked && p.nowhere ? kVelocity : kReachable;
                        const ImU32 color = (base & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
                        if (text) {
                            std::vector<Labels::TextLine> lines{ { std::format("{} {:.2f}", o.move, o.score), o.possible ? base : kMiss } };
                            if (*o.why) lines.push_back({ o.why, o.possible ? kMiss : kUnreachable });
                            labels.Add(dl, proj, o.arc.back(), lines);
                            continue;
                        }
                        for (std::size_t k = 1; k < o.arc.size(); k++) Line(dl, proj, o.arc[k - 1], o.arc[k], color, o.picked ? 4.0f : o.possible ? 2.5f : 1.5f);
                        ImVec2 sa, sb;
                        if (proj(o.arc[o.arc.size() - 3], sa) && proj(o.arc.back(), sb)) ArrowHead(dl, sa, sb, color);
                    }
            ImVec2 at;
            if (!p.moves || !proj(p.to, at)) return;
            /// @note Filled when it goes by itself, a ring when it waits for Jump.
            const ImU32 color = p.nowhere ? kVelocity : kReachable;
            if (p.needsJump) dl->AddCircle(at, 12.0f, color, 20, 3.5f);
            else dl->AddCircleFilled(at, 12.0f, color);
            dl->AddCircle(at, 15.0f, IM_COL32(0, 0, 0, 200), 20, 1.5f);
        }

        void DrawParkour(ImDrawList* dl, const Projector& proj, const Parkour& k)
        {
            if (!core::debug::On("parkour.launch")) return;
            /// @note The record in reach: its edge thick, the one a request would act on, and the hand hold on it.
            if (k.haveReach) {
                const ImU32 reach = ReachColor(k.holdWeight);
                for (int i = 1; i < k.reachCount && i < Parkour::kReachPoints; i++) Line(dl, proj, k.reachEdge[i - 1], k.reachEdge[i], reach, 5.0f);
                ImVec2 hold;
                if (proj(k.handHold, hold)) {
                    dl->AddCircle(hold, 8.0f, reach, 16, 2.5f);
                    dl->AddLine(ImVec2(hold.x - 6, hold.y), ImVec2(hold.x + 6, hold.y), reach, 2.0f);
                    dl->AddLine(ImVec2(hold.x, hold.y - 6), ImVec2(hold.x, hold.y + 6), reach, 2.0f);
                }
            }
            if (!k.seen) return;
            constexpr float kHalf = 0.4f;   ///< Havok units each way along the edge (28 game units)
            const ImU32     color = k.interactable ? kReachable : kUnreachable;
            const float     drop  = k.height / kGameUnitsPerHavok;
            Ledge(dl, proj, k.frontLedge, k.frontNormal, kHalf, drop, color, 3.0f);
            if (k.hasBack) {
                Ledge(dl, proj, k.backLedge, k.frontNormal, kHalf, 0.0f, color, 2.0f);
                const Point along{ -k.frontNormal.y, k.frontNormal.x, 0.0f };
                for (const float side : { -kHalf, kHalf }) Line(dl, proj, Add(k.frontLedge, along, side), Add(k.backLedge, along, side), color, 1.5f);
            }
            for (int i = 1; i < k.arcCount && i < Parkour::kArc; i++) Line(dl, proj, k.arc[i - 1], k.arc[i], kReachable, 2.0f);
            ImVec2 at;
            if (k.arcCount > 0 && proj(k.arc[0], at)) dl->AddCircleFilled(at, k.launchIn >= 0.0f ? 7.0f : 4.0f, kReachable);
        }

        bool Active()
        {
            if (!On()) return false;
            auto* ui = RE::UI::GetSingleton();
            if (!ui || ui->GameIsPaused() || !RE::Main::WorldRootCamera()) return false;
            Store&       s = S();
            const double now = Now();
            std::scoped_lock lock(s.lock);
            return now - s.ctrlAt < kStale || now - s.predAt < kStale;
        }

        void Draw()
        {
            Store&     s = S();
            Controller c;
            Prediction p;
            Movement   mv;
            Matching   m;
            Parkour     pk;
            Affordances af;
            HandTargets ht;
            Body        body;
            bool        haveBody = false;
            Places      pl;
            bool       havePlaces = false;
            MeshEdges  me;
            bool       haveMesh = false;
            Spots      sp;
            bool       haveSpots = false;
            Nodes      nd;
            bool       haveNodes = false;
            Feet       ft;
            bool       haveFeet = false;
            RootOffset ro;
            bool       haveRoot = false;
            ItemReach  ir;
            bool       haveItem = false;
            bool       haveCtrl, havePred, haveMove, haveMatch, haveParkour, haveAffordances, haveTargets;
            {
                const double now = Now();
                std::scoped_lock lock(s.lock);
                c = s.ctrl, p = s.pred, mv = s.move, m = s.match, pk = s.parkour, af = s.affordances;
                haveAffordances = now - s.affordancesAt < kStale;
                ht              = s.handTargets;
                haveBody        = now - s.bodyAt < kStale;
                if (haveBody) body = s.body;
                haveTargets     = now - s.handTargetsAt < kStale;
                pl              = s.places;
                havePlaces      = now - s.placesAt < kStale;
                haveMesh        = now - s.meshEdgesAt < kStale;
                if (haveMesh) me = s.meshEdges;
                haveSpots       = now - s.spotsAt < kStale;
                if (haveSpots) sp = s.spots;
                haveNodes       = now - s.nodesAt < kStale;
                if (haveNodes) nd = s.nodes;
                haveFeet        = now - s.feetAt < kStale;
                if (haveFeet) ft = s.feet;
                haveRoot        = now - s.rootOffsetAt < kStale;
                if (haveRoot) ro = s.rootOffset;
                ir              = s.itemReach;
                haveItem        = now - s.itemReachAt < kItemStale;
                haveCtrl = now - s.ctrlAt < kStale;
                havePred = now - s.predAt < kStale;
                haveMove = now - s.moveAt < kStale;
                haveMatch = now - s.matchAt < kStale;
                haveParkour = now - s.parkourAt < kStale;
            }
            /// @brief The prediction sees something parkour can do (a launch over what lies ahead, or a record in reach):
            ///        it is drawn in kReachable.
            const bool interact = haveParkour && (pk.offers & ~1u) != 0;
            const Projector proj{ RE::Main::WorldRootCamera(), ImGui::GetIO().DisplaySize };
            if (!proj.camera) return;
            ImDrawList* dl = ImGui::GetBackgroundDrawList();
            /// @note Each drawing is its own debug list entry (debug.json), read once a frame.
            const bool capsule = core::debug::On("collision.capsule"), hull = core::debug::On("collision.floating-hull"),
                       rays = core::debug::On("collision.floor-rays"), pogo = core::debug::On("collision.pogo"),
                       parts = core::debug::On("collision.body-parts"), arrows = core::debug::On("movement.arrows"),
                       facing = core::debug::On("movement.facing"), predicted = core::debug::On("movement.predicted-path"),
                       past = core::debug::On("movement.past-path"), mesh = core::debug::On("parkour.mesh-edges"),
                       root = core::debug::On("feet.root-offset"), targets = core::debug::On("hands.targets");

            if (haveCtrl) {
                if (capsule)
                    for (int i = 0; i < c.capsuleCount; i++) DrawCapsule(dl, proj, c.capsules[i], kShape);
                if (hull)
                    for (int e = 0; e < c.hullEdgeCount; e++) Line(dl, proj, c.hullPoints[c.hullEdges[e][0]], c.hullPoints[c.hullEdges[e][1]], kShape, 1.5f);
                if (capsule && c.otherShape) DrawBox(dl, proj, c.boxMin, c.boxMax, kShape);
                if (pogo && c.pogo) DrawPogo(dl, proj, c);
                if (rays) Ring(dl, proj, c.feet, c.radius, GroundColor(c.verdict, c.support));
                for (int e = 0; rays && e < c.endCount; e++) Ring(dl, proj, c.ends[e], c.radius, GroundColor(c.verdict, c.support));
                for (int i = 0; rays && i < c.rayCount; i++) {
                    const Ray& ray = c.rays[i];
                    if (!ray.cast) continue;
                    const ImU32 color = !ray.hit ? kMiss : ray.walkable ? kWalkable : ray.wall ? kWall : kSteep;
                    const Point end   = ray.hit ? Point{ ray.top.x, ray.top.y, ray.hitZ } : ray.bottom;
                    Line(dl, proj, ray.top, end, color, 1.5f);
                    ImVec2 at;
                    if (ray.hit && proj(end, at)) dl->AddCircleFilled(at, 3.0f, color);
                }
                const Point chest{ c.feet.x, c.feet.y, c.feet.z + c.height * 0.5f };
                if (arrows) {
                    Arrow(dl, proj, chest, c.desired, kDesired);
                    Arrow(dl, proj, chest, c.slide, kSteep);
                    Arrow(dl, proj, chest, c.momentum, kVelocity);
                    DrawWeight(dl, proj, c);
                }
            }

            if (haveBody && parts)
                for (const Capsule& part : body.parts) DrawCapsule(dl, proj, part, kBody);

            if (haveCtrl && haveMove && facing) {
                Tick(dl, proj, c.feet, c.radius, mv.yaw, kFacingTick);
                if (mv.haveStick) RingArrow(dl, proj, c.feet, c.radius, mv.stickYaw, kStick);
                if (mv.haveDesired) RingArrow(dl, proj, c.feet, c.radius, mv.desiredYaw, kWantFacing);
            }

            if (havePred && predicted) {
                Point prev = haveCtrl ? c.feet : p.path[0];
                for (int i = 0; i < p.pathCount && i < Prediction::kPath; i++) {
                    Line(dl, proj, prev, p.path[i], interact ? kReachable : GroundColor(p.pathGround[i], p.pathSupport[i]), 3.0f);
                    prev = p.path[i];
                }
                /// @note Black, as the pull she feels: where her weight goes by itself, and from it a rung to where she is asked to be by then.
                Point on = haveCtrl ? c.feet : p.path[0];
                for (const auto& [color, thick] : { std::pair{ IM_COL32(235, 235, 235, 170), 7.0f }, std::pair{ IM_COL32(0, 0, 0, 255), 4.0f } }) {
                    Point last = on;
                    for (int i = 0; i < p.carriedCount; i++) Line(dl, proj, last, p.carried[i], color, thick), last = p.carried[i];
                }
                for (int i = 0; i < p.carriedCount && i < p.pathCount; i++) Line(dl, proj, p.carried[i], p.path[i], IM_COL32(0, 0, 0, 150), 1.5f);
                ImVec2 at;
                for (int k = 0; k < Prediction::kSamples; k++)
                    if (proj(p.at[k], at)) dl->AddCircleFilled(at, 5.0f, interact ? kReachable : GroundColor(p.ground[k], p.support[k]));
                if (p.blocked && proj(p.blockedAt, at)) {
                    dl->AddLine(ImVec2(at.x - 8, at.y - 8), ImVec2(at.x + 8, at.y + 8), kWall, 3.0f);
                    dl->AddLine(ImVec2(at.x - 8, at.y + 8), ImVec2(at.x + 8, at.y - 8), kWall, 3.0f);
                }
            }
            if (havePred && past) {
                ImVec2 at;
                Point  back = haveCtrl ? c.feet : p.history[0];
                for (int i = 0; i < p.historyCount && i < Prediction::kHistory; i++) {
                    Line(dl, proj, back, p.history[i], kPast, 3.0f);
                    back = p.history[i];
                }
                for (int k = 0; k < p.pastCount && k < Prediction::kSamples; k++)
                    if (proj(p.pastAt[k], at)) dl->AddCircleFilled(at, 5.0f, kPast);
            }
            if (haveAffordances) DrawAffordances(dl, proj, af);
            /// @note A little over the lip, so both show where both are.
            if (haveMesh && mesh)
                for (const MeshEdges::Segment& l : me.lines) {
                    const Point up{ 0.0f, 0.0f, 1.0f };
                    Line(dl, proj, Add(l.a, up, 0.03f), Add(l.b, up, 0.03f), l.lip ? kMesh : (kMesh & ~IM_COL32_A_MASK) | (60u << IM_COL32_A_SHIFT), l.lip ? 2.5f : 1.0f);
                }
            if (haveSpots) DrawSpots(dl, proj, sp);
            if (haveNodes) DrawNodes(dl, proj, nd);
            if (havePlaces) DrawPlaces(dl, proj, pl);
            if (haveFeet) DrawFeet(dl, proj, ft);
            /// @note A white line from where physics has her to where she is drawn, in a ring of how far that may be.
            if (haveRoot && root && ro.most > 0.0f) {
                Ring(dl, proj, ro.at, ro.most / kGameUnitsPerHavok, kMiss);
                Line(dl, proj, ro.at, ro.drawn, kVelocity, 3.0f);
                if (ImVec2 at; proj(ro.drawn, at)) dl->AddCircleFilled(at, 5.0f, kVelocity);
            }
            /// @note Where each hand is going: a yellow sphere, larger as its weight rises, none for a hand with no hold.
            if (haveTargets && targets && ht.have)
                for (const auto& [at, weight] : { std::pair{ ht.left, ht.weightL }, std::pair{ ht.right, ht.weightR } }) {
                    ImVec2 sa;
                    if (weight <= 0.0f || !proj(at, sa)) continue;
                    const float r = 4.0f + 6.0f * std::clamp(weight, 0.0f, 1.0f);
                    dl->AddCircleFilled(sa, r, kTarget);
                    dl->AddCircle(sa, r + 1.5f, IM_COL32(0, 0, 0, 200), 16, 1.5f);
                }
            if (haveItem && core::debug::On("hands.item-box")) DrawItemReach(dl, proj, ir);
            if (haveParkour) DrawParkour(dl, proj, pk);

            /// @note Each group of lines is its own entry too; with none of them on there is no window.
            const bool ctrlText = core::debug::On("text.controller"), rulesText = core::debug::On("text.rules"),
                       matchText = core::debug::On("text.motion-matching"), handsText = core::debug::On("text.hands"),
                       parkourText = core::debug::On("text.parkour"), feetText = core::debug::On("text.feet");
            if (!ctrlText && !rulesText && !matchText && !handsText && !parkourText && !feetText) return;
            if (!ctrlText) haveCtrl = haveMove = havePred = false;
            if (!matchText) haveMatch = false;
            if (!handsText) haveTargets = false;
            if (!parkourText) haveAffordances = haveMesh = haveSpots = haveNodes = havePlaces = haveParkour = false;
            if (!feetText) haveRoot = haveFeet = false;
            ImGui::SetNextWindowPos(ImVec2(24.0f, 180.0f), ImGuiCond_Always);
            ImGui::SetNextWindowBgAlpha(0.55f);
            ImGui::Begin("##CBCharacterDebug", nullptr,
                         ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoFocusOnAppearing);
            ImGui::TextUnformatted("Community Behaviors - character");
            if (haveCtrl) {
                ImGui::Text("mode %s   verdict %s   n.z %.2f   hits %d/%d", c.mode, Name(c.verdict), c.groundNz, c.supportHits, c.walkableHits);
                ImGui::Text("support %.2f   slide %.0f   air %.2f s (%s)", c.support, HorizontalSpeed(c.slide), c.airTime, c.entry);
                ImGui::Text("speed %.0f   desired %.0f   vz %.0f", HorizontalSpeed(c.velocity), HorizontalSpeed(c.desired), c.velocity.z * kGameUnitsPerHavok);
                ImGui::Text("momentum %.0f   vz %.0f   weight %.2f   would lean %.0f deg", HorizontalSpeed(c.momentum), c.momentum.z * kGameUnitsPerHavok,
                            std::sqrt(c.weight.x * c.weight.x + c.weight.y * c.weight.y + c.weight.z * c.weight.z), c.lean * kRadToDeg);
                if (havePred && p.carriedCount > 0) ImGui::Text("fights her own weight with %.2f of it", p.fight);
                if (haveBody)
                    ImGui::Text("body %.0f wide, %.0f deep, %.0f to %.0f up   the box %.0f, %.0f to %.0f up", body.width, body.depth, body.bottom, body.top,
                                2.0f * c.radius * kGameUnitsPerHavok, c.lift * kGameUnitsPerHavok, c.height * kGameUnitsPerHavok);
                if (c.jumpIn >= 0.0f) ImGui::Text("jump wind-up %.0f ms left", c.jumpIn * 1000.0f);
                if (c.lift > 0.0f) {
                    if (c.pogo)
                        ImGui::Text("pogo: hull %.0f up   floor %+.0f   rate %+.0f (%s)", c.lift * kGameUnitsPerHavok,
                                    (c.rays[c.pogoRay].hitZ - c.feet.z) * kGameUnitsPerHavok, c.pogoRate * kGameUnitsPerHavok,
                                    c.pogoRate > kPogoIdleRate ? "push" : c.pogoRate < -kPogoIdleRate ? "pull" : "rest");
                    else ImGui::Text("pogo: hull %.0f up   not holding", c.lift * kGameUnitsPerHavok);
                }
            }
            if (haveMove) {
                ImGui::Text("%s   speed %.0f / cap %.0f   engine %.0f   slope x%.2f", mv.strafe ? "strafe" : "orient", mv.speed, mv.cap, mv.full,
                            mv.slope);
                if (mv.haveStick) ImGui::Text("facing %.0f deg from the stick", std::fabs(WrapPi(mv.stickYaw - mv.yaw)) * kRadToDeg);
                if (mv.haveDesired) ImGui::Text("facing %.0f deg from the desired facing", std::fabs(WrapPi(mv.desiredYaw - mv.yaw)) * kRadToDeg);
            }
            if (sprint::State st; ctrlText && sprint::Current(st))
                ImGui::Text("sprint %s%s%s%s", st.sprinting ? "on" : "off", st.wanted ? "   wanted" : "", st.suspended ? "   suspended" : "",
                            *st.why ? (std::string("   (") + st.why + ")").c_str() : "");
            if (rules::Hud r; rulesText && rules::Current(r)) {
                using hky::locomotion::Modifier;
                const auto  v = [&](Modifier k) { return r.state.Factor(k); };
                std::string ids;
                for (const std::string& id : r.active) ids += (ids.empty() ? "" : ", ") + id;
                ImGui::Text("rules %d   holding %s", r.loaded, ids.empty() ? "none" : ids.c_str());
                static constexpr const char* kGaitNames[4] = { "none", "walk", "run", "sprint" };
                const std::size_t capAt = hky::locomotion::Index(Modifier::MaxSpeed);
                const bool        capOn = r.state.weight[capAt] > 0.01f;
                ImGui::Text("speed x%.2f   cap %s   gait up to %s   accel x%.2f   friction x%.2f   braking x%.2f   turn x%.2f", v(Modifier::Speed),
                            capOn ? std::to_string(static_cast<int>(r.state.value[capAt])).c_str() : "-", kGaitNames[static_cast<int>(r.state.maxGait) & 3],
                            v(Modifier::Accel), v(Modifier::Friction), v(Modifier::Braking), v(Modifier::TurnRate));
                for (const std::string& e : r.errors) ImGui::Text("rule error: %s", e.c_str());
            }
            if (haveMatch) {
                ImGui::Text("matching %s @%d [%s]   x%.2f   cost %.2f   %.1f ms   %d switches   blend %.2f s", m.clip, m.frame, m.database,
                            m.rate, m.cost, m.searchMs, m.switches, m.blend);
                ImGui::Text("chooser %s   searching %s", m.chooser, m.active);
            }
            if (havePred) {
                if (p.blocked) ImGui::Text("iState %d   blocked in %.2f s", p.iState, p.blockedIn);
                else           ImGui::Text("iState %d", p.iState);
            }
            if (haveTargets) {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kTarget), "hands: left %.2f   right %.2f   lean %.2f   palms off L %.1f R %.1f",
                                   ht.weightL, ht.weightR, ht.gesture, ht.missL, ht.missR);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ht.depthL > 0.0f || ht.depthR > 0.0f ? kUnreachable : kTarget),
                                   "arms: elbows swung L %.0f R %.0f deg   in her body L %.1f R %.1f (below 0: clear)", ht.swingL, ht.swingR, ht.depthL, ht.depthR);
            }
            if (haveItem && core::debug::On("text.item")) {
                const std::string hand  = ir.hasHand ? std::string(ir.hand) + " hand" : std::string("no hand: ") + ir.why;
                const std::string reach = ir.armShort <= 0.0f ? std::string("the arm reaches") : std::format("{:.0f} past the arm", ir.armShort);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kItem), "item: %s   %.0f high, %.0f away   %s   %s   (from its %s)", ir.name, ir.height,
                                   ir.ahead, hand.c_str(), reach.c_str(), ir.source);
                const std::string held = ir.reaching >= 0.0f ? std::format("   reaching {:.2f} s, palm {:.1f} off", ir.reaching, ir.palmMiss) : std::string();
                const std::string last = *ir.lastPress ? std::format("   last press {:.1f} s ago: {}", ir.lastPressAgo, ir.lastPress) : std::string();
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kItem), "      a press: %s%s%s", ir.reach, held.c_str(), last.c_str());
                if (*ir.phase)
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kItem), "      %s, %.0f to go   %d in the queue   %s", ir.phase, ir.left, ir.queued,
                                       ir.posed ? "pickup clip" : "hand alone");
            }
            if (haveAffordances)
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kParkour), "affordances: %d edges, %d posts in the ring", af.count, af.postCount);
            if (haveMesh) {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kMesh), "mesh: %d edges from %d triangles of %d bodies%s, %d places to ask, %d round shapes left out", me.paths,
                                   me.triangles, me.bodies, me.full ? " (full)" : "", me.left, me.round);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kMesh), "      read in %.2f ms (worst %.2f), searched in %.2f ms on a worker   ground faces up %d, down %d", me.readMs,
                                   me.worstMs, me.searchMs, me.up, me.down);
                if (me.ringInMesh >= 0.0f || me.meshInRing >= 0.0f)
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kMesh), "      %.0f%% of the orange is on the mesh's   %.0f%% of the mesh's is orange", (std::max)(0.0f, me.ringInMesh),
                                       (std::max)(0.0f, me.meshInRing));
            }
            if (haveSpots) {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kReachable), "spots: %d, she fits on %d, red %d, %d to try", sp.total, sp.fits, sp.red, sp.left);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(sp.wrongRed ? kWall : kReachable), "       %d landings, half within %.1f of where they were meant, worst %.1f   stood on %d red",
                                   sp.landings, sp.offHalf, sp.offWorst, sp.wrongRed);
            }
            if (haveNodes) {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kVelocity), "nodes: %d crossings, %d ends, %d posts, %d lips, %d links   %d places up over low edges", nd.crossings, nd.ends, nd.posts, nd.lips,
                                   nd.links, nd.lows);
                ImGui::TextColored(ImVec4(0.80f, 0.43f, 1.0f, 1.0f), "holds: %d lips for her hands, %d of them with nothing under for her feet   %d places along them   %d within a hand of one another", nd.holds, nd.holdsFree, nd.spots, nd.reaches);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kReachable), "Jump: %s   (%.2f, found in %.2f ms)", nd.jump.empty() ? "no place" : nd.jump.c_str(), nd.jumpScore, nd.jumpMs);
                if (*nd.lastFoot) ImGui::Text("trail: the last node on the %s foot   %d of %d leaps came down on the one asked for", nd.lastFoot, nd.got, nd.asked);
                ImGui::Text("field: %d blocks, %d KB   a block read in %.2f ms (worst %.2f), made in %.2f, nodes %.1f (worker)   %s", nd.blocks, nd.kilobytes, nd.readMs, nd.worstMs, nd.fieldMs,
                            nd.graphMs, nd.cellsLeft ? std::format("{} cells to count", nd.cellsLeft).c_str() : "");
            }
            if (haveRoot)
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kVelocity), "root: drawn %.1f off where physics has her, of %.0f allowed   turned %.0f deg   %s, back in %.2f s%s", ro.off, ro.most, ro.turn,
                                   ro.clip ? "goes as the clip does" : "only closes", ro.catchUp, ro.feetUp ? "   feet up" : "");
            if (haveFeet) {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kTarget), "feet: %d landings, half within %.1f of where they were told, nine in ten %.1f   %d moved to fit, %d no place",
                                   ft.landings, ft.offHalf, ft.offMost, ft.moved, ft.nowhere);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kTarget), "      a foot slides %.1f while it is down, nine in ten %.1f   left %s, right %s", ft.slidHalf, ft.slidMost,
                                   ft.feet[0].down ? "down" : "up", ft.feet[1].down ? "down" : "up");
            }
            if (havePlaces && pl.tilt != 0.0f)
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kReachable), "looking %s: her level is tilted %.0f deg", pl.tilt > 0.0f ? "up" : "down", std::atan(std::fabs(pl.tilt)) * kRadToDeg);
            if (havePlaces && pl.railCount > 0)
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kReachable), "on a %s, %.0f long: %s to %s", pl.footing, pl.railLength, pl.railFrom, pl.railTo);
            if (havePlaces) {
                const std::string next = !pl.moves ? std::string(pl.move)
                                                   : std::format("{} to {}{}, {:.0f} away, {:+.0f} up - {}", pl.move, pl.nowhere ? "wherever it lands" : pl.place,
                                                                 pl.atEnd ? " from the end" : "", pl.distance, pl.rise, pl.needsJump ? "on Jump" : "by itself");
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pl.moves && !pl.nowhere ? kReachable : kVelocity), "next: %s   (on %s, %d weighed)", next.c_str(),
                                   pl.footing, pl.optionCount);
                if (pl.confirm >= 0.0f)
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kTarget), "%s", (pl.confirmNeeds > 100.0f ? std::format("off an edge {:.0f} deep: only by Jump", pl.confirmDrop)
                                                                                                             : std::format("stepping off an edge {:.0f} deep: {:.0f}% of {:.2f} s held", pl.confirmDrop, 100.0f * pl.confirm, pl.confirmNeeds)).c_str());
                if (pl.facing)
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pl.moves ? kReachable : kUnreachable), "in front: %s, %.0f up%s%s", pl.height, pl.frontRise,
                                       pl.sprint ? " (sprinting: one class easier)" : "", pl.hands ? " - hands on the wall" : pl.moves ? "" : " - no way up");
            }
            if (haveParkour) {
                std::string actions;
                const auto  add = [&](const char* a) { actions += (actions.empty() ? "" : ", ") + std::string(a); };
                if (pk.offers & 1u) add("jump");
                if (pk.offers & 2u) add("launch over");
                if (pk.offers & 4u)
                    add(std::format("traverse the {} {:.0f} high, {:.0f} away (state not built)", pk.reachFence ? "fence" : "top", pk.reachHeight,
                                    pk.reachDistance).c_str());
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4((pk.offers & ~1u) ? kReachable : kParkour), "actions: %s",
                                   actions.empty() ? "none" : actions.c_str());
            }
            if (haveParkour && pk.seen) {
                const ImVec4 orange = ImGui::ColorConvertU32ToFloat4(pk.interactable ? kReachable : kUnreachable);
                if (pk.interactable)
                    ImGui::TextColored(orange, "parkour: launch over %.0f high, %.0f deep, %.0f ahead - vz %.0f, apex %.0f, takeoff %.0f out%s", pk.height,
                                       pk.depth, pk.distance, pk.vz, pk.apex, pk.takeoff,
                                       pk.launchIn >= 0.0f ? std::format(" - leaving in {:.2f} s{}", pk.launchIn, pk.autoLaunch ? " (auto)" : "").c_str() : "");
                else
                    ImGui::TextColored(orange, "parkour: %.0f high (%.0f over the slope), %.0f deep, %.0f ahead - %s", pk.height, pk.aboveSlope,
                                       pk.depth, pk.distance, pk.refused);
            }
            ImGui::End();
        }

        /// @note Registered whether or not the HUD starts on: the config menu can switch it on later, and Active answers
        ///       false while it is off.
        [[maybe_unused]] const bool s_registered = [] {
            core::ui::RegisterOverlay({ "CharDebugHud", &Active, &Draw });
            return true;
        }();

        /// @brief Every debug list entry this HUD draws (debug.json in this folder).
        constexpr std::array<const char*, 26> kHudEntries{
            "collision.capsule", "collision.floating-hull", "collision.floor-rays", "collision.pogo", "collision.body-parts",
            "movement.arrows", "movement.facing", "movement.predicted-path", "movement.past-path", "feet.next-footsteps",
            "feet.root-offset", "parkour.affordances", "parkour.mesh-edges", "parkour.nodes", "parkour.spots", "parkour.next-move",
            "parkour.launch", "hands.targets", "text.controller", "text.rules", "text.motion-matching", "text.hands", "text.parkour",
            "text.feet", "hands.item-box", "text.item",
        };

    }  // namespace

    /// @note Read again only when a setting changed (debug::Generation): the publishers ask every frame.
    bool On()
    {
        static std::atomic<std::uint32_t> seen{ UINT32_MAX };
        static std::atomic<bool>          any{ false };
        const std::uint32_t               generation = core::debug::Generation();
        if (seen.load(std::memory_order_acquire) != generation) {
            bool on = false;
            for (const char* id : kHudEntries) on = on || core::debug::On(id);
            any.store(on, std::memory_order_relaxed);
            seen.store(generation, std::memory_order_release);
        }
        return any.load(std::memory_order_relaxed);
    }

    void SetOn(bool on)
    {
        for (const char* id : kHudEntries) core::debug::SetValue(core::debug::kListSection, id, on ? "true" : "false");
        LOG_INFO("config: every drawing and line of the character debug HUD is {}", on ? "on" : "off");
    }

    void Publish(const Controller& c)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.ctrl   = c;
        s.ctrlAt = Now();
    }

    void Publish(const Prediction& p)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.pred   = p;
        s.predAt = Now();
    }

    void Publish(const Movement& m)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.move   = m;
        s.moveAt = Now();
    }

    void Publish(const Matching& m)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.match   = m;
        s.matchAt = Now();
    }

    void Publish(const Body& b)
    {
        Store&           s = S();
        std::scoped_lock lock(s.lock);
        s.body   = b;
        s.bodyAt = Now();
    }

    void Publish(const HandTargets& h)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.handTargets   = h;
        s.handTargetsAt = Now();
    }

    void Publish(MeshEdges&& m)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.meshEdges   = std::move(m);
        s.meshEdgesAt = Now();
    }

    void Publish(Nodes&& n)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.nodes   = std::move(n);
        s.nodesAt = Now();
    }

    void Publish(Spots&& p)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.spots   = std::move(p);
        s.spotsAt = Now();
    }

    void Publish(const Feet& f)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.feet   = f;
        s.feetAt = Now();
    }

    void Publish(const RootOffset& r)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.rootOffset   = r;
        s.rootOffsetAt = Now();
    }

    void Publish(const Places& p)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.places   = p;
        s.placesAt = Now();
    }

    void Publish(const ItemReach& i)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.itemReach   = i;
        s.itemReachAt = Now();
    }

    void Publish(const Affordances& a)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.affordances   = a;
        s.affordancesAt = Now();
    }

    void Publish(const Parkour& p)
    {
        Store& s = S();
        std::scoped_lock lock(s.lock);
        s.parkour   = p;
        s.parkourAt = Now();
    }

}  // namespace CB::feature::controller::hud
