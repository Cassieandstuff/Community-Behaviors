#include "PCH.h"

#include "CharHeldItem.h"

#include <platform/anim/FloatSlots.h>

#include <PluginLogger.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>
#include <vector>

namespace CB::feature::controller::helditem {

    namespace {

        namespace lc = hky::locomotion;

        /// @brief The pickup clips' own word that the hand is behind the hip (Advanced Locomotion's inject/Pickups.json).
        const platform::anim::FloatSlotId s_stowSlot = platform::anim::AskFloatSlot("Interact:Stow");

        /// @brief Seconds over which what the palm still missed the item by is closed.
        constexpr double kClose = 0.12;
        /// @brief Missed by more than this (game units) it is not closed but skipped: the item is in the palm at once, not seen to fly there.
        constexpr float kFlies = 25.0f;

        struct Held {
            RE::ObjectRefHandle           item;
            RE::NiPointer<RE::NiAVObject> copy;
            RE::NiPointer<RE::NiNode>     bone;
            RE::NiPoint3                  from, to;            ///< the copy's place on the bone, as it was taken and in the palm
            double                        takenAt = 0.0, until = 0.0;
            bool                          shown   = false;
        };
        /// @brief The left hand's and the right's.
        std::array<Held, 2>& Hands()
        {
            static std::array<Held, 2> h;
            return h;
        }
        /// @brief The hand that took last: the clip's word is about that one.
        std::size_t g_last = 0;
        /// @brief Copies whose taking off is queued: held until it is done.
        std::vector<RE::NiPointer<RE::NiAVObject>>& Going()
        {
            static std::vector<RE::NiPointer<RE::NiAVObject>> g;
            return g;
        }

        /// @brief The mesh an item lies in the world as: an armour's is not its record's own model but its sex's.
        const char* ModelOf(const RE::TESBoundObject& base, RE::PlayerCharacter& player)
        {
            if (const auto* armor = base.As<RE::TESObjectARMO>()) {
                const auto* npc    = player.GetActorBase();
                const bool  female = npc && npc->GetSex() == RE::SEX::kFemale;
                for (const bool f : { female, !female })
                    if (const char* path = armor->worldModels[f ? 1 : 0].GetModel(); path && *path) return path;
                return nullptr;
            }
            const auto* model = base.As<RE::TESModel>();
            const char* path  = model ? model->GetModel() : nullptr;
            return path && *path ? path : nullptr;
        }

        std::vector<RE::BSGeometry*> Shapes(RE::NiAVObject* root)
        {
            std::vector<RE::BSGeometry*> out;
            RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* g) { return out.push_back(g), RE::BSVisit::BSVisitControl::kContinue; });
            return out;
        }

        /// @brief The item's own look: a record's texture swap is on the mesh in the world, not in the file.
        void Dress(RE::NiAVObject* copy, RE::NiAVObject* item)
        {
            const auto a = Shapes(copy), b = Shapes(item);
            if (a.size() != b.size()) return;
            for (std::size_t i = 0; i < a.size(); ++i) {
                RE::BSShaderProperty* mine  = a[i]->GetGeometryRuntimeData().shaderProperty.get();
                RE::BSShaderProperty* other = b[i]->GetGeometryRuntimeData().shaderProperty.get();
                if (!mine || !other || !mine->material || !other->material || mine->material == other->material) continue;
                if (mine->GetRTTI() == other->GetRTTI() && mine->material->GetFeature() == other->material->GetFeature()) mine->SetMaterial(other->material, true);
            }
        }

        /// @brief Whether the item has left the world, and its copy may be seen.
        bool Gone(const RE::ObjectRefHandle& handle)
        {
            const RE::NiPointer<RE::TESObjectREFR> ref = handle.get();
            return !ref || ref->IsDeleted() || ref->IsDisabled() || !ref->GetParentCell() || !ref->Get3D();
        }

        void Drop(Held& h)
        {
            if (h.shown && h.copy) {
                if (auto* tasks = RE::TaskQueueInterface::GetSingleton()) tasks->QueueNodeDetach(h.copy.get());
                Going().push_back(h.copy);
            }
            h = {};
        }

    }  // namespace

    bool Holds(lc::Hand hand) { return hand != lc::Hand::None && Hands()[static_cast<std::size_t>(hand)].copy; }

    void Take(RE::PlayerCharacter& player, RE::TESObjectREFR& item, lc::Hand hand, const hky::physics::Vec3& at, double for_, double now)
    {
        if (hand == lc::Hand::None) return;
        g_last  = static_cast<std::size_t>(hand);
        Held& h = Hands()[g_last];
        Drop(h);
        if (item.IsDeleted() || item.IsDisabled() || !item.GetParentCell()) return;
        const RE::NiPointer<RE::NiAVObject> live(item.Get3D());
        const RE::TESBoundObject*           base = item.GetBaseObject();
        RE::NiAVObject*                     body = player.Get3D(false);
        if (!live || !base || !body) return;
        static const RE::BSFixedString kBones[2] = { "NPC L Hand [LHnd]", "NPC R Hand [RHnd]" };
        const bool                     right     = hand == lc::Hand::Right;
        RE::NiAVObject*                found     = body->GetObjectByName(kBones[right ? 1 : 0]);
        RE::NiNode*                    bone      = found ? found->AsNode() : nullptr;
        const char*                    path      = ModelOf(*base, player);
        if (!bone || !path || bone->world.scale <= 0.0f) return;

        /// @note From the mesh's file, not from the item: a copy of that would bring its body in the physics world along.
        RE::NiPointer<RE::NiNode> file;
        if (RE::BSModelDB::Demand(path, file, RE::BSModelDB::DBTraits::ArgsType{}) != RE::BSResource::ErrorCode::kNone || !file) {
            static int told = 0;
            if (told++ < 5) LOG_WARN("item reach: '{}' has no mesh to hold", path);
            return;
        }
        RE::NiObject*                 made = file->Clone();
        RE::NiPointer<RE::NiAVObject> copy(made ? made->AsNode() : nullptr);
        if (!copy) return;
        RE::BSVisit::TraverseScenegraphObjects(copy.get(), [](RE::NiAVObject* o) { return o->collisionObject.reset(), RE::BSVisit::BSVisitControl::kContinue; });
        Dress(copy.get(), live.get());

        const RE::NiTransform toBone = bone->world.Invert();
        copy->local                  = toBone * live->world;
        /// @brief The middle of the palm on the hand bone (the hand IK data's handOffsetLS).
        const RE::NiPoint3 palm{ right ? 0.16f : -0.16f, -0.04f, 3.8f };

        h.item   = item.GetHandle();
        h.copy   = std::move(copy);
        h.bone   = RE::NiPointer<RE::NiNode>(bone);
        h.from   = h.copy->local.translate;
        h.to     = h.from + palm - toBone * RE::NiPoint3{ at.x, at.y, at.z };
        h.takenAt = now, h.until = now + for_;
        if (const float missed = (h.to - h.from).Length(); missed > kFlies) {
            static int told = 0;
            if (told++ < 20) LOG_INFO("item reach: it was {:.0f} off her palm, and is put there", missed);
            h.from = h.to;
        }
    }

    void Leave(lc::Hand hand, double at)
    {
        if (Holds(hand)) Hands()[static_cast<std::size_t>(hand)].until = at;
    }

    void Tick(double now)
    {
        std::erase_if(Going(), [](const auto& copy) { return !copy->parent; });
        const auto* camera = RE::PlayerCamera::GetSingleton();
        const bool  first  = camera && camera->IsInFirstPerson();
        for (std::size_t i = 0; i < 2; ++i) {
            Held& h = Hands()[i];
            if (!h.copy) continue;
            const bool stowed = i == g_last && h.shown && platform::anim::PlayerFloat(s_stowSlot).value_or(0.0f) >= 0.5f;
            if (now >= h.until || stowed || first) {
                Drop(h);
                continue;
            }
            const float u           = static_cast<float>(std::clamp((now - h.takenAt) / kClose, 0.0, 1.0));
            h.copy->local.translate = h.from + (h.to - h.from) * u;
            if (h.shown || !Gone(h.item)) continue;
            auto* tasks = RE::TaskQueueInterface::GetSingleton();
            if (!tasks) {
                Drop(h);
                continue;
            }
            tasks->QueueNodeAttach(h.copy.get(), h.bone.get());
            h.shown         = true;
            static int told = 0;
            if (told++ < 40) LOG_INFO("item reach: she holds it in her {} hand, {:.1f} off her palm as she took it", i ? "right" : "left", (h.to - h.from).Length());
        }
    }

    void Skip(double gone)
    {
        for (Held& h : Hands())
            if (h.copy) h.takenAt += gone, h.until += gone;
    }

}  // namespace CB::feature::controller::helditem
