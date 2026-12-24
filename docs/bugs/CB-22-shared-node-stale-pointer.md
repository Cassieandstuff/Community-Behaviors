# CB-22: a character's pointer left in a shared behavior node crashes the next clone

**Status:** INVESTIGATING (fix landed, needs an in-game check)
**First seen:** 2026-12-16   **Area:** runtime (behavior graph)

## Symptom
Access violation at `SkyrimSE.exe+0A882E6` (`hkReferencedObject::addReference`, ID 57010, `cmp word ptr [rcx+8], 0`) on a
garbage pointer, while cloning the `hkbBlenderGenerator` "CraftingAlchemyBlendCamera" of `MT_Behavior.hkb`: the
`hkbBoneWeightArray` copy constructor, from the blender child's, from `hkbBehaviorGraph::getOrCreateNodeClone`. Once,
1 h 51 min into run 82 (crash log `D:\CB-tmp\handik-tracks\run82-crash.log`).

## Root cause
A vanilla bug that CB's clone path trips over. In 1.6.1170:
- The active-node walker (`ActiveNodeVisitor_Dispatch`, 0x140c28f30) runs a blender's bindings
  (`hkbBindable::copyVariablesToMembers`, 0x140ac1660) on nodes that `getNodeClone` returns as the shared template when
  the character has no clone yet. Its look-ahead (0x140c29fd0) returns raw child pointers, which are templates too.
- `copyBinding` (0x140b048e0) stores a POINTER variable's object in the member. The child's `m_boneWeights` is bound to
  the character property `WerewolfTransformCameraBlend_0`, whose array lives inside `defaultmale.hkx` or
  `defaultfemale.hkx` with memory size 0, so it is not reference counted.
- Both sexes share `mt_behavior.hkx`. When the character file that wrote the pointer is freed, the template holds freed
  memory, and the next clone of it reads that memory.

The swapped pointer, the binding and the write path are confirmed from the crash log, the cache file and the disassembly.
That the freed file was a character file (probably `defaultfemale.hkx`) is inferred.

Fix: `src/features/Engine Fixes/SharedNodeBindings.cpp` skips pointer bindings copied into a node that is not a clone in a
graph that clones. Other bindings still copy.

## Ruled out
- CB's blender, child and bone-weight copy constructors: they match vanilla.
- The template being unloaded: it was still loaded; only the array it pointed at was gone.

## Next
In game: the log names the shared nodes the fix protected. A long run with NPCs of both sexes, then an alchemy table and a
werewolf transformation, ends with no crash and correct cameras. Then this file leaves.
