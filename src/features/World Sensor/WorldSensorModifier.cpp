#include "PCH.h"

#include "features/World Sensor/WorldSensorModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharGround.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <optional>
#include <string>

namespace CB::feature::sensor {

    namespace {

        constexpr const char* kClassName = "CBWorldSensorModifier";

        void Finish(void* object)
        {
            if (object) new (object) WorldSensorModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<WorldSensorModifier*>(object)->~WorldSensorModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(WorldSensorModifier) unsigned char scratch[sizeof(WorldSensorModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared =
            platform::classes::Declare({ kClassName, sizeof(WorldSensorModifier), &Finish, &Cleanup, &Vtable });

        /// @brief What the world is doing to `actor` now, uneased.
        struct Reading {
            float         depth = 0.0f, submerged = 0.0f;
            std::int32_t  material = 0;
            bool          onGround = false;
        };

        Reading Read(RE::Actor& actor)
        {
            Reading     r;
            const float feet = actor.GetPositionZ();
            /// @note The water the engine itself puts her in (the loaded water plane, else the cell's): no water is -infinity.
            const float surface = actor.GetWaterHeight();
            if (std::isfinite(surface) && surface > feet) {
                r.depth            = surface - feet;
                const float height = actor.GetHeight();
                r.submerged        = height > 1.0f ? std::clamp(r.depth / height, 0.0f, 1.0f) : 1.0f;
            }
            if (const RE::bhkCharacterController* ctrl = actor.GetCharController()) {
                r.onGround = ctrl->flags.any(RE::CHARACTER_FLAGS::kSupport);
                if (r.onGround) r.material = static_cast<std::int32_t>(std::to_underlying(ctrl->surfaceMaterial));
            }
            return r;
        }

        struct Normal {
            float x = 0.0f, y = 0.0f, z = 1.0f;
        };
        Normal Unit(float x, float y, float z)
        {
            const float l = std::sqrt(x * x + y * y + z * z);
            return l > 1.0e-6f ? Normal{ x / l, y / l, z / l } : Normal{};
        }
        /// @brief How steep `n` is along the horizontal `fx`, `fy` (unit), radians, up positive.
        float SlopeAlong(const Normal& n, float fx, float fy) { return n.z > 0.05f ? std::atan(-(n.x * fx + n.y * fy) / n.z) : 0.0f; }

        /// @brief Seconds in the air the last ground is held before her normal eases to up.
        constexpr float kAirHold = 0.2f;
        /// @brief Steeper than the floor under her by this along her way (radians, 5 deg), her way's own slope wins: a tread is flat.
        constexpr float kStairs = 0.0872665f;

        /// @brief The ground's normal she walks along now, uneased; none in the air.
        /// @note  The floor query's verdict for her controller (CharGround's PublishedVerdict: its footprint's combined normal), for the
        ///        player and every managed NPC; else up. Where her predicted path climbs more than that floor says along the way she
        ///        faces (the flat treads of a flight), the path's plane. Until a flight is read from the place itself (ST-B).
        std::optional<Normal> GroundUnder(RE::Actor& actor, bool onGround, float fx, float fy)
        {
            if (!onGround) return std::nullopt;
            Normal n;
            if (const auto* ctrl = reinterpret_cast<const ::bhkCharacterController*>(actor.GetCharController())) {
                CB::feature::controller::FloorVerdict floor;
                if (CB::feature::controller::PublishedVerdict(*ctrl, floor) && floor.ground == CB::feature::controller::Ground::Grounded)
                    n = Unit(floor.groundNx, floor.groundNy, floor.groundNz);
            }
            if (hky::locomotion::SlopeAsk ask; CB::feature::controller::motion::SlopeAskOf(actor.GetFormID(), ask) &&
                                               std::fabs(ask.grade) > std::fabs(SlopeAlong(n, fx, fy)) + kStairs)
                n = { -fx * std::sin(ask.grade), -fy * std::sin(ask.grade), std::cos(ask.grade) };
            return n;
        }

        const char* MaterialName(std::int32_t id)
        {
            const auto* type = RE::BGSMaterialType::GetMaterialType(static_cast<RE::MATERIAL_ID>(static_cast<std::uint32_t>(id)));
            return type && type->materialName.c_str() ? type->materialName.c_str() : "?";
        }

    }  // namespace

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    WorldSensorModifier::WorldSensorModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag)
    {
        m_userData |= 2;
        m_read    = 0;
        m_airTime = 0.0f;
    }

    WorldSensorModifier::WorldSensorModifier(const WorldSensorModifier& other)
    :   hkbModifier(other),
        m_easeTime(other.m_easeTime),
        m_waterDepth(0.0f),
        m_submerged(0.0f),
        m_material(0),
        m_onGround(false),
        m_read(0),
        m_normalTime(other.m_normalTime),
        m_slope(0.0f),
        m_airTime(0.0f)
    {
        m_userData |= 2;
        m_groundNormal.set(0.0f, 0.0f, 1.0f, 0.0f);
    }

    const ::hkClass* WorldSensorModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void WorldSensorModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("WorldSensorModifier::update");
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        const Reading now = Read(*actor);
        /// @note Eased toward the reading at a rate, not by a fixed fraction a frame, so it is the same at any frame rate; the first read is taken whole.
        const float ease      = std::isfinite(m_easeTime) && m_easeTime > 0.0f && m_read ? 1.0f - std::exp(-timestep / m_easeTime) : 1.0f;
        const float submerged = m_submerged + (now.submerged - m_submerged) * ease;
        const bool  wet = now.depth > 0.0f, was = m_waterDepth > 0.0f;
        const bool  moved = now.material != m_material;

        /// @note Her facing, Skyrim's heading h pointing along (sin h, cos h).
        const float heading = actor->GetHeading(false), fx = std::sin(heading), fy = std::cos(heading);
        m_airTime            = now.onGround ? 0.0f : m_airTime + timestep;
        const auto& last     = m_groundNormal.getQuad().m128_f32;
        Normal      toward   = m_read ? Normal{ last[0], last[1], last[2] } : Normal{};
        if (const auto under = GroundUnder(*actor, now.onGround, fx, fy)) toward = *under;
        else if (m_airTime > kAirHold) toward = Normal{};
        const float  turn   = std::isfinite(m_normalTime) && m_normalTime > 0.0f && m_read ? 1.0f - std::exp(-timestep / m_normalTime) : 1.0f;
        const Normal normal = Unit(last[0] + (toward.x - last[0]) * turn, last[1] + (toward.y - last[1]) * turn, last[2] + (toward.z - last[2]) * turn);
        m_groundNormal.set(normal.x, normal.y, normal.z, 0.0f);
        m_slope = SlopeAlong(normal, fx, fy) * 57.29578f;

        m_waterDepth = now.depth;
        m_submerged  = std::abs(submerged - now.submerged) < 1e-4f ? now.submerged : submerged;
        m_material   = now.material;
        m_onGround   = now.onGround;
        m_read       = 1;

        /// @note CB's class registration states no output role, so Havok copies no member back.
        namespace ch = CB::feature::controller;
        if (const std::string v = ch::motion::BoundVariable(context, *this, "waterDepth"); !v.empty()) ch::SetGraphFloat(actor, v, m_waterDepth);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "submerged"); !v.empty()) ch::SetGraphFloat(actor, v, m_submerged);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "material"); !v.empty()) ch::SetGraphInt(actor, v, m_material);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "onGround"); !v.empty()) ch::SetGraphBool(actor, v, m_onGround);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "slope"); !v.empty()) ch::SetGraphFloat(actor, v, m_slope);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "groundNormal"); !v.empty()) ch::SetGraphPoint(actor, v, { normal.x, normal.y, normal.z });

        if (actor->IsPlayerRef()) {
            if (wet != was) LOG_INFO("sensor: '{}' {} the water ({:.0f} deep at her feet)", m_name.cString() ? m_name.cString() : "", wet ? "in" : "out of", m_waterDepth);
            if (moved && m_material) LOG_INFO("sensor: '{}' on {} ({:#x})", m_name.cString() ? m_name.cString() : "", MaterialName(m_material), static_cast<std::uint32_t>(m_material));
        }
    }

    bool WorldSensorModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* WorldSensorModifier::cloneNode(::hkbBehaviorGraph&) const { return new WorldSensorModifier(*this); }

}  // namespace CB::feature::sensor
