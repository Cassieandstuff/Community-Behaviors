#include "PCH.h"

#include <platform/bench/Bench.h>

#include <platform/profile/Hitch.h>

#include <DevBenchAPI.h>
#include <nlohmann/json.hpp>
#include <PluginLogger.h>

#include <cstring>
#include <mutex>
#include <vector>

namespace CB::platform::bench {

    namespace {

        using Json = nlohmann::json;

        struct Switch {
            const char*        name;
            const char*        about;
            std::atomic<bool>* on;
        };

        struct Switches {
            std::mutex          lock;
            std::vector<Switch> all;
        };
        /// @note Never destroyed: a handler may still run on DevBench's thread at exit.
        Switches& S()
        {
            static Switches* s = new Switches;
            return *s;
        }

        std::atomic<DevBenchAPI::IDevBenchInterface001*> g_bench{ nullptr };

        void Reply(void* sink, DevBenchAPI::WriteFn write, const Json& out) { write(sink, out.dump().c_str()); }

        Json Parse(const char* args)
        {
            Json in = Json::parse(args ? args : "{}", nullptr, false);
            return in.is_object() ? in : Json::object();
        }

        /// @note Reads what the frame thread has written under its lock: nothing of the game's is touched, so no main-thread hop.
        void Perf(void*, const char* args, void* sink, DevBenchAPI::WriteFn write)
        {
            const Json in      = Parse(args);
            const int  seconds = in.value("seconds", 30);
            if (in.value("action", std::string("recent")) == "reset") {
                profile::hitch::Forget();
                return Reply(sink, write, { { "reset", true } });
            }
            if (!profile::hitch::On())
                return Reply(sink, write, { { "error", "the hitch watch is off: settings.ini [Debug] bHitchWatch = true, then restart the game" } });
            Reply(sink, write, Json::parse(profile::hitch::RecentJson(seconds)));
        }

        void Feature(void*, const char* args, void* sink, DevBenchAPI::WriteFn write)
        {
            const Json        in     = Parse(args);
            const std::string action = in.value("action", std::string("list"));
            const std::string name   = in.value("name", std::string());
            Switches&         s      = S();
            std::scoped_lock  lock(s.lock);
            if (action == "list" || name.empty()) {
                Json list = Json::array();
                for (const Switch& w : s.all) list.push_back({ { "name", w.name }, { "on", w.on->load(std::memory_order_relaxed) }, { "about", w.about } });
                return Reply(sink, write, { { "switches", list } });
            }
            for (const Switch& w : s.all) {
                if (name != w.name) continue;
                if (action == "set") {
                    if (!in.contains("on") || !in["on"].is_boolean()) return Reply(sink, write, { { "error", "set needs \"on\": true or false" } });
                    const bool was = w.on->exchange(in["on"].get<bool>(), std::memory_order_relaxed);
                    LOG_INFO("bench: '{}' {} -> {}", w.name, was ? "on" : "off", in["on"].get<bool>() ? "on" : "off");
                    return Reply(sink, write, { { "name", w.name }, { "on", in["on"].get<bool>() }, { "was", was } });
                }
                return Reply(sink, write, { { "name", w.name }, { "on", w.on->load(std::memory_order_relaxed) }, { "about", w.about } });
            }
            Reply(sink, write, { { "error", "no switch '" + name + "': action list names them" } });
        }

    }  // namespace

    bool AddSwitch(const char* name, const char* about, std::atomic<bool>& on)
    {
        Switches&        s = S();
        std::scoped_lock lock(s.lock);
        for (const Switch& w : s.all)
            if (std::strcmp(w.name, name) == 0) return false;
        s.all.push_back({ name, about, &on });
        return true;
    }

    bool Connected() noexcept { return g_bench.load(std::memory_order_acquire) != nullptr; }

    void Emit(const char* topic, const std::string& payloadJson)
    {
        if (auto* bench = g_bench.load(std::memory_order_acquire)) bench->EmitEvent(topic, payloadJson.c_str());
    }

    void Connect()
    {
        if (Connected()) return;
        auto* bench = DevBenchAPI::GetDevBenchInterface001();
        if (!bench) {
            LOG_INFO("bench: DevBench has not answered yet - asked again once data has loaded");
            return;
        }
        bench->RegisterTool("cb.perf", R"js({
            "description": "Community Behaviors' hitch watch: for each of the last seconds, how many frames there were, how many took over 50 ms and the longest (wall clock), what the plugin spent in all (its hooks, its graph nodes, its background workers) and the most costly by name, with their calls. Read it after a stutter to see whether the plugin was the cost. action 'reset' forgets what was kept.",
            "inputSchema": { "type": "object", "properties": {
                "seconds": { "type": "integer", "minimum": 1, "maximum": 120, "description": "how many of the last seconds (default 30)" },
                "action": { "type": "string", "enum": ["recent", "reset"], "description": "recent (default) or reset" } } },
            "readOnly": true })js",
                            &Perf, nullptr);
        bench->RegisterTool("cb.feature", R"js({
            "description": "Community Behaviors' switches for a test, set while the game runs (an A/B: one off, the same play again, the hitch watch compared). action 'list' names them with what each does.",
            "inputSchema": { "type": "object", "properties": {
                "action": { "type": "string", "enum": ["list", "get", "set"], "description": "list (default), get or set" },
                "name": { "type": "string", "description": "a switch, as list names it" },
                "on": { "type": "boolean", "description": "set: on or off" } } } })js",
                            &Feature, nullptr);
        g_bench.store(bench, std::memory_order_release);
        LOG_INFO("bench: on DevBench (build {}) - tools cb.perf and cb.feature, event cb.hitch", bench->GetBuildNumber());
    }

}  // namespace CB::platform::bench
