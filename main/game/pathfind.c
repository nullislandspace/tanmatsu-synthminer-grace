// SPDX-License-Identifier: MIT
// =====================================================================
//  SynthMiner  --  the route finder, as the game uses it (see pathfind.h)
// ---------------------------------------------------------------------
//  THE SEAM. Everything on this side of it is ordinary game code: it knows
//  what a chunk is, what a fence is and which cow is in love. Everything on
//  the other side (game/pathfind_core.c, compiled into build/ulp/pathfind.bin)
//  is a search that knows nothing but a 512-cell map and two cost tables.
//  The mailbox is the only thing between them, which is what lets the same
//  search run on a 17.5 MHz core with no world, no allocator and no FPU.
//
//  WHAT ONE TICK DOES, in this order and no other:
//
//      1. drop routes that are no longer this creature's or no longer wanted;
//      2. hand the creature the next waypoint of the route it is walking;
//      3. take the answer the coprocessor sent for the request in flight;
//      4. give the next creature that needs a route to the coprocessor.
//
//  ONE REQUEST IN FLIGHT, and one creature served per tick. That is not a
//  limit the hardware imposes so much as the shape of the problem: a search
//  takes a few milliseconds on the LP core and a tick is fifty, so one
//  request a tick is already more route-finding than a herd of cows needs,
//  and it keeps the whole feature to one mailbox and one state machine
//  instead of a queue nobody can debug.
//
//  WHY A CREATURE ASKS ONCE AND WALKS. A route is eight waypoints long and a
//  creature re-asks when it has walked onto the first one. So a zombie
//  crossing a room is one search, not twenty a second, and the LP core is
//  asleep between them. That is the difference between pathfinding being
//  affordable on this hardware and being a luxury: the game pays nothing for
//  a creature that is already walking.
// =====================================================================

#include "game/pathfind.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"

#include "game/mob.h"
#include "game/pathfind_core.h"  // PATHFIND_CORE_MAX_EXPANSIONS: the cap the search is told to stop at
#include "graceloader.h"
#include "graceloader_ulp.h"
#include "world/blocks.h"
#include "world/chunk.h"

static const char* TAG = "pathfind";

// The blob, named the same way the textures and the music are: a file in the
// app directory, listed in metadata.json, uploaded by `make install`, staged
// by the emulator's stager. Not a byte array in app.so -- 16 KiB of a
// different CPU's code does not belong in the 1.2 MB the launcher maps.
#define ULP_BLOB_PATH "ulp/pathfind.bin"

#define SIDE   GRACELOADER_ULP_PATH_SIDE
#define CELLS  GRACELOADER_ULP_PATH_CELLS
#define COLUMNS GRACELOADER_ULP_PATH_COLUMNS
#define NODES  GRACELOADER_ULP_PATH_MAX_NODES

// The window is centred on the creature, so it reaches this many blocks in
// each horizontal direction. Four is the user's answer to "how far does a
// mob need to see": enough to get around a room, a fence line or a pond,
// and small enough that the map is 512 bytes and the search is milliseconds.
#define HALF (SIDE / 2)

// How long a creature waits before it asks again after a search came back
// with nothing. Twenty ticks is one second: short enough that a route that
// opens up (a door, a drained pond) is used, long enough that a mob stuck
// behind a wall is not spending every coprocessor solve in the world on
// failing to reach the same place.
#define PATHFIND_RETRY_TICKS 20

// How long a route stays valid whether or not the creature is making
// progress. Six seconds, which is longer than any eight-waypoint route takes
// to walk and shorter than the time it takes to notice a mob that has been
// pressed against a door for half a minute. When it expires the route is
// dropped and the creature asks again, which is also the escape hatch for a
// waypoint the body cannot actually step onto.
#define ROUTE_TTL_TICKS 120

// How often the counters get printed while the game is running. Two hundred
// ticks is ten seconds, which is about how long somebody will watch the
// console before concluding nothing is happening.
#define PATHFIND_REPORT_TICKS 200

// The LP core runs off RC_FAST (SOC_CLK_RC_FAST_FREQ_APPROX, 17.5 MHz). The
// blob reports cycles because dividing by a clock would need a soft float in
// a core that has no FPU; printing microseconds is this side's job.
#define LP_CORE_MHZ 17.5f

// --- Who asks, and what the search is allowed to do ---------------------
//
// THE THREE COST TABLES, one per graceloader_ulp_kind_t, and they are the
// game's existing rules about caution written down as numbers instead of as
// a branch in mob_tick. What mob.c already does -- a heeling dog will follow
// you into a lake, a zombie will wade but not swim, a cow will not walk off
// a ledge -- is what these tables say to the search, so the route a creature
// gets is the route it would have tried to walk by hand.
//
// Water is a COST and not a wall for everything: a mob that is already in a
// lake has to be able to find its way out, and a zombie on the far bank of a
// pond it could swim is a zombie that should swim. What differs is the price,
// which is what makes "cross the water only when there is no other way" an
// outcome of the search rather than a rule somebody checks.
typedef struct {
    uint8_t mat[4];    // indexed by graceloader_ulp_material_t
    uint8_t step[GRACELOADER_ULP_STEP_COUNT];
    uint8_t flags;
} cost_table_t;

static cost_table_t const k_costs[GRACELOADER_ULP_KIND_COUNT] = {
    // A hostile creature. Water is a mild inconvenience, a fall is something
    // it will do to reach you, and a two-block drop is the edge of what the
    // Deep Mine's ledges are made of. UP2 is impassable for everything: a
    // mob cannot climb a two-block step, so a route over one is a lie.
    [GRACELOADER_ULP_KIND_HOSTILE] = {
        .mat   = {1, GRACELOADER_ULP_COST_IMPASSABLE, 2, GRACELOADER_ULP_COST_IMPASSABLE},
        .step  = {0, 1, 2, 3, GRACELOADER_ULP_COST_IMPASSABLE, 6},
        .flags = GRACELOADER_ULP_FLAG_ALLOW_WATER | GRACELOADER_ULP_FLAG_ALLOW_DROP,
    },
    // A cow, a pig, a sheep. Water is a last resort and a drop is not on the
    // menu at all, which is the user's rule for animals: an animal that
    // wanders into a lake or off a cliff is an animal the player has to go
    // and fetch.
    [GRACELOADER_ULP_KIND_PASSIVE] = {
        .mat   = {1, GRACELOADER_ULP_COST_IMPASSABLE, 20, GRACELOADER_ULP_COST_IMPASSABLE},
        .step  = {0, 1, 2, 4, GRACELOADER_ULP_COST_IMPASSABLE, GRACELOADER_ULP_COST_IMPASSABLE},
        .flags = GRACELOADER_ULP_FLAG_ALLOW_WATER,
    },
    // A tamed dog at heel. It comes when called, through water and down a
    // ledge, because a pet that stops at a stream is a pet you have to carry.
    // More careful than a zombie about falling (8 rather than 6) and less
    // careful than a cow about water.
    [GRACELOADER_ULP_KIND_FOLLOWER] = {
        .mat   = {1, GRACELOADER_ULP_COST_IMPASSABLE, 6, GRACELOADER_ULP_COST_IMPASSABLE},
        .step  = {0, 1, 2, 3, GRACELOADER_ULP_COST_IMPASSABLE, 8},
        .flags = GRACELOADER_ULP_FLAG_ALLOW_WATER | GRACELOADER_ULP_FLAG_ALLOW_DROP,
    },
};

// --- What the game remembers about a route ------------------------------
//
// mob_t holds the ONE waypoint a creature is walking to; the rest of the
// route stays here. That split is not tidiness: game/mob.c is pure (it is
// built by the host checks, with no graceloader and no engine), so it cannot
// see a mailbox, and it does not need to see eight waypoints when it is
// walking to the first one.
//
// PSRAM, like every other static in this app (app.ld): 128 routes of eight
// waypoints is ~11 KiB, and internal SRAM is the scarce resource this whole
// feature exists to stop spending.
typedef struct {
    uint32_t id;        // the creature this belongs to; 0 = nobody's
    uint32_t goal_id;   // who it was asked to reach, to notice the goal changed
    uint8_t  n;         // waypoints left, counting the one on the creature
    uint8_t  status;    // the last answer, for the report
    int16_t  age;       // ticks since the route was handed over
    int32_t  x[NODES];  // world coordinates, nearest first
    int16_t  y[NODES];
    int32_t  z[NODES];
} route_t;

static route_t s_route[MOB_MAX];
static uint8_t s_cooldown[MOB_MAX];  // ticks before this creature may ask again
static uint8_t s_cursor;             // who gets asked next, so everyone gets a turn

static bool s_active;   // the game loop is running
static bool s_ready;    // blob resident, LP core answered its handshake
static uint32_t s_tick;

// The counters this file owns, next to the ones the blob owns. Both are
// printed by pathfind_report(), because a coprocessor has no console and the
// only way to see it working is to have the side that talks to it say what it
// got back.
typedef struct {
    uint32_t submits;
    uint32_t answers;
    uint32_t found;
    uint32_t not_found;
    uint32_t limits;
    uint32_t bad_requests;
    uint32_t no_start;
    uint32_t no_goal;
    uint32_t timeouts;
    uint32_t rejected;   // submit() said "one already in flight"
    uint32_t waypoints;  // waypoints handed to creatures
    uint32_t longest_us;
    uint32_t total_us;
    uint32_t solves;
} counts_t;

static counts_t s_count;

// --- What a block means to the search -----------------------------------

// THE ONLY PLACE THE GAME DECIDES WHAT IS WALKABLE. The search has four
// materials and no idea what a cactus is, so every judgement about the world
// happens here, once, into four numbers.
//
// BLOCKED is the user's rule made concrete: a fence is not solid -- you can
// see through it and a bucket of water pours through it -- but a mob may not
// walk through it, so it is a wall to the search and a wall to the mob. The
// same slot carries lava and cactus for the same reason: they are walkable
// shapes that this creature should not enter, which is exactly what
// hazard_ahead() in mob.c already refuses, now said in the map instead of
// after the fact.
static uint8_t classify(uint8_t block) {
    block_kind_t const kind = (block_kind_t)block_kind(block);
    if (kind == K_FENCE) return GRACELOADER_ULP_MAT_BLOCKED;
    // A closed gate is a fence; an open one is nothing at all. Same rule as
    // is_fence() in mob.c, and it has to be the same rule or a pen means two
    // different things to the two halves of the pathfinding.
    if (kind == K_GATE) return block_solid(block) ? GRACELOADER_ULP_MAT_BLOCKED : GRACELOADER_ULP_MAT_AIR;

    // Lava burns from the same predicate a player burns from (physics.h) and
    // a cactus hurts on contact. Neither is solid, both are "do not walk
    // into", and BLOCKED is what that means to the search.
    if (block == BLK_LAVA || block == BLK_CACTUS) return GRACELOADER_ULP_MAT_BLOCKED;

    if (block_liquid(block)) return GRACELOADER_ULP_MAT_WATER;
    if (block_solid(block)) return GRACELOADER_ULP_MAT_SOLID;
    return GRACELOADER_ULP_MAT_AIR;
}

// --- The window ----------------------------------------------------------

typedef struct {
    int32_t x0, y0, z0;  // the world cell at window-local (0, 0, 0)
} window_t;

// THE REQUEST IN FLIGHT: who asked, the id it asked under, and the window its
// map was sampled from. The window has to be remembered, because a reply is
// in window-local cells and the creature has moved by the time it arrives --
// without it, the waypoints would be written at the wrong place in the world.
static int s_pending_slot = -1;
static uint32_t s_pending_id;
static window_t s_pending_window;

// The window sits on the creature horizontally and is clamped vertically.
//
// Horizontally it is centred, full stop: a creature four blocks from the
// edge of the loaded world samples unloaded chunks, and an unloaded chunk is
// solid (D-14), so the search sees a wall and routes around it. That is the
// same rule mob.c already enforces by refusing to let a creature leave the
// resident ring, and it needs no special case here.
//
// Vertically it cannot be. A creature standing on the sea floor at y=3 wants
// a window that includes the floor it is on, and a window centred on it would
// start at y=-1. So the bottom is clamped into the world and the creature
// stays inside the window, which is the only thing the search needs.
static void window_around(window_t* w, double x, double y, double z) {
    int32_t const fx = (int32_t)floor(x), fy = (int32_t)floor(y), fz = (int32_t)floor(z);

    w->x0 = fx - HALF;
    w->z0 = fz - HALF;

    int32_t y0 = fy - HALF;
    if (y0 < 0) y0 = 0;
    if (y0 > CH_H - SIDE) y0 = CH_H - SIDE;
    w->y0 = y0;
}

static int clamp_local(int32_t world, int32_t origin) {
    int v = (int)(world - origin);
    if (v < 0) return 0;
    if (v > SIDE - 1) return SIDE - 1;
    return v;
}

// Fill the map the search reads: 512 cells, one byte each, plus the one
// thing the window cannot describe about itself.
//
// WHY base_mask EXISTS. Whether a cell has a floor is a question about the
// cell below it, and for the bottom layer of the window that cell is outside
// the window. The game knows it -- it sampled the world -- so it hands the
// answer in as one bit per column. Without it, every window would have a
// phantom hole in its lowest layer and a creature standing on the ground
// would be told it cannot stand where it is standing.
//
// Nothing else is derived here. In particular the game does not work out how
// high the ground is, or which cells a mob can stand in: that is the search's
// business, and it is the search that has to agree with itself. A second
// definition of "standable" on this side of the core boundary would be a
// second definition that drifts.
static void fill_map(graceloader_ulp_path_req_t* req, window_t const* w) {
    for (int col = 0; col < COLUMNS; col++) {
        int const lx = col & (SIDE - 1);
        int const lz = col >> 3;
        int32_t const wx = w->x0 + lx, wz = w->z0 + lz;

        // The block under the bottom layer, for the bottom layer's floors.
        uint8_t const below = classify(world_block(wx, w->y0 - 1, wz));
        req->base_mask[col >> 3] = (below == GRACELOADER_ULP_MAT_SOLID) ? (uint8_t)(1u << (col & 7)) : 0u;

        for (int ly = 0; ly < SIDE; ly++) {
            int const i = GRACELOADER_ULP_PATH_IDX(lx, ly, lz);
            req->occ[i] = classify(world_block(wx, w->y0 + ly, wz));
        }
    }
}

// --- Who wants a route, and who they want to reach ----------------------

static uint8_t kind_for(mob_t const* m) {
    mob_def_t const* d = mob_def(m->kind);
    if (d->hostile) return GRACELOADER_ULP_KIND_HOSTILE;
    if (m->tame) return GRACELOADER_ULP_KIND_FOLLOWER;
    return GRACELOADER_ULP_KIND_PASSIVE;
}

// A route is worth a coprocessor solve for exactly the intents where the
// creature is walking somewhere on purpose. Wandering, fleeing and standing
// are not that: a wandering animal that pathfinds is an animal that pathfinds
// into a lake it was ambling past, and the whole point of the window being
// small is that it is used where a destination exists.
static bool route_intent(uint8_t intent) {
    return intent == MOB_HUNT || intent == MOB_SEEK || intent == MOB_FOLLOW;
}

// The creature a route belongs to, as a pool index, or -1.
//
// route_goal is an ID and not an index, for the same reason target_id is
// (mob.h): a creature that dies frees its slot and the next one born takes
// it, so a cow walking to "slot 7" ends up walking to something that was not
// there a second ago.
static int goal_index(mob_t const* m) {
    if (m->route_goal == 0u) return -2;  // -2 means "the player", handled by the caller
    for (int i = 0; i < MOB_MAX; i++) {
        mob_t const* other = mob_at(i);
        if (other->alive && other->id == m->route_goal) return i;
    }
    return -1;
}

// Where the creature is walking to, in world coordinates. False when there is
// nobody to walk to: the mate it was after is gone, the creature it is angry at
// left the pool, its intent says nobody.
static bool goal_pos(mob_t const* m, phys_body_t const* player, double* gx, double* gy, double* gz) {
    if (m->route_goal == 0u) {
        if (player == NULL) return false;
        *gx = player->x;
        *gy = player->y;
        *gz = player->z;
        return true;
    }
    int const gi = goal_index(m);
    if (gi < 0) return false;
    mob_t const* goal = mob_at(gi);
    *gx = goal->body.x;
    *gy = goal->body.y;
    *gz = goal->body.z;
    return true;
}

// HOW CLOSE IS CLOSE ENOUGH TO NOT NEED A ROUTE AT ALL.
//
// The same distances mob_tick already uses to decide it has arrived: a heeling
// dog stops two blocks out, a hostile creature stops within a swing, an animal
// in love stops when it is next to its partner. Asking a coprocessor to search
// a way to somewhere a creature is already standing is the one thing a
// pathfinder should never do, and it is also what would make a dog at heel
// spend every solve in the world re-finding the two blocks in front of it.
static bool already_there(mob_t const* m, phys_body_t const* player) {
    double gx, gy, gz;
    if (!goal_pos(m, player, &gx, &gy, &gz)) return false;

    double need = (double)MOB_FOLLOW_STANDOFF;
    if (m->intent == MOB_HUNT) need = (double)MOB_ATTACK_RANGE;
    else if (m->intent == MOB_SEEK) need = (double)MOB_BREED_RANGE;

    double const dx = gx - m->body.x, dz = gz - m->body.z;
    return dx * dx + dz * dz < need * need;
}

// --- The routes ----------------------------------------------------------

static void route_clear(int i) {
    s_route[i].id   = 0;
    s_route[i].goal_id = 0;
    s_route[i].n    = 0;
    s_route[i].age  = 0;
    mob_t* m = mob_at_mut(i);
    if (m != NULL) {
        m->route_left    = 0;
        m->route_reached = 0;
    }
}

static void route_put(int i, mob_t* m, graceloader_ulp_path_res_t const* res, window_t const* w) {
    route_t* r = &s_route[i];
    r->id      = m->id;
    r->goal_id = m->route_goal;
    r->status  = (uint8_t)res->status;
    r->n       = 0;
    r->age     = 0;

    for (int k = 0; k < res->path_len && k < NODES; k++) {
        int const lx = res->path[k * 3 + 0];
        int const ly = res->path[k * 3 + 1];
        int const lz = res->path[k * 3 + 2];
        if (lx >= SIDE || ly >= SIDE || lz >= SIDE) break;  // a reply outside the window is a bad reply

        // Cell centres, not cell corners: a waypoint at the middle of a cell
        // is a place a body walks to, and a waypoint at its corner is a place
        // it catches on the way.
        r->x[r->n] = w->x0 + lx;
        r->y[r->n] = (int16_t)(w->y0 + ly);
        r->z[r->n] = w->z0 + lz;
        r->n++;
    }

    if (r->n == 0) {
        route_clear(i);
        return;
    }

    m->route_x     = (float)(r->x[0] + 0.5);
    m->route_z     = (float)(r->z[0] + 0.5);
    m->route_y     = r->y[0];
    m->route_left  = (uint8_t)r->n;
    m->route_reached = 0;
    s_count.waypoints += r->n;
}

// Walk a creature onto the next waypoint of the route it is on.
//
// mob.c sets route_reached when it gets within MOB_ROUTE_ARRIVE of the
// waypoint it was given; this is the other half, which is where the "only
// re-solve when the mob has passed the first waypoint" rule actually lives.
// Nothing here re-asks the coprocessor while a creature still has waypoints
// it has not walked.
static void route_advance(int i, mob_t* m) {
    if (!m->route_reached) return;
    m->route_reached = 0;

    route_t* r = &s_route[i];
    if (r->n == 0 || r->id != m->id) {
        route_clear(i);
        return;
    }

    // Shift the queue down. Eight waypoints, memmove, no ring buffer: this
    // runs once per arrival, which is a handful of times per route.
    r->n--;
    if (r->n > 0) {
        memmove(&r->x[0], &r->x[1], (size_t)r->n * sizeof(r->x[0]));
        memmove(&r->y[0], &r->y[1], (size_t)r->n * sizeof(r->y[0]));
        memmove(&r->z[0], &r->z[1], (size_t)r->n * sizeof(r->z[0]));
        m->route_x    = (float)(r->x[0] + 0.5);
        m->route_z    = (float)(r->z[0] + 0.5);
        m->route_y    = r->y[0];
        m->route_left = (uint8_t)r->n;
    } else {
        route_clear(i);
    }
}

static void count_status(uint16_t status) {
    s_count.solves++;
    switch (status) {
        case GRACELOADER_ULP_PATH_FOUND: s_count.found++; break;
        case GRACELOADER_ULP_PATH_NOT_FOUND: s_count.not_found++; break;
        case GRACELOADER_ULP_PATH_LIMIT: s_count.limits++; break;
        case GRACELOADER_ULP_PATH_NO_START: s_count.no_start++; break;
        case GRACELOADER_ULP_PATH_NO_GOAL: s_count.no_goal++; break;
        default: s_count.bad_requests++; break;
    }
}

// --- One tick ------------------------------------------------------------

void pathfind_update(phys_body_t const* player, uint32_t now) {
    (void)now;

    if (!s_active || !s_ready) return;

    graceloader_ulp_mbox_t* mbox = graceloader_ulp_mailbox();
    if (mbox == NULL) {
        s_ready = false;
        return;
    }

    s_tick++;

    // 1. Routes that are no longer anybody's.
    for (int i = 0; i < MOB_MAX; i++) {
        mob_t* m = mob_at_mut(i);
        if (!m->alive) {
            if (s_route[i].n != 0) route_clear(i);
            if (s_cooldown[i] != 0) s_cooldown[i]--;
            continue;
        }
        if (s_cooldown[i] != 0) s_cooldown[i]--;

        route_t* r = &s_route[i];
        if (r->n == 0) continue;
        if (r->id != m->id || !route_intent(m->intent) || r->goal_id != m->route_goal ||
            already_there(m, player) || ++r->age > ROUTE_TTL_TICKS) {
            // The creature died and something else took its slot, changed its
            // mind, started walking to somebody else, or has been walking this
            // route for longer than a route takes. All four mean the same
            // thing: these waypoints are not what this creature is doing.
            route_clear(i);
        }
    }

    // 2. Arrivals.
    for (int i = 0; i < MOB_MAX; i++) {
        mob_t* m = mob_at_mut(i);
        if (!m->alive || m->route_reached == 0) continue;
        route_advance(i, m);
    }

    // 3. The answer, if there is one.
    graceloader_ulp_path_res_t res;
    if (graceloader_ulp_path_poll(&res)) {
        count_status(res.status);
        uint32_t const us = (uint32_t)((float)res.cycles / LP_CORE_MHZ);
        s_count.total_us += us;
        if (us > s_count.longest_us) s_count.longest_us = us;

        int const i = s_pending_slot;
        mob_t* m    = mob_at_mut(i);
        if (m == NULL || !m->alive || m->id != s_pending_id) {
            // The creature that asked is not there any more -- it died, or its
            // chunk went out of the ring. The answer is simply not used, which
            // is also why the request carries the id it was made for.
            s_pending_slot = -1;
            s_pending_id   = 0;
        } else if (res.status == GRACELOADER_ULP_PATH_FOUND && res.path_len > 0) {
            route_put(i, m, &res, &s_pending_window);
            s_pending_slot = -1;
            s_pending_id   = 0;
        } else {
            route_clear(i);
            s_cooldown[i] = PATHFIND_RETRY_TICKS;
            s_pending_slot = -1;
            s_pending_id   = 0;
            ESP_LOGD(TAG, "no route for %s id=%u status=%u expansions=%u", mob_def(m->kind)->name,
                     (unsigned)m->id, (unsigned)res.status, (unsigned)res.expansions);
        }
    }

    // 4. The next creature that needs one.
    //
    // One per tick, and a rotating cursor rather than "the first one that
    // wants one", because otherwise a cow stuck behind a fence at the bottom
    // of the pool would spend every request in the world and nothing after it
    // would ever be searched.
    if (s_pending_slot >= 0) {
        // Still waiting for the answer to the request already in flight.
        // Nothing else may be submitted until it lands (graceloader_ulp_path_submit
        // would refuse anyway) and the window it was asked for has to stay
        // valid, because the map in the mailbox is the one being searched.
        return;
    }

    for (int scan = 0; scan < MOB_MAX; scan++) {
        int const i = (s_cursor + scan) % MOB_MAX;
        mob_t* m    = mob_at_mut(i);
        if (!m->alive) continue;
        if (!route_intent(m->intent)) continue;
        if (m->route_left > 0) continue;              // it is already walking
        if (s_cooldown[i] != 0) continue;             // it just failed
        if (s_route[i].n != 0 && s_route[i].id == m->id) continue;

        int const gi = goal_index(m);
        if (gi == -1) continue;  // the mate it is after is gone
        if (already_there(m, player)) continue;  // it is standing where it wants to be

        // The creature has to be in the loaded world, because the map is read
        // out of the chunk store and a creature outside it would be sampled
        // as a wall. mob.c keeps them inside the ring; asking anyway would
        // spend a search on a 512-cell map of nothing.
        int32_t const cx = chunk_of((int32_t)floor(m->body.x));
        int32_t const cz = chunk_of((int32_t)floor(m->body.z));
        if (chunk_find(cx, cz) == NULL) continue;

        window_around(&s_pending_window, m->body.x, m->body.y, m->body.z);

        graceloader_ulp_path_req_t* req = graceloader_ulp_path_request();
        if (req == NULL) {
            s_ready = false;
            return;
        }

        memset(req, 0, sizeof(*req));
        req->side  = SIDE;
        req->kind  = kind_for(m);
        req->flags = k_costs[req->kind].flags;
        memcpy(req->cost_mat, k_costs[req->kind].mat, sizeof(req->cost_mat));
        memcpy(req->cost_step, k_costs[req->kind].step, sizeof(req->cost_step));
        req->max_expansions = PATHFIND_CORE_MAX_EXPANSIONS;

        // The creature's own cell, at its feet. If it is in mid-air the search
        // snaps it to the floor of that column, which is the honest answer to
        // "where is this mob standing".
        req->start[0] = (uint8_t)clamp_local((int32_t)floor(m->body.x), s_pending_window.x0);
        req->start[1] = (uint8_t)clamp_local((int32_t)floor(m->body.y), s_pending_window.y0);
        req->start[2] = (uint8_t)clamp_local((int32_t)floor(m->body.z), s_pending_window.z0);

        // The goal, clamped into the window -- which is the right answer rather
        // than a fudge. A target outside the window is reached by walking to the
        // edge of the window and asking again, and that is exactly what a route
        // that leaves the window does anyway: eight waypoints is not a plan for
        // the whole level, it is a plan for the next few seconds.
        double gx, gy, gz;
        if (gi == -2) {
            gx = player->x;
            gy = player->y;
            gz = player->z;
        } else {
            mob_t const* goal = mob_at(gi);
            gx = goal->body.x;
            gy = goal->body.y;
            gz = goal->body.z;
        }
        req->goal[0] = (uint8_t)clamp_local((int32_t)floor(gx), s_pending_window.x0);
        req->goal[1] = (uint8_t)clamp_local((int32_t)floor(gy), s_pending_window.y0);
        req->goal[2] = (uint8_t)clamp_local((int32_t)floor(gz), s_pending_window.z0);

        fill_map(req, &s_pending_window);

        esp_err_t const err = graceloader_ulp_path_submit();
        if (err == ESP_OK) {
            s_count.submits++;
            s_cursor = (uint8_t)((i + 1) % MOB_MAX);
            s_pending_slot = i;
            s_pending_id   = m->id;
            // Remember who asked, because the reply says nothing about it: the
            // mailbox has one request and one answer, and the only link between
            // an answer and a creature is this pair of numbers.
            s_route[i].id      = m->id;
            s_route[i].goal_id = m->route_goal;
            s_route[i].n       = 0;
            s_route[i].age     = 0;
            ESP_LOGD(TAG, "asked for %s id=%u kind=%u start=(%d,%d,%d) goal=(%d,%d,%d)",
                     mob_def(m->kind)->name, (unsigned)m->id, (unsigned)req->kind, req->start[0],
                     req->start[1], req->start[2], req->goal[0], req->goal[1], req->goal[2]);
        } else {
            s_count.rejected++;
            ESP_LOGD(TAG, "submit refused: %s", esp_err_to_name(err));
        }
        break;  // one request a tick, whatever the answer was
    }

    if ((s_tick % PATHFIND_REPORT_TICKS) == 0u) pathfind_report("tick");
}

// --- Bring-up ------------------------------------------------------------

void pathfind_boot(void) {
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", graceloader_get_install_basepath(), ULP_BLOB_PATH);

    esp_err_t err = graceloader_ulp_load_file(path);
    if (err != ESP_OK) {
        // The most likely reason by a long way, and the one that is easy to
        // get wrong: `make install` uploads the blob, `make push` does not.
        ESP_LOGE(TAG, "no ULP program at %s: %s", path, esp_err_to_name(err));
        ESP_LOGE(TAG, "build it with `make ulp` and put it on the card with `make install`");
        s_ready = false;
        return;
    }

    // LOADED, NOT STARTED. The blob is resident from here on -- copying 16 KiB
    // into LPRAM is not something to do every time the player unpauses -- but
    // the core itself is only woken by pathfind_set_active(true), which is the
    // one place that knows whether the game loop is running. Booting into the
    // title screen with the coprocessor already searching would be the exact
    // thing this feature is supposed to avoid.
    s_ready = true;
    pathfind_report("boot");
}

void pathfind_set_active(bool active) {
    if (active == s_active) return;
    s_active = active;

    if (!s_ready) return;

    if (!active) {
        // Drop the request in flight before the LP core is stopped, so a
        // search that finishes after the world has changed cannot publish an
        // answer nobody asked for into a mailbox the next world will read.
        graceloader_ulp_path_abort();
        graceloader_ulp_stop();
        for (int i = 0; i < MOB_MAX; i++) route_clear(i);
        s_pending_slot = -1;
        s_pending_id   = 0;
        ESP_LOGI(TAG, "ULP paused (game loop not running)");
        return;
    }

    esp_err_t const err = graceloader_ulp_start(0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ULP core would not restart: %s", esp_err_to_name(err));
        s_ready = false;
        return;
    }
    ESP_LOGI(TAG, "ULP resumed");
}

bool pathfind_ready(void) {
    return s_ready && graceloader_ulp_is_running();
}

// --- The debug channel ---------------------------------------------------
//
// A coprocessor has no console. Everything there is to know about a run is
// the counters it keeps in the mailbox and the counters this file keeps
// beside them, and both are printed here, on the log the badge already
// shows. This is what "verify that ULP processing works" means without a
// second core you can attach to.
void pathfind_report(char const* why) {
    graceloader_ulp_stats_t st;
    graceloader_ulp_get_stats(&st);

    ESP_LOGI(TAG, "ULP [%s]: loaded=%d running=%d reserve=%u mailbox=%p", why, (int)st.loaded,
             (int)st.running, (unsigned)st.reserve_bytes, (void*)graceloader_ulp_mailbox());
    ESP_LOGI(TAG, "  coprocessor: magic=0x%08x v%u solves=%u errors=%u wakeups=%u busy=%u "
                  "exceptions=%u boot_cycles=%u",
             (unsigned)st.ctl.magic, (unsigned)st.ctl.version, (unsigned)st.ctl.solves,
             (unsigned)st.ctl.errors, (unsigned)st.ctl.wakeups, (unsigned)st.ctl.busy,
             (unsigned)st.ctl.last_exception, (unsigned)st.ctl.boot_cycles);
    ESP_LOGI(TAG, "  graceloader: submits=%u polls=%u answers=%u timeouts=%u last_seq=%u",
             (unsigned)st.submits, (unsigned)st.polls, (unsigned)st.answers, (unsigned)st.timeouts,
             (unsigned)st.last_res_seq);
    ESP_LOGI(TAG, "  game: submits=%u found=%u not_found=%u limit=%u no_start=%u no_goal=%u bad=%u "
                  "rejected=%u waypoints=%u",
             s_count.submits, s_count.found, s_count.not_found, s_count.limits, s_count.no_start,
             s_count.no_goal, s_count.bad_requests, s_count.rejected, s_count.waypoints);
    if (s_count.solves > 0) {
        ESP_LOGI(TAG, "  search: %u solves, %u us total, %u us longest (at %.1f MHz)",
                 s_count.solves, s_count.total_us, s_count.longest_us, (double)LP_CORE_MHZ);
    }
}
