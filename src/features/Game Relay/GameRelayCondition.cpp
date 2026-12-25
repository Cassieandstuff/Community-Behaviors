#include "PCH.h"

#include "GameRelayCondition.h"

#include <core/debug/Settings.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/relay/BehaviorVariables.h>
#include <platform/relay/Relay.h>

#include <Behavior/Behavior/Character/hkbCharacter.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>

namespace CB::feature::relay {

    namespace {

        namespace pr = CB::platform::relay;

        constexpr const char* kClassName = "CBGameRelayCondition";

        void Finish(void* object)
        {
            if (object) new (object) GameRelayCondition(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<GameRelayCondition*>(object)->~GameRelayCondition(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(GameRelayCondition) unsigned char scratch[sizeof(GameRelayCondition)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name
        ///       loads with a null vtable.
        [[maybe_unused]] const bool s_declared =
            platform::classes::Declare({ kClassName, sizeof(GameRelayCondition), &Finish, &Cleanup, &Vtable });

        /// @return the compiled form of `text`, compiled once per distinct text for the life of the process.
        /// @note  A text that fails to compile is cached too (invalid), so its error is logged once.
        const pr::CompiledExpr* CompiledFor(const char* text)
        {
            static std::mutex                                                          lock;
            static std::unordered_map<std::string, std::unique_ptr<pr::CompiledExpr>> cache;
            const std::string                                                          key = text ? text : "";
            std::scoped_lock                                                           guard(lock);
            auto&                                                                      slot = cache[key];
            if (!slot) {
                std::string err;
                slot = std::make_unique<pr::CompiledExpr>(pr::Compile(key, err));
                if (!slot->Valid()) LOG_WARN("[relay-condition] '{}' does not compile ({}) - the condition is false", key, err);
            }
            return slot.get();
        }

        /// @brief logs.relay-conditions: log a condition's first result per character and every change after.
        void Trace(const GameRelayCondition* condition, const ::hkbCharacter* character, RE::Actor* actor, bool result)
        {
            static const bool on = core::debug::On("logs.relay-conditions");
            if (!on) return;
            static std::mutex                                             lock;
            static std::map<std::pair<const void*, const void*>, bool>    last;
            {
                std::scoped_lock guard(lock);
                auto [it, first] = last.try_emplace({ condition, character }, result);
                if (!first) {
                    if (it->second == result) return;
                    it->second = result;
                }
            }
            LOG_INFO("[relay-condition] '{}' on {:08X}: {}", condition->m_expression.cString() ? condition->m_expression.cString() : "",
                     actor ? actor->GetFormID() : 0u, result);
        }

    }  // namespace

    GameRelayCondition::GameRelayCondition(::hkFinishLoadedObjectFlag flag) :
        hkbCondition(flag), m_expression(flag), m_compiled(nullptr)
    {}

    const ::hkClass* GameRelayCondition::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    bool GameRelayCondition::isTrue(const ::hkbContext& context)
    {
        const pr::CompiledExpr* expr = m_compiled.load(std::memory_order_acquire);
        if (!expr) {
            expr = CompiledFor(m_expression.cString());
            m_compiled.store(expr, std::memory_order_release);
        }
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!expr->Valid() || !actor) return false;

        static thread_local pr::EvalContext ctx;
        ctx.Reset(actor);
        const pr::BehaviorVariables variables(context);
        ctx.variables = &variables;
        const bool result = expr->Evaluate(ctx).AsBool();
        ctx.variables = nullptr;
        Trace(this, context.m_character, actor, result);
        return result;
    }

}  // namespace CB::feature::relay
