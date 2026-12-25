#include "PCH.h"

#include "Prompt.h"

#include <core/ui/UiInput.h>
#include <features/Advanced Input/Input.h>
#include <features/Advanced Input/Timeline.h>
#include <platform/hud/TrueHud.h>
#include <platform/startup/Startup.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace CB::feature::prompt {

    namespace {

        namespace hud = CB::platform::hud;

        constexpr std::string_view kSymbol = "CB_Prompt";
        /// @brief An asker silent this long has stopped asking: game seconds, and frames too, so one long frame ends nothing.
        constexpr double        kLapse       = 0.25;
        constexpr std::uint64_t kLapseFrames = 3;
        constexpr float         kLeastTime   = 0.1f;
        constexpr int           kUpPolls     = 2;   ///< GiveBack's
        /// @brief How long after its end a prompt's picture still follows its bone: longer than any ending of CB.Prompt's.
        constexpr double kFollow = 1.5;
        /// @brief Prompts added without one ever attaching before the swf counts as broken (logged once, pictures off).
        constexpr int kAttachTries = 8;

        /// @brief The drawn size (CB.Prompt's pixels, on a screen kScreenHeight high): kSize up to kFullAt units from the camera, then
        ///        smaller with the distance, never below kFarSize.
        constexpr float kSize = 0.75f, kFarSize = 0.5f, kFullAt = 700.0f, kScreenHeight = 720.0f;
        /// @brief How near the screen's edge its middle may come, as a share of the screen's height: it must be read wherever the bone is.
        constexpr float kEdge = 0.16f;
        /// @brief Where it is with no bone to sit on, or one behind the camera: shares of the screen, y down.
        constexpr float kSpotX = 0.5f, kSpotY = 0.72f;
        /// @brief Which device was used last: a stick pushed this far (0-1), a mouse moved this much in one frame.
        constexpr float kStickUsed = 0.3f, kMouseUsed = 3.0f;

        /// @brief CB.Prompt.setButton's two arguments.
        struct Glyph {
            std::string shape;
            std::string label;
        };

        struct PadButton {
            std::uint32_t code;
            const char*   shape;
            const char*   label;
        };
        /// @brief A gamepad's buttons by the code its events and ControlMap carry.
        /// @note  The codes are the pad's own: with a PlayStation pad the game rewrites its control map into that pad's codes
        ///        (ControlMap::gamePadMapType), so the same number is another button.
        using Xbox = RE::BSWin32GamepadDevice::Key;
        constexpr std::array kXbox{
            PadButton{ Xbox::kA, "face", "A" },
            PadButton{ Xbox::kB, "face", "B" },
            PadButton{ Xbox::kX, "face", "X" },
            PadButton{ Xbox::kY, "face", "Y" },
            PadButton{ Xbox::kLeftShoulder, "bumper", "LB" },
            PadButton{ Xbox::kRightShoulder, "bumper", "RB" },
            PadButton{ Xbox::kLeftTrigger, "trigger", "LT" },
            PadButton{ Xbox::kRightTrigger, "trigger", "RT" },
            PadButton{ Xbox::kLeftThumb, "stick", "LS" },
            PadButton{ Xbox::kRightThumb, "stick", "RS" },
            PadButton{ Xbox::kUp, "pad", "0" },
            PadButton{ Xbox::kRight, "pad", "90" },
            PadButton{ Xbox::kDown, "pad", "180" },
            PadButton{ Xbox::kLeft, "pad", "270" },
            PadButton{ Xbox::kStart, "menu", "" },
            PadButton{ Xbox::kBack, "view", "" },
        };
        using Orbis = RE::BSPCOrbisGamepadDevice::Key;
        constexpr std::array kPlayStation{
            PadButton{ Orbis::kPS3_A, "cross", "" },
            PadButton{ Orbis::kPS3_B, "circle", "" },
            PadButton{ Orbis::kPS3_X, "square", "" },
            PadButton{ Orbis::kPS3_Y, "triangle", "" },
            PadButton{ Orbis::kPS3_LB, "bumper", "L1" },
            PadButton{ Orbis::kPS3_RB, "bumper", "R1" },
            PadButton{ Orbis::kPS3_LT, "trigger", "L2" },
            PadButton{ Orbis::kPS3_RT, "trigger", "R2" },
            PadButton{ Orbis::kPS3_L3, "stick", "L3" },
            PadButton{ Orbis::kPS3_R3, "stick", "R3" },
            PadButton{ Orbis::kUp, "pad", "0" },
            PadButton{ Orbis::kRight, "pad", "90" },
            PadButton{ Orbis::kDown, "pad", "180" },
            PadButton{ Orbis::kLeft, "pad", "270" },
            PadButton{ Orbis::kPS3_Start, "menu", "" },
            PadButton{ Orbis::kPS3_Back, "view", "" },
        };

        enum class Phase : std::uint8_t { Waiting, Pressed, Missed, Lost, Gone };

        /// @brief One prompt, from its first Ask until its picture has faded. What changes after that Ask is read and written under
        ///        Shared::lock; `keys` only by the main thread.
        struct Live {
            std::string     who, action, bone;
            RE::ActorHandle on;
            double          seconds = 0.0;
            bool            takesPress = true;

            Phase         phase     = Phase::Waiting;
            double        startedAt = 0.0, askedAt = 0.0, endedAt = 0.0;   ///< input::GameClock
            std::uint64_t askedFrame = 0;

            bool                    keysRead = false;
            std::vector<input::Key> keys;            ///< the action's, on every device that has one
            Glyph                   keyGlyph, padGlyph;
            bool                    hasKey = false, hasPad = false;
            bool                    onPad  = false;  ///< the glyph shown
            bool                    drawn  = false;  ///< its widget was added
            bool                    armed  = false;  ///< a press counts: the button was taken in an earlier frame (main thread)

            bool         placed = false;   ///< `at` is the bone's place
            RE::NiPoint3 at;
        };

        struct Shared {
            std::mutex            lock;
            std::shared_ptr<Live> current;   ///< what Ask answers for; a prompt still fading is only its widget's
        };
        Shared& Sh()
        {
            static Shared s;
            return s;
        }

        std::atomic<bool> g_attached{ false };   ///< a widget reached Initialize: the symbol exists

        /// @brief A button taken from the game.
        struct Taken {
            masher::TakeoverId id = 0;
            input::Key         key;
            int                up = 0;   ///< polls in a row it was up, once the prompt no longer waits
        };

        /// @brief Everything here is the main thread's.
        struct Main {
            TRUEHUD_API::IVTrueHUD1* api      = nullptr;
            bool                     broken   = false;
            int                      unattached = 0;
            std::uint32_t            nextId   = 0;
            bool                     pad      = false;   ///< the last device used is the gamepad
            bool                     padKnown = false;
            std::uint64_t            pressAt  = 0;
            std::vector<Taken>       taken;
            std::shared_ptr<Live>    takenFor;               ///< the prompt they were taken for
            std::vector<std::shared_ptr<Live>> shown;        ///< the prompts whose bone is followed: the current one and those fading
        };
        Main& M()
        {
            static Main m;
            return m;
        }

        /// @brief A prompt's picture. TrueHUD owns it from AddWidget on and runs Update each HUD frame.
        class Widget final : public TRUEHUD_API::WidgetBase {
        public:
            Widget(std::uint32_t id, std::shared_ptr<Live> live) : WidgetBase(id), _live(std::move(live)) {}

            /// @note TrueHUD runs this again when its settings change: the button is sent anew.
            void Initialize() override
            {
                g_attached.store(true, std::memory_order_relaxed);
                if (!_retired) SetWidgetState(WidgetState::kActive);
                _sent = Sent::Nothing;
            }

            void Dispose() override {}

            void Update(float) override
            {
                if (_retired) return;
                const double now = input::GameClock();
                Phase        phase;
                double       since = 0.0, left = 0.0;
                Glyph        glyph;
                bool         onPad = false, placed = false;
                RE::NiPoint3 at;
                {
                    std::scoped_lock guard(Sh().lock);
                    phase = _live->phase;
                    since = now - (phase == Phase::Waiting ? _live->startedAt : _live->endedAt);
                    left  = 1.0 - since / _live->seconds;
                    onPad = _live->onPad;
                    glyph = onPad ? _live->padGlyph : _live->keyGlyph;
                    placed = _live->placed;
                    at     = _live->at;
                }
                if (const Sent want = onPad ? Sent::Pad : Sent::Key; _sent != want) {
                    const RE::GFxValue args[2] = { RE::GFxValue(glyph.shape.c_str()), RE::GFxValue(glyph.label.c_str()) };
                    _object.Invoke("setButton", nullptr, args, 2);
                    _sent = want;
                }
                Place(placed ? &at : nullptr);
                if (phase == Phase::Waiting) {
                    const RE::GFxValue args[2] = { RE::GFxValue(left), RE::GFxValue(since) };
                    _object.Invoke("showLeft", nullptr, args, 2);
                    return;
                }
                const RE::GFxValue arg(since);
                _object.Invoke(phase == Phase::Pressed ? "showHit" : phase == Phase::Missed ? "showMiss" : "showGone", nullptr, &arg, 1);
                RE::GFxValue ready;
                _object.Invoke("isReadyToRemove", &ready);
                if (ready.IsBool() && ready.GetBool()) {
                    _retired     = true;
                    _widgetState = WidgetState::kRemoved;
                }
            }

        private:
            enum class Sent : std::uint8_t { Nothing, Key, Pad };

            /// @param at the bone's place in the world, null without one
            /// @note  This may run off the main thread, so no actor or 3D is touched here: Follow reads the bone.
            void Place(const RE::NiPoint3* at)
            {
                const RE::GRectF rect   = _view->GetVisibleFrameRect();
                const float      width  = rect.right - rect.left, height = rect.bottom - rect.top;
                float            x = kSpotX * width, y = kSpotY * height, size = kSize;

                RE::NiCamera* const camera = RE::Main::WorldRootCamera();
                if (at && camera) {
                    float sx = 0.0f, sy = 0.0f, sz = 0.0f;
                    /// @note It gives the camera port's 0-1, y up; Flash's y runs down.
                    if (camera->WorldPtToScreenPt3(*at, sx, sy, sz, 1.0e-5f) && sz > 0.0f) {
                        const float edge = kEdge * height;
                        x                = std::clamp(sx * width, edge, width - edge);
                        y                = std::clamp((1.0f - sy) * height, edge, height - edge);
                        const float away = camera->world.translate.GetDistance(*at);
                        size             = std::clamp(kSize * kFullAt / (std::max)(away, 1.0f), kFarSize, kSize);
                    }
                }
                const RE::GFxValue args[3] = {
                    RE::GFxValue(static_cast<double>(rect.left + x)),
                    RE::GFxValue(static_cast<double>(rect.top + y)),
                    RE::GFxValue(static_cast<double>(100.0f * size * height / kScreenHeight)),
                };
                _object.Invoke("place", nullptr, args, 3);
            }

            const std::shared_ptr<Live> _live;
            Sent                        _sent    = Sent::Nothing;
            bool                        _retired = false;
        };

        void Finish(Live& p, Phase phase, double now)
        {
            p.phase   = phase;
            p.endedAt = now;
        }

        /// @brief Reads `p`'s bone for its widget. A bone or an actor no longer there leaves the last place it had.
        /// @return false when the actor it is on is gone: dead, unloaded, or without 3D
        /// @pre    Main thread, under Shared::lock.
        bool Follow(Live& p)
        {
            if (!p.on) return true;
            const RE::NiPointer<RE::Actor>      actor = p.on.get();
            const RE::NiPointer<RE::NiAVObject> root{ actor ? actor->Get3D() : nullptr };
            if (!root) return false;
            if (const auto* bone = root->GetObjectByName(p.bone)) {
                p.at     = bone->world.translate;
                p.placed = true;
            }
            return !actor->IsDead();
        }

        /// @brief Which device she used last, for the button shown. Before any use, the one the game itself reads.
        void WatchDevice(Main& m)
        {
            if (!m.padKnown) {
                auto* devices = RE::BSInputDeviceManager::GetSingleton();
                if (!devices) return;
                m.pad      = devices->IsGamepadEnabled();
                m.padKnown = true;
            }
            const auto length = [](input::Axis2 a) { return std::hypot(a.x, a.y); };
            if (length(input::Mouse()) > kMouseUsed) m.pad = false;
            if (length(input::Stick(false)) > kStickUsed || length(input::Stick(true)) > kStickUsed) m.pad = true;
            input::Key    key;
            std::uint64_t at = 0;
            if (input::LastPress(key, at) && at != m.pressAt) {
                m.pressAt = at;
                m.pad     = key.device == input::Device::Gamepad;
            }
        }

        Glyph PadGlyph(std::uint32_t code, bool playStation)
        {
            const auto find = [code](const auto& table) -> Glyph {
                const auto it = std::ranges::find(table, code, &PadButton::code);
                return it == table.end() ? Glyph{ "face", "?" } : Glyph{ it->shape, it->label };
            };
            return playStation ? find(kPlayStation) : find(kXbox);
        }

        /// @brief The action's buttons from the player's own controls, and how to draw them.
        void ReadKeys(Live& p)
        {
            p.keysRead    = true;
            auto* map     = RE::ControlMap::GetSingleton();
            auto* devices = RE::BSInputDeviceManager::GetSingleton();
            if (!map || !devices) return;
            for (const input::Device d : { input::Device::Keyboard, input::Device::Mouse, input::Device::Gamepad }) {
                const auto          device = static_cast<RE::INPUT_DEVICE>(d);
                const std::uint32_t code   = map->GetMappedKey(p.action, device);
                if (code == RE::ControlMap::kInvalid) continue;
                p.keys.push_back({ d, code });
                if (d == input::Device::Gamepad) {
                    p.padGlyph = PadGlyph(code, map->GetGamePadType() == RE::PC_GAMEPAD_TYPE::kOrbis);
                    p.hasPad   = true;
                } else if (!p.hasKey) {
                    RE::BSFixedString name;
                    const bool        named = devices->GetButtonNameFromID(device, static_cast<std::int32_t>(code), name) && !name.empty();
                    p.keyGlyph              = { "key", named ? name.c_str() : std::format("{:#x}", code) };
                    p.hasKey                = true;
                }
            }
            if (p.keys.empty()) LOG_WARN("prompt: '{}' has no button in the player's controls: nobody can press it", p.action);
        }

        /// @brief Hands the taken buttons back to the game once they are up: a release without its press would reach it otherwise.
        /// @note Up twice in a row: the game's event queue is short, and a held button missing from one dispatch reads as up for it.
        void GiveBack(Main& m)
        {
            for (Taken& t : m.taken) t.up = input::IsDown(t.key) ? 0 : t.up + 1;
            std::erase_if(m.taken, [](const Taken& t) {
                if (t.up < kUpPolls) return false;
                masher::Release(t.id);
                return true;
            });
        }

        /// @brief Adds `p`'s picture once TrueHUD can take it.
        void Draw(Main& m, const std::shared_ptr<Live>& p)
        {
            if (!m.api || m.broken || !hud::WidgetsReady()) return;
            {
                std::scoped_lock guard(Sh().lock);
                if (std::exchange(p->drawn, true)) return;
            }
            if (!g_attached.load(std::memory_order_relaxed) && ++m.unattached > kAttachTries) {
                m.broken = true;
                LOG_ERROR("prompt: TrueHUD never attached '{}' from Interface/{}; the press works, nothing is drawn", kSymbol, hud::kWidgetsSwf);
                return;
            }
            const auto widget = std::make_shared<Widget>(++m.nextId, p);
            m.api->AddWidget(hud::Handle(), hud::kPrompt, widget->_widgetID, kSymbol, widget);
        }

        /// @brief After each input dispatch: the current prompt's press and its deadline.
        void Poll()
        {
            Main& m = M();
            WatchDevice(m);
            auto* ui = RE::UI::GetSingleton();
            if (ui && ui->GameIsPaused()) return;

            const double          now = input::GameClock();
            std::shared_ptr<Live> p;
            bool                  waiting = false;
            {
                Shared&          s = Sh();
                std::scoped_lock guard(s.lock);
                p = s.current;
                std::erase_if(m.shown, [now](const auto& l) { return l->phase != Phase::Waiting && now - l->endedAt > kFollow; });
                for (const auto& l : m.shown)
                    if (l != p) Follow(*l);
                if (p) {
                    if (!std::ranges::contains(m.shown, p)) m.shown.push_back(p);
                    if (const bool there = Follow(*p); !there && p->phase == Phase::Waiting) {
                        Finish(*p, Phase::Lost, now);
                        LOG_INFO("prompt: the one '{}' was on for {} is gone (dead or unloaded)", p->action, p->who);
                    }
                    if (now - p->askedAt > kLapse && input::GameFrame() - p->askedFrame > kLapseFrames) {
                        if (p->phase == Phase::Waiting) {
                            Finish(*p, Phase::Gone, now);
                            LOG_INFO("prompt: {} stopped asking for '{}'", p->who, p->action);
                        }
                        s.current.reset();
                    }
                    if (p->phase == Phase::Waiting) {
                        if (!p->keysRead) ReadKeys(*p);
                        p->onPad = p->hasPad && (m.pad || !p->hasKey);
                        const double left = p->seconds - (now - p->startedAt);
                        /// @note The press first: one in the frame the time runs out in was in time.
                        if (p->armed && masher::GameplayOwnsInput() && std::ranges::any_of(p->keys, [](input::Key k) { return input::Pressed(k); })) {
                            Finish(*p, Phase::Pressed, now);
                            LOG_INFO("prompt: '{}' pressed for {}, {:.2f} s left of {:.2f}", p->action, p->who, (std::max)(left, 0.0), p->seconds);
                        } else if (left <= 0.0) {
                            Finish(*p, Phase::Missed, now);
                            LOG_INFO("prompt: '{}' missed for {}, after {:.2f} s", p->action, p->who, p->seconds);
                        }
                    }
                    waiting = p->phase == Phase::Waiting;
                }
            }
            if (!waiting || m.takenFor != p) GiveBack(m);
            if (waiting && p->takesPress && m.takenFor != p && m.taken.empty()) {
                m.takenFor = p;
                /// @note Held for 0 s counts as held: no press of it is replayed to the game as a tap.
                for (const input::Key& k : p->keys)
                    if (const masher::TakeoverId id = masher::TakeOver(k, 0.0f)) m.taken.push_back({ id, k });
            }
            /// @note Set last: a press in the frame the prompt began went to the game, so it's no answer.
            if (waiting) p->armed = !p->takesPress || m.takenFor == p;
            if (p) Draw(m, p);
        }

        [[maybe_unused]] const bool s_poll = core::ui::AfterInputDispatch(&Poll, "prompt");

        void Connect() { M().api = hud::Api(); }

        [[maybe_unused]] const bool s_connect = platform::startup::OnDataLoaded(&Connect, "prompt");

    }  // namespace

    State Ask(const char* who, const Request& request)
    {
        if (!masher::Hooked()) return State::None;
        const double     now = input::GameClock();
        Shared&          s   = Sh();
        std::scoped_lock guard(s.lock);
        if (!s.current) {
            auto p        = std::make_shared<Live>();
            p->who        = who;
            p->action     = request.action;
            p->bone       = request.bone;
            p->on         = request.on;
            p->seconds    = (std::max)(request.seconds, kLeastTime);
            p->takesPress = request.takesPress;
            p->startedAt  = now;
            s.current     = std::move(p);
            LOG_INFO("prompt: {} asks for '{}' on '{}' within {:.2f} s", who, request.action, request.bone, s.current->seconds);
        } else if (s.current->who != who) {
            return State::None;
        }
        Live& p      = *s.current;
        p.askedAt    = now;
        p.askedFrame = input::GameFrame();
        switch (p.phase) {
        case Phase::Pressed: return State::Pressed;
        case Phase::Missed:  return State::Missed;
        case Phase::Lost:    return State::Lost;
        default:             return State::Waiting;
        }
    }

    void End(const char* who)
    {
        Shared&          s = Sh();
        std::scoped_lock guard(s.lock);
        if (!s.current || s.current->who != who) return;
        if (s.current->phase == Phase::Waiting) Finish(*s.current, Phase::Gone, input::GameClock());
        s.current.reset();
    }

}  // namespace CB::feature::prompt
