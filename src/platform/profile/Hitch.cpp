#include "PCH.h"

#include <platform/profile/Hitch.h>

#include <core/debug/Settings.h>
#include <platform/bench/Bench.h>

#include <nlohmann/json.hpp>

#include <PluginLogger.h>

#include <algorithm>
#include <deque>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace CB::platform::profile::hitch {

    namespace {

        using Clock = std::chrono::steady_clock;

        /// @brief A frame longer than this is a hitch (seconds): 20 frames a second.
        constexpr float kSlow = 0.05f;
        constexpr int   kSlots = 1024, kTop = 8, kMostLines = 300;

        struct Slot {
            const char*                who   = "";
            const char*                where = "";
            std::atomic<std::uint64_t> ns{ 0 }, calls{ 0 };
            std::uint64_t              minuteNs = 0, minuteCalls = 0;   ///< the reporter's alone
        };

        struct Table {
            std::array<Slot, kSlots> slots;
            std::atomic<std::uint32_t> count{ 0 };
            std::mutex                 adding;
        };
        Table& T()
        {
            static Table* t = new Table;
            return *t;
        }

        /// @brief What the Scopes nested in the open one took, this thread.
        thread_local std::int64_t t_inner = 0;

        struct Window {
            float frames = 0.0f, slow = 0.0f, longest = 0.0f, spent = 0.0f, minute = 0.0f, minuteSlow = 0.0f;
            int   lines  = 0;
        };
        Window g_window;

        /// @brief One second, kept for cb.perf.
        struct Second {
            double                                                   at = 0.0;   ///< seconds since the first frame
            int                                                      frames = 0, slow = 0;
            float                                                    longestMs = 0.0f, pluginMs = 0.0f;
            std::vector<std::tuple<std::uint32_t, float, std::uint64_t>> top;   ///< slot, ms, calls
        };
        struct Kept {
            std::mutex         lock;
            std::deque<Second> seconds;
        };
        Kept& K()
        {
            static Kept* k = new Kept;
            return *k;
        }
        constexpr std::size_t kKeep = 120;

        nlohmann::json SecondJson(const Second& s)
        {
            nlohmann::json top = nlohmann::json::array();
            for (const auto& [slot, ms, calls] : s.top) {
                const Slot& at = T().slots[slot];
                top.push_back({ { "who", at.who }, { "where", at.where }, { "ms", ms }, { "calls", calls } });
            }
            return { { "at", s.at }, { "frames", s.frames }, { "slow", s.slow }, { "longestMs", s.longestMs }, { "pluginMs", s.pluginMs }, { "top", top } };
        }

        void Add(std::uint32_t slot, std::int64_t ns)
        {
            Slot& s = T().slots[slot];
            s.ns.fetch_add(static_cast<std::uint64_t>((std::max)(ns, std::int64_t{ 0 })), std::memory_order_relaxed);
            s.calls.fetch_add(1, std::memory_order_relaxed);
        }

        /// @brief Notes that a menu opened or closed since the player's last frame.
        /// @note The player's movement frame doesn't run while a menu pauses the game, so a short menu (a book opened at
        ///       a pickup) reads as one long frame. A frame that spans a menu event is a pause, not a hitch. A menu that
        ///       doesn't pause (dialogue) costs one frame of the window, which is harmless.
        class MenuWatch final : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent*, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
            {
                touched.store(true, std::memory_order_relaxed);
                return RE::BSEventNotifyControl::kContinue;
            }
            std::atomic<bool> touched{ false };
        };
        MenuWatch g_menus;

        /// @return Whether a menu opened or closed since the last call. Registers the watch the first time the UI exists.
        bool MenuSinceLastFrame()
        {
            static bool watching = false;
            if (!watching) {
                if (auto* ui = RE::UI::GetSingleton()) {
                    ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_menus);
                    watching = true;
                }
            }
            return g_menus.touched.exchange(false, std::memory_order_relaxed);
        }

        std::string TopOf(std::vector<std::pair<std::uint64_t, std::uint32_t>>& by, const std::vector<std::uint64_t>& calls, double& total)
        {
            std::sort(by.begin(), by.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            total = 0.0;
            for (const auto& [ns, i] : by) total += ns / 1.0e6;
            std::string out;
            for (std::size_t k = 0; k < by.size() && k < kTop && by[k].first > 0; ++k) {
                const Slot& s = T().slots[by[k].second];
                out += std::format("{}{} on {} {:.1f} ms ({} calls)", k ? "; " : "", s.who, s.where, by[k].first / 1.0e6, calls[by[k].second]);
            }
            return out;
        }

    }  // namespace

    bool On() noexcept
    {
        static const bool on = core::debug::FlagOn("hitch_watch");
        return on;
    }

    std::uint32_t Register(const char* who, const char* where)
    {
        Table&           t = T();
        std::scoped_lock lock(t.adding);
        const std::uint32_t n = t.count.load(std::memory_order_relaxed);
        for (std::uint32_t i = 0; i < n; ++i)
            if (std::strcmp(t.slots[i].who, who) == 0 && std::strcmp(t.slots[i].where, where) == 0) return i;
        if (n >= kSlots) return kSlots - 1;
        t.slots[n].who = who, t.slots[n].where = where;
        t.count.store(n + 1, std::memory_order_release);
        return n;
    }

    Scope::Scope(std::uint32_t slot) noexcept : m_slot(slot), m_on(On())
    {
        if (!m_on) return;
        m_inner = std::exchange(t_inner, 0);
        m_from  = Clock::now();
    }

    Scope::~Scope()
    {
        if (!m_on) return;
        const std::int64_t whole = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - m_from).count();
        Add(m_slot, whole - t_inner);
        t_inner = m_inner + whole;
    }

    Busy::Busy(const char* who) noexcept : m_on(On())
    {
        if (!m_on) return;
        m_slot = Register(who, "a worker");
        m_from = Clock::now();
    }

    Busy::~Busy()
    {
        if (m_on) Add(m_slot, std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - m_from).count());
    }

    std::string RecentJson(int seconds)
    {
        Kept&            k = K();
        std::scoped_lock lock(k.lock);
        const std::size_t n    = static_cast<std::size_t>(std::clamp(seconds, 1, static_cast<int>(kKeep)));
        nlohmann::json    list = nlohmann::json::array();
        for (std::size_t i = k.seconds.size() > n ? k.seconds.size() - n : 0; i < k.seconds.size(); ++i) list.push_back(SecondJson(k.seconds[i]));
        return nlohmann::json{ { "seconds", list }, { "slowOver", kSlow * 1000.0f } }.dump();
    }

    void Forget()
    {
        Kept&            k = K();
        std::scoped_lock lock(k.lock);
        k.seconds.clear();
    }

    void Frame(float)
    {
        if (!On()) return;
        /// @note By the wall clock: the game hands out a frame's time capped, so a frame of 150 ms read as 60.
        static Clock::time_point last{};
        const Clock::time_point  now = Clock::now();
        const float              seconds = last == Clock::time_point{} ? 0.0f : std::chrono::duration<float>(now - last).count();
        last = now;
        /// @note A pause is no frame: a gap over 5 s (a load), or any gap a menu opened or closed in.
        const bool menu = MenuSinceLastFrame();
        if (!(seconds > 0.0f) || seconds > 5.0f || menu) return;
        Window& w = g_window;
        w.frames += 1.0f, w.spent += seconds, w.minute += seconds;
        w.longest = (std::max)(w.longest, seconds);
        if (seconds > kSlow) w.slow += 1.0f, w.minuteSlow += 1.0f;
        if (w.spent < 1.0f) return;

        Table&              t = T();
        const std::uint32_t n = t.count.load(std::memory_order_acquire);
        std::vector<std::pair<std::uint64_t, std::uint32_t>> second, minute;
        std::vector<std::uint64_t>                           calls(n), minuteCalls(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            Slot&               s  = t.slots[i];
            const std::uint64_t ns = s.ns.exchange(0, std::memory_order_relaxed), c = s.calls.exchange(0, std::memory_order_relaxed);
            s.minuteNs += ns, s.minuteCalls += c;
            second.emplace_back(ns, i), calls[i] = c;
        }
        {
            static const Clock::time_point first = Clock::now();
            Second kept;
            kept.at = std::chrono::duration<double>(Clock::now() - first).count();
            kept.frames = static_cast<int>(w.frames), kept.slow = static_cast<int>(w.slow), kept.longestMs = w.longest * 1000.0f;
            auto by = second;
            std::sort(by.begin(), by.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (const auto& [ns, i] : by) kept.pluginMs += static_cast<float>(ns / 1.0e6);
            for (std::size_t k = 0; k < by.size() && k < kTop && by[k].first > 0; ++k) kept.top.emplace_back(by[k].second, static_cast<float>(by[k].first / 1.0e6), calls[by[k].second]);
            if (kept.slow > 0) bench::Emit("cb.hitch", SecondJson(kept).dump());
            Kept&            k = K();
            std::scoped_lock lock(k.lock);
            k.seconds.push_back(std::move(kept));
            while (k.seconds.size() > kKeep) k.seconds.pop_front();
        }
        if (w.slow > 0.0f && w.lines < kMostLines) {
            ++w.lines;
            double     total = 0.0;
            const auto top   = TopOf(second, calls, total);
            LOG_WARN("hitch: {:.0f} of {:.0f} frame(s) in the last {:.1f} s took over {:.0f} ms, the longest {:.0f} ms; the plugin spent {:.1f} ms in all: {}", w.slow, w.frames,
                     w.spent, kSlow * 1000.0f, w.longest * 1000.0f, total, top);
        }
        if (w.minute >= 60.0f) {
            for (std::uint32_t i = 0; i < n; ++i) {
                Slot& s = t.slots[i];
                minute.emplace_back(s.minuteNs, i), minuteCalls[i] = s.minuteCalls;
                s.minuteNs = s.minuteCalls = 0;
            }
            if (w.lines < kMostLines) {
                ++w.lines;
                double     total = 0.0;
                const auto top   = TopOf(minute, minuteCalls, total);
                LOG_INFO("hitch: the last {:.0f} s, {:.0f} slow frame(s); the plugin spent {:.0f} ms ({:.1f} ms a second): {}", w.minute, w.minuteSlow, total, total / w.minute, top);
            }
            w.minute = w.minuteSlow = 0.0f;
        }
        w.frames = w.slow = w.longest = w.spent = 0.0f;
    }

}  // namespace CB::platform::profile::hitch
