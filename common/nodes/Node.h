#pragma once

#include <nodes/ClassBehavior.h>

#include <Common/Base/hkBase.h>

#include <new>
#include <span>

/// @file
/// @brief CB's own graph nodes, each written once and compiled by two hosts: the plugin, in the game, and Behavior Kit, on its own
///        Havok library. The recipe for a node is README.md, beside this.
/// @note  A node here includes Havok headers by name only: each host brings its own copy of them. What a node asks of what is around it
///        goes through Host.h, never through CommonLib, SKSE or a feature.
/// @note  The folder's headers build as C++20 and later: Behavior Kit's callers are C++20.

namespace CB::nodes {

    /// @brief The behavior of node class T, which names itself (`T::kClassName`) and has a finish constructor.
    template <class T>
    ClassBehavior BehaviorOf()
    {
        struct Ops {
            static void Finish(void* object)
            {
                if (object) new (object) T(::hkFinishLoadedObjectFlag{});
            }
            static void Cleanup(void* object) { static_cast<T*>(object)->~T(); }
            /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
            static const void* Vtable()
            {
                alignas(T) unsigned char scratch[sizeof(T)] = {};
                Finish(scratch);
                return *reinterpret_cast<const void* const*>(scratch);
            }
        };
        return { T::kClassName, sizeof(T), &Ops::Finish, &Ops::Cleanup, &Ops::Vtable };
    }

    /// @brief Every node class of this folder (Nodes.cpp's list); a host registers them all.
    /// @note  A list, not a static initializer per node: Behavior Kit links the nodes through a static library, which drops an object
    ///        nothing names.
    std::span<const ClassBehavior> All();

}  // namespace CB::nodes
