#include <nodes/Node.h>

#include <nodes/Fade.h>

namespace CB::nodes {

    /// @note A line per node, so that two topics adding one merge.
    std::span<const ClassBehavior> All()
    {
        static const ClassBehavior all[] = {
            BehaviorOf<FadeModifier>(),
        };
        return all;
    }

}  // namespace CB::nodes
