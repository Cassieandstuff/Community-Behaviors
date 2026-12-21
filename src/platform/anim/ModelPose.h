#pragma once

#include <platform/ik/Math.h>

#include <Common/Base/hkBase.h>
#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>

#include <algorithm>
#include <string_view>

/// @file
/// @brief A generator's output pose read and changed a bone at a time in model space, its other bones following.
/// @note  Nothing is kept between calls: each Model walks up from the bone. Meant for the handful of bones a driver moves.

namespace CB::platform::anim {

    inline ik::Vec3 ToVec(const ::hkVector4& v) { return { v.getQuad().m128_f32[0], v.getQuad().m128_f32[1], v.getQuad().m128_f32[2] }; }
    inline ik::Quat ToQuat(const ::hkQuaternion& q)
    {
        const __m128& v = q.m_vec.getQuad();
        return { v.m128_f32[0], v.m128_f32[1], v.m128_f32[2], v.m128_f32[3] };
    }

    /// @brief The bone named `name` (byte-exact) of `skeleton`, -1 for none.
    inline int BoneNamed(const ::hkaSkeleton& skeleton, std::string_view name)
    {
        for (int i = 0; i < skeleton.m_bones.getSize(); ++i)
            if (const char* n = skeleton.m_bones[i].m_name.cString(); n && name == n) return i;
        return -1;
    }

    class ModelPose {
    public:
        struct Xf {
            ik::Vec3 t;
            ik::Quat r;
        };
        /// @pre `output` holds a pose (TRACK_POSE)
        ModelPose(const ::hkaSkeleton& skeleton, ::hkbGeneratorOutput& output)
        :   m_parents(skeleton.m_parentIndices),
            m_local(output.accessPoseLocal()),
            m_count((std::min)(output.getNumPoseLocal(), skeleton.m_parentIndices.getSize()))
        {}
        bool Has(int bone) const { return m_local && bone >= 0 && bone < m_count; }
        int  Parent(int bone) const { return Has(bone) ? m_parents[bone] : -1; }
        /// @note A parent's scale does not reach its child, as in Havok's hkQsTransform::setMul for a translation.
        Xf   Model(int bone) const
        {
            Xf out;
            for (int b = bone, guard = 0; Has(b) && guard < m_count; b = m_parents[b], ++guard) {
                const ik::Quat r = ToQuat(m_local[b].m_rotation);
                out              = { ToVec(m_local[b].m_translation) + ik::Rotate(r, out.t), ik::Normalized(r * out.r) };
            }
            return out;
        }
        /// @brief Gives `bone` the model rotation `model`.
        /// @pre   Has(bone)
        void Turn(int bone, const ik::Quat& model)
        {
            const ik::Quat r = ik::Normalized(ik::Conjugate(Model(Parent(bone)).r) * model);
            m_local[bone].m_rotation.m_vec.getQuad() = _mm_setr_ps(r.x, r.y, r.z, r.w);
        }
        /// @brief Moves `bone` by `by` in model space.
        /// @pre   Has(bone)
        void Move(int bone, const ik::Vec3& by)
        {
            const ik::Vec3 d = ik::Rotate(ik::Conjugate(Model(Parent(bone)).r), by);
            __m128&        t = m_local[bone].m_translation.getQuad();
            t                = _mm_add_ps(t, _mm_setr_ps(d.x, d.y, d.z, 0.0f));
        }

    private:
        const ::hkArray<::hkInt16>& m_parents;
        ::hkQsTransform*            m_local;
        int                         m_count;
    };

}  // namespace CB::platform::anim
