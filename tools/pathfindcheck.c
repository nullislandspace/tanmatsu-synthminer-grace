// =====================================================================
//  SynthMiner  --  host-side check of the coprocessor's search
// ---------------------------------------------------------------------
//  Built and run by `make pathfindcheck` with the host compiler (no badge
//  needed). Exit status 0 = all checks passed.
//
//  WHY THIS EXISTS AT ALL. main/game/pathfind_core.c is compiled twice: for
//  the ESP32-P4's low power core by tools/build_ulp.sh, and here. Nobody can
//  step through the one on the badge, and a search that is subtly wrong shows
//  up as a cow walking into a fence three seconds before it walks around it --
//  which is not a bug anybody can see the shape of. So the search is checked
//  where it can be, on the same source the coprocessor runs byte-identically.
//
//  WHAT IS WORTH CHECKING, and what is not. The algorithm's textbook
//  correctness is not the interesting part; what is interesting is the
//  geometry, because that is where a pathfinder that is right and a pathfinder
//  that works differ:
//
//    a route is a route you can WALK      every cell of it has something under
//                                         it, or is water
//    the window does not describe its own floor   the bottom layer needs
//                                         base_mask, and a bug there means a
//                                         mob cannot stand where it is standing
//    a chasm is not a straight line       the search must not route through air
//    water is a price and not a wall      and the price decides whether it is
//                                         crossed or walked around
//    a fence is a wall to the search      even though it is not solid
//    the answer is the nearest end first  or the mob walks the route backwards
//
//  Plus the mailbox contract, which is the part that would otherwise only
//  ever be tested on a device: res_seq stays cleared through the solve and
//  only pathfind_core_publish() makes the reply visible.
// =====================================================================

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "game/pathfind_core.h"

static int s_fail = 0;

#define CHECK(cond, ...)                    \
    do {                                    \
        if (!(cond)) {                      \
            printf("  FAIL: " __VA_ARGS__); \
            printf("\n");                   \
            s_fail++;                       \
        }                                   \
    } while (0)

#define SIDE  GRACELOADER_ULP_PATH_SIDE
#define CELLS GRACELOADER_ULP_PATH_CELLS

// --- Building a request -------------------------------------------------
//
// The same shape game/pathfind.c builds, minus the world: these tests are the
// map itself, so that what a route means is unambiguous.

typedef struct {
    graceloader_ulp_path_req_t req;
    graceloader_ulp_path_res_t res;
} bench_t;

// The cost tables game/pathfind.c uses for a hostile creature, which is the
// most permissive set here and therefore the one the geometry tests run with:
// water allowed at 2, drops allowed at 6, everything else the same.
static void costs_hostile(graceloader_ulp_path_req_t* req) {
    req->kind  = GRACELOADER_ULP_KIND_HOSTILE;
    req->flags = GRACELOADER_ULP_FLAG_ALLOW_WATER | GRACELOADER_ULP_FLAG_ALLOW_DROP;
    req->cost_mat[GRACELOADER_ULP_MAT_AIR]     = 1;
    req->cost_mat[GRACELOADER_ULP_MAT_SOLID]   = GRACELOADER_ULP_COST_IMPASSABLE;
    req->cost_mat[GRACELOADER_ULP_MAT_WATER]   = 2;
    req->cost_mat[GRACELOADER_ULP_MAT_BLOCKED] = GRACELOADER_ULP_COST_IMPASSABLE;
    req->cost_step[GRACELOADER_ULP_STEP_FLAT]   = 0;
    req->cost_step[GRACELOADER_ULP_STEP_DOWN1]  = 1;
    req->cost_step[GRACELOADER_ULP_STEP_UP1]    = 2;
    req->cost_step[GRACELOADER_ULP_STEP_DOWN2]  = 3;
    req->cost_step[GRACELOADER_ULP_STEP_UP2]    = GRACELOADER_ULP_COST_IMPASSABLE;
    req->cost_step[GRACELOADER_ULP_STEP_DROP3]  = 6;
}

// ... and a passive one: water is a last resort and a drop is not on the menu.
static void costs_passive(graceloader_ulp_path_req_t* req) {
    costs_hostile(req);
    req->kind                                  = GRACELOADER_ULP_KIND_PASSIVE;
    req->flags                                 = GRACELOADER_ULP_FLAG_ALLOW_WATER;
    req->cost_mat[GRACELOADER_ULP_MAT_WATER]   = 20;
    req->cost_step[GRACELOADER_ULP_STEP_DOWN2] = 4;
    req->cost_step[GRACELOADER_ULP_STEP_DROP3] = GRACELOADER_ULP_COST_IMPASSABLE;
}

static void bench_reset(bench_t* b) {
    memset(b, 0, sizeof *b);
    b->req.side           = SIDE;
    b->req.max_expansions = PATHFIND_CORE_MAX_EXPANSIONS;
    costs_hostile(&b->req);
    // Every column has ground under the bottom layer, which is the ordinary
    // case: a window sitting on the terrain. Tests that want otherwise say so.
    for (int i = 0; i < GRACELOADER_ULP_PATH_BASE_BYTES; i++) b->req.base_mask[i] = 0xFFu;
}

static void set_cell(bench_t* b, int x, int y, int z, uint8_t mat) {
    b->req.occ[GRACELOADER_ULP_PATH_IDX(x, y, z)] = mat;
}

static uint8_t cell_of(bench_t const* b, int x, int y, int z) {
    return b->req.occ[GRACELOADER_ULP_PATH_IDX(x, y, z)];
}

// A room: solid floor across the bottom layer, air above it. Every cell at
// y = 1 is standable, which is the world these tests walk in.
static void bench_room(bench_t* b) {
    bench_reset(b);
    for (int z = 0; z < SIDE; z++)
        for (int x = 0; x < SIDE; x++) set_cell(b, x, 0, z, GRACELOADER_ULP_MAT_SOLID);
}

static void solve(bench_t* b, int sx, int sy, int sz, int gx, int gy, int gz) {
    b->req.start[0] = (uint8_t)sx;
    b->req.start[1] = (uint8_t)sy;
    b->req.start[2] = (uint8_t)sz;
    b->req.goal[0]  = (uint8_t)gx;
    b->req.goal[1]  = (uint8_t)gy;
    b->req.goal[2]  = (uint8_t)gz;
    pathfind_core_solve(&b->req, &b->res);
}

// The world coordinate of a waypoint, for the messages: a bare (3,1,4) is
// hard to argue about and "x=3 z=4 y=1" is not.
static void print_path(bench_t const* b) {
    printf("    path (%u cells, cost %u):", b->res.path_len, b->res.path_cost);
    for (int k = 0; k < b->res.path_len; k++) {
        printf(" (%d,%d,%d)", b->res.path[k * 3], b->res.path[k * 3 + 1], b->res.path[k * 3 + 2]);
    }
    printf("\n");
}

// Every cell of the answer must be somewhere a creature could actually be.
// This is the check the whole design hangs on: a search that routes through
// air finds a shorter path than a walkable one, and it is right.
static int path_is_walkable(bench_t const* b) {
    for (int k = 0; k < b->res.path_len; k++) {
        int const x = b->res.path[k * 3], y = b->res.path[k * 3 + 1], z = b->res.path[k * 3 + 2];
        if (x < 0 || x >= SIDE || y < 0 || y >= SIDE || z < 0 || z >= SIDE) return 0;
        uint8_t const here = cell_of(b, x, y, z);
        if (here == GRACELOADER_ULP_MAT_SOLID || here == GRACELOADER_ULP_MAT_BLOCKED) return 0;
        if (here == GRACELOADER_ULP_MAT_WATER) continue;  // a mob can float
        if (y == 0) {
            int const col = z * SIDE + x;
            if ((b->req.base_mask[col >> 3] & (uint8_t)(1u << (col & 7))) == 0) return 0;
        } else if (cell_of(b, x, y - 1, z) != GRACELOADER_ULP_MAT_SOLID) {
            return 0;
        }
    }
    return 1;
}

// Consecutive waypoints have to be cells a body can step between: no axis
// moves more than one, and the height change is one of the steps the cost
// table knows about. A route with a two-block jump in it is a route through a
// wall the search decided to ignore.
static int path_is_continuous(bench_t const* b) {
    for (int k = 1; k < b->res.path_len; k++) {
        int const dx = b->res.path[k * 3] - b->res.path[(k - 1) * 3];
        int const dy = b->res.path[k * 3 + 1] - b->res.path[(k - 1) * 3 + 1];
        int const dz = b->res.path[k * 3 + 2] - b->res.path[(k - 1) * 3 + 2];
        if (dx < -1 || dx > 1 || dz < -1 || dz > 1) return 0;
        if (dy < -3 || dy > 1) return 0;
    }
    return 1;
}

// --- The mailbox contract -----------------------------------------------

static void check_publish(void) {
    printf("publish: the reply is not visible until it is published\n");
    bench_t b;
    bench_room(&b);
    solve(&b, 1, 1, 1, 6, 1, 6);

    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "flat room: no route found");
    CHECK(b.res.res_seq == 0u, "solve() published the reply itself");

    b.req.req_seq = 4242u;
    pathfind_core_publish(&b.req, &b.res);
    CHECK(b.res.res_seq == 4242u, "publish() did not hand the reply over");

    // Publishing twice is what a stale request would do; it must stay the
    // caller's sequence number and not drift.
    pathfind_core_publish(&b.req, &b.res);
    CHECK(b.res.res_seq == 4242u, "publish() changed the sequence number on the second call");

    print_path(&b);
}

// --- Geometry -------------------------------------------------------------

static void check_flat_room(void) {
    printf("flat room: a straight line, nearest end first\n");
    bench_t b;
    bench_room(&b);
    solve(&b, 1, 1, 1, 6, 1, 6);

    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "no route across an empty room");
    CHECK(b.res.path_len > 0 && b.res.path_len <= GRACELOADER_ULP_PATH_MAX_NODES, "path_len out of range: %u",
          b.res.path_len);
    CHECK(path_is_walkable(&b), "route crosses a cell nothing stands on");
    CHECK(path_is_continuous(&b), "route jumps between cells");

    // Five blocks away on both axes, and a diagonal step covers one block on
    // each for the price of one step: five steps, one air cell each.
    CHECK(b.res.path_cost == 5u, "straight-line cost is %u, expected 5", b.res.path_cost);

    // Nearest first. The first waypoint is one step from where the creature
    // is standing -- if the answer came back goal-first the mob would walk the
    // route backwards, which is the kind of bug that reads as "it wandered away
    // from me" and never as a reversed array.
    int const fx = b.res.path[0], fy = b.res.path[1], fz = b.res.path[2];
    int const ax = fx > 1 ? fx - 1 : 1 - fx, az = fz > 1 ? fz - 1 : 1 - fz;
    CHECK(ax <= 1 && az <= 1 && fy == 1, "first waypoint (%d,%d,%d) is not next to the start", fx, fy, fz);

    // The last one is the goal itself.
    CHECK(b.res.path_len == 5 && b.res.path[(b.res.path_len - 1) * 3] == 6 &&
              b.res.path[(b.res.path_len - 1) * 3 + 2] == 6,
          "route does not end at the goal (len %u)", b.res.path_len);
    print_path(&b);
}

static void check_start_and_goal(void) {
    printf("start and goal: snapped to the floor of their column\n");
    bench_t b;
    bench_room(&b);

    // A body in mid-air over its own column: the honest start is the floor of
    // that column, not the cell it happens to be falling through.
    solve(&b, 2, 4, 2, 5, 1, 5);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a start in mid-air was not snapped to its floor");
    CHECK(b.res.path_len > 0 && b.res.path[1] == 1, "first waypoint is at y=%u, expected 1", b.res.path[1]);

    // Same for the goal: a player is a body standing in a cell, and the cell
    // the search has to reach is the one under them.
    bench_room(&b);
    solve(&b, 1, 1, 1, 6, 5, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a goal in mid-air was not snapped to its floor");
    // The last waypoint's y, which is path[len*3 + 1]: a waypoint is (x,y,z)
    // and the last byte of the list is z, which is easy to grab by mistake and
    // reads as a route that ends in the right place at the wrong height.
    CHECK(b.res.path_len > 0 && b.res.path[b.res.path_len * 3 - 2] == 1, "route ends at y=%u, expected 1",
          b.res.path_len > 0 ? b.res.path[b.res.path_len * 3 - 2] : 0xFFu);

    // Nowhere to stand anywhere in the window: the search says so instead of
    // inventing a route.
    bench_reset(&b);
    for (int i = 0; i < CELLS; i++) b.req.occ[i] = GRACELOADER_ULP_MAT_SOLID;
    for (int i = 0; i < GRACELOADER_ULP_PATH_BASE_BYTES; i++) b.req.base_mask[i] = 0;
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NO_START, "a window with no floor answered %u, expected NO_START",
          b.res.status);
    CHECK(b.res.path_len == 0, "a failed search still returned %u waypoints", b.res.path_len);
}

static void check_base_mask(void) {
    printf("base_mask: the bottom layer's floor is outside the window\n");
    bench_t b;

    // All air, and the game says nothing is under the bottom layer. Then
    // nothing in the window is standable and the search must say so -- this is
    // the exact bug base_mask exists for, and without it the search would
    // happily route a mob through a floor it cannot see.
    bench_reset(&b);
    for (int i = 0; i < GRACELOADER_ULP_PATH_BASE_BYTES; i++) b.req.base_mask[i] = 0;
    solve(&b, 1, 0, 1, 6, 0, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NO_START, "no base_mask answered %u, expected NO_START",
          b.res.status);

    // Same window, base_mask set: the bottom layer is standable and the route
    // exists. One bit per column, so the mask is also checked column by column.
    bench_reset(&b);
    solve(&b, 1, 0, 1, 6, 0, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "base_mask did not make the bottom layer standable");
    CHECK(b.res.path_len > 0 && b.res.path[1] == 0, "route is at y=%u, expected 0", b.res.path[1]);

    // A hole in the mask is a hole in the floor: the route has to go round it.
    // Three columns of it, so that there is a way round -- a hole all the way
    // across the window is a chasm, and the honest answer to that one is
    // "no route", which check_chasm already insists on.
    bench_reset(&b);
    for (int z = 2; z <= 4; z++) {
        int const col = z * SIDE + 3;
        b.req.base_mask[col >> 3] &= (uint8_t)~(1u << (col & 7));
    }
    solve(&b, 1, 0, 1, 6, 0, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a hole in the floor was not routed around (%u)",
          b.res.status);
    CHECK(path_is_walkable(&b), "the route round the hole crosses a cell with no floor under it");
    for (int k = 0; k < b.res.path_len; k++) {
        int const x = b.res.path[k * 3], y = b.res.path[k * 3 + 1], z = b.res.path[k * 3 + 2];
        CHECK(x != 3 || y != 0 || z < 2 || z > 4, "route crosses the hole at (3,%d,%d)", y, z);
    }
    print_path(&b);

    // And the same hole all the way across the window has no way round, so the
    // search says so instead of routing through it.
    bench_reset(&b);
    for (int z = 0; z < SIDE; z++) {
        int const col = z * SIDE + 3;
        b.req.base_mask[col >> 3] &= (uint8_t)~(1u << (col & 7));
    }
    solve(&b, 1, 0, 1, 6, 0, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "a hole across the whole window was crossed (%u)",
          b.res.status);
}

static void check_walls(void) {
    printf("walls: solid is impassable, one block is climbable, two is not\n");
    bench_t b;

    // A one-block lip across the whole window. UP1 is allowed, so the search
    // walks up onto it and over.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) set_cell(&b, 4, 1, z, GRACELOADER_ULP_MAT_SOLID);
    solve(&b, 1, 1, 1, 6, 2, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a one-block lip was not climbed (%u)", b.res.status);
    CHECK(path_is_walkable(&b), "the route over the lip crosses a cell with nothing under it");
    // Over the top means through y = 2 at x = 4: the lip is one block high, so
    // its walking surface is one above the room's floor and a route that never
    // leaves y = 1 went through the wall, not over it.
    int over = 0;
    for (int k = 0; k < b.res.path_len; k++) {
        if (b.res.path[k * 3] == 4 && b.res.path[k * 3 + 1] == 2) over = 1;
    }
    CHECK(over, "the route did not climb over the lip (see the path below)");
    print_path(&b);

    // Two blocks high: UP2 is impassable for every kind, because no mob in this
    // game climbs a two-block step. The answer has to be "no route" and not a
    // route through the wall.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) {
        set_cell(&b, 4, 1, z, GRACELOADER_ULP_MAT_SOLID);
        set_cell(&b, 4, 2, z, GRACELOADER_ULP_MAT_SOLID);
    }
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "a two-block wall was climbed (%u)", b.res.status);
    CHECK(b.res.path_len == 0, "a wall was walked through anyway: %u waypoints", b.res.path_len);

    // A wall with a gap in it: found, and the route goes through the gap.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) {
        if (z == 3 || z == 4) continue;
        set_cell(&b, 4, 1, z, GRACELOADER_ULP_MAT_SOLID);
        set_cell(&b, 4, 2, z, GRACELOADER_ULP_MAT_SOLID);
    }
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a wall with a gap was not passed (%u)", b.res.status);
    int through = 0;
    for (int k = 0; k < b.res.path_len; k++) {
        if (b.res.path[k * 3] == 4 && (b.res.path[k * 3 + 2] == 3 || b.res.path[k * 3 + 2] == 4)) through = 1;
    }
    CHECK(through, "the route did not use the gap");
    print_path(&b);
}

static void check_fence(void) {
    printf("fence: not solid, and a wall to the search anyway\n");
    bench_t b;

    // BLOCKED is the material game/pathfind.c writes for a fence, a closed
    // gate, lava and cactus. It is walkable-shaped and impassable, and the
    // search has to treat it as impassable or a pen means nothing.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) set_cell(&b, 4, 1, z, GRACELOADER_ULP_MAT_BLOCKED);
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "a fence line was walked through (%u)", b.res.status);

    // Standing ON a fence is the other half: the top of a fence is solid, and
    // a creature standing on it is a creature that got out of the pen.
    bench_reset(&b);
    for (int z = 0; z < SIDE; z++) {
        set_cell(&b, 4, 0, z, GRACELOADER_ULP_MAT_BLOCKED);
        for (int x = 0; x < SIDE; x++) {
            if (x != 4) set_cell(&b, x, 0, z, GRACELOADER_ULP_MAT_SOLID);
        }
    }
    for (int i = 0; i < GRACELOADER_ULP_PATH_BASE_BYTES; i++) b.req.base_mask[i] = 0;
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "a creature stood on top of a fence (%u)", b.res.status);
}

static void check_chasm(void) {
    printf("chasm: air over nothing is not a straight line\n");
    bench_t b;

    // A gap with no floor under it, from x=3 to x=4, all the way across the
    // window. The straight line is four steps and every one of them is over
    // nothing; the honest answer is "no route", and a search that answers
    // "found" here is a search that walks mobs off ledges.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) {
        set_cell(&b, 3, 0, z, GRACELOADER_ULP_MAT_AIR);
        set_cell(&b, 4, 0, z, GRACELOADER_ULP_MAT_AIR);
        int const c3 = z * SIDE + 3, c4 = z * SIDE + 4;
        b.req.base_mask[c3 >> 3] &= (uint8_t)~(1u << (c3 & 7));
        b.req.base_mask[c4 >> 3] &= (uint8_t)~(1u << (c4 & 7));
    }
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "a chasm was jumped (%u)", b.res.status);

    // A one-block drop IS a step, and a hostile creature takes it: DOWN1 is
    // cheaper than UP1, and DROP3 costs something but is allowed.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) {
        for (int x = 4; x < SIDE; x++) set_cell(&b, x, 0, z, GRACELOADER_ULP_MAT_AIR);
    }
    for (int z = 0; z < SIDE; z++) {
        for (int x = 4; x < SIDE; x++) {
            int const col = z * SIDE + x;
            b.req.base_mask[col >> 3] |= (uint8_t)(1u << (col & 7));  // the floor is one lower, outside the window
        }
    }
    solve(&b, 1, 1, 1, 6, 0, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a one-block step down was refused (%u)", b.res.status);
    CHECK(path_is_walkable(&b), "the route down crosses a cell with nothing under it");

    // ... and a passive creature will not take a three-block drop at all.
    bench_reset(&b);
    costs_passive(&b.req);
    // Three blocks of solid, so the top of the plateau is y = 3 and the ground
    // on the far side is y = 0: the only step across is a three-block drop,
    // which cost_step prices at IMPASSABLE for a cow and ALLOW_DROP clears.
    for (int z = 0; z < SIDE; z++) {
        for (int x = 0; x < 4; x++) {
            for (int y = 0; y < 3; y++) set_cell(&b, x, y, z, GRACELOADER_ULP_MAT_SOLID);
        }
    }
    solve(&b, 1, 3, 1, 6, 0, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "a cow walked off a three-block ledge (%u)", b.res.status);

    // The same ledge with drops priced, which is what a zombie does: down, and
    // down is a step like any other.
    bench_reset(&b);
    for (int z = 0; z < SIDE; z++) {
        for (int x = 0; x < 4; x++) {
            for (int y = 0; y < 3; y++) set_cell(&b, x, y, z, GRACELOADER_ULP_MAT_SOLID);
        }
    }
    solve(&b, 1, 3, 1, 6, 0, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a priced three-block drop was refused (%u)", b.res.status);
    CHECK(path_is_walkable(&b), "the route down the ledge crosses a cell with nothing under it");
}

static void check_water(void) {
    printf("water: a price and not a wall\n");
    bench_t b;

    // A moat three blocks deep, all the way across the window. The surface has
    // nothing solid under it, so a rule that demanded a floor for every cell
    // would make every pond deeper than one block impassable -- and a zombie on
    // the far bank would answer "no route" while standing in water it could
    // swim across.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) {
        for (int y = 1; y <= 3; y++) set_cell(&b, 3, y, z, GRACELOADER_ULP_MAT_WATER);
    }
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "a deep moat was impassable (%u)", b.res.status);
    CHECK(path_is_walkable(&b), "the swim route crosses a cell that is neither water nor standing");
    int swam = 0;
    for (int k = 0; k < b.res.path_len; k++) {
        if (b.res.path[k * 3] == 3) swam = 1;
    }
    CHECK(swam, "the route did not cross the moat it had to cross");

    // ALLOW_WATER cleared and the same moat is a wall. This is the flag doing
    // its job: the game saying "this creature may not swim at all" without
    // knowing that water is entry 2 of a table.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++) {
        for (int y = 1; y <= 3; y++) set_cell(&b, 3, y, z, GRACELOADER_ULP_MAT_WATER);
    }
    b.req.flags = GRACELOADER_ULP_FLAG_ALLOW_DROP;
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "water was swum with ALLOW_WATER cleared (%u)",
          b.res.status);

    // THE INTERESTING ONE: water crossed only when there is no other way.
    // A pond with a land bridge round it. A hostile creature pays 2 for water
    // and takes the short way; a cow pays 20 and walks round.
    bench_t cow, zombie;
    for (int pass = 0; pass < 2; pass++) {
        bench_t* t = pass == 0 ? &zombie : &cow;
        bench_room(t);
        for (int z = 0; z <= 5; z++) {
            for (int y = 1; y <= 2; y++) {
                set_cell(t, 3, y, z, GRACELOADER_ULP_MAT_WATER);
                set_cell(t, 4, y, z, GRACELOADER_ULP_MAT_WATER);
            }
        }
        if (pass == 1) costs_passive(&t->req);
        solve(t, 1, 1, 1, 6, 1, 1);
        CHECK(t->res.status == GRACELOADER_ULP_PATH_FOUND, "pond: no route (%d)", pass);
        int wet = 0;
        for (int k = 0; k < t->res.path_len; k++) {
            int const x = t->res.path[k * 3], y = t->res.path[k * 3 + 1], z = t->res.path[k * 3 + 2];
            if (cell_of(t, x, y, z) == GRACELOADER_ULP_MAT_WATER) wet++;
        }
        if (pass == 0) CHECK(wet > 0, "a zombie walked round a pond it could swim");
        else CHECK(wet == 0, "a cow swam a pond it could have walked round (%d cells of water)", wet);
        printf("    %s: %u waypoints, %d water cells, cost %u\n", pass == 0 ? "zombie" : "cow", t->res.path_len, wet,
               t->res.path_cost);
    }
}

static void check_limits(void) {
    printf("limits: the search stops when it is told to\n");
    bench_t b;

    // max_expansions is the bound game/pathfind.c puts on a search, and the
    // whole reason the worst case is knowable. A cap of one must answer LIMIT
    // and not keep going.
    bench_room(&b);
    b.req.max_expansions = 1;
    solve(&b, 0, 1, 0, 7, 1, 7);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_LIMIT, "a cap of one expansion was not honoured (%u)",
          b.res.status);
    CHECK(b.res.expansions <= 1u, "the search expanded %u cells with a cap of 1", b.res.expansions);
    CHECK(b.res.path_len == 0, "a search that ran out answered with %u waypoints", b.res.path_len);

    // A cap of zero means "no opinion", and the solver's own bound applies.
    bench_room(&b);
    b.req.max_expansions = 0;
    solve(&b, 0, 1, 0, 7, 1, 7);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "max_expansions=0 broke the search (%u)", b.res.status);

    // A request that is nonsense says so.
    bench_room(&b);
    b.req.side = 4;
    solve(&b, 1, 1, 1, 6, 1, 6);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_BAD_REQUEST, "side=4 was not rejected (%u)", b.res.status);
    b.req.side = SIDE;

    // A goal outside the window is a bad request, not a crash.
    bench_room(&b);
    solve(&b, 1, 1, 1, 9, 1, 1);
    CHECK(b.res.status == GRACELOADER_ULP_PATH_BAD_REQUEST, "an out-of-window goal was not rejected (%u)",
          b.res.status);
}

// The worst case, measured. Not an assertion about how long the LP core takes
// -- this is a host machine -- but an assertion that the worst case is BOUNDED
// at all, which is the thing that makes a 17.5 MHz core an acceptable place to
// run this. The numbers the badge reports come from the mailbox counters, and
// pathfind_report() prints them in microseconds.
static void check_worst_case(void) {
    printf("worst case: bounded, and measured here for scale\n");
    bench_t b;

    // A window with nothing in it, corner to corner. This is the ordinary
    // case, and the interesting result is how SMALL it is: an admissible
    // heuristic makes a straight line, and the search looks at the route and
    // almost nothing else.
    bench_room(&b);
    for (int z = 0; z < SIDE; z++)
        for (int x = 0; x < SIDE; x++) set_cell(&b, x, 0, x, GRACELOADER_ULP_MAT_AIR);  // a few holes

    clock_t const t0 = clock();
    solve(&b, 0, 1, 0, 7, 1, 7);
    double const ms = (double)(clock() - t0) / (double)CLOCKS_PER_SEC * 1000.0;

    CHECK(b.res.status == GRACELOADER_ULP_PATH_FOUND, "corner to corner failed (%u)", b.res.status);
    CHECK(b.res.expansions <= PATHFIND_CORE_MAX_EXPANSIONS, "expanded %u cells, over the cap of %u",
          b.res.expansions, PATHFIND_CORE_MAX_EXPANSIONS);
    CHECK(b.res.generated <= PATHFIND_CORE_MAX_EXPANSIONS * 8u * 6u, "generated %u candidates, over the bound",
          b.res.generated);
    printf("    %u expansions, %u generated, cost %u, %.3f ms on the host\n", b.res.expansions, b.res.generated,
           b.res.path_cost, ms);
    uint16_t const open_cost = b.res.path_cost;

    // THE ACTUAL WORST CASE: a search that cannot succeed and does not know
    // it cannot succeed, so it looks at every cell it can reach first. A lake
    // fills the window -- water is enterable without a floor, so all 512
    // cells are candidates -- and a wall the full height of the window cuts
    // it in half. The search has to exhaust the 256 cells on its own side
    // before it can honestly say "no route", and the heap has to hold them
    // all without dropping any.
    bench_reset(&b);
    for (int i = 0; i < CELLS; i++) b.req.occ[i] = GRACELOADER_ULP_MAT_WATER;
    for (int z = 0; z < SIDE; z++) {
        for (int y = 0; y < SIDE; y++) set_cell(&b, 4, y, z, GRACELOADER_ULP_MAT_SOLID);
    }

    clock_t const w0 = clock();
    solve(&b, 0, 1, 0, 7, 1, 7);
    double const wms = (double)(clock() - w0) / (double)CLOCKS_PER_SEC * 1000.0;

    CHECK(b.res.status == GRACELOADER_ULP_PATH_NOT_FOUND, "a wall across the window was walked through (%u)",
          b.res.status);
    CHECK(b.res.expansions >= 256u, "the search gave up after %u cells, expected at least the 256 it could reach",
          b.res.expansions);
    CHECK(b.res.expansions <= PATHFIND_CORE_MAX_EXPANSIONS, "expanded %u cells, over the cap of %u",
          b.res.expansions, PATHFIND_CORE_MAX_EXPANSIONS);
    printf("    %u expansions, %u generated, %.3f ms on the host\n", b.res.expansions, b.res.generated, wms);

    // And the same search a hundred times, which is roughly what a busy minute
    // of a herd looks like, to show the arrays are re-initialised and not
    // carrying state from one request to the next.
    for (int i = 0; i < 100; i++) {
        bench_t r;
        bench_room(&r);
        solve(&r, 0, 1, 0, 7, 1, 7);
        if (r.res.status != GRACELOADER_ULP_PATH_FOUND || r.res.path_cost != open_cost) {
            CHECK(0, "run %d of the same search answered differently (%u, cost %u)", i, r.res.status,
                  r.res.path_cost);
            break;
        }
    }
}

int main(void) {
    check_publish();
    check_flat_room();
    check_start_and_goal();
    check_base_mask();
    check_walls();
    check_fence();
    check_chasm();
    check_water();
    check_limits();
    check_worst_case();

    if (s_fail) {
        printf("\npathfindcheck: %d FAILURE(S)\n", s_fail);
        return 1;
    }
    printf("\npathfindcheck: all checks passed\n");
    return 0;
}
