#include "PCH.h"

#include "CharDebugHud.h"

#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>

#include <hky/locomotion/BodyShape.h>

#include <array>
#include <cmath>

/// @file
/// @brief The room her body takes up as she is drawn (hky BodyShape), read off her bones once a frame. Only drawn so far, over the box she
///        collides with.
/// @note  The bones are the last frame's, with her root's offset, her lean and her hands' work in them: what is seen is what is measured.

namespace CB::feature::controller::body {

    namespace {
        namespace ph   = hky::physics;
        namespace lc   = hky::locomotion;
        namespace game = CB::platform::game;
        using Frame    = platform::hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        /// @brief Her joints as drawn; false on a skeleton without them all.
        bool Joints(RE::NiAVObject& root, lc::BodyJoints& out)
        {
            static const std::array<RE::BSFixedString, 8> kBones{ "NPC Head [Head]", "NPC Neck [Neck]", "NPC L UpperArm [LUar]", "NPC R UpperArm [RUar]",
                                                                  "NPC L Thigh [LThg]", "NPC R Thigh [RThg]", "NPC L Foot [Lft ]", "NPC R Foot [Rft ]" };
            const std::array<ph::Vec3*, 8> to{ &out.head, &out.neck, &out.shoulder[0], &out.shoulder[1], &out.hip[0], &out.hip[1], &out.ankle[0], &out.ankle[1] };
            for (std::size_t i = 0; i < kBones.size(); ++i) {
                const RE::NiAVObject* bone = root.GetObjectByName(kBones[i]);
                if (!bone) return false;
                *to[i] = { bone->world.translate.x, bone->world.translate.y, bone->world.translate.z };
            }
            return true;
        }

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            if (!hud::On() || deltaTime <= 0.0f) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return;
            const auto& mc = player->GetActorRuntimeData().movementController;
            if (!mc || static_cast<void*>(mc.get()) != controller) return;
            RE::NiAVObject* root = player->Get3D(false);
            lc::BodyJoints  joints;
            if (!root || !Joints(*root, joints)) return;

            /// @note Her size goes with her: the measures are those of a body of scale 1.
            lc::BodyShapeTunables t;
            const float           scale = root->world.scale;
            for (float* size : { &t.head, &t.crown, &t.trunk, &t.above, &t.legs }) *size *= scale;
            const lc::BodyShape shape = lc::ShapeOf(joints, t);
            const float         yaw = player->GetAngleZ(), ahead = std::sin(yaw), up = std::cos(yaw), feet = root->world.translate.z;
            constexpr float     k = ph::kHavokToGame;
            hud::Body           b;
            static_assert(std::tuple_size_v<decltype(b.parts)> == lc::BodyShape::kParts);
            for (std::size_t i = 0; i < b.parts.size(); ++i) {
                const ph::Capsule& c = shape.parts[i];
                b.parts[i]           = { { c.a.x / k, c.a.y / k, c.a.z / k }, { c.b.x / k, c.b.y / k, c.b.z / k }, c.radius / k };
            }
            b.width = shape.Width(ahead, up), b.depth = shape.Width(up, -ahead);
            b.top = shape.Top() - feet, b.bottom = shape.Bottom() - feet;
            hud::Publish(b);
        }

        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, platform::hooks::Priority::Normal, "CharBody");
    }  // namespace

}  // namespace CB::feature::controller::body
