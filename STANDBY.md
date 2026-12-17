# On standby: fault containment (branch `fault-containment`)

Paused on 2026-12-17 while the work moved to
[doom-multiverse](https://github.com/Kodoque1/doom-multiverse) (the fork(2) version
of the same idea, on Chocolate Doom). This file is the state and the order, so a
fresh session can resume without re-deriving anything. Branch: `fault-containment`,
on top of `inset-wip`.

## What is on this branch

1. **`2744e17` No lost keys across a switch; screen walls under the sprites.**
   Interrupts are off from the first byte a switch saves to the last it loads, and
   the switch key's copy follows `mtx_keys_route`'s rule. Measured headless: 6/6
   and 8/8 switches with the key released (the old build: 4 for 6, key stuck).
   Screen walls are painted after the solid pass, before the masked one.
2. **`34f6c4a` article:** the 3D player's controls start from its state at load.
3. **`6a726b2` Fault containment.** A nested depth's fatal error or CPU exception
   (#DE, #UD, #GP, #PF, through DPMI exception handlers) no longer exits to DOS:
   - the host marks the depth finished and paints a crash screen into its own
     framebuffer, so the screen walls that showed it now show the crash;
   - the machine goes to the next depth in the ring;
   - about 3 s later the depth boots again from nothing (fresh engine image, zone,
     raw pool); a depth that keeps crashing waits twice as long each time and is
     left down after 4 in a row (`MTX_FAULT_MAX_STREAK`);
   - the root's own faults are unchanged (they still end the program).
   - `K` crashes the depth the viewer is in; `-mtxfault <depth> <frame> <e|u|z|g>`
     crashes one from the command line (e: fatal error, u: #UD, z: #DE, g: #GP).
   - `verify/` finds the checkout and DOSBox by itself (`MTX_ROOT` defaults to the
     checkout; `MTX_DOSBOX` or `dosbox` on PATH).

## Verified, and not

| | |
|---|---|
| Host test suite (`cd nested && make run`) | ALL PASS, 16 tests, including **[16] fault containment** (the scheduler side: a crashed depth leaves the ring, the turn passes on, the reboot countdown, the streak limit) |
| Builds | yes |
| **In DOSBox, inside a real DOOM2.EXE** | **never run.** No v1.9 DOOM2.EXE/DOOM2.WAD was available in the session |

Everything that needs the real executable is untested: the DPMI exception
handlers catching a fault in a depth, the crash screen showing in the walls, the
reboot, and keys 2744e17 fixed in a live run.

## To resume

You need **Doom 2 version 1.9**: `DOOM2.EXE` and `DOOM2.WAD` (not in the repo,
deliberately; see `verify/HANDOFF.md`, "What you must supply yourself").

```sh
cp <your>/DOOM2.EXE <your>/DOOM2.WAD verify/after/
cd nested && make run                       # host tests: expect ALL PASS
# then, in DOSBox Staging (verify/run.sh boots it headless and captures the window):
#   doom2 -file level0.wad -warp 1 -mtxfault 1 300 g
```

In this order:

1. **The ring still runs** with no fault: `verify/trial_levels3.sh` (its kill
   conditions are printed at the end).
2. **One injected fault per kind**, in depth 1 at frame 300: `e`, `u`, `z`, `g`.
   Expect in `MTX.LOG`: the fault, then about 3 s later `[MTX] REBOOT depth 1 at host frame …`.
   Expect on screen: depth 0's wall shows the crash screen, then depth 1 again.
3. **The streak limit:** a depth set to crash at every boot is left down after 4.
4. **`K` from the keyboard** while viewing depth 2, then switch away and back.
5. **Keys across switches** (2744e17): hold Right while pressing the switch key;
   the view must stop when Right is released.

Then merge into `inset-wip` (or open a PR) once 1-4 pass.

## Still open from before (unchanged)

See `nested/README.md`, "Still open", and `verify/NEXT.md`: frame rate of the
non-viewed depths (`doc/dev/HANDOFF.md`), switching every 4 frames whatever the
depth is doing, `TEMPORARY` probes in `engine/mtx_boot.c`, VESA not covered.
