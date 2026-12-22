#include "PCH.h"

#include "Actions.h"
#include "Input.h"
#include "Timeline.h"

#include <core/ui/UiInput.h>
#include <features/Camera/Camera.h>
#include <hky/locomotion/ActionBuffer.h>
#include <hky/locomotion/Dodge.h>
#include <hky/locomotion/Movement.h>
#include <platform/anim/FloatSlots.h>

#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

/// @file
/// @brief The actions list behind Actions.h: the registry, the request in the slot, and the retry run after each input
///        dispatch.

namespace CB::feature::input {

    namespace {

        namespace anim = CB::platform::anim;
        namespace loco = hky::locomotion;

        struct Entry {
            Action                 action;
            anim::FloatSlotId      bufferSlot = anim::kNoFloatSlot;
            anim::FloatSlotId      cancelSlot = anim::kNoFloatSlot;
            MomentId               moment     = kNoMoment;
            /// @note Made on first send: the game's string pool is not up during static initialization.
            RE::BSFixedString      event;
            std::string            status = "not asked for yet";
            /// @brief A press the graph decides on (Press::graph): published as `fCBPressed<Name>` until a graph state
            ///        raises `CBTook.<Name>` or it is older than kPressMemory.
            bool                   pending    = false;
            Request                request;
            bool                   hold       = false;
            double                 releasedAt = -1.0;
            const char*            waitReason = "";
            /// @brief The graph-decided press has a Refused entry in the history already (one per ask).
            bool                   refused    = false;
            RE::BSFixedString      pressedVar;
        };

        /// @brief How long a press the graph decides on stays published: the longest window a state may give it.
        constexpr double kPressMemory = 1.0;
        /// @brief `fCBPressed<Name>` with no press waiting: longer ago than any window.
        constexpr float  kNoPress     = 10.0f;

        /// @note Function-local: features register from their own static initializers.
        std::vector<Entry>& Registry()
        {
            static std::vector<Entry> r;
            return r;
        }

        std::mutex            g_statusLock;
        loco::ActionBuffer    g_buffer;
        /// @note The slot's request; meaningful while g_buffer's slot holds an action.
        Request               g_request;
        const char*           g_waitReason = "";
        /// @brief The slot's request has a Refused entry in the history already (one per ask).
        bool                  g_refused    = false;
        std::uint32_t         g_heldBefore = 0;

        std::array<InputSnapshot, kInputHistory> g_history{};
        int                                      g_historyHead = -1, g_historyCount = 0;

        void PushHistory(const InputSnapshot& s)
        {
            g_historyHead            = (g_historyHead + 1) % kInputHistory;
            g_history[g_historyHead] = s;
            g_historyCount           = (std::min)(g_historyCount + 1, kInputHistory);
        }

        /// @brief A snapshot as the shared input history's sample: the world direction (its heading, read with that
        ///        instant's camera) at the stick's length.
        loco::StickSample StickOf(const InputSnapshot& s)
        {
            if (!s.hasHeading) return { s.time, 0.0f, 0.0f };
            const float len = (std::min)(1.0f, std::sqrt(s.moveX * s.moveX + s.moveY * s.moveY));
            return { s.time, len * std::sin(s.heading), len * std::cos(s.heading) };
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        bool Valid(ActionId id) { return id >= 0 && id < static_cast<ActionId>(Registry().size()); }

        constexpr float kNoHeading = std::numeric_limits<float>::quiet_NaN();

        /// @brief The world heading a request asked for at its press, NaN for none: an Asked entry's heading.
        float AskedHeading(const Request& r) { return r.hasIntent ? r.intent : kNoHeading; }

        /// @brief The heading a request goes along when taken (the press's, else the stick at the send), NaN for none.
        float TakenHeading(const Request& r)
        {
            float heading = 0.0f;
            return loco::RequestedHeading(r.hasIntent, r.intent, r.send.hasHeading, r.send.heading, heading) ? heading : kNoHeading;
        }

        /// @brief An ask's first wait is its one Refused entry: `refused` says it was recorded.
        void RecordRefusal(const Entry& e, const Request& r, RefuseReason why, bool& refused)
        {
            if (refused) return;
            refused = true;
            RecordAction(e.moment, loco::HistoryPhase::Refused, why, AskedHeading(r));
        }

        void SetStatus(Entry& e, std::string s, bool log)
        {
            if (log) LOG_INFO("action {}: {}", e.action.name, s);
            std::scoped_lock lock(g_statusLock);
            e.status = std::move(s);
        }

        std::uint32_t HeldButtons()
        {
            constexpr Button all[] = { kAttackRight, kAttackLeft, kSprint, kJump, kSneak, kShout, kActivate, kReadyWeapon };
            std::uint32_t    held  = 0;
            for (const Button b : all)
                if (ButtonDown(b)) held |= b;
            return held;
        }

        /// @brief What the request carried besides its stick, for the log: "" or " (held left; then pressed right)".
        std::string InputNote(const Request& r)
        {
            std::string note;
            if (r.press.held) note = "held " + ButtonNames(r.press.held);
            if (r.pressedSince) note += (note.empty() ? "" : "; ") + std::string("then pressed ") + ButtonNames(r.pressedSince);
            return note.empty() ? note : " (" + note + ")";
        }

        /// @brief Tries the slot once: drops it when its window ran out, waits on the action's rules, else sends its event.
        void Try()
        {
            const auto& slot = g_buffer.Slot();
            if (!Valid(slot.action)) return;
            Entry&       e      = Registry()[slot.action];
            auto*        player = RE::PlayerCharacter::GetSingleton();
            const double now    = Now();
            const float  track  = anim::PlayerFloat(e.bufferSlot).value_or(0.0f);
            if (!player || !g_buffer.Live(now, 1.0f + track)) {
                SetStatus(e, std::format("expired after {:.0f} ms waiting: {}", (now - slot.pressedAt) * 1000.0,
                                         *g_waitReason ? g_waitReason : "never tried"), true);
                RecordAction(e.moment, loco::HistoryPhase::Expired, kWindowRanOut, AskedHeading(g_request));
                g_buffer.Clear();
                return;
            }
            g_request.send       = Capture();
            const char* refusal  = e.action.refusal ? e.action.refusal(player, g_request) : "";
            const char* busy     = e.action.busy ? e.action.busy(player, g_request) : "";
            const float cancel   = anim::PlayerFloat(e.cancelSlot).value_or(0.0f);
            if (const char* why = loco::ActionWait(refusal, busy, cancel); *why) {
                g_waitReason = why;
                RecordRefusal(e, g_request, *refusal ? kRefusedByRule : kRefusedBusy, g_refused);
                return;
            }
            const std::string asked = e.action.payload ? e.action.payload(player, g_request) : std::string();
            bool taken = false;
            if (e.action.send) taken = e.action.send(player, g_request);
            else {
                if (e.event.empty()) e.event = RE::BSFixedString(e.action.event.c_str());
                taken = player->NotifyAnimationGraph(e.event);
            }
            if (!taken) {
                g_waitReason = e.action.send ? "the engine refused it" : "no graph answered";
                RecordRefusal(e, g_request, kUnanswered, g_refused);
                return;
            }
            const double  waited  = (now - slot.pressedAt) * 1000.0;
            const Request request = g_request;
            g_buffer.Clear();
            RecordAction(e.moment, loco::HistoryPhase::Taken, 0, TakenHeading(request));
            if (e.action.answered) e.action.answered(player, request);
            std::string line = asked + InputNote(request);
            if (waited > 0.5) line += std::format(" (buffered {:.0f} ms)", waited);
            if (*busy && cancel > 0.5f) line += std::format(" (Cancel track opened it: was {})", busy);
            SetStatus(e, std::move(line), true);
        }

        /// @brief Diagnostic: names the graph's state once when the engine's attack state has not gone back to none for
        ///        3 s (an attack that never ended locks every action but movement; seen 2026-12-07 under button spam).
        void WatchAttackState()
        {
            static double since  = -1.0;
            static bool   logged = false;
            auto*         player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->Is3DLoaded()) return;
            const auto attack = player->AsActorState()->GetAttackState();
            if (attack == RE::ATTACK_STATE_ENUM::kNone) {
                if (logged) LOG_INFO("actions: the attack state went back to none");
                since  = -1.0;
                logged = false;
                return;
            }
            const double now = Now();
            if (since < 0.0) since = now;
            if (logged || now - since < 3.0) return;
            logged = true;
            auto b = [&](const char* name) {
                bool v = false;
                return player->GetGraphVariableBool(name, v) ? (v ? "1" : "0") : "-";
            };
            auto i = [&](const char* name) {
                std::int32_t v = 0;
                return player->GetGraphVariableInt(name, v) ? std::to_string(v) : std::string("-");
            };
            LOG_WARN("actions: the attack state has been {} for {:.1f} s - IsAttackReady {} IsAttacking {} IsBlocking {} iWantBlock {} "
                     "iState {} AD_IsDodging {} bAnimationDriven {} MM_Enable {}",
                     static_cast<int>(attack), now - since, b("IsAttackReady"), b("IsAttacking"), b("IsBlocking"), i("iWantBlock"),
                     i("iState"), b("AD_IsDodging"), b("bAnimationDriven"), i("MM_Enable"));
        }

        /// @brief Buttons that went down after a waiting request's press join it.
        void WatchButtons(std::uint32_t held)
        {
            if (Valid(g_buffer.Slot().action) && Frame() != g_request.press.frame) g_request.pressedSince |= held & ~g_heldBefore;
            g_heldBefore = held;
        }

        /// @brief The stick the player meant at `first`'s time: `first` (the newest snapshot, maybe not yet in the
        ///        history), then the history before it.
        bool IntentAt(const InputSnapshot& first, float memory, float& heading, double& when)
        {
            std::array<loco::StickSample, kInputHistory + 1> sticks;
            int                                              n = 0;
            sticks[n++] = StickOf(first);
            InputSnapshot past;
            for (int i = 0; History(i, past); ++i)
                if (past.time < first.time) sticks[n++] = StickOf(past);
            return loco::PressHeading(sticks.data(), n, first.time, memory, heading, when);
        }

        /// @brief `fCBIntentAngle` (degrees clockwise from the facing, of the stick meant within 0.1 s; held when there is
        ///        none) and `fCBIntentAmount` (the stick now, 0..1).
        void PublishIntent(RE::PlayerCharacter* player, const InputSnapshot& now)
        {
            static const RE::BSFixedString angle("fCBIntentAngle");
            static const RE::BSFixedString amount("fCBIntentAmount");
            constexpr float                kRadToDeg = 57.2957795f;
            float                          heading   = 0.0f;
            double                         when      = 0.0;
            if (IntentAt(now, 0.1f, heading, when))
                player->SetGraphVariableFloat(angle, loco::PickDodgeDirection(true, heading, now.bodyYaw).angle * kRadToDeg);
            player->SetGraphVariableFloat(amount, (std::min)(1.0f, std::hypot(now.moveX, now.moveY)));
        }

        /// @brief Each graph-decided press: dropped once older than kPressMemory, else written as `fCBPressed<Name>` (its
        ///        age, or kNoPress while the action is refused) with its payload, so the graph reads both when it acts.
        void PublishPresses(RE::PlayerCharacter* player, const InputSnapshot& now)
        {
            for (Entry& e : Registry()) {
                if (e.pressedVar.empty()) e.pressedVar = RE::BSFixedString(("fCBPressed" + e.action.name).c_str());
                float published = kNoPress;
                if (e.pending) {
                    const bool   held = e.hold && e.releasedAt < 0.0;
                    const double age  = held ? 0.0 : now.time - (e.hold ? e.releasedAt : e.request.press.time);
                    if (age > kPressMemory) {
                        SetStatus(e, std::format("expired after {:.0f} ms: {}", (now.time - e.request.press.time) * 1000.0,
                                                 *e.waitReason ? e.waitReason : "no graph state took it"), true);
                        RecordAction(e.moment, loco::HistoryPhase::Expired, kWindowRanOut, AskedHeading(e.request));
                        e.pending = false;
                    } else {
                        e.request.send       = now;
                        const char* refusal  = e.action.refusal ? e.action.refusal(player, e.request) : "";
                        e.waitReason         = refusal;
                        if (*refusal) RecordRefusal(e, e.request, kRefusedByRule, e.refused);
                        if (!*refusal) {
                            if (e.action.payload) e.action.payload(player, e.request);
                            published = static_cast<float>(age);
                        }
                    }
                }
                player->SetGraphVariableFloat(e.pressedVar, published);
            }
        }

        /// @brief `CBTook.<Name>` from the player's graph, kept for the next dispatch: graph events arrive on the graph's
        ///        update thread.
        std::mutex               g_tookLock;
        std::vector<std::string> g_took;

        class TookSink final : public RE::BSTEventSink<RE::BSAnimationGraphEvent> {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* e, RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
            {
                if (!e || !e->tag.c_str()) return RE::BSEventNotifyControl::kContinue;
                /// @note The engine hands `name.payload` over as tag and payload, or leaves the dot in the tag.
                std::string tag     = e->tag.c_str();
                std::string payload = e->payload.c_str() ? e->payload.c_str() : "";
                if (const auto dot = tag.find('.'); payload.empty() && dot != std::string::npos) {
                    payload = tag.substr(dot + 1);
                    tag.resize(dot);
                }
                if (tag != "CBTook" || payload.empty()) return RE::BSEventNotifyControl::kContinue;
                std::scoped_lock lock(g_tookLock);
                g_took.push_back(std::move(payload));
                return RE::BSEventNotifyControl::kContinue;
            }
        };
        TookSink g_tookSink;

        /// @brief Listens on the player's graph, again whenever it is rebuilt (a load, a race change).
        void AttachTook(RE::PlayerCharacter* player)
        {
            static const void*                               attached = nullptr;
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!player->GetAnimationGraphManager(manager) || !manager || manager.get() == attached) return;
            player->RemoveAnimationGraphEventSink(&g_tookSink);
            if (player->AddAnimationGraphEventSink(&g_tookSink)) attached = manager.get();
        }

        /// @brief A graph state took an action: its press is used up, its costs charged, the timeline marked.
        void Took(RE::PlayerCharacter* player, const InputSnapshot& now)
        {
            std::vector<std::string> took;
            {
                std::scoped_lock lock(g_tookLock);
                took.swap(g_took);
            }
            for (const std::string& name : took) {
                for (Entry& e : Registry()) {
                    if (e.action.name != name) continue;
                    Request taken = e.request;
                    taken.send    = now;
                    RecordAction(e.moment, loco::HistoryPhase::Taken, 0, e.pending ? TakenHeading(taken) : kNoHeading);
                    if (!e.pending) {
                        SetStatus(e, "a graph state took it with no press waiting", true);
                        break;
                    }
                    e.pending = false;
                    player->SetGraphVariableFloat(e.pressedVar, kNoPress);
                    if (e.action.answered) e.action.answered(player, e.request);
                    const std::string asked = e.action.payload ? e.action.payload(player, e.request) : e.action.name;
                    SetStatus(e, std::format("{} - a graph state took it {:.0f} ms after the press", asked, (now.time - e.request.press.time) * 1000.0),
                              true);
                    break;
                }
            }
        }

        void Pump()
        {
            const InputSnapshot now = Capture();
            PushHistory(now);
            WatchButtons(now.held);
            Try();
            if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Is3DLoaded()) {
                AttachTook(player);
                Took(player, now);
                PublishPresses(player, now);
                PublishIntent(player, now);
            }
            WatchAttackState();
        }

        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Pump, "Advanced Input actions", "adv_input");

    }  // namespace

    ActionId RegisterAction(Action a)
    {
        Entry e;
        e.bufferSlot = anim::AskFloatSlot("Buffer:" + a.name);
        e.cancelSlot = anim::AskFloatSlot("Cancel:" + a.name);
        e.moment     = RegisterMoment(a.name);
        e.action     = std::move(a);
        Registry().push_back(std::move(e));
        return static_cast<ActionId>(Registry().size() - 1);
    }

    void PressAction(ActionId id, const Press& press)
    {
        if (!Valid(id)) return;
        if (press.graph) {
            Entry& e            = Registry()[id];
            if (e.pending) RecordAction(e.moment, loco::HistoryPhase::Expired, kReplaced, AskedHeading(e.request));
            e.request           = {};
            e.request.action    = id;
            e.request.press     = Capture();
            double when         = 0.0;
            e.request.hasIntent = IntentAt(e.request.press, press.stickMemory, e.request.intent, when);
            e.request.intentAge = e.request.hasIntent ? static_cast<float>(e.request.press.time - when) : 0.0f;
            e.pending           = true;
            e.hold              = press.hold;
            e.releasedAt        = -1.0;
            e.waitReason        = "";
            e.refused           = false;
            if (!press.recorded) RecordAction(e.moment, loco::HistoryPhase::Asked, 0, AskedHeading(e.request));
            return;
        }
        const auto&    before     = g_buffer.Slot();
        const ActionId beforeId   = before.action;
        const bool     beforeLive = Valid(beforeId) && g_buffer.Live(Now());
        if (beforeLive && beforeId != id)
            SetStatus(Registry()[before.action], std::format("replaced by {}", Registry()[id].action.name), true);
        if (!g_buffer.Offer(id, Registry()[id].action.priority, press.window, press.hold, Now())) {
            SetStatus(Registry()[id], std::format("dropped: {} waits with a higher priority", Registry()[before.action].action.name), true);
            if (!press.recorded) RecordAction(Registry()[id].moment, loco::HistoryPhase::Asked);
            RecordAction(Registry()[id].moment, loco::HistoryPhase::Refused, kOutranked);
            return;
        }
        if (beforeLive) RecordAction(Registry()[beforeId].moment, loco::HistoryPhase::Expired, kReplaced, AskedHeading(g_request));
        g_request              = {};
        g_request.action       = id;
        g_request.press        = Capture();
        double when = 0.0;
        g_request.hasIntent = IntentAt(g_request.press, press.stickMemory, g_request.intent, when);
        g_request.intentAge = g_request.hasIntent ? static_cast<float>(g_request.press.time - when) : 0.0f;
        g_waitReason        = "";
        g_refused           = false;
        if (!press.recorded) RecordAction(Registry()[id].moment, loco::HistoryPhase::Asked, 0, AskedHeading(g_request));
        if (press.tryNow) Try();
    }

    bool History(int framesAgo, InputSnapshot& out)
    {
        if (framesAgo < 0 || framesAgo >= g_historyCount) return false;
        out = g_history[(g_historyHead - framesAgo + kInputHistory) % kInputHistory];
        return true;
    }

    void ReleaseAction(ActionId id)
    {
        g_buffer.Release(id, Now());
        if (!Valid(id)) return;
        if (Registry()[id].pending && Registry()[id].releasedAt < 0.0) Registry()[id].releasedAt = Now();
        ReleaseMoment(Registry()[id].moment);
    }

    void CancelAction(ActionId id)
    {
        if (Valid(id) && g_buffer.Slot().action == id) g_buffer.Clear();
    }

    int ActionMoment(ActionId id) { return Valid(id) ? Registry()[id].moment : kNoMoment; }

    InputSnapshot Capture()
    {
        InputSnapshot s;
        s.time  = Now();
        s.frame = Frame();
        if (auto* controls = RE::PlayerControls::GetSingleton()) {
            s.moveX = controls->data.moveInputVec.x;
            s.moveY = controls->data.moveInputVec.y;
        }
        if (auto* player = RE::PlayerCharacter::GetSingleton()) s.bodyYaw = player->GetAngleZ();
        /// @note Without CB's camera the move input is read relative to the body.
        s.cameraYaw = s.bodyYaw;
        if (!camera::ControlYaw(s.cameraYaw)) s.cameraYaw = s.bodyYaw;
        s.hasHeading = loco::StickHeadingOf(s.moveX, s.moveY, s.cameraYaw, s.heading);
        s.held       = HeldButtons();
        return s;
    }

    bool ButtonDown(Button b)
    {
        auto* map    = RE::ControlMap::GetSingleton();
        auto* events = RE::UserEvents::GetSingleton();
        if (!map || !events) return false;
        const RE::BSFixedString* name = nullptr;
        switch (b) {
        case kAttackRight: name = &events->rightAttack; break;
        case kAttackLeft:  name = &events->leftAttack; break;
        case kSprint:      name = &events->sprint; break;
        case kJump:        name = &events->jump; break;
        case kSneak:       name = &events->sneak; break;
        case kShout:       name = &events->shout; break;
        case kActivate:    name = &events->activate; break;
        case kReadyWeapon: name = &events->readyWeapon; break;
        }
        if (!name) return false;
        constexpr Device devices[] = { Device::Keyboard, Device::Mouse, Device::Gamepad };
        for (const Device d : devices) {
            const std::uint32_t code = map->GetMappedKey(*name, static_cast<RE::INPUT_DEVICE>(d));
            if (code != RE::ControlMap::kInvalid && IsDown({ d, code })) return true;
        }
        return false;
    }

    std::string ButtonNames(std::uint32_t buttons)
    {
        static constexpr std::pair<Button, const char*> kNames[] = {
            { kAttackRight, "right" }, { kAttackLeft, "left" }, { kSprint, "sprint" }, { kJump, "jump" },
            { kSneak, "sneak" },       { kShout, "shout" },     { kActivate, "activate" }, { kReadyWeapon, "ready" },
        };
        std::string out;
        for (const auto& [b, n] : kNames) {
            if (!(buttons & b)) continue;
            if (!out.empty()) out += '+';
            out += n;
        }
        return out;
    }

    std::string ActionStatus(ActionId id)
    {
        if (!Valid(id)) return {};
        std::scoped_lock lock(g_statusLock);
        return Registry()[id].status;
    }

}  // namespace CB::feature::input
