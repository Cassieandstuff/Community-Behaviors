#pragma once

#include <hky/layout/CBWarpModifier.h>
#include <hky/runtime/Physics.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Event/hkbEvent.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <optional>

/// @file
/// @brief CBWarpModifier, CB's own Havok modifier: a body landed on a point at a time (warp-and-path.md step 2a). Motion never
///        comes from the graph's output in Skyrim, so the modifier only publishes the warp for its actor (Fly), and CB's physics
///        step carries the body (CharStateWrapper's TravelStep for an NPC on a way). The layout is
///        schema/modifiers/CBWarpModifier.yaml's: the platform registers the class from that descriptor and checks the sizes agree.

namespace CB::feature::warp {

    /// @brief A warp for an actor, as its controller reads it.
    struct Warp {
        hky::physics::Vec3   target;
        std::optional<float> facing;
        float                window = 0.0f;   ///< seconds in the air
        double               until  = 0.0;    ///< the landing, steady-clock seconds; 0 until the body leaves the ground
    };

    /// @brief For the physics step, on each step the body is in the air (any thread): the warp for actor `form`, if any. The first
    ///        such step begins its clock: the event that asked for it may come before the body leaves (a wind-up, a step to the
    ///        edge), and the window is the time in the air.
    std::optional<Warp> Fly(std::uint32_t form);
    /// @brief For the physics step (any thread): the velocity that keeps actor `form` on its clip-shaped warp this step (`followClip`,
    ///        traversal-hfw.md P1.2), from its feet; none when it has none. The clip's time is read from what it plays now, and the
    ///        warp lands it on the target at the window's end; a clip that is no longer playing ends the warp as failed.
    std::optional<hky::physics::Vec3> Follow(std::uint32_t form, const hky::physics::Vec3& feet, float dt);
    /// @brief Puts the event `name` into the queue `context`'s node runs with, as a modifier raises one. @return false: no such event
    bool RaiseEvent(const ::hkbContext& context, const std::string& name);

    /// @brief Whether a warp carries actor `form` now: its clock begun (Fly) and its landing not yet come. Begins nothing.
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

    private:
        /// @brief `followClip`'s start: the clip `actor` plays now, warped from here onto the target. @return why not, or empty
        std::string BeginFollowing(RE::Actor& actor, double now);
    };
    HKY_LAYOUT_CHECK(WarpModifier, hky::layout::CBWarpModifier);

}  // namespace CB::feature::warp
