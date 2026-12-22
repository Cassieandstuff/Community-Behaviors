#pragma once

#include "CharGround.h"

#include <array>
#include <string>
#include <vector>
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
        Point               momentum;            ///< how she really moves (hky Momentum), where `velocity` is what the step asked of the body
        Point               weight{ 0, 0, -1 };  ///< gravity as she feels it, in its own measure: 1 is her weight at rest
        float               lean = 0;            ///< how far off straight down that is, radians
        Point               slide;               ///< the slide velocity (horizontal), part of `velocity`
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
        std::array<Point, 32> hullPoints{};   ///< a convex-hull child's vertices (vanilla's step-shaped controller shape)
        std::array<std::array<std::uint8_t, 2>, 64> hullEdges{};
        int                 hullEdgeCount = 0;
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
        std::array<Point, kPath>     carried{};      ///< where her weight alone would have her at the same moments (hky Carried)
        int          carriedCount = 0;
        float        fight = 0;                      ///< how hard she has to push to be on the one and not on the other, in her own weight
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
    ///        stands on, and the shape of that. Parkour takes it on Jump, or once the stick has been held at it (CharRail.h).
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
        static constexpr int kRail = 160;
        std::array<Point, kRail> rail{};        ///< the rail she is on (CharRail.h), down its middle
        int         railCount = 0;              ///< 0: on none
        const char* railFrom = "", *railTo = "";   ///< what ends it, at its first point and its last
        float       railLength = 0;             ///< game units
        float       tilt = 0;                   ///< how the player's look tilts her level (locomotion::PlaceQuery::tilt)
        float       distance = 0, rise = 0;     ///< game units
        const char* height = "-";               ///< its height class (a literal)
        bool        facing = false;             ///< something stands in front, `frontRise` up, whether or not it can be gone onto
        float       frontRise = 0;
        bool        hands  = false;             ///< a wall to climb: her hands would go on it
        bool        sprint = false;
        /// @brief The stick taking her off an edge: how far it has got (0 to 1, -1: it asks no such thing), the seconds it takes and how deep it is.
        float       confirm = -1, confirmNeeds = 0, confirmDrop = 0;
    };

    /// @brief The edges read out of the collision's triangles (CharMeshEdges.h), a test view beside the ring's.
    struct MeshEdges {
        struct Segment {
            Point a, b;
            bool  lip = false;       ///< asked, and one; else still to be asked
        };
        std::vector<Segment> lines;
        int   bodies = 0, triangles = 0, round = 0;   ///< read; `round` shapes were left out
        bool  full   = false;        ///< there was more than is read at once
        int   paths  = 0, left = 0;  ///< edges, and places on them still to be asked
        float readMs = 0, worstMs = 0, searchMs = 0;
        int   up = 0, down = 0;      ///< how often the ground under her faced up by its triangles' winding, and down
        float ringInMesh = -1, meshInRing = -1;   ///< percent of each the other has too; below 0 there is none
    };

    /// @brief Her body wherever she could stand round her (CharSpots.h), a test view.
    struct Spots {
        enum class Kind : std::uint8_t {
            Waiting,   ///< not yet tried
            Pick,      ///< what the place query would do
            Now,       ///< she can go there now
            Later,     ///< she fits, and cannot get there from here as she goes
            Red,       ///< she does not fit
        };
        struct Ring {
            Point at;
            Kind  kind = Kind::Waiting;
        };
        struct Body {
            Point       at;              ///< its feet
            Kind        kind = Kind::Now;
            const char* move = "";       ///< how she would go, a literal
            const char* why  = "";       ///< what it would take, or what is wrong, a literal
            bool        touched = false;
            Point       hit;             ///< `touched`: what is in her way, where she is in it
            float       hitUp = 0;       ///< ... that far over her feet, game units
        };
        std::vector<Ring> rings;
        std::vector<Body> bodies;
        std::array<Capsule, 6> shape{};   ///< her own, about her feet
        int   shapeCount = 0;
        bool  boxed = false;              ///< part of it is no capsule: its box, about her feet, stands for it
        Point boxMin, boxMax;
        int   total = 0, fits = 0, red = 0, left = 0;
        int   landings = 0, wrongRed = 0;   ///< leaps that came down, and red spots she has stood on
        float offHalf = 0, offWorst = 0;    ///< game units: half the landings were nearer where they were meant than this, and the worst
    };

    /// @brief The nodes and links of the tops round her, and her way through them (CharNodes.h), a test view.
    struct Nodes {
        enum class Kind : std::uint8_t { End, Crossing, Post, Lip, Hold };
        struct Node {
            Point       at;
            Kind        kind   = Kind::End;
            int         arms   = 0;
            bool        fits   = true;
            bool        choice = false;   ///< where she chooses next
            const char* end    = "";      ///< End: what it stops at, a literal
            const char* foot   = "";      ///< the foot she is to come down on it with, L or R
            std::string jump;             ///< which link of Jump's chain ends here, and how
            bool        goal   = false;   ///< ... and that it is the one the first was chosen for
        };
        struct Line {
            enum Kind : std::uint8_t { Link, Other, OtherLeap, Way, Leap, Border, Hold, HoldFree, HoldReach, Jump, JumpOn, Low, SectionLeap, SectionClimb, SectionDrop, WallFoot, WallTop, WallApex };   ///< Section*: a link of our own navmesh tiles between sections; Wall*: a wall's foot and ends, its head, its head where it is a lip; Low: up over an edge too low to hang from; Jump: what a press does now; JumpOn: what that leads to; Hold: a lip for her hands, a wall under it; HoldFree: none; HoldReach: from one to another within a hand's reach
            std::vector<Point> points;
            Kind               kind  = Link;
            float              spare = 1.0f;   ///< a leap's, 0 to 1
        };
        std::vector<Node>  nodes;
        std::vector<Line>  lines;
        std::vector<Point> tops;   ///< one to a column she could stand on
        std::string        jump;   ///< Jump's chain, in words
        float              jumpScore = 0, jumpMs = 0;
        int   crossings = 0, ends = 0, posts = 0, lips = 0, links = 0, lows = 0;
        int   holds = 0, holdsFree = 0, spots = 0, reaches = 0;   ///< lips her hands can hold; those she would hang from free for the most part; places along them; pairs a hand goes over between
        int   blocks = 0, kilobytes = 0, cellsLeft = 0;
        const char* lastFoot = "";      ///< the one she came to the last node on, a literal
        int   asked = 0, got = 0;        ///< leaps that asked for a foot, and those that came down on it
        float readMs = 0, worstMs = 0, fieldMs = 0, graphMs = 0;
    };

    /// @brief Where each foot comes down next (CharFeet.h), a test view.
    struct Feet {
        struct Foot {
            bool  down  = false;         ///< planted now
            bool  found = false;         ///< it comes down within the path ahead ...
            float in    = 0;             ///< ... in this many seconds
            float yaw   = 0;             ///< the way she faces then
            Point clip;                  ///< where the clip and her path put it, at her root's height
            bool  fits  = false;
            Point place, normal;         ///< the place it takes there
            float moved = 0;             ///< how far from `clip`, game units
        };
        std::array<Foot, 2> feet{};      ///< left, right
        int   landings = 0, moved = 0, nowhere = 0;
        float offHalf = 0, offMost = 0;      ///< half of them came down within this of what was told, and nine in ten within that
        float slidHalf = 0, slidMost = 0;    ///< how far a foot slides while it is down, likewise
    };

    /// @brief The body she is drawn as against the one physics moves (features/Root Offset).
    struct RootOffset {
        Point at, drawn;             ///< physics' feet, and the drawn root
        float off = 0, most = 0;     ///< game units between them, and how many are allowed
        float turn = 0;              ///< degrees she is drawn turned, clockwise
        bool  clip = false;          ///< a clip's travel moves the drawn root (else the offset only closes)
        bool  feetUp = false;        ///< neither foot is down: it closes faster
        float catchUp = 0;           ///< seconds it may take, as the pose search asks
    };

    /// @brief Where each hand is going (CharHands.h).
    struct HandTargets {
        bool  have = false;          ///< either is on something, or on its way
        Point left, right;           ///< Havok units, world
        float weightL = 0, weightR = 0;
        float gesture = 0;           ///< how far she leans for them
        float missL = -1, missR = -1;   ///< each palm to its target, game units, as last drawn; -1 = no hand bone
        float swingL = 0, swingR = 0;   ///< how far each elbow is swung clear of her, degrees
        float depthL = -99, depthR = -99;   ///< how far each arm's bone is inside her body; below 0 it is out
    };

    /// @brief The room her body takes up as she is drawn (CharBody, hky BodyShape), beside the one box she collides with.
    struct Body {
        std::array<Capsule, 4> parts{};
        float                  width = 0, depth = 0, top = 0, bottom = 0;   ///< game units; the last two over her feet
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
        const char* reach = "";             ///< "in reach", or what stands against it (a literal)
        bool        take  = false;          ///< a press on it is held for her hand (char_item_take)
        float       reaching = -1.0f;       ///< seconds since a held press; below 0: none held
        float       palmMiss = -1.0f;       ///< how far the reaching palm is from the place; below 0: unknown
        const char* lastPress = "";         ///< what the last press did (a literal)
        float       lastPressAgo = 0.0f;    ///< seconds since it
        const char* phase  = "";            ///< what she is doing about the queue's first; "" with none
        float       left   = 0.0f;          ///< on her way: game units to where she takes it from
        int         queued = 0;
        bool        posed  = false;         ///< the last reach had a pickup clip
    };

    /// @brief Whether the HUD runs (char_debug_hud at launch, then SetOn); publishers skip their work when it does not.
    bool On();

    /// @brief Switch the HUD on or off from the next frame, and write it to settings.ini (`[Character] bDebugHud`) so the
    ///        next launch starts the same way.
    void SetOn(bool on);

    void Publish(const Controller& c);
    void Publish(const Prediction& p);
    void Publish(const Body& b);
    void Publish(const Movement& m);
    void Publish(const Matching& m);
    void Publish(const Parkour& p);
    void Publish(const Affordances& a);
    void Publish(const HandTargets& h);
    void Publish(MeshEdges&& m);
    void Publish(Spots&& p);
    void Publish(Nodes&& n);
    void Publish(const Feet& f);
    void Publish(const RootOffset& r);
    void Publish(const Places& p);
    void Publish(const ItemReach& i);

}  // namespace CB::feature::controller::hud
