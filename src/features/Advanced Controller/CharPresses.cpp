#include "PCH.h"

#include "CharPresses.h"

#include <atomic>

namespace CB::feature::controller::presses {

    namespace {
        /// @brief Jump and Sneak as pressed, every device as mapped. In the air the game asks for neither.
        class Presses final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            static Presses& Get()
            {
                static Presses s;
                return s;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* devices  = RE::BSInputDeviceManager::GetSingleton();
                bool  expected = false;
                if (devices && m_registered.compare_exchange_strong(expected, true)) devices->AddEventSink(this);
            }
            std::uint32_t Jumps() const { return m_jump.load(std::memory_order_relaxed); }
            std::uint32_t Sneaks() const { return m_sneak.load(std::memory_order_relaxed); }

            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                auto* names = RE::UserEvents::GetSingleton();
                for (RE::InputEvent* e = a_event && names ? *a_event : nullptr; e; e = e->next) {
                    const RE::ButtonEvent* b = e->AsButtonEvent();
                    if (!b || !b->IsDown()) continue;
                    if (b->QUserEvent() == names->jump) m_jump.fetch_add(1, std::memory_order_relaxed);
                    else if (b->QUserEvent() == names->sneak) m_sneak.fetch_add(1, std::memory_order_relaxed);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool>          m_registered{ false };
            std::atomic<std::uint32_t> m_jump{ 0 }, m_sneak{ 0 };
        };
    }

    void Register() { Presses::Get().Register(); }

    std::uint32_t Jumps()
    {
        Presses::Get().Register();
        return Presses::Get().Jumps();
    }

    std::uint32_t Sneaks()
    {
        Presses::Get().Register();
        return Presses::Get().Sneaks();
    }

}  // namespace CB::feature::controller::presses
