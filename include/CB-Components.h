/// @file
/// @brief Declare graph variables and events to Community Behaviors' compiler. Plain C, no dependencies.
/// @note  Community Behaviors compiles every behavior graph before the game loads it. A plugin may add components to that
///        compile: variables and events, for a project or one graph of it. It never gets the graph; nodes, states,
///        transitions and bindings belong in a .hky bundle, where Behavior Kit can open them.
/// @note  Send from your kPostLoad or kPostPostLoad handler (both are on time):
///
///            CB_ComponentsMessage m = { CB_COMPONENTS_VERSION, sizeof m, components, sizeof(CB_Component), count };
///            SKSE::GetMessagingInterface()->Dispatch(CB_COMPONENTS_MESSAGE, &m, sizeof m, CB_COMPONENTS_RECEIVER);
///
///        Dispatch returns false when Community Behaviors isn't loaded. Your strings need only live until Dispatch
///        returns: CB copies everything during the call and writes `status`, `readVersion` and `detail` back. One plugin
///        may send several messages; they add up. Send a newer kind or type in a message of its own, so an older CB that
///        refuses it still takes the rest. What each graph ended up with is in Data/community_behaviors_cache/
///        components.tsv after a launch.
/// @warning For whoever adds a field in a later version: no version of either struct may have padding (an older CB checks
///          every byte past its own size, and uninitialised padding would make it refuse), and 0 must always mean
///          "as before".
#pragma once
#include <stddef.h>
#include <stdint.h>

/// @brief The SKSE plugin name to Dispatch to. A public promise: CB's CMake keeps the plugin's name.
#define CB_COMPONENTS_RECEIVER "CommunityBehaviors"
/// @brief The message type ('CBC1').
#define CB_COMPONENTS_MESSAGE 0x43424331u
/// @brief Changes only when an old field's meaning breaks; added fields only raise the sizes.
#define CB_COMPONENTS_VERSION 1u

/// @brief What a component is. 0 is invalid.
enum CB_ComponentKind { CB_COMPONENT_EVENT = 1, CB_COMPONENT_VARIABLE = 2 };

/// @brief The variable types a component may have.
/// @note  Not Havok's numbers (BOOL 0 ... QUATERNION 8) on purpose: a Havok number passed by mistake is refused instead of
///        read as another type. No pointer: a pointer variable means something only to a node bound to it, and bindings
///        are composition.
enum CB_ComponentType {
    CB_COMPONENT_BOOL = 16,
    CB_COMPONENT_INT8,
    CB_COMPONENT_INT16,
    CB_COMPONENT_INT32,
    CB_COMPONENT_REAL,
    CB_COMPONENT_VECTOR3,
    CB_COMPONENT_VECTOR4,
    CB_COMPONENT_QUATERNION
};

/// @brief What CB wrote into `status`.
enum CB_ComponentsStatus {
    CB_COMPONENTS_UNSEEN  = 0,  ///< CB never read the message (not loaded, or another receiver)
    CB_COMPONENTS_TAKEN   = 1,  ///< taken; the compile will use it. Each graph's outcome is in components.tsv
    CB_COMPONENTS_LATE    = 2,  ///< sent after CB closed its declarations: in no graph this launch
    CB_COMPONENTS_INVALID = 3,  ///< nothing taken, your mistake: `detail` names the component and why
    CB_COMPONENTS_NEWER   = 4   ///< nothing taken, CB is too old: an unknown kind or type, a larger `version`, a reserved
                                ///< field that isn't 0, or a byte past the sizes this CB reads that isn't 0. `readVersion`
                                ///< says what CB reads
};

/// @brief One variable or event.
typedef struct CB_Component {
    uint32_t    kind;       ///< CB_ComponentKind
    uint32_t    reserved0;  ///< 0. Not 0: CB_COMPONENTS_NEWER (a later version may give it a meaning)
    const char* project;    ///< UTF-8, BDI's projectPath relative to Data\Meshes ("actors\\character"); a leading segment
                            ///< ("actors") matches every project under it
    const char* graph;      ///< optional, relative to each matching project's folder ("behaviors\\0_master.hkx");
                            ///< NULL = every graph of the project
    const char* name;       ///< stored byte-exact; one that differs from a declared name only by case is a clash
    uint32_t    type;       ///< variables: CB_ComponentType; events: 0
    union {
        int32_t i;          ///< BOOL (0 or 1), INT8, INT16, INT32: the value itself, range-checked for its type
        float   f[4];       ///< REAL: f[0]; VECTOR3: x y z; VECTOR4 and QUATERNION: x y z w
    } value;                ///< variables: starting value; events ignore it
    uint32_t    reserved1;  ///< 0. Not 0: CB_COMPONENTS_NEWER (a later version may give it a meaning)
} CB_Component;             ///< x64: 56 bytes, no padding

/// @brief One message: a plugin's components, and the fields CB writes back.
typedef struct CB_ComponentsMessage {
    uint32_t            version;        ///< CB_COMPONENTS_VERSION
    uint32_t            size;           ///< sizeof(CB_ComponentsMessage)
    const CB_Component* components;
    uint32_t            componentSize;  ///< sizeof(CB_Component): CB steps through the array by it
    uint32_t            count;
    uint32_t            status;         ///< written by CB during the call: CB_ComponentsStatus
    uint32_t            readVersion;    ///< written by CB: the version it reads, so a plugin can fall back
    char                detail[256];    ///< written by CB: why, when not taken
} CB_ComponentsMessage;                 ///< x64: 288 bytes, no padding

#ifdef __cplusplus
static_assert(sizeof(CB_Component) == 56 && offsetof(CB_Component, value) == 36 && offsetof(CB_Component, reserved1) == 52,
              "CB_Component layout");
static_assert(sizeof(CB_ComponentsMessage) == 288 && offsetof(CB_ComponentsMessage, status) == 24 &&
                  offsetof(CB_ComponentsMessage, readVersion) == 28 && offsetof(CB_ComponentsMessage, detail) == 32,
              "CB_ComponentsMessage layout");
#endif
