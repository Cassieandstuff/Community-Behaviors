#include "PCH.h"

#include "HingedMesh.h"

#include <BSHavok/bhkRigidBody.h>
#include <Common/Base/Types/Geometry/Aabb/hkAabb.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>
#include <Physics/Collide/Shape/hkpShape.h>
#include <Physics/Dynamics/Entity/hkpRigidBody.h>

#include <hky/codec/resource/PathKey.h>

#include <platform/hooks/VirtualSlot.h>
#include <platform/hooks/registry/Registry.h>

#include <array>
#include <cfloat>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace CB::feature::doors {

    namespace {

        namespace hooks  = platform::hooks;
        namespace engine = platform::hooks::engine;
        namespace loc    = hky::locomotion;

        /// @brief The one mesh of the test: one upright panel, a convex hull, 95 degrees. Placed in the Sleeping Giant Inn,
        ///        the Hall of the Vigilant and five holds' halls.
        constexpr std::string_view kTestMesh = "architecture/farmhouse/farmhouseanimdoor01.nif";

        constexpr float kDoorMass       = 25.0f;   ///< kg
        constexpr float kAngularDamping = 0.2f;
        constexpr int   kSamples        = 61;

        /// @brief What the game runs on every model it loads, before the model database hands it out.
        /// @note  Called on whichever thread loads the model.
        struct PostCreateSlot {
            static constexpr const char* name = "TESModelDB::TESProcessor::PostCreate";
            static REL::VariantID        Table() { return RE::VTABLE_TESModelDB____TESProcessor[0]; }
            static std::size_t           Index() { return 1; }
        };
        using PostCreate = hooks::VirtualSlot<PostCreateSlot, void(RE::BSModelDB::BSModelProcessor*, const RE::BSModelDB::DBTraits::ArgsType&,
                                                                   const char*, RE::NiPointer<RE::NiNode>&, std::uint32_t&)>;

        struct Registry {
            std::mutex                                                         lock;
            std::unordered_map<std::string, std::shared_ptr<const HingedMesh>> meshes;
        };
        Registry& R()
        {
            static Registry r;
            return r;
        }

        /// @return `path` as a key under Meshes, whether or not it starts there.
        std::string MeshKey(const char* path)
        {
            std::string                k     = path ? hky::codec::resource::PathKey(path) : std::string();
            constexpr std::string_view kRoot = "meshes/";
            if (const std::size_t at = k.rfind(kRoot); at != std::string::npos) k.erase(0, at + kRoot.size());
            return k;
        }

        /// @brief NiQuatTransform, which CommonLib only declares.
        struct QuatTransform {
            RE::NiPoint3     translate{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
            RE::NiQuaternion rotate{ -FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX };
            float            scale = -FLT_MAX;
        };
        static_assert(sizeof(QuatTransform) == 0x20);

        /// @return `node`'s poses as `interpolator` runs from `begin` to `end`.
        /// @note  A channel with no keys comes back as -FLT_MAX: the node keeps its own there.
        std::vector<loc::Bone> Sample(RE::NiInterpolator& interpolator, RE::NiAVObject& node, float begin, float end)
        {
            std::vector<loc::Bone> poses(kSamples);
            for (int i = 0; i < kSamples; ++i) {
                QuatTransform v;
                interpolator.Update1(begin + (end - begin) * static_cast<float>(i) / (kSamples - 1), &node, reinterpret_cast<RE::NiQuatTransform&>(v));
                const RE::NiPoint3     t = v.translate.x > -FLT_MAX ? v.translate : node.local.translate;
                const RE::NiQuaternion q = v.rotate.w > -FLT_MAX ? v.rotate : RE::NiQuaternion(node.local.rotate);
                poses[i].t[0] = t.x, poses[i].t[1] = t.y, poses[i].t[2] = t.z;
                poses[i].q = { q.x, q.y, q.z, q.w };
            }
            return poses;
        }

        /// @return the one panel the Open sequence turns, with its hinge; empty when it moves anything else.
        std::optional<HingedMesh> ReadHinge(RE::NiNode& root, RE::NiControllerSequence& open)
        {
            const float duration = open.frequency > 0.0f ? (open.endKeyTime - open.beginKeyTime) / open.frequency : 0.0f;
            std::optional<HingedMesh> out;
            for (std::uint32_t i = 0; i < open.arraySize; ++i) {
                RE::NiInterpolator*   interpolator = open.interpArray[i].interpolator.get();
                RE::NiAVObject* const node         = interpolator ? root.GetObjectByName(open.idTagArray[i].avObjectName) : nullptr;
                if (!node) continue;
                auto hinge = loc::HingeOf(Sample(*interpolator, *node, open.beginKeyTime, open.endKeyTime), duration);
                if (!hinge || out || !node->AsNode()) return std::nullopt;
                out = HingedMesh{ node->name.c_str(), std::move(*hinge) };
            }
            return out;
        }

        /// @return whether the running game has every function a hinge is made with: without them a mesh keeps its animation.
        bool CanMakeHinges()
        {
            for (const engine::Symbol* s : { &engine::LimitedHinge_Ctor, &engine::LimitedHinge_SetInBodySpace, &engine::LimitedHinge_SetMotorEnabled,
                                             &engine::LimitedHinge_SetMotor, &engine::PositionMotor_Ctor })
                if (!engine::Available(*s)) return false;
            return true;
        }

        struct Box {
            std::array<float, 3> min{}, max{};   ///< Havok units, the body's space
        };

        /// @return the box of a body's convex shape; empty for a mesh shape, which Havok does not simulate.
        std::optional<Box> ConvexBox(const ::hkpRigidBody& body)
        {
            const ::hkpShape* shape = body.getCollidable()->getShape();
            if (!shape || (shape->getType() != HK_SHAPE_CONVEX_VERTICES && shape->getType() != HK_SHAPE_BOX)) return std::nullopt;
            alignas(16)::hkTransform identity;
            identity.getColumn(0)     = ::hkVector4(1.0f, 0.0f, 0.0f, 0.0f);
            identity.getColumn(1)     = ::hkVector4(0.0f, 1.0f, 0.0f, 0.0f);
            identity.getColumn(2)     = ::hkVector4(0.0f, 0.0f, 1.0f, 0.0f);
            identity.getTranslation() = ::hkVector4(0.0f, 0.0f, 0.0f, 0.0f);
            /// @note hkpShape::getAabb, vtable slot 7 (see CharGround.cpp).
            using Fn = void (*)(const ::hkpShape*, const ::hkTransform&, float, ::hkAabb&);
            ::hkAabb box;
            reinterpret_cast<Fn>((*reinterpret_cast<void* const* const*>(shape))[7])(shape, identity, 0.0f, box);
            Box out;
            for (int i = 0; i < 3; ++i) out.min[i] = box.m_min(i), out.max[i] = box.m_max(i);
            return out;
        }

        /// @brief Rebuild a keyframed body with the mass of a solid `box`, so it can be simulated later.
        /// @note  Havok cannot simulate a body made keyframed without mass, and vanilla's door bodies have none. Given mass, the
        ///        game's own CreateFromCinfo (0x140e91710) builds the body simulated and then keyframes it, which stores the
        ///        simulated motion; a clone is built from the same info, so every placed door gets it.
        /// @return whether the body now has a motion to switch to.
        bool GiveMass(::bhkRigidBody& wrapper, const Box& box)
        {
            bool  created = false;
            auto* info    = static_cast<::bhkRigidBodyCinfo*>(wrapper.GetCinfo(created));
            if (!info) return false;
            const float x = box.max[0] - box.min[0], y = box.max[1] - box.min[1], z = box.max[2] - box.min[2];
            const float k = kDoorMass / 12.0f;
            auto&       b = info->m_rigidBody;
            b.m_mass                       = kDoorMass;
            b.m_angularDamping             = kAngularDamping;
            b.m_centerOfMass               = ::hkVector4((box.min[0] + box.max[0]) * 0.5f, (box.min[1] + box.max[1]) * 0.5f, (box.min[2] + box.max[2]) * 0.5f, 0.0f);
            b.m_inertiaTensor.getColumn(0) = ::hkVector4(k * (y * y + z * z), 0.0f, 0.0f, 0.0f);
            b.m_inertiaTensor.getColumn(1) = ::hkVector4(0.0f, k * (x * x + z * z), 0.0f, 0.0f);
            b.m_inertiaTensor.getColumn(2) = ::hkVector4(0.0f, 0.0f, k * (x * x + y * y), 0.0f);
            wrapper.CreateFromCinfo(info);
            wrapper.FreeCinfo(created);
            auto* body = static_cast<::hkpRigidBody*>(wrapper.m_referencedObject);
            return body && body->getStoredDynamicMotion();
        }

        /// @return a mesh's own handle at `at` as a grip: facing along the panel's thinnest axis, away from its middle.
        loc::DoorGrip OwnGrip(const RE::NiPoint3& at, const std::array<float, 3>& lo, const std::array<float, 3>& hi)
        {
            int thin = 0;
            for (int i = 1; i < 3; ++i)
                if (hi[i] - lo[i] < hi[thin] - lo[thin]) thin = i;
            loc::DoorGrip grip{ { at.x, at.y, at.z }, {} };
            grip.out[thin] = grip.at[thin] >= (lo[thin] + hi[thin]) * 0.5f ? 1.0f : -1.0f;
            return grip;
        }

        /// @brief Add the two guessed handles under `panel`, unless the mesh brought its own.
        /// @return the handles as grips, the mesh's own or the guessed ones; empty when there are none.
        std::vector<loc::DoorGrip> AddHandles(RE::NiNode& panel, const Box& box, const loc::DoorHinge& hinge)
        {
            const float                toGame = RE::bhkWorld::GetWorldScaleInverse();
            std::array<float, 3>       lo, hi;
            for (int i = 0; i < 3; ++i) lo[i] = box.min[i] * toGame, hi[i] = box.max[i] * toGame;
            std::vector<loc::DoorGrip> own;
            for (const auto& child : panel.GetChildren())
                if (child && std::string_view(child->name.c_str()).starts_with(kHandlePrefix)) own.push_back(OwnGrip(child->local.translate, lo, hi));
            if (!own.empty()) return own;

            /// @note The test mesh's panel and its parent share an upright axis, so the parent's axis serves in the panel's space.
            const auto grips = loc::GuessGrips(lo, hi, hinge.axis);
            if (!grips) return {};
            constexpr std::array<std::string_view, 2> kNames{ "Front", "Back" };
            for (std::size_t i = 0; i < grips->size(); ++i) {
                RE::NiNode* handle = RE::NiNode::Create(0);
                if (!handle) return { grips->begin(), grips->begin() + static_cast<std::ptrdiff_t>(i) };
                const auto& at          = (*grips)[i].at;
                handle->name            = RE::BSFixedString(std::string(kHandlePrefix) + std::string(kNames[i]));
                handle->local.translate = { at[0], at[1], at[2] };
                panel.AttachChild(handle, true);
            }
            return { grips->begin(), grips->end() };
        }

        /// @brief Make the model a hinged door, or leave it exactly as it loaded.
        void Prepare(const std::string& key, RE::NiNode& root)
        {
            if (!CanMakeHinges()) {
                LOG_WARN("[doors] {}: this game version has no verified hinge functions; left as it is", key);
                return;
            }
            auto* controllers = root.GetControllers();
            auto* manager     = controllers ? controllers->AsNiControllerManager() : nullptr;
            auto* open        = manager ? manager->GetSequenceByName("Open") : nullptr;
            if (!open) {
                LOG_WARN("[doors] {}: no Open sequence; left as it is", key);
                return;
            }
            auto mesh = ReadHinge(root, *open);
            if (!mesh) {
                LOG_WARN("[doors] {}: its Open sequence is not one panel on a hinge; left as it is", key);
                return;
            }
            RE::NiAVObject* const object    = root.GetObjectByName(RE::BSFixedString(mesh->panel));
            RE::NiNode* const     panel     = object ? object->AsNode() : nullptr;
            auto* const           collision = panel ? panel->GetCollisionObject() : nullptr;
            auto* const           wrapper   = collision ? reinterpret_cast<::bhkRigidBody*>(collision->GetRigidBody()) : nullptr;
            const auto*           body      = wrapper ? static_cast<const ::hkpRigidBody*>(wrapper->m_referencedObject) : nullptr;
            const auto            box       = body ? ConvexBox(*body) : std::nullopt;
            if (!box) {
                LOG_WARN("[doors] {}: panel '{}' has no convex body; left as it is", key, mesh->panel);
                return;
            }
            if (!GiveMass(*wrapper, *box)) {
                LOG_ERROR("[doors] {}: panel '{}' took no mass; left as it is", key, mesh->panel);
                return;
            }
            mesh->grips = AddHandles(*panel, *box, mesh->hinge);
            /// @note With no controller manager the engine's toggle only flips the open state (Door.h), and nothing else turns
            ///       the panel.
            root.controllers = nullptr;

            const auto& h = mesh->hinge;
            LOG_INFO("[doors] {}: panel '{}' hinged on ({:.2f}, {:.2f}, {:.2f}), opens {:.1f} deg (peak {:.1f}) in {:.2f} s", key, mesh->panel, h.axis[0],
                     h.axis[1], h.axis[2], h.openAngle * 57.2957795f, h.maxAngle * 57.2957795f, h.duration);
            auto&            r = R();
            std::scoped_lock guard(r.lock);
            r.meshes[key] = std::make_shared<const HingedMesh>(std::move(*mesh));
        }

        /// @note Before the game's own processing, which ends by updating the model's world transforms.
        void OnPostCreate(PostCreate::Next next, RE::BSModelDB::BSModelProcessor* self, const RE::BSModelDB::DBTraits::ArgsType& args, const char* path,
                          RE::NiPointer<RE::NiNode>& root, std::uint32_t& type)
        {
            if (root && path)
                if (const std::string key = MeshKey(path); key == kTestMesh) Prepare(key, *root);
            next(self, args, path, root, type);
        }

        [[maybe_unused]] const bool s_postCreate = PostCreate::Subscribe(&OnPostCreate, hooks::Priority::Normal, "Doors", "physics_doors");

    }  // namespace

    std::shared_ptr<const HingedMesh> FindHingedMesh(const char* modelPath)
    {
        auto&            r = R();
        std::scoped_lock guard(r.lock);
        const auto       it = r.meshes.find(MeshKey(modelPath));
        return it == r.meshes.end() ? nullptr : it->second;
    }

}  // namespace CB::feature::doors
