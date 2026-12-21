#pragma once

#include <hky/layout/CBPath.h>
#include <hky/layout/CBPathModifier.h>
#include <hky/locomotion/Path.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <memory>
#include <string_view>

/// @file
/// @brief CBPath, CB's own Havok object for a path (warp-and-path.md), the value of a POINTER graph variable; CBPathModifier, which
///        binds one. Layouts are schema/arrays/CBPath.yaml's and schema/modifiers/CBPathModifier.yaml's: the platform registers both
///        classes from those descriptors (platform/classes) and checks the sizes agree.
/// @note  A path CB makes is CB's to free, never Havok's: its m_memSizeAndFlags is 0, under which Havok counts no references
///        (as CharStateWrapper's states). A replaced one is kept a while before it goes, since a binding may have copied it.

namespace CB::feature::path {

    class PathObject : public ::hkReferencedObject {
    public:
        ::hkArray<::hkVector4> m_points;    ///< +0x10: x, y, z; w the facing (radians), NaN none
        ::hkBool               m_closed;    ///< +0x20
        void*                  m_runtime;   ///< +0x28, runtime: a std::shared_ptr<const Path> built from the points (not serialized)

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit PathObject(::hkFinishLoadedObjectFlag flag);
        ~PathObject() override;
        const ::hkClass* getClassType() const override;

        /// @brief The game-free path: the one it was made from, or one built from its points once (an authored path).
        std::shared_ptr<const hky::locomotion::Path> Path() const;
    };
    HKY_LAYOUT_CHECK(PathObject, hky::layout::CBPath);

    /// @brief A path of CB's own: its points written out, the path kept. Freed by CB (Retire), never by Havok.
    PathObject* Make(std::shared_ptr<const hky::locomotion::Path> path);

    /// @brief Makes `path` the value of the POINTER variable `variable` in the graph `context` runs in (the graph a modifier is in).
    /// @return false when the graph has no such variable, or it is not a POINTER
    /// @note  The object it replaces there, if CB's, is retired: freed a few seconds later.
    bool Write(const ::hkbContext& context, std::string_view variable, std::shared_ptr<const hky::locomotion::Path> path);
    /// @brief The value of the POINTER variable `variable` in `context`'s graph; null when none, or not a path.
    const PathObject* Read(const ::hkbContext& context, std::string_view variable);

    /// @brief For the physics step (any thread): the velocity that keeps actor `form` on the path its CBPathModifier holds it to this
    ///        step, carried by the root travel of the clip it plays (hky::locomotion::PathRide); none when nothing holds it.
    std::optional<hky::physics::Vec3> Hold(std::uint32_t form, const hky::physics::Vec3& feet, float dt);
    /// @brief The heading the path faces where actor `form` is held; none when nothing holds it.
    std::optional<float> Facing(std::uint32_t form);

    class PathModifier : public ::hkbModifier {
    public:
        PathObject*   m_path;      ///< +0x50, bound to a POINTER variable
        ::hkReal      m_length;    ///< +0x58, out
        ::hkVector4   m_offset;    ///< +0x60
        ::hkStringPtr m_endEvent;  ///< +0x70
        ::hkReal      m_nearEnd;   ///< +0x78
        ::hkReal      m_along;     ///< +0x7c, out
        ::hkReal      m_left;      ///< +0x80, out
        ::hkBool      m_active;    ///< +0x84, out
        ::hkBool      m_hold;      ///< +0x85
        void*         m_runtime;   ///< +0x88, runtime (not serialized)

        explicit PathModifier(::hkFinishLoadedObjectFlag flag);
        PathModifier(const PathModifier& other);
        ~PathModifier() override;
        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        void             deactivate(const ::hkbContext& context) override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(PathModifier, hky::layout::CBPathModifier);

}  // namespace CB::feature::path
