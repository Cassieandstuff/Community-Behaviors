#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace RE { class PlayerCharacter; }

/// @file
/// @brief The actions list: what the player asks the graph for, queued with the input it was asked with. A feature
///        registers an action (its event, its priority, its rules, the variables it writes, what it charges); its triggers
///        press it; a press captures the player's input into a request, the buffer keeps one slot (engine
///        locomotion/ActionBuffer.h), and the slot's event is sent each input dispatch until a graph answers or the
///        window runs out.
/// @note  When an action may go is procedural and authored together: the action's `refusal` (the actor cannot at all)
///        always holds; its `busy` rule (not actionable yet: attacking, mid-dodge) holds unless the clip playing opens it
///        with a `Cancel:<name>` float track above 0.5; the same track below -0.5 holds an actor the rule calls
///        actionable (locomotion::ActionWait). Then the graph decides: an event no active transition listens for is not
///        answered, so the request waits. A transition the graph should refuse must be absent (a state without it), not
///        one with a false condition, until it is known how the engine counts those (to probe).
/// @note  `Buffer:<name>` (a float track, 0 = normal) scales the window while a clip writes it: +1 doubles it, -1
///        buffers nothing. A skeleton without either slot reads them as 0.
/// @note  The payload is written before every send, so the graph reads an action's variables only when it takes the
///        transition. It reads the request: the input at the press (what the player asked for, the stick already turned
///        into a world heading by the camera of that instant) and the input now.
/// @note  Every ask and its outcome goes into the player's action history under the action's moment id (Timeline.h
///        RecordAction): Asked at the press (with the stick it meant), Refused once at its first wait (RefuseReason),
///        Expired when its window runs out or a newer press replaces it (ExpireReason), Taken when a graph answers.
///        ReleaseAction gives the newest held ask its release time. The history only records: the slot still sends.
/// @note  Main thread only, but ActionStatus.

namespace CB::feature::input {

    using ActionId = int;
    inline constexpr ActionId kNoAction = -1;

    /// @brief The game's buttons by what they do: the user event's keys in the player's own bindings, on any device.
    enum Button : std::uint32_t {
        kAttackRight = 1u << 0,  ///< "Right Attack/Block"
        kAttackLeft  = 1u << 1,  ///< "Left Attack/Block"
        kSprint      = 1u << 2,
        kJump        = 1u << 3,
        kSneak       = 1u << 4,
        kShout       = 1u << 5,
        kActivate    = 1u << 6,
        kReadyWeapon = 1u << 7,
    };

    /// @brief The player's input at one instant.
    struct InputSnapshot {
        double        time       = 0.0;    ///< steady-clock seconds
        std::uint64_t frame      = 0;      ///< Advanced Input's dispatch count
        float         moveX      = 0.0f;   ///< PlayerControls' move input, -1..1, x right, y away from the camera
        float         moveY      = 0.0f;
        bool          hasHeading = false;  ///< the stick was out of its dead zone
        float         heading    = 0.0f;   ///< world heading the stick asked for, radians, read with this instant's camera
        float         cameraYaw  = 0.0f;   ///< the control yaw (the body's without CB's camera)
        float         bodyYaw    = 0.0f;
        std::uint32_t held       = 0;      ///< Button bits down
    };

    /// @brief One asked-for action and the input that asked for it.
    struct Request {
        ActionId      action       = kNoAction;
        InputSnapshot press;              ///< as it was pressed
        /// @brief The stick the player meant at the press, from the input history (locomotion::PressHeading): the newest
        ///        firm stick within the press's stick memory, so a press as a flick springs back still has it.
        bool          hasIntent    = false;
        float         intent       = 0.0f;   ///< world heading, radians
        float         intentAge    = 0.0f;   ///< seconds before the press its sample was taken
        InputSnapshot send;               ///< as it is tried now (each try captures it anew)
        std::uint32_t pressedSince = 0;   ///< Button bits that went down after the press while it waited
    };

    struct Action {
        std::string name;        ///< for the log, the status and the `Buffer:<name>` / `Cancel:<name>` slots
        std::string event;       ///< the graph event, exact
        int         priority = 0;
        /// @brief Why the actor cannot do it at all now, or "": the request waits; no track overrides it.
        const char* (*refusal)(RE::PlayerCharacter*, const Request&) = nullptr;
        /// @brief Why the actor is not actionable yet, or "": the request waits unless `Cancel:<name>` opens it.
        const char* (*busy)(RE::PlayerCharacter*, const Request&) = nullptr;
        /// @brief Writes the variables the graph reads on entry; returns what it asked for, for the log.
        std::string (*payload)(RE::PlayerCharacter*, const Request&) = nullptr;
        /// @brief A graph answered: charge costs, turn the body.
        void (*answered)(RE::PlayerCharacter*, const Request&) = nullptr;
        /// @brief Sends the action in place of raising `event`: a vanilla action run through the engine's action data
        ///        (VanillaActions.cpp). Returns whether it was taken; false and the request waits.
        bool (*send)(RE::PlayerCharacter*, const Request&) = nullptr;
    };

    /// @pre During static initialization (it asks for the `Buffer:<name>` and `Cancel:<name>` float slots).
    ActionId RegisterAction(Action a);

    /// @brief How a press waits.
    struct Press {
        float window      = 0.3f;    ///< seconds it may wait
        bool  hold        = false;   ///< whether it waits while held (then ReleaseAction ends that)
        float stickMemory = 0.1f;    ///< seconds back the press's stick intent may come from (0 = the press's own stick)
        /// @brief Try at once. False for a press that just failed where it was made (a vanilla action the engine
        ///        refused): the next input dispatch tries it, not a call nested inside the engine's own.
        bool  tryNow      = true;
        /// @brief The graph decides when it comes out, not the slot: the press is written each dispatch as
        ///        `fCBPressed<Name>` (seconds since it, or 10 while the action is refused), with the action's payload,
        ///        and a graph state raises the action's event when its own rule allows (an expression such as
        ///        `AD_Dodge if (fCBPressedDodge < AD_BufferWindow && !IsAttacking)`). The state that plays it raises
        ///        `CBTook.<Name>`: that uses the press up, charges its costs and marks the timeline. Never retried by code.
        /// @note  `window` does not apply: the graph's rule is the window; an untaken press is dropped after a second.
        bool  graph       = false;
        /// @brief The ask is in the history already (the key's own press recorded it): no second Asked entry.
        bool  recorded    = false;
    };

    /// @brief The action was asked for now: the input is captured and the request takes the slot by priority.
    void PressAction(ActionId id, const Press& press);
    /// @brief The action's button came up.
    void ReleaseAction(ActionId id);
    /// @brief Drops the waiting request if it is `id`'s: the action happened some other way.
    void CancelAction(ActionId id);
    /// @brief The moment id the action marks on the timeline (Timeline.h) when a graph takes it.
    int  ActionMoment(ActionId id);

    /// @brief The player's input now. Main thread.
    InputSnapshot Capture();
    /// @brief The input history: one snapshot per input dispatch, `framesAgo` back (0 = the latest), up to
    ///        kInputHistory - 1; false past what it holds. Main thread.
    bool History(int framesAgo, InputSnapshot& out);
    /// @brief Frames the input history keeps: about a second at 120 fps.
    inline constexpr int kInputHistory = 128;
    /// @brief Whether a key bound to `b` is down on any device. Main thread.
    bool ButtonDown(Button b);
    /// @brief "left+sprint", "" for none.
    std::string ButtonNames(std::uint32_t buttons);

    /// @brief One line about the action's latest send, wait or expiry. Thread-safe.
    std::string ActionStatus(ActionId id);

}  // namespace CB::feature::input
