#include "PCH.h"

#include "core/ui/UiHost.h"
#include "core/ui/UiInput.h"

#include <core/debug/Settings.h>
#include <platform/hooks/StandDown.h>

#include <array>
#include <mutex>
#include <vector>

#include <imgui.h>

#include <masher/Masher.h>

/// @file
/// @brief See UiInput.h. Keyboard and mouse only: the first clients are a prompt and a config window, both mouse first.
///        A gamepad is not translated yet.

namespace CB::core::ui {

    namespace {

        /// @brief Events a frame can take before the oldest are dropped: a host that stops drawing must not grow this.
        constexpr std::size_t kMaxQueued = 512;

        struct Queued {
            enum class Kind : std::uint8_t { Key, MouseButton, Wheel, Char };
            Kind          kind;
            std::uint32_t code;   ///< ImGuiKey, mouse button index, or the typed code point
            bool          down;   ///< Key, MouseButton
            float         wheel;  ///< Wheel: +1 up, -1 down
        };

        std::mutex          g_lock;
        std::vector<Queued> g_queue;

        /// @brief DirectInput scancodes (the physical key on a US layout) to ImGuiKey. Text comes from CharEvent, which
        ///        carries the character the layout makes, so a letter's position only matters for shortcuts.
        const std::array<ImGuiKey, 256>& KeyTable()
        {
            static const auto table = [] {
                std::array<ImGuiKey, 256> t{};   // value-initialised: ImGuiKey_None
                using K = RE::BSKeyboardDevice::Key;
                const auto set = [&t](auto scan, ImGuiKey key) { t[static_cast<std::size_t>(scan)] = key; };

                set(K::kEscape, ImGuiKey_Escape);
                set(K::kBackspace, ImGuiKey_Backspace);
                set(K::kTab, ImGuiKey_Tab);
                set(K::kEnter, ImGuiKey_Enter);
                set(K::kKP_Enter, ImGuiKey_KeypadEnter);
                set(K::kSpacebar, ImGuiKey_Space);
                set(K::kLeftControl, ImGuiKey_LeftCtrl);
                set(K::kRightControl, ImGuiKey_RightCtrl);
                set(K::kLeftShift, ImGuiKey_LeftShift);
                set(K::kRightShift, ImGuiKey_RightShift);
                set(K::kLeftAlt, ImGuiKey_LeftAlt);
                set(K::kRightAlt, ImGuiKey_RightAlt);
                set(K::kHome, ImGuiKey_Home);
                set(K::kEnd, ImGuiKey_End);
                set(K::kPageUp, ImGuiKey_PageUp);
                set(K::kPageDown, ImGuiKey_PageDown);
                set(K::kInsert, ImGuiKey_Insert);
                set(K::kDelete, ImGuiKey_Delete);
                set(K::kUp, ImGuiKey_UpArrow);
                set(K::kDown, ImGuiKey_DownArrow);
                set(K::kLeft, ImGuiKey_LeftArrow);
                set(K::kRight, ImGuiKey_RightArrow);

                /// @note The top-row digits run 0x02..0x0B (1..9, then 0); the letter rows are QWERTYUIOP from 0x10,
                ///       ASDFGHJKL from 0x1E and ZXCVBNM from 0x2C; F1..F10 run 0x3B..0x44, F11 and F12 are 0x57 and 0x58.
                for (int i = 0; i < 9; ++i) set(0x02 + i, static_cast<ImGuiKey>(ImGuiKey_1 + i));
                set(0x0B, ImGuiKey_0);
                const auto row = [&set](std::uint32_t first, const char* letters) {
                    for (std::uint32_t i = 0; letters[i]; ++i) set(first + i, static_cast<ImGuiKey>(ImGuiKey_A + (letters[i] - 'A')));
                };
                row(0x10, "QWERTYUIOP");
                row(0x1E, "ASDFGHJKL");
                row(0x2C, "ZXCVBNM");
                for (int i = 0; i < 10; ++i) set(0x3B + i, static_cast<ImGuiKey>(ImGuiKey_F1 + i));
                set(0x57, ImGuiKey_F11);
                set(0x58, ImGuiKey_F12);
                return t;
            }();
            return table;
        }

        void Push(const Queued& q)
        {
            std::scoped_lock lock(g_lock);
            if (g_queue.size() >= kMaxQueued) g_queue.erase(g_queue.begin());
            g_queue.push_back(q);
        }

        /// @brief MASHER's taker: each press, release and typed character of a dispatch the host took from the game.
        void Translate(const masher::Event& e)
        {
            if (platform::hooks::StoodDown()) return;
            if (e.kind == masher::Event::Kind::Char) {
                Push({ Queued::Kind::Char, e.code, true, 0.0f });
                return;
            }
            if (e.device == masher::Device::Keyboard) {
                const ImGuiKey key = e.code < 256 ? KeyTable()[e.code] : ImGuiKey_None;
                if (key != ImGuiKey_None) Push({ Queued::Kind::Key, static_cast<std::uint32_t>(key), e.down, 0.0f });
            } else if (e.device == masher::Device::Mouse) {
                using M = RE::BSWin32MouseDevice::Key;
                const auto id = static_cast<M>(e.code);
                if (id == M::kWheelUp) { if (e.down) Push({ Queued::Kind::Wheel, 0, true, 1.0f }); }
                else if (id == M::kWheelDown) { if (e.down) Push({ Queued::Kind::Wheel, 0, true, -1.0f }); }
                else if (e.code < static_cast<std::uint32_t>(ImGuiMouseButton_COUNT)) Push({ Queued::Kind::MouseButton, e.code, e.down, 0.0f });
            }
        }

        struct After {
            void (*fn)();
            const char*      who;
            std::string_view flag;
        };

        /// @note Function-local statics: subscribers register at static initialization, which may run before a
        ///       namespace-scope vector would have been constructed.
        std::vector<After>& Afters()
        {
            static std::vector<After> afters;
            return afters;
        }

        bool& Installed()
        {
            static bool installed = false;
            return installed;
        }

        /// @invariant Settled by InstallInput before the hook can call it; never changes after.
        /// @note Stood down, CB takes no input and runs nothing after a dispatch; MASHER's other hosts are untouched.
        void RunAfters()
        {
            if (platform::hooks::StoodDown()) return;
            for (const After& a : Afters()) a.fn();
        }

        void Log(masher::LogLevel level, const char* message)
        {
            switch (level) {
            case masher::LogLevel::Info: LOG_INFO("{}", message); break;
            case masher::LogLevel::Warn: LOG_WARN("{}", message); break;
            case masher::LogLevel::Error: LOG_ERROR("{}", message); break;
            }
        }

    }  // namespace

    bool AfterInputDispatch(void (*fn)(), const char* who, std::string_view flag)
    {
        if (Installed()) {
            LOG_ERROR("input: '{}' subscribed after the input layer was installed - ignored", who);
            return false;
        }
        Afters().push_back({ fn, who, flag });
        return true;
    }

    void InstallInput()
    {
        if (Installed()) return;
        Installed() = true;
        std::erase_if(Afters(), [](const After& a) {
            if (a.flag.empty() || core::debug::On(a.flag)) return false;
            LOG_INFO("input: '{}' is off by its flag {}", a.who, a.flag);
            return true;
        });
        for (const After& a : Afters()) LOG_INFO("input: '{}' runs after each input dispatch", a.who);

        masher::Options o;
        o.name       = "Community Behaviors";
        o.log        = &Log;
        o.buffer     = true;
        o.wantsInput = &WantsInput;
        o.taken      = &Translate;
        if (!Afters().empty()) o.afterDispatch = &RunAfters;
        masher::Init(o);
    }

    bool CanTakeInput()
    {
        return masher::Hooked();
    }

    std::uint64_t InputPumps()
    {
        return masher::Dispatches();
    }

    void DrainInput(ImGuiIO& io)
    {
        std::vector<Queued> take;
        {
            std::scoped_lock lock(g_lock);
            take.swap(g_queue);
        }
        for (const Queued& q : take) {
            switch (q.kind) {
            case Queued::Kind::Key: io.AddKeyEvent(static_cast<ImGuiKey>(q.code), q.down); break;
            case Queued::Kind::MouseButton: io.AddMouseButtonEvent(static_cast<int>(q.code), q.down); break;
            case Queued::Kind::Wheel: io.AddMouseWheelEvent(0.0f, q.wheel); break;
            case Queued::Kind::Char: io.AddInputCharacter(q.code); break;
            }
        }
    }

}  // namespace CB::core::ui
