#include "PCH.h"

#include "core/resolve/ComponentMessages.h"

#include "../../../include/CB-Components.h"

#include <condition_variable>
#include <mutex>

namespace CB::core::resolve {

    namespace {

        struct State {
            std::mutex                                       lock;
            std::condition_variable                          closedCv;
            bool                                             closed = false;
            std::vector<CB::config::components::Declaration> taken;
        };

        State& S()
        {
            static State s;
            return s;
        }

        void OnAny(SKSE::MessagingInterface::Message* msg)
        {
            if (!msg || msg->type != CB_COMPONENTS_MESSAGE) return;
            const std::string_view sender = msg->sender ? msg->sender : "";
            State&                 s      = S();
            std::unique_lock       guard(s.lock);
            std::vector<CB::config::components::Declaration> got;
            const auto o = CB::config::components::Read(msg->data, msg->dataLen, sender, s.closed, got);
            const std::size_t n = got.size();
            s.taken.insert(s.taken.end(), std::make_move_iterator(got.begin()), std::make_move_iterator(got.end()));
            guard.unlock();
            if (o.status == CB_COMPONENTS_TAKEN)
                LOG_INFO("components: '{}' declares {} component(s)", sender, n);
            else if (o.status == CB_COMPONENTS_LATE)
                LOG_ERROR("components: '{}' sent its components after declarations closed — they are in no graph this launch", sender);
            else
                LOG_ERROR("components: '{}': nothing taken ({}): {}", sender, o.status == CB_COMPONENTS_NEWER ? "needs a newer CB" : "invalid",
                          o.detail);
        }

    }  // namespace

    void ListenForComponents()
    {
        if (auto* messaging = SKSE::GetMessagingInterface(); !messaging || !messaging->RegisterListener(nullptr, &OnAny))
            LOG_ERROR("components: could not listen for other plugins' messages — their components are in no graph");
    }

    void CloseComponents()
    {
        State& s = S();
        {
            std::scoped_lock guard(s.lock);
            if (s.closed) return;
            s.closed = true;
        }
        s.closedCv.notify_all();
        LOG_INFO("components: declarations closed — {} component(s) from other plugins", s.taken.size());
    }

    void WaitComponentsClosed()
    {
        State&       s = S();
        std::unique_lock guard(s.lock);
        s.closedCv.wait(guard, [&] { return s.closed; });
    }

    const std::vector<CB::config::components::Declaration>& Components()
    {
        return S().taken;
    }

}  // namespace CB::core::resolve
