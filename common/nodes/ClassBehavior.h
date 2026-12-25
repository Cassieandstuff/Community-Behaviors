#pragma once

#include <cstddef>

/// @file
/// @brief What a host needs of a node class's C++ side. Free of Havok, so a registry's header can name it without Havok's.

namespace CB::nodes {

    /// @brief What the schema cannot say about a class: how to finish, destroy and recognize a C++ instance.
    struct ClassBehavior {
        const char* name;               ///< the schema descriptor's name, exactly
        std::size_t size;               ///< sizeof the C++ class; must equal the descriptor's size
        void (*finish)(void* object);   ///< placement-new of the finish constructor on loaded bytes
        void (*cleanup)(void* object);  ///< the destructor without the delete
        const void* (*vtable)();        ///< a finished instance's vtable
    };

}  // namespace CB::nodes
