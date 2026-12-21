#pragma once

#include "CharGround.h"

#include <array>
#include <cstdint>

/// @file
/// @brief The character debug HUD's data: each controller feature publishes its part of the controlled
///        character's step here (IsControlled: the player's, or the ridden horse's), and
///        the HUD (char_debug_hud) draws the latest copy over the finished frame.
/// @note Positions and velocities are Havok world units (the HUD converts); publishing is a no-op unless the HUD
///       flag is on, so the features pay nothing otherwise.

namespace CB::feature::controller::hud {

    struct Point {
        float x = 0, y = 0, z = 0;
    };

    /// @brief One floor-query ray as cast: from `top` straight down to `bottom`, and what it hit.
    struct Ray {
        bool  cast = false;   ///< false: skipped (the pogo's axis was sure), not drawn
        Point top, bottom;
        bool  hit      = false;
        float hitZ     = 0;
        bool  walkable = false;
        bool  wall     = false;   ///< steeper than wallNormalZ, or another character: never support
    };

    /// @brief One capsule of the collision shape, in world space: the segment between `a` and `b`, swept by `radius`.
    struct Capsule {
        Point a, b;
        float radius = 0;
    };

    /// @brief The ground states' step: what they decided and the motion they handed the proxy.
    struct Controller {
        Point               feet;
        float               radius = 0, height = 0;
        const char*         mode   = "-";      ///< Grounded / Airborne (static strings)
        const char*         entry  = "-";      ///< how the last airborne phase began
        Ground              verdict = Ground::Airborne;
        float               groundNz = 1;
        int                 supportHits = 0, walkableHits = 0;
        float               support = 0, airTime = 0;   ///< the floor verdict's support (0-1)
        Point               velocity, desired;   ///< the step's output velocity and the movement asked for
        Point               slide;               ///< the slide velocity (horizontal), part of `velocity`
        bool                variableJump = false, jumpReleased = false;
        float               jumpIn = -1;         ///< seconds left on a pending jump's wind-up, -1 for none
        std::array<Ray, 18> rays{};          ///< the fore end's nine, then a long body's hind end's nine
        int                 rayCount = 0;
        std::array<Point, 2> ends{};         ///< a long body's fore and hind footprint centres
        int                 endCount = 0;
        std::array<Capsule, 6> capsules{};   ///< the collision shape's capsules (a list shape's children)
        int                 capsuleCount = 0;
        /// @brief Part of the shape is no capsule (or there are more than `capsules` holds): the shape's box is drawn.
        bool                otherShape = false;
        Point               boxMin, boxMax;   ///< the shape's world AABB
        float               lift = 0;         ///< how far the shape floats above the feet (char_pogo)
        bool                pogo = false;     ///< the pogo held the feet this step
        int                 pogoRay  = -1;    ///< the ray it stands on (index into `rays`)
        float               pogoRate = 0;     ///< its correction rate, Havok units/s (+ pushes up, - pulls down)
    };

    /// @brief The predictor's trajectory (P1) and the path through it, in world space.
    struct Prediction {
        static constexpr int kSamples = 3;
        static constexpr int kPath    = 12;
        std::array<Point, kSamples>  at{};
        std::array<Ground, kSamples> ground{};
        std::array<float, kSamples>  support{};
        std::array<float, kSamples>  time{};
        std::array<Point, kPath>     path{};         ///< the predicted path's points (falls and jumps included)
        std::array<Ground, kPath>    pathGround{};
        std::array<float, kPath>     pathSupport{};
        int          pathCount = 0;
        bool         blocked   = false;
        Point        blockedAt;                     ///< where the path stops at an impassable hit
        float        blockedIn = -1.0f;             ///< seconds to that hit, -1 for none
        std::int32_t iState    = 0;
        static constexpr int kHistory = 18;
        std::array<Point, kHistory>  history{};     ///< where the player was, newest first, back to the farthest past sample
        int                          historyCount = 0;
        std::array<Point, kSamples>  pastAt{};      ///< the past samples: motion matching's, else as far back as `time`
        int                          pastCount = 0;
    };

    /// @brief The movement model's frame (game units/s, Skyrim headings): the speed handed on, its cap for the current
    ///        direction, the engine's forward speed and the slope factor in the cap, the facing, the stick and the
    ///        desired facing.
    struct Movement {
        bool  strafe = false;
        float speed = 0, cap = 0, full = 0, slope = 1;
        float yaw       = 0;
        bool  haveStick = false;
        float stickYaw  = 0;
        bool  haveDesired = false;
        float desiredYaw  = 0;   ///< locomotion::State::desiredYaw
    };

    /// @brief Motion matching's last search: the clip and frame it chose, that frame's biased cost, the search's time
    ///        and the switches so far, the databases searched and the chooser's inputs (each text truncated to fit).
    struct Matching {
        char  clip[48]     = {};
        char  database[32] = {};   ///< the chosen clip's database
        char  active[96]   = {};   ///< the databases the chooser picked, comma-separated
        char  chooser[96]  = {};   ///< the chooser's inputs (movement mode, rotation, state, gait, stance, raised flags)
        int   frame        = 0;
        float cost = 0, searchMs = 0;
        int   switches = 0;
        float rate     = 1;   ///< the playback rate (clip seconds per second)
        float blend    = 0;   ///< seconds left in the dead blend across the last switch, 0 when none runs
    };

    /// @brief Parkour's part (drawn in the HUD's one orange, which nothing else uses): the ledge the launch probe saw
    ///        ahead (CharLaunch.h), what the trigger made of it, and the solved arc.
    struct Parkour {
        static constexpr int kArc = 16;
        bool        seen         = false;   ///< a ledge ahead
        bool        interactable = false;   ///< a launch clears it (locomotion::SolveLaunch found one)
        const char* refused      = "";      ///< why not, a literal
        Point       frontLedge, backLedge;  ///< on the ledges, at their tops
        Point       frontNormal;            ///< horizontal unit, out of the face toward the character
        bool        hasBack = false;
        float       height = 0, depth = 0, distance = 0, aboveSlope = 0;   ///< game units
        float       launchIn = -1;          ///< seconds to a decided launch (a held press or an auto launch), -1 for none
        bool        autoLaunch = false;     ///< it would go with no press (fLaunchAutoSpeed)
        float       vz = 0, apex = 0, takeoff = 0;   ///< the plan: launch speed, the arc's top, takeoff before the ledge (game units)
        std::array<Point, kArc> arc{};      ///< the planned arc from its takeoff to its touchdown
        int         arcCount = 0;
        std::uint8_t offers = 0;            ///< the routes on offer (locomotion::RouteOffer bits): the predicted actions
        /// @brief The ring's record in reach of the facing (affordance::InReach), if any.
        bool        haveReach = false;
        static constexpr int kReachPoints = 64;
        std::array<Point, kReachPoints> reachEdge{};      ///< its front edge, a path
        int         reachCount = 0;
        float       reachHeight = 0, reachDistance = 0;   ///< game units, at the edge's nearest point
        bool        reachFence  = false;
        Point       handHold;               ///< locomotion::HoldPoint on the record in reach (TR_HandHold), when haveReach
        float       holdWeight = 0;         ///< TR_HandHoldWeight for it: 0 past reach (shown red) to 1 resting on it (green)
    };

    /// @brief The affordance ring (CharAffordance.h) as painted with bDebugAffordances: every record's front edge, in
    ///        kParkour's orange, faded by how long since it was confirmed.
    struct Affordances {
        static constexpr int kMax = 32, kMaxPoints = 512;
        struct EdgePoint {
            Point at;                ///< on the front edge, at the top
            Point normal;            ///< horizontal unit, out of the face there
            bool  gap = false;       ///< no edge between the point before and this one
        };
        struct Edge {
            int   first = 0, count = 0;   ///< its path in `points`
            bool  fromEnds = false, toEnds = false;   ///< known to end there, else still being followed
            float depth  = 0;        ///< Havok units back from the edge (to the back ledge for a fence)
            float height = 0;        ///< Havok units, the top above the floor it was seen from
            bool  fence  = false;    ///< a back ledge within reach (else a top)
            float fresh  = 1;        ///< 1 just confirmed, 0 about to expire
        };
        std::array<Edge, kMax>            edges{};
        int                               count = 0;
        std::array<EdgePoint, kMaxPoints> points{};
        int                               pointCount = 0;
        std::array<Point, kMax>           posts{};      ///< tops too small for an edge
        int                               postCount = 0;
    };

    /// @brief The place query's answer (locomotion::FindPlace): where the player's input would take her from what she
    ///        stands on, and the shape of that. Shown only; nothing follows it yet.
    struct Places {
        static constexpr int kWays = 16, kArc = 16, kOptions = 12;
        const char* footing = "-";              ///< what she stands on (a literal)
        Point       at;                         ///< the top underfoot
        struct Way {
            Point at;                           ///< the last of the top that way
            bool  drop = false, wall = false;
        };
        std::array<Way, kWays> ways{};
        int         wayCount = 0;               ///< 0: open all round
        const char* move  = "-";                ///< a literal
        const char* place = "-";
        bool        moves = false;              ///< the answer goes somewhere (not stay or walk)
        bool        needsJump = false, atEnd = false, nowhere = false;   ///< nowhere: the leap with no place to land on
        Point       from, to;
        /// @brief One thing she could do (locomotion::PlaceOption): an arrow, with its move, score and why it lost beside it.
        struct Option {
            const char* move  = "-";            ///< a literal, as `why`
            const char* why   = "";             ///< why it is not the pick, or what it would take
            float       score = 0;
            bool        possible = true, picked = false;
            std::array<Point, kArc> arc{};      ///< from where it leaves to where it goes
        };
        std::array<Option, kOptions> options{}; ///< highest score first, the pick among them
        int         optionCount = 0;
        float       distance = 0, rise = 0;     ///< game units
        const char* height = "-";               ///< its height class (a literal)
        bool        facing = false;             ///< something stands in front, `frontRise` up, whether or not it can be gone onto
        float       frontRise = 0;
        bool        hands  = false;             ///< a wall to climb: her hands would go on it
        bool        sprint = false;
    };

    /// @brief Hand IK's targets as the graph holds them (read back after it ran, so an expression's rewrite shows):
    ///        TR_HandHoldL / R and the weights that drive the gesture blend and the controls.
    struct HandTargets {
        bool  have = false;          ///< TR_HasHandHold
        Point left, right;           ///< TR_HandHoldL / R (Havok units, world)
        float weight  = 0;           ///< TR_HandHoldWeight (the controls' transform fraction)
        float gesture = 0;           ///< TR_GestureWeight (the gesture blend)
        float missL = -1, missR = -1;   ///< each palm to its target, game units, as last drawn; -1 = no hand bone
    };

    /// @brief The selected item and where a hand would take it (CharItemReach.h). Shown only; nothing follows it yet.
    struct ItemReach {
        char        name[48] = {};
        const char* source   = "";          ///< what the place on it was read from (a literal)
        const char* hand     = "none";      ///< a literal, as `why`
        const char* why      = "";          ///< with no hand: what stands against it
        bool        hasHand  = false;
        Point       at;                     ///< where the palm would go
        Point       shoulder;               ///< of the hand that would go there (with none, the nearer)
        float       height = 0, ahead = 0;  ///< game units, over and from her feet
        float       armShort = 0;           ///< game units the place is past the straight arm; 0 or less: it reaches
        bool        hasBox = false;
        std::array<Point, 8> box{};         ///< the item's box: bit 0 x, bit 1 y, bit 2 z of its own axes
    };

    /// @brief Whether the HUD runs (char_debug_hud at launch, then SetOn); publishers skip their work when it does not.
    bool On();

    /// @brief Switch the HUD on or off from the next frame, and write it to settings.ini (`[Character] bDebugHud`) so the
    ///        next launch starts the same way.
    void SetOn(bool on);

    void Publish(const Controller& c);
    void Publish(const Prediction& p);
    void Publish(const Movement& m);
    void Publish(const Matching& m);
    void Publish(const Parkour& p);
    void Publish(const Affordances& a);
    void Publish(const HandTargets& h);
    void Publish(const Places& p);
    void Publish(const ItemReach& i);

}  // namespace CB::feature::controller::hud
