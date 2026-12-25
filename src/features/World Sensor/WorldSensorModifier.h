#pragma once

#include <hky/layout/CBWorldSensorModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBWorldSensorModifier, CB's own Havok modifier: what the world is doing to the character, for the graph (water on her
///        body, the ground's material, its normal and slope). The layout is schema/modifiers/CBWorldSensorModifier.yaml's: the platform registers the
///        class from that descriptor (platform/classes) and checks the sizes agree.

namespace CB::feature::sensor {

    class WorldSensorModifier : public ::hkbModifier {
    public:
        ::hkReal  m_easeTime;     ///< +0x50, seconds for m_submerged to follow
        ::hkReal  m_waterDepth;   ///< +0x54, out: feet under the surface, game units
        ::hkReal  m_submerged;    ///< +0x58, out: 0..1 of her height under water, eased
        ::hkInt32 m_material;     ///< +0x5c, out: MATERIAL_ID under her feet, 0 off the ground
        ::hkBool  m_onGround;     ///< +0x60, out
        ::hkInt32 m_read;         ///< +0x64, runtime: nonzero once it has read the world
        ::hkReal  m_normalTime;   ///< +0x68, seconds for m_groundNormal to follow
        ::hkReal  m_slope;        ///< +0x6c, out: deg along the way she faces, up positive
        ::hkVector4 m_groundNormal;   ///< +0x70, out: world, unit, eased
        ::hkReal  m_airTime;      ///< +0x80, runtime: seconds off the ground

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit WorldSensorModifier(::hkFinishLoadedObjectFlag flag);
        WorldSensorModifier(const WorldSensorModifier& other);
        ~WorldSensorModifier() override = default;

        const ::hkClass* getClassType() const override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(WorldSensorModifier, hky::layout::CBWorldSensorModifier);

}  // namespace CB::feature::sensor
