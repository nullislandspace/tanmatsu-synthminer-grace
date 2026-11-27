# Implementation plan: coprocessor pathfinding (ESP32-P4 LP core)

Living document. It records what was researched, what was decided, what is
built, what is measured, and what still needs a badge. Started 2026-11-05.

Branch: `ulp`, in four repositories at once — this feature does not fit inside
one of them:

| Repository | What lives there on `ulp` |
|---|---|
| `tanmatsu-graceloader` | the LP-core driver and the 13 exported `graceloader_ulp_*` APIs |
| `tanmatsu-template-grace` | `include/graceloader_ulp.h`, the ABI both sides compile |
| `tanmatsu-synthminer-grace` | the ULP program, the search, the game side that uses it |
| `virtual-tanmatsu-graceloader` | the same mailbox and the same search, answered on a PC |

---

## Part U-1 — The research, and the answers that shaped the design

Asked before anything was written, against
`docs.espressif.com/projects/esp-idf/en/stable/esp32p4/api-reference/system/ulp-lp-core.html`
and ESP-IDF 6.0.2's own `components/ulp`.

**Can the ULP run in parallel to the normal cores?** Yes, and this is the whole
point. On the P4 the "ULP" in question is the **LP core**: a third *physical*
core in the same CPU cluster — RV32IMAC, no FPU, no FreeRTOS, no allocator. It
is not a thread the game schedules and not a peripheral the game emulates. It
sits in `wfi` costing almost nothing until the HP core raises an interrupt at
it, runs, writes its answer into LPRAM, and goes back to sleep. A search
happening there is concurrent with both HP cores by construction.

**Could the firmware be loaded dynamically from the SD card by graceloader?**
Yes. `ulp_lp_core_load_binary(image, len)` takes an opaque buffer and a length;
nothing about a ULP program has to be known when graceloader is built. So the
blob is an ordinary file in the app's own directory, exactly like a texture or
a music file, and the loader reads it at app startup. Two consequences that
mattered:

- **One resident blob.** The reserve is a single slice of LPRAM and loading a
  binary overwrites it. graceloader owns that slice, so an app may *load* a
  program but must not be able to *replace another app's* behind the loader's
  back. This is why IDF's own `ulp_lp_core_*` calls are deliberately **not**
  in the export table (see `tools/update-template.sh`).
- **The blob is not app.so.** It is a different CPU, a different libc
  (picolibc), a different linker script, and it is linked at absolute
  addresses. It cannot be a section of the ELF the launcher maps.

**How much RAM does it have?** The P4 has **32 KiB of LPRAM** in total
(`SOC_LP_RAM_LOW 0x50108000` … `SOC_LP_RAM_HIGH 0x50110000`, and the same
32 KiB is what `SOC_RTC_DRAM_*` names — LP RAM *is* the RTC DRAM on this chip).
That 32 KiB is shared with IDF's own RTC reservations and `lp_ram_seg`. What a
ULP program gets is `CONFIG_ULP_COPROC_RESERVE_MEM`, which this project sets to
**16384 bytes**. See Part U-5 for how those 16 KiB are spent.

**Would using it reduce what the normal cores have?** Only in three places, and
all three are cheap:

1. **16 KiB of LPRAM leaves `lp_ram_seg`.** This is the only real subtraction,
   and on this configuration it subtracts nothing that was being used: the
   graceloader config already refuses LP RAM as a heap
   (`CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP=n`, for the cache reason in
   Part U-2) and only a few hundred bytes of the non-reserved LPRAM are in use.
   The rest was dead space.
2. **A transient PSRAM staging buffer** in `graceloader_ulp_load_file()` —
   16 KiB, freed as soon as the copy into LPRAM is done.
3. **~12 KiB of app statics** in SynthMiner (the route table), in **PSRAM** —
   app.so's `.bss` is allocated `MALLOC_CAP_SPIRAM` by kbelfx, so this never
   touches internal SRAM either.

What it costs the HP cores in *time* is: filling a 512-byte map, one store to
publish a request, one load to poll for an answer. The search itself costs them
nothing at all.

**How much extra internal memory would graceloader spend?** `main/ulp.c` adds
one static state struct (~48 bytes of internal DRAM), the 16 KiB LPRAM reserve,
and the transient PSRAM buffer above. No per-app allocation, no queue, no task.

**And the questions that decided the shape.** These are the user's, in the order
they were asked, because the design is mostly them:

- The CH32V203 I2C coprocessor is **off limits**. This is the P4's own LP core
  or nothing.
- Re-solving every tick is not needed: a mob walks its current route and asks
  again when it passes the first waypoint. Continuous motion, one search per
  leg.
- The algorithm should prefer land, cross water only when there is no other
  way, and avoid perilous drops; the game marks hazards (fence, gate, lava,
  cactus) the same way it marks a wall.
- Aggro is 16 blocks, but a 16³ window is 4096 cells — eight times the map, a
  search that would take a tenth of a second on a 17.5 MHz core, and a heap
  that would have to be bounded by hand. **A full A\* is not needed at aggro
  range**; the close-quarters case is what needs a route at all.
- **8×8×8 it is.** 512 cells, 512 bytes of map, milliseconds.
- **No HP SRAM.** Internal RAM is the scarce resource; every working byte of
  the search lives in LP RAM, and everything the game keeps lives in PSRAM.
  "DRAM" in the earlier exchange means **external PSRAM**, and PSRAM is fine
  for the HP side.

---

## Part U-2 — The hardware, as IDF 6.0.2 actually describes it

| Fact | Value | Where it comes from |
|---|---|---|
| LP core ISA | RV32IMAC, **no FPU** | `esp32p4` target; the blob compiles with `-march=rv32imac` |
| LP core clock | RC_FAST, ≈ **17.5 MHz** | `SOC_CLK_RC_FAST_FREQ_APPROX` |
| LP RAM | 32 KiB, `0x50108000…0x50110000` | `soc/soc.h` |
| Reserved for the ULP | 16384 B, `0x50108200…0x5010c200` | `CONFIG_ULP_COPROC_RESERVE_MEM` |
| IDF's own LP↔HP shared block | 16 B at the very top | `CONFIG_ULP_SHARED_MEM=0x10`, a hidden Kconfig — **do not bump** |
| PSRAM / flash from the LP core | **not reachable at all** | the LP core has no MSPI access; a `malloc` there is not slow, it does not exist |
| Cache coherency | **not a problem** | LPRAM is outside every cacheable range on the P4, so no `esp_cache_msync()` is needed; a compiler barrier is enough |
| Wakeup HP → LP | software interrupt (`ulp_lp_core_sw_intr_to_lp_trigger`) arriving as a PMU interrupt | `ulp_lp_core_interrupts.h` |
| Wakeup LP → HP | none used | the game polls once per tick anyway; an interrupt in that direction would buy nothing |

Two things IDF **6.1** has and 6.0.2 does not, checked so that nobody reaches
for them: `ULP_COPROC_RUN_FROM_HP_MEM`, `ULP_COPROC_RESERVE_HP_MEM_BYTES`,
`ULP_LP_CORE_MEMPROT`. Nothing here depends on them.

The cache point deserves the emphasis it got in the code comments: on the P4 the
usual IDF habit of `esp_cache_msync()`-ing a shared buffer is not needed for
LPRAM, because LPRAM is not in the data cache's address window. What *is*
needed is compiler ordering — the HP side must not let the store that publishes
`res_seq` be reordered before the stores that fill in the answer, and vice
versa on the LP side. Both sides use `__atomic_signal_fence(__ATOMIC_SEQ_CST)`
for exactly that, and nothing more.

---

## Part U-3 — Decisions

Numbered `D-ULP-nn` because `synthminer.md` owns `D-01…D-1xx` and these are a
different feature's log.

- **D-ULP-01** — The coprocessor is the P4 LP core. The CH32V203 is off limits.
- **D-ULP-02** — Window is **8×8×8** (`GRACELOADER_ULP_PATH_SIDE 8`), centred on
  the creature horizontally, clamped into the world vertically. 16³ was
  measured and rejected (Part U-1).
- **D-ULP-03** — **Every working byte of the search is in LP RAM.** No HP
  internal SRAM, at all. HP-side statics go to PSRAM.
- **D-ULP-04** — The ULP program is a **file in the app directory**
  (`ulp/pathfind.bin`), listed in `metadata.json`, built by the app's own
  Makefile, loaded at app startup. Not embedded in app.so.
- **D-ULP-05** — The blob is **loaded once** at startup and **started/stopped
  with the game loop**: running in the title screen, a menu, a loading screen or
  the free camera is a bug, not an optimisation.
- **D-ULP-06** — **One request in flight, one creature served per tick.** A
  search is milliseconds and a tick is 50 ms; more concurrency than that is a
  queue nobody can debug.
- **D-ULP-07** — A creature asks **once per leg**: it re-asks when it has walked
  onto the first waypoint of the route it was given, not on a timer.
- **D-ULP-08** — Water is a **cost, not a wall**, for every creature; the price
  is what makes "cross water only if there is no other way" an outcome of the
  search rather than a rule somebody checks. Drops are a cost too, and are
  refused outright for passive animals.
- **D-ULP-09** — Hazards are marked **BLOCKED in the map**, not avoided after
  the fact: fence, closed gate, lava, cactus. An open gate is air.
- **D-ULP-10** — A route is worth searching only for the intents that are
  walking somewhere **on purpose**: `MOB_HUNT`, `MOB_SEEK` (a fed animal going
  to its partner), `MOB_FOLLOW` (a heeling dog, an animal following the food in
  your hand). Wandering, fleeing and standing are not.
- **D-ULP-11** — The search is compiled from **one source** that three things
  build: the LP core binary, the host check, and the emulator's shim. "The
  emulator agrees with the badge" is a property of the build, not a habit.
- **D-ULP-12** — `CONFIG_ULP_COPROC_RESERVE_MEM` is **part of the app ABI**.
  An app's blob is linked at fixed addresses inside that slice; changing the
  number invalidates every app's blob. It is written down in the graceloader
  config comment for that reason.

---

## Part U-4 — Architecture: four places, one seam

```
SynthMiner app.so (HP cores)                 ULP program (LP core)
------------------------------------         -------------------------
main/main.c                                  ulp/ulp_main.c
  pathfind_boot()      once, at on_init       wait for a wakeup
  pathfind_set_active()every frame            search it
  pathfind_update()    once per tick          publish, sleep
        |
main/game/pathfind.c                          main/game/pathfind_core.c
  samples the world                            A*, 512 cells, integers only
  fills the mailbox                            no world, no heap, no float
  hands waypoints to mobs                      no graceloader, no engine
        |                                            |
        +------------ the mailbox (1 KiB in LPRAM) -+

graceloader (main/ulp.c)  owns the reserve, loads the blob, wakes the core
virtual graceloader       answers the same 13 calls, and runs the same search
```

The seam is the mailbox and nothing else. `pathfind.c` does not know how the
route is found; `pathfind_core.c` does not know what a chunk, a fence or a cow
is. That is what lets the same search run on a 17.5 MHz core with no world.

| File | Repo | Role |
|---|---|---|
| `main/graceloader_ulp.h` | graceloader | the ABI: mailbox layout + the 13 APIs |
| `main/ulp.c` | graceloader | the driver: load, start, submit, poll, stats |
| `include/graceloader_ulp.h` | template | the same file, vendored to every app |
| `ulp/ulp_main.c` | SynthMiner | the LP core's `main()`: the loop |
| `ulp/ld/lp_core_riscv_mbox.ld` | SynthMiner | places the blob and the mailbox in LPRAM |
| `main/game/pathfind_core.c/.h` | SynthMiner | the search, built by three things |
| `main/game/pathfind.c/.h` | SynthMiner | the game side: sampling, submitting, waypoints |
| `tools/build_ulp.sh` | SynthMiner | the bare-metal build |
| `tools/pathfindcheck.c` | SynthMiner | the host proof that the search is right |
| `src/shims/ulp_shim.c` | virtual graceloader | the same 13 calls, on a PC |
| `src/shims/ulp/pathfind_core.c` | virtual graceloader | a byte-identical copy of the search |

`main/game/mob.c` is on the pure side of this: it holds *one* waypoint per
creature (`route_x/route_z/route_y/route_left/route_reached`) and nothing else.
It never sees a mailbox, never searches, and never re-solves. `pathfind.c` owns
the rest of the route. That split exists because `mob.c` is in the host-check
set (`tools/hostpurity.sh` bans `graceloader.h` in it) and because a creature
walking to the next cell has no business holding eight of them.

---

## Part U-5 — The mailbox and the LPRAM budget

### The 16 KiB reserve, as the linker actually lays it out

Measured from `build/ulp/pathfind.elf` after `make ulp`:

| Region | Address | Size |
|---|---|---|
| exception/interrupt vectors | `0x50108200` | 128 B |
| `.text` | `0x50108280` | 2 996 B |
| `.srodata` (neighbour tables) | `0x50108bb4` | 34 B |
| `.bss` (the search's arrays) | `0x50108e5c` | 6 180 B |
| **stack** (`__stack_top` = mailbox) | `0x5010a680…0x5010bdf0` | **6 000 B** |
| **the mailbox** `.ulp_mbox` | `0x5010bdf0` | 1 024 B |
| IDF's LP↔HP shared block | `0x5010c1f0` | 16 B |
| | | **16 384 B** |

The linker script asserts `. <= __stack_top`, so a search that grows its arrays
fails the link instead of quietly eating the stack. That assertion is the
reason the reserve size can be trusted rather than watched.

`pathfind_core_solve` is 1 472 bytes of RV32 (`0x5c0`), i.e. the search is a
little over a third of the code in the blob; the rest is IDF's LP startup,
vector, interrupt, UART and shared-memory support, compiled in by hand because
the LP core has no OS to link against.

### The mailbox (1 024 B)

| Struct | Size | Direction |
|---|---|---|
| `graceloader_ulp_ctl_t` | 32 B | LP → HP: `magic`, `version`, `solves`, `errors`, `wakeups`, `last_exception`, `boot_cycles`, `busy` |
| `graceloader_ulp_path_req_t` | 548 B | HP → LP: sequence, kind, start, goal, flags, **both cost tables**, `max_expansions`, `occ[512]`, `base_mask[8]` |
| `graceloader_ulp_path_res_t` | 44 B | LP → HP: sequence, status, up to 8 waypoints, `expansions`, `generated`, `path_cost`, `cycles` |
| `spare[]` | 400 B | unused headroom |

`GRACELOADER_ULP_MBOX_BYTES` is 1024 and the struct is `static_assert`-checked
against it in the header.

**The map is 2 bits per block, packed into 512 bytes** — `occ[i]` is one byte
per cell rather than a bitfield, because unpacking on a 17.5 MHz core with no
FPU is not worth 384 bytes of LPRAM. (The original 2-bits-per-block sketch from
the design conversation became a byte per cell for exactly that reason; the
*window* is what the user chose, not the packing.)

**Why the cost tables travel in the request.** The search has four materials and
six step types and no idea what a cactus is. Every judgement about the world is
made once, in `pathfind.c::classify()`, into numbers. That keeps the LP core
ignorant of block ids, which is what lets the same search serve a zombie, a cow
and a dog with three different ideas about water and falling.

**Why there is no `floor_h[]` in the request.** An earlier draft carried the
"which cell in this column can a creature stand in" answer from the game. That
duplicated a rule across a core boundary — `mob.c`'s standability test and a
second copy in `pathfind.c` — and two copies of a rule drift. The search now
computes it itself (`snap_to_floor()`: scan the column down first, then up;
eight lookups, twice per request) and the game only fills `occ[]` and
`base_mask[]`.

### The protocol

```
HP: mbox->req = <map, costs, goal>            (plain stores)
HP: mbox->ctl.busy = 1; ulp_lp_core_sw_intr_to_lp_trigger()
LP: wakes from wfi, sees req.req_seq != res.res_seq, searches
LP: writes res.*, stamps res.cycles from mcycle
LP: fence; res.res_seq = req.req_seq          (this store IS the answer)
LP: ctl.solves++, ctl.busy = 0, back to wfi
HP: polls res.res_seq == req.req_seq, once per tick
```

`res_seq` is the only handshake. `0` is not a valid sequence number on either
side, which is what makes "nothing outstanding" representable without a flag.
`path_abort()` exists so that pausing the game can drop a search in flight
rather than let it publish an answer into a mailbox the next world will read.

`pathfind_core_solve()` clears `res_seq` on the way in and
`pathfind_core_publish()` is the only thing that sets it. Splitting those two
is not tidiness: anything written *after* `res_seq` — the cycle count, for
instance — is something the HP core may never see.

---

## Part U-6 — The search

`main/game/pathfind_core.c`, ~520 lines, integers only, no allocation.

**A\* with a binary min-heap that actually decrease-keys.** Each cell has a
slot in the heap (`s_heap_pos[i]`, `-1` = not in it) and pushing a cell already
in the heap moves it up instead of adding a duplicate. The earlier lazy-deletion
version pushed unboundedly — 2 147 pushes in a 256-cell search against a
1 024-entry array, which silently `return`ed when full and silently produced a
wrong answer. `HEAP_MAX == CELLS == 512` is now a bound that is *true*, not a
number that hopes.

**Neighbourhood.** 8 horizontal directions × 5 vertical offsets
(`dy ∈ {-3,-2,-1,0,1}`) = 40 candidate moves, mapped onto six named step types:

| Step | dy | Meaning |
|---|---|---|
| `DROP3` | −3 | falls off a ledge (3 cells down into the window) |
| `DOWN2` | −2 | steps down two |
| `DOWN1` | −1 | steps down one |
| `FLAT` | 0 | same level |
| `UP1` | +1 | steps up one — the only climb anything can do |
| `UP2` | +2 | **impassable for every kind**: a mob cannot climb a two-block step, so a route over one is a lie |

`UP2` being impassable is not a tuning choice; it is the difference between a
route a body can walk and a route the search invented.

**Enterability.** A cell is enterable when it is walkable *and* (it is water or
it has a floor). Water is floatable, so a deep lake stays crossable rather than
turning into a basin-shaped wall. `has_floor()` reads the cell below, or
`base_mask` for the bottom layer — the floor under the window is outside it, and
`base_mask[8]` is how the game says "there is ground down there" without
widening the window.

**Heuristic.** Chebyshev distance × the cheapest step in the cost tables. Every
move changes each axis by at most one, so it never overstates what is left,
which is the whole admissibility requirement. `|dx| + |dz|` would overstate it,
because a diagonal step covers both axes for the price of one step. Without the
heuristic this is Dijkstra and it looks at everything.

**Bounds.** `PATHFIND_CORE_MAX_EXPANSIONS 512`, and the request carries
`max_expansions` so the game can ask for less. Hitting it answers
`GRACELOADER_ULP_PATH_LIMIT`, not a hang and not a wrong path.

**Validation.** `side != 8`, a start or goal outside the window, or a cost table
with nothing passable in it answer `BAD_REQUEST` rather than reading outside the
arrays. (Without the index check, an out-of-range coordinate wraps through
`GRACELOADER_ULP_PATH_IDX` and the search reads a different cell than the one
it means.)

**Waypoints.** Up to 8, nearest end first, as window-local cells; `pathfind.c`
turns them into world coordinates using the window it remembered, at **cell
centres** — a waypoint at the middle of a cell is a place a body walks to, a
waypoint at its corner is a place it catches on.

### Measured, on the host (`make pathfindcheck`)

| Case | Result |
|---|---|
| publish ordering | the reply is invisible until `publish()` |
| flat room | 5 cells, cost 5, nearest end first |
| start/goal snapping | a start in mid-air resolves to its column's floor |
| `base_mask` | a route along the bottom layer, whose floor is outside the window |
| walls | one block climbable (cost 8), two blocks not (route goes around) |
| fence | not solid to the renderer, a wall to the search |
| chasm | air over nothing is not a straight line |
| water | zombie: 5 waypoints, 2 water cells, cost 7 — cow: 8 waypoints, **0** water cells, cost 11 |
| limits | the search stops when told to |
| worst case | a full lake plus a wall across the window: **256 expansions, 2 147 generated**, `NOT_FOUND` |

The worst case is the number that matters for timing: 256 expansions is the
whole window closed, and at ~300 instructions per expansion on a 17.5 MHz core
that is a handful of milliseconds — against a 50 ms tick.

---

## Part U-7 — The game side

### Who asks

`pathfind_update(&s_player.body, now)` runs **once per tick, immediately before
`mob_tick()`** — the waypoints are what the creatures are about to walk on, and
asking afterwards would make every route one tick stale and every creature
start each route standing still. It never blocks: it only looks at whether an
answer arrived.

Per tick, in this order:

1. drop routes that are no longer this creature's, or whose goal moved, or that
   expired;
2. hand the creature the next waypoint of the route it is walking;
3. take the answer for the request in flight and put its waypoints on the
   creature that asked;
4. give the next creature that needs a route to the coprocessor — **one per
   tick**, chosen by a rotating cursor so a herd takes turns.

A creature is only asked for when: its intent is `MOB_HUNT` / `MOB_SEEK` /
`MOB_FOLLOW` (D-ULP-10), it is not already within arrival distance of its goal
(`MOB_ATTACK_RANGE` for hostile, `MOB_FOLLOW_STANDOFF` for a heeling dog,
`MOB_BREED_RANGE` for an animal in love), it has no route, and its cooldown has
expired.

**Non-hostile mobs are in this on purpose.** A cow walking to the partner it was
fed with, and an animal following the food in your hand, are exactly the
"walking somewhere on purpose" case; the same three cost tables and the same
search serve them. A cow *wandering* is not, and does not get a solve.

### The three cost tables (`pathfind.c::k_costs`)

| Kind | AIR | SOLID | WATER | BLOCKED | FLAT | DOWN1 | DOWN2 | UP1 | UP2 | DROP | Flags |
|---|---|---|---|---|---|---|---|---|---|---|---|
| hostile (zombie, skeleton, spider) | 1 | ∞ | 2 | ∞ | 0 | 1 | 2 | 3 | ∞ | 6 | water, drop |
| passive (cow, pig, sheep, chicken) | 1 | ∞ | **20** | ∞ | 0 | 1 | 2 | 4 | ∞ | **∞** | water |
| follower (tamed dog) | 1 | ∞ | 6 | ∞ | 0 | 1 | 2 | 3 | ∞ | 8 | water, drop |

These are mob.c's existing rules about caution written as numbers instead of as
a branch: a dog at heel follows you into a lake, a zombie wades but does not
prefer to, a cow will not walk off a ledge. The `pathfindcheck` water case is
the proof that the *preference* works: the cow takes a longer route (cost 11, 8
waypoints) to stay out of the water the zombie walks straight through (cost 7).

### What the game remembers

`route_t s_route[MOB_MAX]` — 128 routes × 8 waypoints ≈ **11.8 KiB, in PSRAM**
(app.so's `.bss` is `MALLOC_CAP_SPIRAM`), plus a 128-byte cooldown array.
Nothing here is in internal SRAM (D-ULP-03).

Two safety valves, both measured against how long a route actually takes:
`ROUTE_TTL_TICKS 120` (six seconds — longer than any 8-waypoint route takes to
walk, shorter than the time it takes to notice a mob pressed against a door)
and `PATHFIND_RETRY_TICKS 20` (one second — long enough that a mob stuck behind
a wall is not spending every solve in the world failing to reach the same
place, short enough that a door that opens is used).

### The window

Centred on the creature horizontally, clamped vertically into `0…CH_H-8`.
Horizontally it does not need clamping: sampling a non-resident chunk returns
`BLK_BARRIER` (solid, D-14), so the search sees a wall at the edge of the
loaded world and routes around it — the same rule `mob.c` already enforces by
refusing to let a creature leave the resident ring.

Vertically it cannot be centred: a creature on the sea floor at y=3 would get a
window starting at y=−1. The bottom is clamped and the creature stays inside
the window, which is all the search needs.

---

## Part U-8 — Lifecycle: loaded once, running only while the game runs

`pathfind_boot()` runs at the end of `on_init`: it loads the blob from
`<install>/ulp/pathfind.bin` and reports. **Loaded, not started.** Copying
16 KiB into LPRAM is not something to redo every time the player unpauses;
waking the core is.

`pathfind_set_active()` is called once per frame from `on_update()` with one
rule and no exceptions:

```c
pathfind_set_active(s_app == APP_PLAY && s_cam_mode == CAM_PLAYER && !menu_active());
```

Asked in one place rather than at each of the places the game changes state, so
there is one rule instead of five chances to forget one. It is a no-op when the
answer has not changed.

Going inactive aborts the request in flight, stops the core, and clears every
route — because a coprocessor solving routes for a paused world is a
coprocessor writing waypoints nobody will read, into a mailbox the next world
will then misread. `start_loading()` calls `pathfind_set_active(false)` first
thing for the same reason.

**Nothing here is fatal.** No blob on the card, a graceloader built without an
LP core, or a blob built against a different reserve size all leave the game
running exactly as it did before pathfinding existed, with the reason on the
log. `GRACELOADER_ULP_AVAILABLE` is 0 in that case and the whole feature is a
few no-op function calls.

---

## Part U-9 — Build and packaging

`make build` in SynthMiner is `check ulp`: the blob is built as part of a
normal build, and `make check` runs `pathfindcheck` alongside the existing host
checks.

`tools/build_ulp.sh` is not CMake. CMake has no way to express "half of these
sources are for the other CPU", and the LP core has no OS to link against, so
the pieces of IDF's `ulp` component it needs (startup, vectors, interrupts,
shared memory, LP timer, UART) are compiled in by hand.

**The three numbers that have to agree**, read out of the tree rather than
written down:

1. `CONFIG_ULP_COPROC_RESERVE_MEM` — taken from `include/sdkconfig.h`, which is
   already the copy of graceloader's config app.so compiles against. The linker
   script places the mailbox at `base + reserve − shared − mailbox bytes`;
   `graceloader_ulp_mailbox()` computes the same address from the same numbers.
   Different numbers, two mailboxes, a game talking to RAM the coprocessor is
   not looking at.
2. `GRACELOADER_ULP_MBOX_BYTES` — read out of `include/graceloader_ulp.h` and
   passed to the linker as `-D`.
3. `main/graceloader_ulp.h` (graceloader) ≡ `include/graceloader_ulp.h` (app) —
   copied by `tools/update-template.sh`, and the *same file* is handed to the
   ULP build, so the mailbox layout cannot drift between the two sides of it.

Packaging:

- `metadata/metadata.json` lists `ulp/pathfind.bin` as an asset
  (`tools/make_metadata.py`, `FIXED = ("app.so", "ulp/pathfind.bin")`).
- `make install` mkdirs `<install>/ulp` and uploads the blob; `make push` does
  too, and does it **before** app.so, because a new app.so paired with the blob
  from before it changed is a card where the two halves disagree.
- `make apprepo` copies the blob into the app repository's package directory.
- The emulator's `tools/stage-app.py` reads `metadata.json` and already handles
  subdirectory assets, so the blob lands on the virtual card automatically.

---

## Part U-10 — graceloader's API surface

13 exported calls (`main/symbol_export/all`, `main/exported_symbols.cmake`,
`components/kbelf/src/kbelf_lib_all.c`), all reachable from an app:

| Call | Notes |
|---|---|
| `graceloader_ulp_load_file(path)` | the app-facing one: reads a blob off the card into PSRAM, hands it to IDF |
| `graceloader_ulp_load_binary(image, len)` | same, from memory; refuses `len > reserve` with `ESP_ERR_INVALID_SIZE` |
| `graceloader_ulp_start(timeout_ms)` | the only call that blocks: waits for the blob to write its ABI magic, default 500 ms |
| `graceloader_ulp_stop()` | |
| `graceloader_ulp_is_running()` / `is_loaded()` | |
| `graceloader_ulp_reserve_bytes()` | so an app can check its blob against this loader's config |
| `graceloader_ulp_mailbox()` | the LPRAM address, for an app that wants the raw mailbox |
| `graceloader_ulp_path_request()` | pointer to the request slot, or NULL |
| `graceloader_ulp_path_submit()` | publish + wake; `ESP_ERR_INVALID_STATE` if one is already in flight |
| `graceloader_ulp_path_poll(out)` | 1 when the answer for the outstanding request has arrived |
| `graceloader_ulp_path_abort()` | give up on the request in flight |
| `graceloader_ulp_get_stats(out)` | both sides' counters |

IDF's own `ulp_lp_core_*` calls are **not** exported, on purpose
(`tools/update-template.sh` says so in a comment): the loader owns the one
resident blob, and an app calling `ulp_lp_core_load_binary()` itself would
replace another app's behind the loader's back.

`make sync-template` ran clean: 4 580 exported symbols, `include/graceloader_ulp.h`
copied into the template, `fakelib/liball.so` and `include/sdkconfig.h`
regenerated, and SynthMiner re-vendored from the template. `make symcheck` in
SynthMiner confirms every undefined symbol in `app.so` is one graceloader
exports.

---

## Part U-11 — Verification

There is no badge in front of anybody right now, so this is what "verified"
means here, and where it stops meaning it.

**On the host, no hardware:**

- `make pathfindcheck` — the search itself, byte-identical to the blob's,
  against ten hand-built worlds. All pass (Part U-6).
- `make hostpurity` — `mob.c` and the search stay free of graceloader, the
  engine and IDF headers, which is what keeps them host-buildable.
- `make check` runs both, plus the existing language/metadata/texture/mesh/world
  checks. SynthMiner's `make build` exits 0.

**On the emulator (`virtual-tanmatsu-graceloader`, branch `ulp`):**

- `src/shims/ulp_shim.c` answers all 13 calls, and `src/shims/ulp/pathfind_core.c`
  is a copy of the app's search, so an app running there exercises the real
  ABI, the real struct layout, the real request/answer sequence and the real
  algorithm.
- `make ulp-check` (`tools/check-vendored.sh`) diffs the vendored copies against
  the app's and the template's originals, and diffs the ULP symbols in
  `src/shims/trap_list.h` against what graceloader actually exports — in both
  directions. A stale copy fails the build instead of quietly returning a route
  the badge would not.
- Verified end to end on the virtual card: the app boots, finds
  `/sd/apps/at.cavac.synthminer/ulp/pathfind.bin`, loads 16 384 bytes into a
  16 384 byte reserve, and prints the bring-up report.

**What the emulator does *not* simulate, said out loud rather than hidden:**
there is no third core and no second clock, so a search happens at `submit()`
instead of a few milliseconds later. Everything the app can observe — the order
of submit and poll, the sequence numbers, the status codes, the counters, the
one-request-in-flight rule — is the same; only the latency differs, and the
app's poll-every-tick loop is written so a fast answer and a slow one look the
same from here. `res.cycles` is the one number that cannot be honest: it is an
estimate derived from the blob's own instruction count (1 472 bytes of RV32 for
the solve, ~300 instructions per expansion, ~4 000 per request) and it is
printed as an estimate.

**What still needs a badge, and nobody should pretend otherwise:**

- real `res.cycles`, and therefore real per-search latency;
- the LP core's actual wakeup latency from `wfi`;
- whether `ulp_lp_core_sw_intr_to_lp_trigger()` and the PMU handler behave as
  the blob assumes on silicon;
- the app reaching real play mode with mobs in it. The emulator drives the app
  through the debug console, and the only devtest scene that runs the world's
  simulation is `replay`, which needs a recorded `.smr` the repository does not
  carry. Every other test scene is a scripted camera, and a scripted camera is
  deliberately not a running world — so the ULP is loaded and reported on, but
  no search is submitted there yet.

That last one is the honest gap, and Part U-13 is about closing it.

---

## Part U-12 — Memory and time budget

**LP RAM (the 16 KiB reserve):** 9.2 KiB of blob (2 996 text + 34 rodata +
6 180 bss), 1 KiB mailbox, 6 000 B of stack headroom, 128 B of vectors. The
search's own arrays are the 6 180 B of `.bss`: `s_g`/`s_came` (1 KiB each),
`s_closed` (512 B), `s_heap_f`/`s_heap_i` (1 KiB each), `s_heap_pos` (1 KiB),
`s_hmask` (512 B), plus the folded cost tables.

**HP side:** ~11.8 KiB of PSRAM statics in the app, a 548-byte request and a
44-byte answer written into LPRAM per search, and a 16 KiB PSRAM buffer that
exists only while the blob is being loaded. **Zero bytes of internal SRAM**
(D-ULP-03).

**Per tick, HP cost:** one poll (a load), at most one 512-cell world sample and
548-byte map write, and at most one submit (a store plus an interrupt). At one
request per tick, a herd of 128 animals is served in 128 ticks — 6.4 seconds —
and a creature that is already walking costs nothing at all.

**Per search, LP cost:** 8–256 expansions, i.e. roughly 0.15 ms to ~5 ms at
17.5 MHz, on a core that is in `wfi` the rest of the time.

---

## Part U-13 — Status and what is left

| Item | Status |
|---|---|
| `ulp` branch in all four repos | done |
| graceloader LP-core driver + 13 exported APIs | done |
| `make sync-template` → template `include/graceloader_ulp.h` | done |
| ABI header vendored into SynthMiner and the emulator | done |
| `CONFIG_ULP_COPROC_*` in the graceloader config | done |
| The search (`pathfind_core.c`) | done, host-checked |
| The ULP program (`ulp_main.c`) + linker script | done, builds and links at 16 KiB |
| `make ulp` in the app Makefile, blob in `metadata.json` | done |
| `make install` / `push` / `apprepo` carry the blob | done |
| Loaded at app startup, started only while the game loop runs | done |
| Hostile mobs use A\* when hunting | done |
| Non-hostile mobs use A\* in `MOB_FOLLOW` / `MOB_SEEK` | done |
| Hazards (fence, closed gate, lava, cactus) marked BLOCKED | done |
| Waypoint-following in `mob.c`, re-ask on arrival | done |
| Debug counters on the log (`pathfind_report`) | done, every 200 ticks and on every state change |
| Emulator ULP support + drift check | done, builds; blob load verified |
| On-device run with mobs | **not done — no badge available** |
| A devtest scene that runs a real world (so the emulator can drive one) | **open** |
| Real `res.cycles` on silicon | **open** |

### Suggested next steps

1. **A `play` devtest scene.** Every existing scene is a scripted camera, which
   is correct for a renderer benchmark and useless for pathfinding. A scene that
   opens a scratch world and lets the simulation actually run — no scripted
   camera, mobs spawning, `pathfind_report` printing — would make
   `RUN perf scene=play secs=30` verify this feature on a badge *and* on the
   emulator, with no keyboard in front of either.
2. **First badge run.** `make install`, watch the `ULP [boot]` / `ULP [tick]`
   lines, and check `ctl.magic == 0x4c505547`, `ctl.solves > 0`, and
   `cycles / 17.5` against the millisecond budget in Part U-12.
3. **Then tune, with numbers.** The window (8³), `max_expansions`, the water
   prices and `PATHFIND_RETRY_TICKS` are all one-line changes; none of them
   should be changed before step 2 says what they currently cost.
