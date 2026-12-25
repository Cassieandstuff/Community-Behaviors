#pragma once

#include <cstdint>
#include <string>

class hkClass;
class hkbBindable;
class hkbContext;

/// @file
/// @brief What a shared node asks of the host it runs in. Declared here, defined once by each host: the plugin in
///        src/platform/nodes/NodeHost.cpp, Behavior Kit in include/bk/live/nodes/NodeHost.cpp. One missing fails that host's link.
/// @note  A question belongs here only when the two hosts must answer it differently. What Havok can answer, a node asks Havok.

namespace CB::nodes::host {

    /// @return the hkClass the host registered for `name`, built from the schema; null before it did
    const ::hkClass* ClassOf(const char* name);

    /// @brief Writes the graph variable that `member` of `node` is bound to; nothing when it is bound to none, or nobody runs the graph.
    /// @note  Why a node writes its outputs itself: the class registration states no output role, so Havok copies no member back.
    void WriteBack(const ::hkbContext& context, const ::hkbBindable& node, const char* member, float value);

    /// @brief A line for the host's log about the player's graph. A host with no such log drops it, as the plugin does for anyone else.
    void Say(const ::hkbContext& context, const std::string& line);

    /// @brief The slot of `who` (a string literal, kept) in the host's timing of nodes.
    std::uint32_t TimedSlot(const char* who);

    /// @brief Times its scope against a slot, where the host times nodes.
    class Timed {
    public:
        explicit Timed(std::uint32_t slot) noexcept;
        ~Timed();
        Timed(const Timed&)            = delete;
        Timed& operator=(const Timed&) = delete;

    private:
        alignas(8) unsigned char m_room[48];   ///< the host's own scope; its definition checks that it fits
    };

}  // namespace CB::nodes::host

/// @brief Times the rest of the scope as `who` (a string literal).
#define CB_NODE_TIMED(who)                                                                 \
    static const std::uint32_t    cb_node_slot_ = ::CB::nodes::host::TimedSlot(who);       \
    const ::CB::nodes::host::Timed cb_node_timed_(cb_node_slot_)
