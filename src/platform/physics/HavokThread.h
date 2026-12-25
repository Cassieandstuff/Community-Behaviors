#pragma once

/// @file
/// @brief A Havok memory router for a thread of CB's own, made as the game makes one for its own threads.

namespace CB::platform::physics {

    /// @brief Gives the calling thread a Havok memory router if it has none, kept till the thread ends.
    /// @param name the thread's name to Havok's memory system (a string literal)
    /// @return whether the thread has a router now: false only where the game's own setup is not pinned (SE, VR)
    /// @note  Whatever allocates through Havok needs one, and a thread without one reads through null: a mesh tree's box query once its
    ///        keys outgrow the array it was given (0x140b24550), the broad phase's box query on every call (0x140bf2120 takes its bit field
    ///        from the router's temp allocator, 0x140a89730), the release of a Havok object's last reference. The game's threads have one;
    ///        CB's own (the world's delivery thread) get theirs here, the first time they ask.
    /// @pre   Not while holding a lock Havok's setup could wait behind: the game's own Havok-setup lock is taken inside.
    bool HavokThread(const char* name);

}  // namespace CB::platform::physics
