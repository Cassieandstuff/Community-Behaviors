#include "PCH.h"

#include "SharedBehaviors.h"

#include <mutex>

namespace CB::platform::shared {

    namespace {

        struct Store {
            std::mutex lock;
            Source     source;
        };
        Store& S()
        {
            static Store s;
            return s;
        }

    }  // namespace

    void Publish(Source source)
    {
        Store&           s = S();
        std::scoped_lock guard(s.lock);
        s.source = std::move(source);
    }

    const std::vector<hky::compile::SharedBehavior>& All()
    {
        static const std::vector<hky::compile::SharedBehavior> none;
        Source                                                 source;
        {
            Store&           s = S();
            std::scoped_lock guard(s.lock);
            source = s.source;
        }
        return source ? source() : none;
    }

    Participation Find(std::string_view projectName, std::string_view category)
    {
        for (const auto& shared : All()) {
            if (!shared.RouteOf(category)) continue;
            if (const auto* who = shared.ParticipantNamed(projectName)) return { &shared, who };
        }
        return {};
    }

}  // namespace CB::platform::shared
