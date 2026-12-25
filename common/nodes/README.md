# Graph nodes, written once

A node in this folder is one pair of source files with two hosts. The plugin compiles them against the CB SDK
(`lib/cb-sdk`) and runs them in the game. Behavior Kit fetches this repository, takes only this folder, compiles the
same files against its own Havok library, and runs them in live play. A fix here is a fix in both.

| File | What it is |
|---|---|
| `Fade.h/.cpp` | A node: the example to copy |
| `FadeCurve.h` | Its arithmetic, free of Havok, so `cb-tests` can test it |
| `Nodes.cpp` | The list of nodes, a line each. Both hosts register what it names |
| `Host.h` | What a node may ask of its host. Each host answers in its own `NodeHost.cpp` |
| `ClassBook`, `MemberKinds` | Builds each node's Havok class from HKY-SDK's schema, for both hosts |

## Moving a node here

1. **Agree with whoever owns the node.** From the move on, Behavior Kit's hand-written copy is gone too, so nobody
   writes a change twice.
2. **Move the class** to `namespace CB::nodes`, one `.h` and one `.cpp`. Give it `kClassName`, a finish constructor
   (`hkFinishLoadedObjectFlag`), a copy constructor that resets its runtime, `getClassType` through `host::ClassOf`,
   and `cloneNode`. Drop its `Finish`, `Cleanup`, `Vtable` and `Declare`: `BehaviorOf<T>()` makes them.
3. **Check the layout** with `HKY_LAYOUT_CHECK` and a `HKY_LAYOUT_FIELD` for each serialized member.
4. **Pull its arithmetic out** into a header that needs no Havok, and test that in `tools/cb-tests`.
5. **Add its line** to `Nodes.cpp` and its file to `CMakeLists.txt`.
6. **In Behavior Kit**, delete the hand-written node and its class-table line, and add a program like
   `tests/LiveFadeTests.cpp` that runs the node on Havok.
7. **Land this repository first**, then Behavior Kit with its pin raised.

## Rules

- **Only our own code.** This repository is public. Havok's headers are included by name; nothing of theirs is copied
  here, and nothing at all comes from Behavior Kit's Havok library.
- **A node includes** Havok, `hky/...`, the standard library and this folder. Never `PCH.h`, CommonLib, SKSE, a feature
  or `platform/`.
- **What a node remembers lives in the node**, after its serialized members, and each clone starts it fresh. Never in a
  table keyed by a node's or character's address: addresses are used again, and Behavior Kit runs several graphs.
- **A question goes into `Host.h` only when the two hosts must answer differently.** Actors, hooks and the game's
  settings are such questions. Graph variables, events and time come from `hkbContext`.
- **Outputs are written by the node** (`host::WriteBack`): Havok copies no member back to its variable for our classes.

## Where the two sets of Havok headers differ

Checked 2026-12-24, ignoring line endings. Everything else under `Source/` is the same. A node that needs one of these
settles the difference first: `hkbGeneratorOutput.h` (when a track counts as there), `hkbHandle.h` (`isValid` is missing
in the CB SDK), `hkbHandIkDriver.h`, `hkbHandIkDriverInfo.h`, `hkVector4Util.h`, `hkMemorySystem.h`, `hkpWorld.h`,
`hkpCompressedMeshShape.h`, `hkpSimpleContactConstraintInfo.h`.

The CB SDK also makes the exe's globals references (`HK_EXE_GLOBALS_BY_REFERENCE`). A node that reaches a Havok global
or singleton gets the game's in one host and Behavior Kit's in the other, which is what it wants.
