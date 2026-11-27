#pragma once
// =====================================================================
//  SynthMiner  --  the route finder, as the game uses it
// ---------------------------------------------------------------------
//  The HP side of the coprocessor pathfinding: sample an 8x8x8 window
//  around a creature, hand it to the LP core, and put the waypoints it
//  answers with onto that creature.
//
//  WHY THIS IS A SEPARATE FILE FROM game/pathfind_core.c. The search is
//  compiled for the LP core, which has no world, no allocator, no FPU
//  and no graceloader. This file is the opposite: it knows what a chunk
//  is, what a fence is, what a cow is, and it is the only place that
//  talks to graceloader_ulp_*. Nothing in the search reaches in here and
//  nothing in here reaches into the search -- the mailbox is the seam.
//
//  WHY THE GAME DOES NOT SEARCH THIS ITSELF. The P4's low power core is
//  a third physical core, asleep in wfi until asked, running at 17.5 MHz
//  in 32 KiB of its own RAM. A* over 512 cells costs it a few
//  milliseconds and costs the two HP cores nothing at all, which is the
//  difference between pathfinding that runs every tick for every animal
//  and pathfinding that runs when an animal actually needs a route. See
//  claudeplans/pathfinding.md.
//
//  NOT PURE (tools/hostpurity.sh). This one includes graceloader and the
//  world, so it is not in the host-check set; the search it drives is,
//  through game/pathfind_core.c and tools/pathfindcheck.c.
// =====================================================================

#include <stdbool.h>
#include <stdint.h>

#include "game/physics.h"

// Load the app's ULP program and start it. Called once, from on_init.
//
// The blob is an ordinary file in the app directory -- <install>/ulp/
// pathfind.bin, listed in metadata.json and built by `make ulp` --
// because the LP core is a different CPU with a different libc and a
// different linker script, and nothing about app.so can carry it.
//
// Never fatal. A card without the file, a graceloader built without an
// LP core, or a blob built against a different reserve size all leave
// the game running exactly as it did before pathfinding existed, with
// the reason on the log.
void pathfind_boot(void);

// The coprocessor runs while the game loop runs and not while the title
// screen or a menu does. Stopping it is not a power saving so much as a
// guarantee: a menu pauses the world, and a coprocessor solving routes
// for a paused world is a coprocessor writing waypoints nobody will
// read, into a mailbox the next world will then misread.
void pathfind_set_active(bool active);

// True when a blob is resident and the LP core answered its handshake.
bool pathfind_ready(void);

// One tick of the game loop, BEFORE mob_tick(): collect the answer to
// the request in flight, put its waypoints on the creature that asked,
// and give the next creature that needs a route to the coprocessor.
//
// Before, and not after, because the waypoints are what the creatures
// are about to walk on. Asking after the tick means every route is one
// tick stale and every creature starts each route standing still.
//
// Never blocks. A search takes the LP core milliseconds and this function
// only ever looks at whether an answer has arrived.
void pathfind_update(phys_body_t const* player, uint32_t now);

// The counters, on the log: what the LP core counted (solves, failures,
// wakeups, cycles) and what this file counted (submits, answers,
// timeouts). This is the debug channel for a coprocessor that has no
// console of its own.
void pathfind_report(char const* why);
