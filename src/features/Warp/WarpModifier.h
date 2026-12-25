#pragma once

#include <hky/layout/CBWarpModifier.h>
#include <hky/runtime/Physics.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Event/hkbEvent.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <optional>
#include <string>

/// @file
/// @brief CBWarpModifier, CB's own Havok modifier: a body landed on a point at a time. When it takes a body, how it carries it and when it is
///        done are HKY's (WarpHold.h); here are its class, its events and its variables. Motion never comes from the graph's output in
///        Skyrim: CB's physics step carries the body (Step). The layout is schema/modifiers/CBWarpModifier.yaml's: the platform registers
///        the class from that descriptor and checks the sizes agree.

namespace CB::feature::warp {

    /// @brief For the physics step (any thread): the velocity (units/s) a warp gives actor `form` this step from its feet, the player's and an
    ///        NPC's alike.
    /// @param gravity units/s^2, for a body in the air: it may go on an arc, whose time begins with the first such step. None: only a clip
    ///        the actor plays carries it.
    /// @return none when no warp carries it
    std::optional<hky::physics::Vec3> Step(std::uint32_t form, const hky::physics::Vec3& feet, float dt, std::optional<float> gravity = std::nullopt);
    /// @brief The heading a warp gives actor `form` now, for whoever turns the body (any thread); none when none does.
    std::optional<float> Facing(std::uint32_t form);
    /// @brief Puts the event `name` into the queue `context`'s node runs with, as a modifier raises one. @return false: no such event
    bool RaiseEvent(const ::hkbContext& context, const std::string& name);

    /// @brief Whether a warp carries actor `form` now: begun, and not landed yet. Begins nothing.
    bool Carries(std::uint32_t form);

    class WarpModifier : public ::hkbModifier {
    public:
        ::hkVector4  m_target;       ///< +0x50
        ::hkReal     m_facing;       ///< +0x60
        ::hkBool     m_useFacing;    ///< +0x64
        ::hkBool     m_followClip;   ///< +0x65
        ::hkReal     m_window;       ///< +0x68
        ::hkReal     m_maxSpeed;     ///< +0x6c
        ::hkStringPtr m_startEvent;  ///< +0x70
        ::hkStringPtr m_doneEvent;   ///< +0x78
        ::hkStringPtr m_failEvent;   ///< +0x80
        ::hkReal     m_left;         ///< +0x88, out
        ::hkBool     m_active;       ///< +0x8c, out
        void*        m_runtime;      ///< +0x90, runtime (not serialized)

        explicit WarpModifier(::hkFinishLoadedObjectFlag flag);
        WarpModifier(const WarpModifier& other);
        ~WarpModifier() override;
        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        void             handleEvent(const ::hkbContext& context, const ::hkbEvent e) override;
        void             deactivate(const ::hkbContext& context) override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(WarpModifier, hky::layout::CBWarpModifier);

}  // namespace CB::feature::warp
