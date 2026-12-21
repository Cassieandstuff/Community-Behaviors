#include "PCH.h"

#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <Common/Base/Reflection/Registry/hkVtableClassRegistry.h>
#include <Common/Serialize/Util/hkBuiltinTypeRegistry.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Node/hkbBindable.h>
#include <Behavior/Behavior/Node/hkbNode.h>
#include <Behavior/Behavior/Variables/hkbVariableBindingSet.h>
#include <Behavior/Behavior/Variables/hkbVariableInfo.h>

#include <atomic>
#include <unordered_map>

/// @file
/// @brief Vanilla's stale pointer in a shared behavior node: the crash cloning "CraftingAlchemyBlendCamera" (run 82,
///        2026-12-16 02:08, 1 h 51 min in).
/// @note  How it happens (AE 1.6.1170):
///        - The active-node walker (ActiveNodeVisitor_Dispatch, 0x140c28f30) copies a blender's bindings into it before
///          it reads the children. It reaches nodes through getNodeClone, which hands back the shared template when
///          this character has no clone of it yet, and through its look-ahead (0x140c29fd0), which hands back a raw
///          child pointer, a template. hkbBindable::copyVariablesToMembers (0x140ac1660) then writes into the
///          template.
///        - A pointer binding (copyBinding, 0x140b048e0, variable type POINTER) stores this character's object in the
///          member. A blender child's m_boneWeights bound to the character property WerewolfTransformCameraBlend_0
///          gets the array inside the character's defaultmale/defaultfemale.hkx. Those arrays live in the packfile
///          (memory size 0), so the reference count is skipped and nothing keeps them alive.
///        - Both sexes share one mt_behavior.hkx, but each character file is freed on its own. Once the file that
///          wrote the pointer is unloaded, the next clone of the template adds a reference to freed memory.
/// @note  The fix: no pointer binding is copied into a node this character does not own, a node that is not a clone
///        in a graph that clones (vanilla's own test in getNodeClone). Numbers and bools still copy, so the walkers'
///        weights are what vanilla computes. A clone gets its pointers when it is activated and updated, as before.
///        This also keeps the engine-made object a pointer variable gets (CBPoseSearchQuery) out of the templates.

namespace CB::feature::enginefixes {

    namespace {

        namespace hooks = platform::hooks;
        using Copy      = hooks::Override<&::hkbBindable::copyVariablesToMembers>;
        using CopyOne   = hooks::Override<&::hkbVariableBindingSet::copyBinding>;

        constexpr int kTell = 8;   ///< skipped writes named in the log

        /// @brief The shared node whose bindings this thread is copying, or nullptr.
        /// @note  Set around one copyVariablesToMembers call, which copies the node's own bindings and those of every
        ///        bindable it owns (a blender's children, their bone weights).
        thread_local const ::hkbNode* t_shared = nullptr;

        /// @brief Whether objects of a vtable are behavior nodes. @note Per thread, so it takes no lock.
        thread_local std::unordered_map<const void*, bool> t_isNode;

        std::atomic<std::uint64_t> g_skipped{ 0 };

        bool IsNode(const ::hkbBindable* bindable)
        {
            const void* vtable = *reinterpret_cast<const void* const*>(bindable);
            if (const auto it = t_isNode.find(vtable); it != t_isNode.end()) return it->second;
            const ::hkClass* cls = ::hkBuiltinTypeRegistry::getInstance().getVtableClassRegistry()->getClassFromVirtualInstance(bindable);
            const bool       node = cls && ::hkbNodeClass.isSuperClass(*cls);
            t_isNode.emplace(vtable, node);
            return node;
        }

        /// @return the node when the character copying into it does not own it, else nullptr.
        const ::hkbNode* SharedNode(const ::hkbBindable* bindable, const ::hkbContext& context)
        {
            const ::hkbCharacter* character = context.m_character;
            if (!character || !character->m_behaviorGraph || !character->m_behaviorGraph->m_nodeTemplateToCloneMap) return nullptr;
            if (!IsNode(bindable)) return nullptr;
            const auto* node = static_cast<const ::hkbNode*>(bindable);
            return node->m_cloneState == ::hkbNode::CLONE_STATE_CLONE ? nullptr : node;
        }

        int OnCopy(Copy::Next next, ::hkbBindable* self, const ::hkbContext& context, bool fromMembers)
        {
            const ::hkbNode* shared = fromMembers ? nullptr : SharedNode(self, context);
            if (!shared) return next(self, context, fromMembers);
            const ::hkbNode* outer = t_shared;
            t_shared               = shared;
            const int result       = next(self, context, fromMembers);
            t_shared               = outer;
            return result;
        }

        /// @return the bound variable's (or character property's) type is POINTER, as copyBinding reads it.
        bool IsPointer(const ::hkbVariableBindingSet::CopyContext& c, const ::hkbVariableBindingSet::Binding& b)
        {
            const bool             property = b.m_bindingType == ::hkbVariableBindingSet::Binding::BINDING_TYPE_CHARACTER_PROPERTY;
            const ::hkbVariableInfo* infos  = property ? c.m_behaviorCharacterPropertyInfos : c.m_behaviorVariableInfos;
            const int              count    = property ? c.m_numBehaviorCharacterPropertyInfos : c.m_numBehaviorVariableInfos;
            const int              index    = b.m_variableIndex;
            if (!infos || index < 0 || index >= count) return false;
            return infos[index].m_type == ::hkbVariableInfo::VARIABLE_TYPE_POINTER;
        }

        void OnBinding(CopyOne::Next next, ::hkbVariableBindingSet::CopyContext& c, const ::hkbVariableBindingSet::Binding& b, bool isEnable,
                       void* object, bool fromMembers)
        {
            if (!t_shared || fromMembers || !IsPointer(c, b)) return next(c, b, isEnable, object, fromMembers);
            const std::uint64_t n = g_skipped.fetch_add(1, std::memory_order_relaxed);
            if (n < kTell) {
                const char* name = t_shared->m_name.cString();
                LOG_INFO("engine fixes: kept a character's pointer ({}) out of the shared node '{}'{}", b.m_memberPath.cString() ? b.m_memberPath.cString() : "?",
                         name ? name : "?", n + 1 == kTell ? " - not naming more" : "");
            }
        }

        [[maybe_unused]] const bool s_copy    = Copy::Subscribe(&OnCopy, hooks::Priority::Normal, "SharedNodeBindings");
        [[maybe_unused]] const bool s_binding = CopyOne::Subscribe(&OnBinding, hooks::Priority::Normal, "SharedNodeBindings");

    }  // namespace

}  // namespace CB::feature::enginefixes
