// =====================================================================
//  SynthMiner  --  the app skeleton
// ---------------------------------------------------------------------
//  The whole app for now: one block turning in front of the camera, lit
//  by a sun. It is here to prove the shape of an engine app end to end
//  -- run loop, scene, lighting, input -- and to be the thing the block
//  world grows out of.
//
//  The engine owns the loop (se_run): device bootstrap, the frame clock,
//  the input pump, the device-global keys, vsync and the blit. This file
//  is content plus per-frame logic, which is the whole point of the
//  inversion: see synthengine3D/docs/architecture.md.
//
//  What is deliberately NOT here yet: the world, a mesh builder,
//  textures, a camera that moves with the player. Those arrive with the
//  game.
// =====================================================================

#include <math.h>
#include <string.h>
#include <time.h>
#include "audio/audio.h"
#include "bsp/power.h"
#include "audio/music.h"
#include "common/trace.h"

// Which build this is, the same one the test kit reports. Through
// common/build_id.h, because a local fallback here without the include
// is exactly how every trace file came to say "unknown" (F-129).
#include "common/build_id.h"
#include "audio/sfx.h"
#include "bsp/device.h"
#include "common/texcache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "game/daytime.h"
#include "fred/fred.h"
#include "game/benchpath.h"
#include "game/flycam.h"
#include "game/raycast.h"
#include "game/hud.h"
#include "game/input.h"
#include "game/interact.h"
#include "game/membench.h"
#include "game/pathfind.h"
#include "game/player.h"
#include "game/replay.h"
#include "items/item_entity.h"
#include "game/tick.h"
#include "gl_input.h"
#include "graceloader.h"
#include "i18n/i18n.h"
#include "math/mesh_render.h"
#include "synthengine3d.h"  // the whole public API
#include "testkit/devtest.h"
#include "testkit/profile.h"
#include "testkit/report.h"
#include "testkit/showtime.h"
#include "ui/icons.h"
#include "ui/amount_ui.h"
#include "ui/bench_ui.h"
#include "ui/cheat_ui.h"
#include "ui/chest_ui.h"
#include "ui/craft_ui.h"
#include "ui/composter_ui.h"
#include "fred/beast.h"
#include "ui/maker_ui.h"
#include "ui/stove_ui.h"
#include "ui/smith_ui.h"
#include "ui/furnace_ui.h"
#include "se_stream.h"
#include "ui/menu.h"
#include "ui/settings.h"
#include "ui/title.h"
#include "voxel/voxel_sky.h"
#include "vfd.h"
#include "world/chunk.h"
#include "world/chunk_render.h"
#include "world/chunk_worker.h"
#include "world/chunkmesh.h"
#include "world/blockupdate.h"
#include "world/blockent.h"
#include "world/crops.h"
#include "world/light.h"
#include "world/dimension.h"
#include "world/dimension_switch.h"
#include "world/mineshaft.h"
#include "world/region.h"
#include "testkit/screenshot.h"
#include "world/datadir.h"
#include "world/vfs_compat.h"
#include "world/worldgen.h"
#include "world/worldstore.h"

static char const TAG[] = "synthminer";

// The near clip plane has to be closer than the nearest thing the eye
// can legitimately be to, or that thing is clipped away and the player
// sees through the world. Two cases, and the ceiling is the tight one:
//
//   a wall they are touching   half the body width          0.30
//   a ceiling they stand under h - eye height = 1.8 - 1.62  0.18
//
// Set in CMakeLists.txt, where the reasoning is; checked here, where
// both numbers are visible at once. It was 0.5 and you could put your
// face through a tree.
_Static_assert(RENDER_NEAR_CLIP_Z < (double)(PHYS_PLAYER_H - PHYS_PLAYER_EYE),
               "the near clip plane is further than the player's head is from a ceiling: "
               "they will see through it");
_Static_assert(RENDER_NEAR_CLIP_Z < (double)(PHYS_PLAYER_W * 0.5f),
               "the near clip plane is further than the player's eye is from a wall they touch: "
               "they will see through it");

// How many finished chunk jobs to take delivery of per frame.
//
// Taking delivery is a pointer swap and a free, so the budget only
// needs to stop a burst landing as one dropped frame -- and it has to
// be big enough to keep up with what is asked for, or the worker fills
// its result queue, blocks, and stops loading chunks as well. Two was
// right when a chunk had three meshes. It now has twelve (CH_MESH_N),
// and two a frame is about thirty a second against a fast flight's
// ninety: the world falls behind the camera and looks like it is
// reloading itself. Eight covers it with room to spare, and each one
// is a quarter the size it used to be.
#define CHUNK_RESULTS_PER_FRAME 8

// --- Quarter-resolution rendering -----------------------------------------
//
// The scene is drawn at half the width and half the height -- a quarter
// of the pixels -- into a PSRAM layer, which the PPA then scales back up
// onto the screen for nothing. This is the single biggest lever the
// engine offers a voxel view, because that view is fill-bound: textured
// fill runs at about 5 Mpx/s, so a screenful of textured blocks costs
// tens of milliseconds whatever the triangle count (F-03).
//
// The cost is sharpness: the PPA's scaler interpolates, so the result is
// soft rather than crisp 2x2 blocks. That is the trade the graphics menu
// will expose (D-06); half is the default because full resolution
// measured 7.8 fps.
#define JOB_UPSCALE 1u

static se_ppa_layer_t s_half;
// Whether the half-size layer exists. Whether it is USED is the
// player's choice (settings_half_res); this is whether it can be.
static bool           s_half_ok = true;

// --- The camera ---------------------------------------------------------
//
// There is no player yet (block 2), so the world is looked at two ways,
// and which one is in charge is decided by whether a test is running:
//
//   A TEST IS RUNNING   a fixed circular path, a pure function of the
//                       show clock. That is what makes the `shots`
//                       framebuffer hashes mean anything and the `perf`
//                       numbers comparable between runs (devtest.h).
//
//   NOBODY IS WATCHING  free flight off the keyboard (game/flycam.h),
//                       so the world can be looked at from wherever it
//                       is suspected of being wrong.
//
// The scripted path is also what answers the question the whole render
// plan rests on: what does a real voxel view cost?

#define FLY_SPEED  6.0f   // blocks a second
#define FLY_RADIUS 90.0f  // of the circle it walks
#define FLY_EYE_H  3.0f   // above the ground below it
#define FLY_PITCH  0.18f  // POSITIVE IS DOWN (se_scene.c, camera_build_basis)

static double   s_time_off;  // show time subtracted while paused
static double   s_paused_at;
static bool     s_flying = true;
static flycam_t s_free;
static bool     s_free_ready;  // the free camera has been put somewhere sensible

// --- Walking, rather than flying ----------------------------------------
//
// Block 3. The player is the default now; the free camera is still
// there on a key, because looking at the world from above is how half
// the render bugs so far were found.
//
// WHO DRIVES THE CAMERA:
//   a test is running   the scripted circle, a pure function of the
//                       show clock, so `shots` hashes mean something
//   F key               the free camera (flycam.h)
//   otherwise           the player (player.h), at a fixed 20 Hz

typedef enum { CAM_PLAYER = 0, CAM_FREE, CAM_SCRIPTED } cam_mode_t;

// --- What the app is doing ------------------------------------------------
//
// The title runs on its own scratch world (ui/title.h), so entering the
// game means closing that and opening a real one. That is the whole
// reason this is a state machine rather than a flag: the WORLD changes
// with the screen, and the chunk store has to be told.
typedef enum {
    APP_TITLE = 0,  // "SynthMiner" in blocks over a generated meadow
    APP_PLAY,       // a real world, open and saving
    APP_LOADING,    // generating what the next state will look at, with a progress bar
    APP_SAVING,     // writing the world out before leaving it, with the same
} app_state_t;

static app_state_t s_app = APP_TITLE;
// When the current world was opened. The trace's times are seconds from
// here, so a line in the file means something without knowing when the
// badge booted.
static int64_t     s_world_t0_us;
static double      s_title_t0;

static bool enter_title(void);
static bool enter_world(int slot, bool create, char const* name, uint32_t seed);
static void save_world(char const* why);
static void save_world_ex(char const* why, bool wait);
// How much of the world has to be there before play starts (D-26).
typedef enum {
    LOAD_GATE_ALL = 0,  // everything in the view distance
    LOAD_GATE_3X3,      // the nine chunks around the player, and no more
} load_gate_t;

static void start_loading(double wx, double wz, app_state_t next, char const* what, load_gate_t gate);

// THE CROSSING (Part M). The order -- save, drain, release, free the
// meshes, record -- belongs to world/dimension_switch.h; what is here is
// the part only the app can do: the arrival point and the nine chunks
// around it.
//
// `known_y` is an arrival height the caller already KNOWS -- the cell of
// the bed a death sends the player back to -- or ARRIVAL_Y_UNKNOWN to let
// the terrain answer for itself.
#define ARRIVAL_Y_UNKNOWN (-1)
static bool cross_to(dimension_t to, double wx, double wz, bool far_end, int known_y);
static bool check_crossing(void);

// Whether the shaft the player is standing in may be crossed again. It
// has to be stepped out of first, because the cell the player arrives in
// is a shaft too -- the trigger is stateless, so nothing would stop the
// bounce (check_crossing).
static bool s_cross_armed;
static bool s_cross_said;

// The column just crossed, and whether its far end still has to be built
// (open_crossed_shaft). Only a SHAFT crossing asks for one: a respawn at the
// bed is not a crossing the player chose a column for, and building a shaft
// there would be another shaft that appeared without anybody building it.
static bool    s_cross_stamp;
static int32_t s_cross_sx, s_cross_sz;
// How many more attempts the far end gets before we stop trying. The load
// that follows a crossing is gated on the nine chunks around the column, so
// the first attempt has everything it needs; the retries are for the case
// where the load gave up early (LOAD_GUARD) and the chunk is still on its
// way. Trying for ever would be a `world_set` a frame on a column that is
// never going to take it.
static int s_cross_tries;

// How many ticks until the next attempt. A crossing drains the worker, and
// doing that every tick on a card that is not answering would be a stall
// every frame. One attempt when the player steps in, then one a second
// later, is enough to know whether the shaft can open.
#define CROSS_RETRY_TICKS 30
static int s_cross_wait;
// The far end of a crossing gets this many attempts (open_crossed_shaft).
#define CROSS_TRIES 20

// --- The time of day ------------------------------------------------------
//
// The world's clock (world_meta_t.time_of_day) moves one tick per
// simulation tick while a world is played, and everything the sky and
// the light need comes from it (game/daytime.h), worked out once a
// frame. The title stands at a fixed morning.
#define TITLE_TIME (DAY_START + 2500)

// How much a sealed cave gets from its directional light. There is no
// sun down there and no hole in the ceiling for one to come through
// (D-139), so the 0.45 the sky gives is far too much: it would shade
// every face as if a sun were overhead. Enough to keep the sides of a
// block from reading flat, and no more. Provisional, like the rest of
// Part M's numbers.
#define DEEP_DIR_LIGHT 0.18f

static daytime_t s_day;

// A screenshot asked for (SM_SCREENSHOT), and the line that says where it
// went (take_screenshot).
static bool   s_shot_wanted;
static char   s_shot_msg[64];
static double s_shot_msg_until;

// The position overlay (SM_INFO, Backspace by default).
static bool s_info;

// Fred (fred/fred.h): his walk cycle and the swing of his arm, advanced
// each frame from what the player is doing -- drawing, not simulation,
// so they need not be replayable.
#define FRED_BACK      4.0f   // third person: blocks behind his eyes
#define FRED_STROKES   1.8f   // swings a second while mining
static float s_walk, s_stride, s_swing_t;
// The swing of an ATTACK (D-158) runs on the same stroke curve as the
// pick, but it is fired by an event rather than held: player_tick counts
// every swing onto player_t::attack_anim, and this ramps 0 -> 1 once per
// swing.  1.0 means nothing is swinging.
static float     s_attack_t = 1.0f;
static uint32_t  s_attack_seen;
// The `replay_third` test scene: third person for this run only, without
// touching the player's settings.txt.
static bool  s_force_third;
// ... and `replay_left`: third person, left-handed, likewise for this run only.
static bool  s_force_left;

// Test-only overrides for the replay scenes (see content_select).
static int  s_force_view = -1;
static bool s_force_noclouds, s_force_nolight;
// ... and `_fullres`, which renders at full resolution for the run
// whatever the half-resolution setting says. It outlived its sibling
// `_banded`: the banded renderer was measured against the z-buffer over
// the bench flight and removed (G6, D-89), so there is only one
// renderer to select now.
static bool s_force_fullres;

// --- The benchmark flight (game/benchpath.h) --------------------------
//
// `bench_gen` generates the world and writes it; `bench` and its
// suffixes fly the same path over what is on the card. The measurement
// starts only once the world is resident, so the frames spent waiting
// are not averaged into it (F-91).
static bool   s_bench_scene;   // flying the bench path
static bool   s_bench_gen;     // ... to generate it, not to measure
static double s_bench_gen_d;   // how far along the path the cursor is
static bool   s_bench_settled; // the measurement's clock has been started

// Between stops when generating: half a chunk, so no column is ever
// outside some stop's view distance and the corridor comes out whole.
#define BENCH_GEN_STEP 8.0

static int view_setting(void) {
    return s_force_view >= 0 ? s_force_view : settings_view();
}

static bool left_handed(void) {
    return s_force_left || settings_left_handed();
}

static bool third_person(void) {
    return s_force_third || settings_third_person();
}

// Replays (game/replay.h). A recording is started and stopped with R
// in a world; a replay is played by the `replay` test scene, on a
// scratch world of the recorded seed. `s_replay_t0` is the show time of
// its first tick, so a test that SETS the clock still gets the tick
// that belongs to that moment.
static double s_replay_t0;
// This run is a replay scene: the player keeps the camera even under a
// test, since the replay is itself the reproducible thing a test wants.
static bool   s_in_replay;
// This run is the `play` scene: a real world, a real player camera and a
// scripted walk, so a test can run THE SIMULATION -- the ticks, the animals
// and the coprocessor routes -- with nobody at the keyboard. Every other
// scene is a camera; this one is a game (claudeplans/pathfinding.md, U-11).
static bool   s_in_play;
static bool   s_play_seeded;  // the animals are placed once, when the player lands
static int    s_play_tick;    // where in the walk pattern this tick is
static bool enter_play(void);
static bool enter_replay(void);
static bool run_savecheck(void);
static bool enter_bench(bool generate);
static bool enter_flight(void);
// The title's clock. A test scene can move it ("title_night") to look at
// the night sky without playing through a day.
static int64_t   s_title_time = TITLE_TIME;
static uint8_t   s_lut[256];  // light byte -> brightness, for mesh_render

// What being underwater looks like (D-86). The two tint factors are
// 0..32, where 32 leaves a channel alone: red and green come down to
// about four tenths, blue stays near full, which is what water does to
// light. WATER_ARGB is both the sky and the fog -- from under the
// surface the distance IS more water, so the two are the same colour,
// and it is dark because the light has been through metres of it.
#define WATER_TINT_RG 13u
#define WATER_TINT_B  27u
#define WATER_ARGB    0xFF14375Fu

static player_t     s_player;
static tick_clock_t s_tick;
static bool         s_player_ready;
static cam_mode_t   s_cam_mode = CAM_PLAYER;
// What actually drove the camera this frame. Not the same as
// s_cam_mode: a running test overrides it, and on_render has to agree
// with on_update about which it was or the overlay describes a camera
// that is not the one being drawn.
static cam_mode_t   s_cam_effective = CAM_PLAYER;
static int          s_ticks_last_frame;

static double fly_time(void) {
    return (s_flying ? showtime_now() : s_paused_at) - s_time_off;
}

// Where the scripted camera is, in WORLD coordinates. The render origin
// turns this into the small numbers the scene sees.
// The "farlands" scene flies this instead: from 64 blocks east of the
// Far Lands edge towards it at walking pace, looking west at the wall,
// and stops 12 blocks short.
static bool s_fl_scene;
#define FL_SCENE_START 64.0
#define FL_SCENE_STOP  12.0
#define FL_SCENE_SPEED 4.3  // blocks a second: walking (PL_WALK at 20 Hz)

static void fly_pose(double t, double* wx, double* wz, float* yaw) {
    if (s_fl_scene) {
        double d = FL_SCENE_START - FL_SCENE_SPEED * t;
        if (d < FL_SCENE_STOP) d = FL_SCENE_STOP;
        *wx  = (double)FARLANDS_X_DEFAULT + d;  // a scratch world: the default edge
        *wz  = 40.5;
        *yaw = (float)(-M_PI / 2.0);  // forward (sin yaw, cos yaw) = (-1, 0): west
        return;
    }
    if (s_bench_scene) {
        bench_path_at(t, wx, wz, yaw);
        return;
    }
    double const a = (double)FLY_SPEED * t / (double)FLY_RADIUS;
    *wx            = cos(a) * (double)FLY_RADIUS;
    *wz            = sin(a) * (double)FLY_RADIUS;
    // Along the direction of travel, which is d/da of the position:
    // (-sin a, cos a). The engine's forward in x and z is
    // (sin yaw, cos yaw), so the yaw that matches both components is
    // -a. (The showreel's +pi/2 matched neither, and the flight has
    // been looking sideways ever since.)
    *yaw           = (float)(-a);
}

// This frame's camera, in world coordinates, filled in on_update and
// used by on_render. One place decides, so the streaming and the
// drawing can never disagree about where the eye is.
static struct {
    double wx, wz;
    float  wy, yaw, pitch;
} s_cam;

// --- Memory ---------------------------------------------------------------
//
// What is actually free, logged at boot. The resident chunk set is by
// far this game's largest allocation (chunk.h: 256 slots x 32 KiB), and
// how many chunks can be resident is what sets the view distance -- so
// the free figure is a design input, not a curiosity. Logged before and
// after the slab so both the headroom and the cost are on record.
//
// Called from on_init, which the engine runs AFTER its own bootstrap:
// the two framebuffers, the depth plane and the geometry lists are
// already allocated by then, so this is the memory the game really has.
static void log_memory(char const* when) {
    size_t const ps_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t const ps_big  = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    size_t const in_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t const in_big  = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "mem %-14s PSRAM %u KiB free (largest %u KiB) | internal %u KiB free (largest %u KiB)", when,
             (unsigned)(ps_free / 1024), (unsigned)(ps_big / 1024), (unsigned)(in_free / 1024),
             (unsigned)(in_big / 1024));
}

// Where the internal SRAM has gone, once, at boot.
//
// "Free" on its own does not answer that: it says how much is left, not
// what took the rest or whether any of it is ours to give back. This
// prints the heap totals AND the addresses of the three kinds of
// storage the app has, because the decisive question -- does an app's
// .bss cost internal SRAM? -- is answered by which region a static
// lives in, and nothing else.
static void log_memory_map(void) {
    static int s_probe;  // a plain static: wherever .bss went, this went
    void*      internal = heap_caps_malloc(64, MALLOC_CAP_INTERNAL);
    void*      psram    = heap_caps_malloc(64, MALLOC_CAP_SPIRAM);

    multi_heap_info_t in, ps;
    heap_caps_get_info(&in, MALLOC_CAP_INTERNAL);
    heap_caps_get_info(&ps, MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "internal heap: %u KiB free of %u KiB (%u KiB used, %u blocks), low water %u KiB",
             (unsigned)(in.total_free_bytes / 1024), (unsigned)((in.total_free_bytes + in.total_allocated_bytes) / 1024),
             (unsigned)(in.total_allocated_bytes / 1024), (unsigned)in.allocated_blocks,
             (unsigned)(in.minimum_free_bytes / 1024));
    ESP_LOGI(TAG, "PSRAM heap:    %u KiB free of %u KiB (%u KiB used, %u blocks)",
             (unsigned)(ps.total_free_bytes / 1024), (unsigned)((ps.total_free_bytes + ps.total_allocated_bytes) / 1024),
             (unsigned)(ps.total_allocated_bytes / 1024), (unsigned)ps.allocated_blocks);
    ESP_LOGI(TAG, "addresses: app static %p | internal alloc %p | PSRAM alloc %p", (void*)&s_probe, internal, psram);
    ESP_LOGI(TAG, "the app's own statics are in %s",
             ((uintptr_t)&s_probe ^ (uintptr_t)psram) < 0x08000000u ? "PSRAM (kbelf loads app.so there)"
                                                                   : "INTERNAL SRAM");
    heap_caps_free(internal);
    heap_caps_free(psram);
}

// --- The test kit ---------------------------------------------------------
//
// The kit drives the app over the debug console: the host asks for a
// test, the app runs it inside this frame loop, reports, and returns to
// the launcher by itself, so `make cycle` needs nobody at the badge.
// It only needs to be able to name a piece of content, start it, and
// say how far in it is (devtest.h).
//
// Today there is one: the block. When the streaming world and the input
// replay arrive (steps 2 and 3), this is where the replay scenes get
// named, and `select` starts one from its beginning.

static char const* s_content = "block";
static double      s_content_t0;

// The scenes a test can ask for. "block" is the default flight; the
// three view distances are that same flight with the graphics setting
// the menu will offer (D-06), so `perf scene=far` measures what a
// player choosing Far actually gets -- frame rate AND the PSRAM the
// meshes hold, which is the half of the cost a frame rate never shows.
static struct {
    char const* name;
    int         preset;  // -1: leave the view alone
} const SCENES[] = {
    {"block", -1},
    {"title", -1},
    {"title_night", -1},
    {"near", 0},
    {"medium", 1},
    {"far", 2},
};

static bool content_select(char const* name) {
    if (name == NULL) return false;
    s_fl_scene = false;
    s_in_play  = false;  // every scene but "play" is a camera again
    // Any scene may be asked for in a language: `scene=menu_settings.de`.
    // It lasts for this run, like the other scene options, and never
    // reaches settings.txt -- it is here so a screenful of Bulgarian can
    // be photographed without anybody's saved settings being touched.
    static char base[48];  // the size of the scene buffers below
    char const* dot = strrchr(name, '.');
    if (dot != NULL) {
        sm_lang_t lang;
        if (i18n_language_from_code(dot + 1, &lang)) {
            i18n_set_language(lang);
            i18n_load_overrides(SM_DATA_DIR);
            snprintf(base, sizeof(base), "%.*s", (int)(dot - name), name);
            name = base;
            ESP_LOGI(TAG, "scene language: %s", i18n_language_code(lang));
        }
    }
    // "savecheck" -- block 5's acceptance: 200 edits through a save.
    if (strcmp(name, "savecheck") == 0) {
        s_content    = "savecheck";
        s_content_t0 = showtime_now();
        return run_savecheck();
    }
    // "replay" -- play replays/test.smr (or the last recording) on a
    // scratch world: the reproducible walk the perf and shots tests want.
    // Options follow as _words, for measuring one feature against another
    // on the same walk: third, left, near / medium / far, nolight,
    // noclouds, banded, fullres. They last for this run only; settings.txt
    // is untouched.
    if (strcmp(name, "replay") == 0 || strncmp(name, "replay_", 7) == 0) {
        static char scene[48];
        snprintf(scene, sizeof(scene), "%s", name);
        s_content       = scene;
        s_content_t0    = showtime_now();
        s_force_third   = strstr(name, "_third") != NULL || strstr(name, "_left") != NULL;
        s_force_left    = strstr(name, "_left") != NULL;
        s_force_view    = strstr(name, "_near") ? 0 : strstr(name, "_medium") ? 1 : strstr(name, "_far") ? 2 : -1;
        s_force_noclouds = strstr(name, "_noclouds") != NULL;
        chunkmesh_set_lighting(strstr(name, "_nolight") == NULL);
        s_force_nolight = strstr(name, "_nolight") != NULL;
        s_bench_scene = false;
        s_bench_gen   = false;
        s_force_fullres = strstr(name, "_fullres") != NULL;
        return enter_replay();
    }
    // "bench" -- the renderer benchmark over the PERSISTED bench world
    // (game/benchpath.h). "bench_gen" makes that world and writes it;
    // it has to be run once before any of the others will start.
    // `_fullres` renders at full resolution for the run.
    if (strcmp(name, "bench") == 0 || strncmp(name, "bench_", 6) == 0) {
        static char scene[48];
        snprintf(scene, sizeof(scene), "%s", name);
        s_content        = scene;
        s_content_t0     = showtime_now();
        s_time_off       = s_content_t0;
        s_bench_scene    = true;
        s_bench_gen      = strcmp(name, "bench_gen") == 0;
        s_fl_scene       = false;
        s_flying         = true;
        s_force_third    = false;
        s_force_left     = false;
        // The bench world is measured at ONE view distance whatever
        // settings.txt says, or two runs are not comparable.
        s_force_view     = 0;
        s_force_noclouds = false;
        s_force_nolight  = false;
        s_force_fullres  = strstr(name, "_fullres") != NULL;
        chunkmesh_set_lighting(true);
        return enter_bench(s_bench_gen);
    }
    // "flight" -- the scripted debug flight (fly_pose) over a scratch world
    // of the old flyover's seed: the scene the frame rates of 2026-09-21
    // were measured on (F-36, F-39), so today's build can be held against
    // them. Near view unless told otherwise; _nolight / _noclouds as for
    // the replays, and _fullres.
    // "farlands" -- walk up to the Far Lands wall (fly_pose), same options.
    if (strcmp(name, "flight") == 0 || strncmp(name, "flight_", 7) == 0 || strcmp(name, "farlands") == 0 ||
        strncmp(name, "farlands_", 9) == 0) {
        static char scene[48];
        s_fl_scene = strncmp(name, "farlands", 8) == 0;
        snprintf(scene, sizeof(scene), "%s", name);
        s_content        = scene;
        s_content_t0     = showtime_now();
        s_time_off       = s_content_t0;
        s_flying         = true;
        s_force_third    = false;
        s_force_left     = false;
        s_force_view     = strstr(name, "_medium") ? 1 : strstr(name, "_far") ? 2 : 0;
        s_force_noclouds = strstr(name, "_noclouds") != NULL;
        s_force_nolight  = strstr(name, "_nolight") != NULL;
        s_bench_scene = false;
        s_bench_gen   = false;
        s_force_fullres  = strstr(name, "_fullres") != NULL;
        chunkmesh_set_lighting(!s_force_nolight);
        return enter_flight();
    }
    // "play" -- the game, not a camera: a scratch world, the player on foot
    // at their spawn, a handful of animals placed around them, and a scripted
    // walk. It is the only scene that runs the simulation, which makes it the
    // only scene that can show the coprocessor routes working (or not) from
    // the console alone: `make cycle TEST="perf scene=play secs=20"`.
    // Options: _near / _medium / _far for the view distance.
    if (strcmp(name, "play") == 0 || strncmp(name, "play_", 5) == 0) {
        static char scene[48];
        snprintf(scene, sizeof(scene), "%s", name);
        s_content        = scene;
        s_content_t0     = showtime_now();
        s_time_off       = s_content_t0;
        s_flying         = false;  // on foot: the player walks where they stand
        s_fl_scene       = false;
        s_bench_scene    = false;
        s_bench_gen      = false;
        s_force_third    = false;
        s_force_left     = false;
        s_force_view     = strstr(name, "_medium") ? 1 : strstr(name, "_far") ? 2 : 0;
        s_force_noclouds = strstr(name, "_noclouds") != NULL;
        s_force_nolight  = strstr(name, "_nolight") != NULL;
        s_force_fullres  = strstr(name, "_fullres") != NULL;
        s_play_seeded    = false;
        s_play_tick      = 0;
        chunkmesh_set_lighting(!s_force_nolight);
        return enter_play();
    }
    // "menu_<screen>" -- the title with one menu screen open over it.
    // An underscore, not a colon: the scene name is part of the shot's
    // file name, and FAT refuses a colon.
    if (strncmp(name, "menu_", 5) == 0) {
        if (s_app != APP_TITLE) {
            save_world("a test asked for a menu");
            enter_title();
        }
        if (!menu_show(name + 5)) return false;
        s_content    = "title";
        s_content_t0 = showtime_now();
        s_title_t0   = s_content_t0;
        return true;
    }
    for (size_t i = 0; i < sizeof(SCENES) / sizeof(SCENES[0]); i++) {
        if (strcmp(name, SCENES[i].name) != 0) continue;
        s_content    = SCENES[i].name;
        s_title_time = strcmp(name, "title_night") == 0 ? TITLE_TIME + DAY_TICKS / 2 + 3000 : TITLE_TIME;
        s_content_t0 = showtime_now();
        s_time_off   = s_content_t0;  // the content's own t = 0
        // The title is a pure function of ITS clock, so a test's t = 0
        // has to be the title's t = 0 or a shot hash means nothing.
        s_title_t0 = s_content_t0;
        s_flying     = true;
        if (SCENES[i].preset >= 0) {
            sm_view_t const v = sm_view_preset(SCENES[i].preset);
            chunk_render_set_view(&v);
            ESP_LOGI(TAG, "scene '%s': draw %d blocks, load radius %d, evict %d", SCENES[i].name, (int)v.draw_dist,
                     v.load_radius, v.evict_radius);
        }
        return true;
    }
    return false;
}
static float content_duration(void) {
    // The bench flight is exactly as long as its path; everything else
    // runs until the harness stops it.
    return s_bench_scene && !s_bench_gen ? (float)BENCH_SECS : -1.0f;
}
static double content_started(void) {
    return s_content_t0;
}
static char const* content_name(void) {
    return s_content;
}
static char const* content_shot(void) {
    return "";
}

static devtest_content_t const CONTENT = {
    .select    = content_select,
    .duration  = content_duration,
    .started   = content_started,
    .name      = content_name,
    .shot_name = content_shot,
};

static devtest_config_t const TEST = {
    .app      = "at.cavac.synthminer",
    .shot_dir = SCREENSHOT_DIR,
    .content  = &CONTENT,
};

// Once a second: the frame rate the kit reports, and the phase split.
static void frame_stats(void);

static void frame_stats(void) {
    static int64_t s_window_us;
    static int     s_frames;
    static int64_t s_last_us;

    int64_t const now = esp_timer_get_time();
    if (s_last_us != 0) s_window_us += now - s_last_us;
    s_last_us = now;
    s_frames++;

    // The present is the one phase the app cannot wrap in a begin/end
    // pair: it runs after on_render returns. It reports itself afterwards
    // instead, so this reads the PREVIOUS frame's present and charges it
    // to this one -- over a reporting period, the same number. Without it
    // "blit" and "vsync" print 0.0 and the present hides in the residual,
    // which is where the page flip's cache write-back would go missing
    // (F-88); the renderer comparison needs it on the record.
    int64_t blit_us = 0, vsync_us = 0;
    se_present_stats(&blit_us, &vsync_us);
    prof_add(PROF_BLIT, blit_us);
    prof_add(PROF_VSYNC, vsync_us);

    prof_frame();

    if (s_window_us < 1000000) return;

    float const fps      = (float)s_frames * 1000000.0f / (float)s_window_us;
    float const frame_ms = (float)s_window_us / 1000.0f / (float)s_frames;
    devtest_period(fps, frame_ms);

    char split[192];
    prof_flush(split, sizeof(split), frame_ms);
    ESP_LOGI(TAG, "%s", split);

    int tested = 0, passed = 0, drawn = 0, sections = 0, resident = 0, missing = 0;
    mesh_submit_counters(&tested, &passed);
    chunk_render_stats(&drawn, &sections, &resident, &missing);
    int     flat_n = 0, tex_n = 0, lines_n = 0;
    int64_t unused_us = 0;
    scene_raster_stats(&flat_n, &lines_n, &unused_us, &unused_us);
    scene_textured_stats(&tex_n, &unused_us);
    ESP_LOGI(TAG,
             "world: %d chunks / %d sections drawn of %d resident (%d missing), %d tris tested -> %d submitted "
             "(flat %d/%d, textured %d/%d)",
             drawn, sections, resident, missing, tested, passed, flat_n, SE_SCENE_TRI_CAP, tex_n,
             SE_SCENE_TEXTURED_TRI_CAP);

    int     gen_n[2];
    int64_t gen_us[2];
    chunk_worker_gen_stats(&gen_n[0], &gen_us[0], &gen_n[1], &gen_us[1]);
    if (gen_n[0] + gen_n[1] > 0) {
        ESP_LOGI(TAG, "generated: %d ordinary chunks at %.1f ms, %d Far Lands at %.1f ms", gen_n[0],
                 gen_n[0] ? (double)gen_us[0] / 1000.0 / gen_n[0] : 0.0, gen_n[1],
                 gen_n[1] ? (double)gen_us[1] / 1000.0 / gen_n[1] : 0.0);
    }

    // A full list drops in submission order, so anything here is a hole
    // in the picture -- a corner of the world, a chunk, half a title.
    int dropped_tri = 0, dropped_ttri = 0;
    scene_drop_stats(&dropped_tri, &dropped_ttri);
    if (dropped_tri > 0 || dropped_ttri > 0) {
        ESP_LOGW(TAG, "GEOMETRY DROPPED: %d flat past the %d cap, %d textured past %d -- the view is incomplete",
                 dropped_tri, SE_SCENE_TRI_CAP, dropped_ttri, SE_SCENE_TEXTURED_TRI_CAP);
    }

    if (s_app == APP_PLAY) {
        ESP_LOGI(TAG, "player at %.2f %.2f %.2f%s", s_player.body.x, s_player.body.y, s_player.body.z,
                 phys_fits(&s_player.body, s_player.body.x, s_player.body.y, s_player.body.z) ? "" : " INSIDE A BLOCK");
    }

    // The streaming's flow, as rates. A world that lags behind the
    // camera looks the same whatever the cause: this says which it is.
    static chunk_worker_flow_t prev;
    static int                 prev_evicted;
    chunk_worker_flow_t        f;
    chunk_worker_flow(&f);
    int const evicted = chunk_render_evicted();
    ESP_LOGI(TAG, "stream/s: asked %d applied %d refused %d | loaded %d meshed %d saved %d evicted %d | queue %d/%d",
             f.asked - prev.asked, f.applied - prev.applied, f.refused - prev.refused, f.loaded - prev.loaded,
             f.meshed - prev.meshed, f.saved - prev.saved, evicted - prev_evicted, f.in_flight, f.capacity);
    prev         = f;
    prev_evicted = evicted;

    // What the CARD costs. Generation is already above; this is the
    // filesystem, which is the half that a region directory full of
    // files -- or a handle cache earning its keep -- shows up in.
    static chunk_worker_io_t prev_io;
    chunk_worker_io_t        io;
    chunk_worker_io_stats(&io);
    int const load_n = io.load_n - prev_io.load_n, save_n = io.save_n - prev_io.save_n;
    int const load_avg = load_n > 0 ? (int)((io.load_us - prev_io.load_us) / load_n) : 0;
    int const save_avg = save_n > 0 ? (int)((io.save_us - prev_io.save_us) / save_n) : 0;
    int const comp_n = io.compact_n - prev_io.compact_n;
    int const comp_avg = comp_n > 0 ? (int)((io.compact_us - prev_io.compact_us) / comp_n) : 0;
    if (load_n > 0 || save_n > 0) {
        ESP_LOGI(TAG, "card/s: %d load at %.1f ms (worst %.1f) | %d save at %.1f ms (worst %.1f)", load_n,
                 load_avg / 1000.0, io.load_max / 1000.0, save_n, save_avg / 1000.0, io.save_max / 1000.0);
    }
    // The physics queue, per second like the card numbers: the running
    // totals are reset here so `fired` and `dropped` read as a rate and
    // `peak` as the worst of the last second, not of the session.
    blockupdate_stats_t const phys = blockupdate_stats();
    blockupdate_stats_reset();
    if (phys.dropped > 0) {
        ESP_LOGW(TAG, "physics/s: %d update(s) REFUSED -- the queue is full (%d cells waiting)", phys.dropped,
                 phys.pending);
    }
    int const failed = io.save_failed - prev_io.save_failed;
    if (failed > 0) {
        ESP_LOGE(TAG, "card/s: %d chunk write(s) REFUSED BY THE CARD -- kept in memory and retried", failed);
    }
    // A different fault, and the one that used to be silent: the section
    // buffer filled, so the chunk went down with fewer records than it
    // held. The save still succeeded and the chunk was still evicted --
    // what is lost is the record, and here permanently, because a chunk
    // is rolled once (D-146).
    int const secdrop = io.section_dropped - prev_io.section_dropped;
    if (secdrop > 0) {
        ESP_LOGE(TAG, "card/s: %d record(s) LOST to a full section buffer -- written without them", secdrop);
    }
    int const paced = io.paced_ms - prev_io.paced_ms;
    if (paced > 0) {
        ESP_LOGW(TAG, "card/s: waited %d ms across %d pause(s) for the card to finish its own work", paced,
                 io.paced_n - prev_io.paced_n);
    }
    if (comp_n > 0) {
        ESP_LOGI(TAG, "card/s: %d region compaction(s) at %.1f ms (worst %.1f)", comp_n, comp_avg / 1000.0,
                 io.compact_max / 1000.0);
    }
    prev_io = io;

    // What the meshes are holding. The 8 MiB chunk slab is fixed at
    // boot; this is the part that grows with the view distance.
    int          mesh_n = 0, chunk_n = 0;
    size_t const mesh_bytes = chunk_store_mesh_bytes(&mesh_n, &chunk_n);
    ESP_LOGI(TAG,
             "psram: meshes %u KiB in %d of %d built (%d chunks resident) | slab %u KiB | %u KiB free | trimmed %d",
             (unsigned)(mesh_bytes / 1024), mesh_n, chunk_n * CH_MESH_N, chunk_n,
             (unsigned)(chunk_store_bytes() / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), chunk_render_trimmed());

    // ... and the same numbers to the card, where they will still be
    // when a bug is noticed an hour from now (common/trace.h).
    if (s_app == APP_PLAY) {
        trace_tick(&(trace_tick_t){
            .t            = (double)(now - s_world_t0_us) / 1000000.0,
            .fps          = fps,
            .px           = s_player.body.x,
            .py           = s_player.body.y,
            .pz           = s_player.body.z,
            .yaw          = (int)(s_player.yaw * (180.0f / 3.14159265f)) % 360,
            .flat         = flat_n,
            .flat_cap     = SE_SCENE_TRI_CAP,
            .tex          = tex_n,
            .tex_cap      = SE_SCENE_TEXTURED_TRI_CAP,
            .drop_flat    = dropped_tri,
            .drop_tex     = dropped_ttri,
            .drawn        = drawn,
            .sections     = sections,
            .resident     = resident,
            .missing      = missing,
            .queue        = f.in_flight,
            .queue_cap    = f.capacity,
            .mesh_kib     = (unsigned)(mesh_bytes / 1024),
            .psram_kib    = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
            .internal_kib = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
            .load_n       = load_n,
            .save_n       = save_n,
            .load_avg_us  = load_avg,
            .save_avg_us  = save_avg,
            .load_max_us  = (int)io.load_max,
            .save_max_us  = (int)io.save_max,
            .compact_n      = comp_n,
            .compact_avg_us = comp_avg,
            .compact_max_us = (int)io.compact_max,
            .save_failed    = failed,
            .section_dropped = secdrop,
            .paced_ms       = paced,
            .phys_pending   = phys.pending,
            .phys_peak      = phys.peak,
            .phys_fired     = phys.fired,
            .phys_dropped   = phys.dropped,
            .phys_carried   = phys.carried,
        });
    }

    s_window_us = 0;
    s_frames    = 0;
}

// The reports datadir.c writes are one line per thing it did, packed
// into a single buffer. Log them as separate lines: a 1 KB ESP_LOGI is
// unreadable, and truncated in the debug console besides.
static void log_lines(char const* what, char* report) {
    for (char* line = report; *line != '\0';) {
        char* const end = strchr(line, '\n');
        if (end != NULL) *end = '\0';
        ESP_LOGI(TAG, "%s: %s", what, line);
        if (end == NULL) break;
        line = end + 1;
    }
}

// --- Callbacks ----------------------------------------------------------

// Once, after the engine has booted the display, audio, input and scene.
static void on_init(void* user) {
    (void)user;
    ESP_LOGI(TAG, "SynthMiner on SynthEngine3D %s", se_version_string());
    devtest_start(&TEST);

    // THE RADIO OFF. The ESP32-C6 beside the P4 is the WiFi and
    // Bluetooth co-processor, and this game uses neither -- nor does
    // graceloader any more, which stopped linking ESP-Hosted on
    // 2026-09-28 (F-116). Left enabled it is a second chip drawing
    // current for nothing, on a handheld running off a battery.
    //
    // HERE RATHER THAN IN THE LOADER because the loader deliberately
    // initialises nothing -- "The app decides what to initialize"
    // (graceloader main.c) -- and bsp_power_set_radio_state() needs a
    // coprocessor handle that only bsp_device_initialize() creates. By
    // the time on_init runs, the engine has done that.
    //
    // Not fatal if it fails: a badge whose coprocessor will not answer
    // has a bigger problem than the radio, and it is not this game's to
    // report.
    esp_err_t const radio = bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_OFF);
    ESP_LOGI(TAG, "radio (ESP32-C6): %s", radio == ESP_OK ? "powered down" : esp_err_to_name(radio));

    // OPTIONAL EXTERNAL VFD: probe + switch on in the background, showing the
    // game's name until a world opens. Its own task on core 1, under the chunk
    // worker, so it comes up during the splash below without touching the
    // framebuffer -- and it does nothing at all on a badge without one.
    vfd_init();

    // THE ENGINE'S OWN SPLASH, with its version -- the first thing the
    // program shows. `se_splash()` rather than `se_splash_ex()`,
    // because the default subtitle is "Version <se_version_string()>"
    // and tracks the engine instead of going stale in a string here.
    //
    // The "SynthMiner" card that used to be here was a placeholder and
    // is gone: the game's own title belongs on the title screen (step
    // 5.1), not on a second text splash the player has to sit through.
    se_splash();

    // The sun is set every frame from the time of day (on_render); this
    // is only what the first frame sees.
    se_light_set(&(se_light_t){.x = -600.0f, .y = 900.0f, .z = -400.0f, .brightness = 0.45f, .two_sided = false});

    // Both output-neutral, both off by default. Frustum culling is a
    // near-pure win. Depth ordering trades a sort against overdraw, and
    // a voxel view is exactly the dense case where it pays -- the
    // showreel measured a canopy shot at 220 -> 175 ms (F-03).
    scene_set_options(&(se_scene_options_t){.frustum_cull = true, .depth_order = true});

    // --- The world ---------------------------------------------------
    log_memory("engine booted");
    log_memory_map();
    membench_run();

    if (!chunk_store_init()) {
        ESP_LOGE(TAG, "chunk_store_init failed (%u KiB)", (unsigned)(chunk_store_bytes() / 1024));
        return;
    }
    ESP_LOGI(TAG, "chunk slab: %u KiB (%d slots x %u KiB)", (unsigned)(chunk_store_bytes() / 1024), CH_SLOT_COUNT,
             (unsigned)(chunk_store_bytes() / CH_SLOT_COUNT / 1024));
    // Torchlight and daylight need their flood queues. Without them the
    // world is simply drawn fully lit.
    if (!light_init()) ESP_LOGW(TAG, "no light queues: the world will be fully lit");
    // The physics queue. Without it nothing flows, which is a duller
    // world but a working one -- exactly the shape of the light
    // failure above, and for the same reason: neither is load-bearing
    // for standing on the ground.
    if (!blockupdate_init()) ESP_LOGW(TAG, "no physics queue: fluids will not flow");
    log_memory("world resident");

    // The half-size layer the scene draws into. It has to match the
    // framebuffer's format and orientation, which the engine resolved at
    // bootstrap.
    if (se_ppa_init()) {
        se_display_info_t di;
        se_display_info(&di);
        if (se_ppa_layer_alloc(&s_half, DISPLAY_LOG_W / 2, DISPLAY_LOG_H / 2, di.pax_format, di.reversed,
                               di.orientation)) {
            ESP_LOGI(TAG, "quarter-resolution layer: %dx%d", DISPLAY_LOG_W / 2, DISPLAY_LOG_H / 2);
        } else {
            ESP_LOGW(TAG, "no quarter-resolution layer; drawing at full resolution");
            s_half_ok = false;
        }
    } else {
        ESP_LOGW(TAG, "PPA unavailable; drawing at full resolution");
        s_half_ok = false;
    }

    // Textures, then the material tables that map blocks onto them.
    // THE H.264 ENCODER GOES FIRST, BEFORE THE TEXTURES TAKE THE INTERNAL
    // HEAP. Its reference frame is the only allocation here that internal
    // SRAM alone can satisfy -- 57 607 contiguous bytes, no PSRAM fallback --
    // and the texture cache is the thing that would otherwise be in the way:
    // 191 textures, about 106 KiB, every one of them asking for internal
    // first. Built now the block lands; the textures then take the PSRAM
    // fallback the loader already offers them, which F-38/F-40 measured as
    // free. Costs 57.6 KiB of internal SRAM for the rest of the run (F-167,
    // se_stream.h).
    // HELD ON PURPOSE. The stream is switched on and off from the menu, and
    // an encoder deleted at stop would have to ask for that block again in a
    // heap that can no longer give it.
    if (se_stream_reserve_permanent_memory() != ESP_OK)
        ESP_LOGW(TAG, "no H.264 encoder: livestream will be unavailable this run");
    static char tex_dir[160];
    snprintf(tex_dir, sizeof(tex_dir), "%s/textures", graceloader_get_install_basepath());
    texcache_init(tex_dir);
    if (!chunk_render_init()) {
        ESP_LOGE(TAG, "chunk_render_init failed");
        return;
    }
    fred_init();  // after the block textures: a block in his hand uses them
    beast_init();  // ... and the animals, which borrow nothing but need the same moment
    // The player's graphics and audio choices. The view distance itself
    // is applied on entering a world: the title has a view of its own.
    // Bindings registered first: the settings file restores them.
    input_init();
    // THE PLAYER'S DATA lives in /sd/synthminer, where the launcher cannot
    // empty it on an update (datadir.h). CraftMiner's card is turned
    // into SynthMiner's here, before anything reads a world, and in this
    // order (D-91, D-92):
    //
    //   1. adopt /sd/craftminer          where any recent CraftMiner kept it
    //   2. adopt /sd/apps/at.cavac.craftminer   where one from before D-80 did
    //   3. rename the saved files        level.cmw -> .smw, r.*.cmr -> .smr
    //   4. delete both old directories   once they are provably empty
    //
    // 1 before 2 so that a card holding both keeps the NEWER layout: no
    // adoption overwrites, so whatever arrives first holds the place.
    // 4 last, and it refuses if 1 or 2 left anything behind.
    //
    // This app does NOT adopt from its own install directory. SynthMiner
    // has only ever existed with the data already split out, so that
    // directory has never held a player's anything.
    {
        // Static, not on the stack: the main task has 8.5 KB and this
        // is the deepest chain in start-up (F-93).
        static char report[512];

        // SAY SO, IF THERE IS ANYTHING TO SAY. The migration moves a
        // card's worth of files and the screen would otherwise hold the
        // engine's splash throughout, which is indistinguishable from a
        // hang -- and was one, the first time it ran (F-93). se_splash_ex
        // blocks for its animation and then LEAVES ITS LAST FRAME on the
        // display, so the message stays up for as long as the work takes:
        // nothing else presents until this block is done.
        //
        // Only when one of the old directories is actually there, so an
        // ordinary start does not pay a second of splash to be told that
        // nothing happened (D-94).
        if (datadir_exists(SM_DATA_DIR_WAS) || datadir_exists(SM_INSTALL_WAS)) {
            ESP_LOGI(TAG, "migrating this card from CraftMiner");
            se_splash_ex("SynthMiner", "Moving your worlds over...", 1.0f);
        }

        int const made = datadir_adopt(SM_DATA_DIR_WAS, SM_DATA_DIR, DD_DATA, report, sizeof(report));
        if (made < 0) ESP_LOGE(TAG, "could not create %s", SM_DATA_DIR);
        log_lines("data", report);

        (void)datadir_adopt(SM_INSTALL_WAS, SM_DATA_DIR, DD_INSTALL, report, sizeof(report));
        log_lines("data", report);

        int const renamed = datadir_rename_saves(SM_DATA_DIR, report, sizeof(report));
        if (renamed > 0) ESP_LOGI(TAG, "saves: %d file(s) renamed for SynthMiner", renamed);
        log_lines("saves", report);

        // And the old game goes. The install directory is what the
        // launcher lists, so removing it is what takes CraftMiner off
        // the menu -- this app is `external_only`, so it was never in
        // appfs to be removed from (D-92).
        datadir_retire(SM_DATA_DIR_WAS, SM_DATA_DIR, DD_DATA, report, sizeof(report));
        log_lines("retire", report);
        datadir_retire(SM_INSTALL_WAS, graceloader_get_install_basepath(), DD_INSTALL, report, sizeof(report));
        log_lines("retire", report);
    }
    settings_load(SM_DATA_DIR);
    // The water material follows the setting, which is ON unless the
    // card says otherwise -- a settings.txt written by an older build
    // has no such key, so an upgrade gets the new default without a
    // migration (settings.h). If the texture is missing, which an
    // install that predates it would be, the switch refuses and the
    // setting is put back so the menu shows what is actually drawn.
    if (!chunk_render_set_water_blend(settings_water_blend())) {
        ESP_LOGW(TAG, "water: no water_blend.png in this install -- staying with the cut-out");
        settings_set_water_blend(false);
    }
    // settings.txt named the language; this is where a player's own
    // corrections to that language, if they have put any on the card,
    // come in over the baked-in text (i18n.h).
    i18n_load_overrides(SM_DATA_DIR);
    ESP_LOGI(TAG, "language: %s (%s)", i18n_language_code(i18n_language()),
             i18n_language_name(i18n_language()));
    // The speaker, now that settings.txt has said whether the player
    // wants music and effects. Failing to start is not fatal: the game
    // runs silent (audio.h).
    sm_audio_init();
    // The launcher's key-cap PNGs, for the Controls menu (synthracer's
    // icons.c). Missing ones fall back to a text label.
    icons_load();
    chunk_render_set_textured(settings_textured());
    chunk_render_set_view(&(sm_view_t){0});
    sm_view_t const v = sm_view_preset(view_setting());
    chunk_render_set_view(&v);
    texcache_report();
    log_memory("textures loaded");

    // The worlds on the card.
    if (!worldstore_init(SM_DATA_DIR)) {
        ESP_LOGE(TAG, "worldstore_init failed");
        return;
    }
    // THE TESTWORLD. Builds before save slots kept one fixed world in
    // worlds/flyover, and people have been playing in it. It moves into
    // the first slot, renamed, the first time this build starts -- and
    // after that there is no flyover to find, so this is a no-op on
    // every later start and on every card that never had it.
    int const adopted = worldstore_adopt_legacy("flyover", "Testworld");
    if (adopted >= 0) {
        ESP_LOGI(TAG, "the world from before save slots is now slot %d, \"Testworld\"", adopted + 1);
    } else if (adopted == -2) {
        ESP_LOGE(TAG, "found the pre-slots world but could not move it; it is untouched in worlds/flyover");
    }

    if (!chunk_worker_start(0)) {
        ESP_LOGE(TAG, "chunk_worker_start failed");
        return;
    }
    ESP_LOGI(TAG, "chunk worker running, %s", chunk_worker_synchronous() ? "SYNCHRONOUS" : "on core 1");

    // The title, on its own scratch world. A real one is opened when
    // the player picks it.
    if (!enter_title()) {
        ESP_LOGE(TAG, "could not open the title world");
        return;
    }

    log_memory("title ready");

    // THE COPROCESSOR'S PROGRAM, loaded last, from the app's own directory
    // (claudeplans/pathfinding.md). It is a file on the card and not a byte
    // array in app.so, so it is the one part of the app that can be missing --
    // an old install, a card that never had `make install` run on it -- and the
    // one part whose absence must not matter: this logs why and the game plays
    // exactly as it did before pathfinding existed.
    pathfind_boot();
}

// --- Changing worlds ------------------------------------------------------
//
// The title runs on a scratch world and the game on a real one, so
// moving between them swaps the world under the chunk store. Both
// directions do the same three things in the same order, and the order
// is the whole content of this: DRAIN the worker first, because a load
// still in flight would land in a slot that is about to be freed; then
// clear the store, because the title's terrain must not still be in
// the ring when the player spawns; only then open the new world.

static world_meta_t   s_meta;
static player_state_t s_saved;
static world_items_t  s_items;  // what lies on the ground, as saved and loaded

static void drain_and_clear(void) {
    // Synchronous mode drains the queues as part of switching, which is
    // exactly the guarantee needed here.
    bool const was_async = !chunk_worker_synchronous();
    chunk_worker_set_synchronous(true);
    chunk_store_clear();
    // Nothing from the old world is still flowing. The queue holds
    // coordinates, and the same coordinates mean something else in the
    // world about to open.
    blockupdate_clear();
    if (was_async) chunk_worker_set_synchronous(false);
}

static bool enter_title(void) {
    trace_close();
    s_in_replay = false;
    // Stop mid-stride: a footstep left ringing across the world change,
    // and a step accumulator carried into the next world, would both be
    // heard (audio.h).
    sm_audio_leave_world();
    drain_and_clear();
    worldstore_close();

    // THE TITLE STANDS IN THE OVERWORLD, whatever the player left the game
    // in. The current dimension is one global (dimension.c), and the
    // directory IS the dimension (D-143), so a title that kept the Deep
    // Mine would read its scratch world through the subdirectory -- find an
    // empty one -- and have no terrain to draw the word on. It would also
    // have no sky to draw at all (D-139), which is the same bug showing up
    // as a black backdrop.
    dimension_set_current(DIM_OVERWORLD);

    if (!title_begin(&s_meta, &s_saved)) return false;
    ESP_LOGI(TAG, "title world: %s (seed %u)", title_is_fresh() ? "GENERATING, first time or a new SM_TITLE_GEN"
                                                                : "reading from the card",
             (unsigned)s_meta.seed);
    chunk_worker_set_world(title_seed(), FARLANDS_X_DEFAULT);
    sm_view_t const tv = title_view();
    chunk_render_set_view(&tv);

    // Everything the drift will look at, before the first letter is
    // written. The path is short and the view radius covers all of it
    // from the middle, so one point is enough.
    double px, pz;
    title_stream_at(0.5 * 16.0, &px, &pz);  // the middle of the loop
    s_cam_mode = CAM_PLAYER;
    menu_close();  // opened when the loading is done
    start_loading(px, pz, APP_TITLE, T(SM_STR_LOADING_PLAIN), LOAD_GATE_ALL);
    return true;
}

// Open the world in `slot` -- or, with `create`, make one there first.
static bool enter_world(int slot, bool create, char const* name, uint32_t seed) {
    s_in_replay = false;
    drain_and_clear();
    title_end();

    char slug[SM_WORLD_SLUG_MAX];
    worldstore_slot_slug(slot, slug, sizeof(slug));
    bool const ok = create ? worldstore_create_in(slot, name, seed, &s_meta, &s_saved)
                           : worldstore_open(slug, &s_meta, &s_saved, &s_items);
    if (!ok) {
        ESP_LOGE(TAG, "could not %s the world in slot %d", create ? "create" : "open", slot + 1);
        enter_title();
        menu_status(create ? "Could not create the world" : "Could not open that world");
        return false;
    }
    ESP_LOGI(TAG, "world \"%s\" (slot %d) %s, seed %u", s_meta.name, slot + 1, create ? "created" : "opened",
             (unsigned)s_meta.seed);

    // WHICH DIMENSION TO OPEN, and before the first chunk is read: the
    // directory IS the dimension (D-143), so a player who left the game
    // standing in the Deep Mine has their terrain in the subdirectory, and
    // a loader that asked for the flat one would find a world with nothing
    // in it. A save from before the Deep Mine reads as 0, which is the
    // overworld, which is what it was.
    dimension_set_current((dimension_t)s_meta.dimension);
    if (dimension_current() != DIM_OVERWORLD) {
        ESP_LOGI(TAG, "in the %s, column %.1f, %.1f", dimension_name(dimension_current()), s_saved.x, s_saved.z);
    }

    // The flight recorder, from here until the world is left. It is not
    // a setting and there is no way to turn it off: a bug is noticed
    // while playing, not while preparing to debug (common/trace.h).
    s_world_t0_us = esp_timer_get_time();
    trace_open(SM_DATA_DIR, APP_GIT_HASH, se_version_string(), s_meta.seed, s_meta.name);
    // EVERY graphics setting that changes what is drawn, recorded as
    // STATE and not only as a change. `water` was a trace_event fired by
    // the toggle key, so a session that never touched the key -- which
    // is every ordinary session -- said nothing about the newest thing
    // in the renderer (F-129).
    trace_note("H view=%d textures=%s half=%s water=%s slot=%d", view_setting(),
               settings_textured() ? "on" : "off", settings_half_res() ? "on" : "off",
               settings_water_blend() ? "blended" : "cutout", slot + 1);

    chunk_worker_set_world(s_meta.seed, s_meta.farlands_x);
    // The player's own view distance: the title's is generous because
    // it is looking at one static word, not walking.
    sm_view_t const pv = sm_view_preset(view_setting());
    chunk_render_set_view(&pv);
    // What was lying on the ground when they left.
    item_entity_restore(s_items.e, create ? 0 : s_items.n);
    // AND NOBODY ELSE'S ANIMALS. The creatures come back with the
    // chunks they were standing in (game/mob.h), so all this has to do
    // is make sure the last world's herd is not still in the pool.
    mob_reset();

    // WHO THEY WERE. Health, hunger and what they carry come back from
    // the save; a player with nothing saved gets the starting kit.
    player_reset(&s_player);
    food_reset(&s_player.food);
    s_player.food.health     = s_saved.health;
    s_player.food.hunger     = s_saved.hunger;
    s_player.food.saturation = s_saved.saturation;
    if (s_saved.has_inv) {
        memcpy(s_player.inv.slot, s_saved.inv, sizeof(s_player.inv.slot));
        memcpy(s_player.inv.seen, s_saved.seen, sizeof(s_player.inv.seen));
        s_player.inv.selected = (int)s_saved.inv_selected;
        memcpy(s_player.equip, s_saved.equip, sizeof(s_player.equip));
    }
    s_player.inv.open = false;
    s_player.equip_cursor = -1;

    // WHERE THEY WERE, exactly, if they were anywhere. Settled on the
    // first frame their chunk is resident (on_update), because until
    // then there is nothing to test the position against.
    phys_body_init(&s_player.body, s_saved.x, s_saved.y, s_saved.z);
    s_player.yaw        = s_saved.yaw;
    s_player.pitch      = s_saved.placed ? s_saved.pitch : 0.0f;
    s_player.prev_x     = s_saved.x;
    s_player.prev_y     = s_saved.y;
    s_player.prev_z     = s_saved.z;
    s_player.prev_yaw   = s_player.yaw;
    s_player.prev_pitch = s_player.pitch;
    s_player_ready      = false;
    // Armed only by stepping OUT of a shaft, so a world that was left
    // standing in one does not cross on the first tick after it loads.
    s_cross_armed = false;
    s_cross_said  = false;
    tick_reset(&s_tick, showtime_now());
    // Frozen until the chunk under them is resident: nobody falls
    // through terrain that has not arrived yet (D-26).
    tick_freeze(&s_tick, true);
    s_cam_mode = CAM_PLAYER;
    menu_close();
    // The ground under the player before the player is on it (D-26),
    // behind a progress bar (5.5). The rest streams in behind them while
    // they are already walking, which is what the freeze above covers.
    start_loading(s_saved.x, s_saved.z, APP_PLAY, T(create ? SM_STR_LOADING_CREATING : SM_STR_LOADING_WORLD),
                  create ? LOAD_GATE_ALL : LOAD_GATE_3X3);
    ESP_LOGI(TAG, "entering at %.1f, %.1f, %.1f (%s)", s_saved.x, s_saved.y, s_saved.z,
             s_saved.placed ? "where they left" : "a new player");
    return true;
}

// Finish a recording and write it to replays/last.smr.
static void stop_recording(void) {
    if (!replay_recording()) return;
    char dir[160], path[192];
    snprintf(dir, sizeof(dir), "%s/replays", SM_DATA_DIR);
    sm_mkdir_p(dir);
    snprintf(path, sizeof(path), "%s/last.smr", dir);
    bool const ok = replay_record_end(path);
    ESP_LOGI(TAG, "replay recording stopped: %s %s", path, ok ? "written" : "NOT WRITTEN");
}

// THE SAVE CHECK (block 5's acceptance): make a world, edit 200 blocks
// across three chunks, save it, throw everything away, open it again and
// count the edits that came back. In a world of its own -- "savecheck",
// outside the slots, so no menu ever shows it -- deleted afterwards
// whatever the result. `make cycle TEST="perf scene=savecheck secs=3"`:
// a SAVECHECK record carries the count, and a miss ends the test "bad".
#define SAVECHECK_EDITS 200

static void settle_world(double wx, double wz);

static bool run_savecheck(void) {
    static struct {
        int32_t x, y, z;
        uint8_t b, st;
    } e[SAVECHECK_EDITS];
    static uint8_t const CYCLE[5] = {BLK_GLASS, BLK_AIR, BLK_PLANKS, BLK_TORCH, BLK_COBBLE};

    drain_and_clear();
    title_end();
    worldstore_close();
    worldstore_delete("savecheck");  // whatever a crashed run left
    world_meta_t   m;
    player_state_t p;
    if (!worldstore_create("savecheck", 0x5AFE5AFEu, &m, &p)) {
        devtest_content_failed("could not create the savecheck world");
        return true;
    }
    chunk_worker_set_world(m.seed, m.farlands_x);
    chunk_worker_set_synchronous(true);
    settle_world(8.0, 8.0);

    // Three chunks, a spread of heights, placing and removing both.
    for (int i = 0; i < SAVECHECK_EDITS; i++) {
        int32_t const bx = (i % 3 == 1) ? CH_W : 0, bz = (i % 3 == 2) ? CH_D : 0;
        e[i].x           = bx + (i * 7) % CH_W;
        e[i].z           = bz + (i * 11) % CH_D;
        e[i].y           = 12 + (i * 5) % 40;
        uint8_t const b  = CYCLE[i % 5];
        world_set(e[i].x, e[i].y, e[i].z, b, b == BLK_AIR ? 0 : ST_PLACED);
    }
    // What the world says now is what has to come back -- a later edit
    // may land on an earlier one's cell.
    for (int i = 0; i < SAVECHECK_EDITS; i++) {
        e[i].b  = world_block(e[i].x, e[i].y, e[i].z);
        e[i].st = world_state(e[i].x, e[i].y, e[i].z);
    }

    int saved = 0;
    for (int i = 0; i < CH_SLOT_COUNT; i++) {
        chunk_t const* c = chunk_slot_at(i);
        if (c->cstate == CS_READY && (c->flags & CF_EDITED) != 0 && chunk_worker_request_save(c->cx, c->cz)) saved++;
    }
    bool const level_ok = worldstore_save(&m, &p, NULL);

    // Everything gone from memory, then back from the card.
    drain_and_clear();
    worldstore_close();
    int survived = 0;
    if (worldstore_open("savecheck", &m, &p, NULL)) {
        chunk_worker_set_world(m.seed, m.farlands_x);
        settle_world(8.0, 8.0);
        for (int i = 0; i < SAVECHECK_EDITS; i++) {
            if (world_block(e[i].x, e[i].y, e[i].z) == e[i].b && world_state(e[i].x, e[i].y, e[i].z) == e[i].st)
                survived++;
        }
    }
    report_emitf("SAVECHECK", "{\"t\":\"savecheck\",\"edits\":%d,\"survived\":%d,\"chunks_saved\":%d,\"level\":%s}",
                 SAVECHECK_EDITS, survived, saved, level_ok ? "true" : "false");
    ESP_LOGI(TAG, "savecheck: %d of %d edits survived (%d chunks saved, level.smw %s)", survived, SAVECHECK_EDITS,
             saved, level_ok ? "written" : "FAILED");
    if (survived != SAVECHECK_EDITS || !level_ok) devtest_content_failed("edits were lost across a save and reload");

    drain_and_clear();
    worldstore_close();
    worldstore_delete("savecheck");
    enter_title();
    return true;
}

// The debug flight on a scratch world of seed 0xC0FFEE -- what the old
// fixed "flyover" world was -- for comparing frame rates with the builds
// that measured on it. The camera is the scripted one (a test is running,
// and this is not a replay).
// The benchmark flight (game/benchpath.h). Unlike every other test
// scene this one opens a PERSISTED world, because the point is to
// measure the renderer rather than the generator: the terrain is made
// once by `bench_gen` and streamed off the card thereafter, the way
// play streams it.
static bool enter_bench(bool generate) {
    drain_and_clear();
    title_end();

    bool fresh = false;
    if (!worldstore_open_bench(BENCH_SEED, &s_meta, &s_saved, &fresh)) {
        ESP_LOGE(TAG, "bench: could not open the bench world");
        return false;
    }
    if (fresh && !generate) {
        // Measuring against terrain that does not exist yet would
        // generate it during the run, which is the whole thing this
        // scene was built to stop happening.
        ESP_LOGE(TAG, "bench: no world on the card -- run `bench_gen` first");
        return false;
    }
    ESP_LOGI(TAG, "bench: world %s (seed %u), %s", fresh ? "created" : "opened", (unsigned)BENCH_SEED,
             generate ? "generating" : "measuring");

    s_meta.time_of_day = TITLE_TIME;  // a fixed morning: the light is part of the measurement
    chunk_worker_set_world(s_meta.seed, s_meta.farlands_x);
    sm_view_t const pv = sm_view_preset(view_setting());
    chunk_render_set_view(&pv);
    item_entity_reset();
    mob_reset();
    player_reset(&s_player);

    double wx, wz;
    float  yaw;
    bench_path_at(0.0, &wx, &wz, &yaw);
    phys_body_init(&s_player.body, wx, 40.0, wz);
    s_player_ready  = false;
    s_in_replay     = false;
    s_cam_mode      = CAM_PLAYER;
    s_bench_gen_d   = 0.0;
    s_bench_settled = false;
    menu_close();
    start_loading(wx, wz, APP_PLAY, generate ? "Generating the bench world" : "Loading the bench world",
                  LOAD_GATE_ALL);
    return true;
}

static bool enter_flight(void) {
    drain_and_clear();
    title_end();
    worldstore_open_scratch(0xC0FFEEu, &s_meta, &s_saved);
    s_meta.time_of_day = TITLE_TIME;  // a morning, as the old builds always were
    chunk_worker_set_world(0xC0FFEEu, s_meta.farlands_x);
    sm_view_t const pv = sm_view_preset(view_setting());
    chunk_render_set_view(&pv);
    item_entity_reset();
    mob_reset();
    player_reset(&s_player);
    double wx, wz;
    float  yaw;
    fly_pose(0.0, &wx, &wz, &yaw);
    phys_body_init(&s_player.body, wx, 40.0, wz);
    s_player_ready = false;
    s_in_replay    = false;
    s_cam_mode     = CAM_PLAYER;
    menu_close();
    // The debug flight is a camera, not a player: it can be anywhere in
    // the view next frame, so it waits for all of it.
    start_loading(wx, wz, APP_PLAY, s_fl_scene ? "Loading the Far Lands" : "Loading flight", LOAD_GATE_ALL);
    return true;
}

// Play a replay: its seed as a scratch world -- nothing saved, nobody's
// world touched -- the player where the recording started, carrying what
// they carried then.
static bool enter_replay(void) {
    char           path[192];
    replay_start_t st;
    snprintf(path, sizeof(path), "%s/replays/test.smr", SM_DATA_DIR);
    if (!replay_load(path, &st)) {
        snprintf(path, sizeof(path), "%s/replays/last.smr", SM_DATA_DIR);
        if (!replay_load(path, &st)) {
            ESP_LOGW(TAG, "no replay to play (replays/test.smr or replays/last.smr)");
            return false;
        }
    }
    ESP_LOGI(TAG, "replay %s: %d ticks, seed %u", path, replay_length(), (unsigned)st.seed);
    drain_and_clear();
    title_end();
    worldstore_open_scratch(st.seed, &s_meta, &s_saved);
    s_meta.time_of_day = st.time_of_day;
    chunk_worker_set_world(st.seed, s_meta.farlands_x);
    sm_view_t const pv = sm_view_preset(view_setting());
    chunk_render_set_view(&pv);
    item_entity_reset();
    mob_reset();
    player_reset(&s_player);
    memcpy(s_player.inv.slot, st.inv, sizeof(s_player.inv.slot));
    s_player.inv.selected = (int)st.selected;
    s_player.inv.open     = false;
    s_saved.x = st.x, s_saved.y = st.y, s_saved.z = st.z, s_saved.yaw = st.yaw, s_saved.pitch = st.pitch;
    s_saved.placed = true;
    phys_body_init(&s_player.body, st.x, st.y, st.z);
    s_player.yaw = s_player.prev_yaw = st.yaw;
    s_player.pitch = s_player.prev_pitch = st.pitch;
    s_player.prev_x = st.x, s_player.prev_y = st.y, s_player.prev_z = st.z;
    s_player_ready = false;
    input_feed(0);
    tick_reset(&s_tick, showtime_now());
    tick_freeze(&s_tick, true);
    s_cam_mode = CAM_PLAYER;
    menu_close();
    // A replay must run against the same world every time, so it waits
    // for the whole view rather than starting on nine chunks.
    start_loading(st.x, st.z, APP_PLAY, "Loading replay", LOAD_GATE_ALL);
    s_in_replay = true;
    return true;
}

// --- The `play` scene -------------------------------------------------
//
// A scratch world of a fixed seed -- the same terrain and the same herd
// rolls every run -- with the player ON FOOT at their spawn instead of a
// camera flying over it.
//
// WHY IT EXISTS. Every other scene is a camera, and a camera has no ticks:
// on_update's simulation branch only runs for the player's own camera, so no
// test could ever reach mob_tick(), and through it the coprocessor routes
// (claudeplans/pathfinding.md). Before this scene the only way to watch the
// LP core solve anything was to hold the badge in your hand and walk, which
// is exactly the thing nobody is doing when the build is broken.
#define PLAY_SEED    0x51A7C0u
#define PLAY_SPAWN_X 8.5
#define PLAY_SPAWN_Z 8.5

static bool enter_play(void) {
    drain_and_clear();
    title_end();
    worldstore_open_scratch(PLAY_SEED, &s_meta, &s_saved);
    s_meta.time_of_day = TITLE_TIME;  // a morning: the animals are about
    chunk_worker_set_world(PLAY_SEED, s_meta.farlands_x);
    sm_view_t const pv = sm_view_preset(view_setting());
    chunk_render_set_view(&pv);
    item_entity_reset();
    mob_reset();
    player_reset(&s_player);
    s_saved.x      = PLAY_SPAWN_X;
    s_saved.z      = PLAY_SPAWN_Z;
    s_saved.yaw    = 0.0f;
    s_saved.placed = false;  // settle_player puts them on the ground (D-26)
    s_player.yaw   = 0.0f;
    s_player_ready = false;
    input_feed(0);
    tick_reset(&s_tick, showtime_now());
    tick_freeze(&s_tick, true);
    s_cam_mode = CAM_PLAYER;
    menu_close();
    // Nine chunks, not the whole view -- the opposite of the other test
    // scenes, and deliberately so. Those are cameras that may look anywhere
    // in a frame; this is a player who walks, and a walk does not need the
    // far half of the world before its first step. What it does need is the
    // ground the animals are placed on, and they are placed within five
    // blocks of the spawn, well inside nine chunks. It is also the difference
    // between the play scene running on the emulator in a few seconds and
    // spending its whole time budget loading.
    start_loading(PLAY_SPAWN_X, PLAY_SPAWN_Z, APP_PLAY, "Loading the play world", LOAD_GATE_3X3);
    s_in_play = true;
    return true;
}

// THE PLAY SCENE'S ANIMALS, placed by hand rather than left to the herd
// rolls.
//
// WHY BY HAND. Whether a cow happens to stand near the spawn is a fact about
// the seed, not about the test, and a run that lands on empty grass proves
// nothing about routes. Placing them makes the scene mean the same thing
// every time -- and it puts animals in the two intents pathfinding exists
// for: two cows in the mood for each other (MOB_SEEK) and the rest following
// the wheat in the player's hand (MOB_FOLLOW). One of each is what the LP
// core is being asked to do, and both at once is what the report shows.
static void play_seed_animals(void) {
    struct {
        int16_t dx, dz;
        uint8_t kind;
        bool    love;
    } const SPOTS[] = {
        {3, 2, MOB_COW, true},
        {-3, 3, MOB_COW, true},   // ... so the two cows walk to each other
        {2, -4, MOB_PIG, false},  // ... and the pigs walk to the wheat
        {-4, -2, MOB_PIG, false},
        {5, 1, MOB_SHEEP, false},
    };

    int32_t const px = (int32_t)floor(s_player.body.x), pz = (int32_t)floor(s_player.body.z);
    int           n  = 0;
    for (size_t i = 0; i < sizeof SPOTS / sizeof SPOTS[0]; i++) {
        int32_t const bx = px + SPOTS[i].dx, bz = pz + SPOTS[i].dz;
        int const     gy = world_ground(bx, bz);
        if (gy <= 0 || gy >= CH_H - 2) continue;  // a column with nowhere to stand
        int const idx = mob_spawn(SPOTS[i].kind, (double)bx + 0.5, (double)gy, (double)bz + 0.5, false);
        if (idx < 0) continue;
        mob_t* m = mob_at_mut(idx);
        if (SPOTS[i].love) m->love = MOB_LOVE_TICKS;  // thirty seconds of intent
        n++;
    }

    // The player holds wheat, which is what a cow and a sheep will follow
    // anywhere (MOBS[].feed in mob.c) and therefore what makes MOB_FOLLOW a
    // thing at all. Without it the animals stand about and nothing is asked.
    s_player.inv.slot[0]  = (inv_slot_t){ITEM_WHEAT, 64, 0};
    s_player.inv.selected = 0;

    ESP_LOGI(TAG, "play: %d animals around the spawn, the player holds wheat", n);
    pathfind_report("play");  // the coprocessor's state, at the moment it starts mattering
}

// THE PLAY SCENE'S DIAGNOSTIC, every five seconds of the walk.
//
// WHY IT IS HERE AND NOT ONLY IN pathfind.c. A coprocessor that was never
// asked and a coprocessor that was asked and answered wrong both look like
// animals walking normally, and the counters alone cannot tell the two
// apart: submits=0 means "nothing wanted a route", which is true for a herd
// of contented cows AND for a broken bring-up. The animals' own intents are
// the missing half -- MOB_SEEK and MOB_FOLLOW are exactly the intents
// pathfind.c asks a route for, so seeing them and still seeing submits=0 is
// a bug, and seeing MOB_WANDER only means the scene asked for nothing.
static void play_report(void) {
    static char const* const INTENTS[] = {"stand", "wander", "flee", "follow", "seek", "hunt"};
    for (int i = 0; i < MOB_MAX; i++) {
        mob_t const* m = mob_at(i);
        if (!m->alive) continue;
        char const* intent = (m->intent < sizeof INTENTS / sizeof INTENTS[0]) ? INTENTS[m->intent] : "?";
        ESP_LOGI(TAG, "play: %s id=%u intent=%s route=%u goal=%u at %.1f,%.1f,%.1f", mob_def(m->kind)->name,
                 (unsigned)m->id, intent, (unsigned)m->route_left, (unsigned)m->route_goal, m->body.x, m->body.y,
                 m->body.z);
    }
    pathfind_report("play");
}

// THE SCRIPTED WALK: forward, a quarter turn, forward again. A player who
// MOVES, because a goal that never moves is a route that never has to be
// re-found, and re-finding is the half of the feature a still camera cannot
// show. LOOK_RATE is 0.11 rad a tick, so fourteen ticks is a right angle;
// 256 ticks is 12.8 s of pattern, walked until the test stops it.
static sm_actions_t play_input(int tick) {
    static struct {
        sm_actions_t mask;
        int          ticks;
    } const WALK[] = {
        {1u << SM_FORWARD, 50},
        {1u << SM_LOOK_LEFT, 14},
        {1u << SM_FORWARD, 50},
        {1u << SM_LOOK_RIGHT, 14},
        {1u << SM_FORWARD, 50},
        {1u << SM_LOOK_RIGHT, 14},
        {1u << SM_FORWARD, 50},
        {1u << SM_LOOK_LEFT, 14},
    };
    int t = tick % 256;
    for (size_t i = 0; i < sizeof WALK / sizeof WALK[0]; i++) {
        if (t < WALK[i].ticks) return WALK[i].mask;
        t -= WALK[i].ticks;
    }
    return 0;  // unreachable; the table adds up to 256
}

// Write everything the open world owns: the player, and every resident
// chunk that has been edited. NEVER on a tick (Part N) -- only here, on
// an explicit save, on leaving, and on eviction.
// Ask for the dirty chunks and DO NOT WAIT. For pausing, where the
// world stays resident and nothing is at risk: whatever the queue
// refuses is still CF_EDITED and will be written on eviction or at the
// next save that does wait.
//
// Because the waiting kind blocks the RENDER TASK. The badge, 2026-09-28:
// one frame with `rest 1797.77` -- 1.8 seconds of nothing -- when Esc
// was pressed, which is 47 saves at 16 ms plus two region compactions
// at 325 and 449 ms, all drained on the task that draws. The user saw
// it as "the menu took a while to pop up".
static int request_dirty_chunks(void) {
    int asked = 0;
    for (int i = 0; i < CH_SLOT_COUNT; i++) {
        chunk_t const* c = chunk_slot_at(i);
        if (c->cstate != CS_READY || (c->flags & CF_EDITED) == 0) continue;
        if (chunk_worker_request_save(c->cx, c->cz)) asked++;
    }
    return asked;
}

// ONE PASS over the resident chunks that differ from the card: ask for
// every one the queue will take, take delivery, and say what the pass
// achieved. It is a pass and not a loop because the loop around it wants
// to know whether the pass got anywhere -- see `saved` and `left`.
//
// `dirty` is counted BEFORE asking and `left` AFTER draining, so the two
// are the same set seen at either end of the pass, and `saved` comes from
// THE WORKER'S OWN TOTAL, not from how many were queued. The first version
// of this returned the number it asked for, so a card that refused every
// write still reported a tidy "49 chunk(s)" -- a number that says the
// opposite of what happened.
typedef struct {
    int dirty;  // resident chunks marked edited when the pass started
    int asked;  // ... of which the queue accepted
    int saved;  // ... and the card actually took
    int left;   // ... still only in memory when the pass ended
} chunk_pass_t;

// `max_ask` bounds the round: 0 asks for everything the queue will take,
// N asks for at most N. It exists because draining the queue is the
// blocking part of a pass, so the number of writes in flight IS the
// longest a frame may stall -- which is what the saving screen needs
// (saving_step) and what the one-shot callers do not care about.
static void save_pass(chunk_pass_t* out, int max_ask) {
    chunk_worker_flow_t before;
    chunk_worker_flow(&before);

    int dirty = 0, asked = 0;
    for (int i = 0; i < CH_SLOT_COUNT; i++) {
        chunk_t const* c = chunk_slot_at(i);
        if (c->cstate != CS_READY || (c->flags & CF_EDITED) == 0) continue;
        dirty++;
        if (max_ask > 0 && asked >= max_ask) continue;  // counted, asked next round
        if (chunk_worker_request_save(c->cx, c->cz)) asked++;
    }

    // Take delivery before anything else: the queue has to drain for the
    // next sweep to have anything to say.
    while (!chunk_worker_idle()) chunk_worker_collect(64);

    int left = 0;
    for (int i = 0; i < CH_SLOT_COUNT; i++) {
        chunk_t const* c = chunk_slot_at(i);
        if (c->cstate == CS_READY && (c->flags & CF_EDITED) != 0) left++;
    }

    chunk_worker_flow_t after;
    chunk_worker_flow(&after);

    out->dirty = dirty;
    out->asked = asked;
    out->saved = after.saved - before.saved;
    out->left  = left;
}

// Write every resident chunk that differs from the card, and do not stop
// until there are none left. Returns how many were written.
//
// IN PASSES, because the worker's queue is 48 deep and a full view is
// 81 chunks: one sweep asking for all of them has 33 REFUSED, and a
// refusal is silent. The badge reported it twice on 2026-09-28 -- the
// title world went to the card with 49 of its 81 chunks, and a pause
// menu said "saved: 48 chunk(s)", which is the queue's size wearing a
// number's clothes. Whatever is refused stays CF_EDITED, so the next
// pass picks it up; the loop ends when a sweep asks for nothing.
//
// The bound is a safety net, not a plan: with 256 slots and a queue of
// 48, six passes clear any possible backlog.
//
// A PASS THAT SAVED NOTHING IS THE OTHER WAY OUT, and it is the one that
// matters when the card is failing. A queue that merely overflowed makes
// progress on every pass; a card that refuses makes none, and the same
// chunks would be asked again for eight passes running. Measured on the
// badge 2026-10-12 (F-153): a refused chunk costs the loader's five tries
// and 372 ms of backoff plus the 100 ms this file pauses after a failure,
// so ~520 ms a chunk. Over the 49 chunks an old world leaves resident
// that is 25 s a pass and **200 s of "Saving world" screen** -- which is
// what the user saw as the game getting stuck on it. Stopping after the
// first pass that got nothing costs one pass and loses nothing: every
// chunk the card refused is still CF_EDITED, the streamer still refuses
// to evict it, and the next save asks for it again.
static int save_dirty_chunks(void) {
    int saved = 0, left = 0;
    for (int pass = 0; pass < 8; pass++) {
        chunk_pass_t p;
        save_pass(&p, 0);
        saved += p.saved;
        left = p.left;
        if (p.asked == 0) break;  // nothing left to ask for
        if (p.saved == 0) {
            ESP_LOGE(TAG, "a whole pass of %d chunk(s) was refused -- stopping rather than asking again", p.asked);
            break;
        }
    }

    // Still dirty? Then the CARD refused, not the queue -- a chunk whose
    // write fails keeps CF_EDITED on purpose, so it is retried rather
    // than lost.
    if (left > 0) {
        ESP_LOGE(TAG, "%d chunk(s) COULD NOT BE WRITTEN and are still only in memory -- the card is failing", left);
    }
    return saved;
}

static void save_world(char const* why) {
    save_world_ex(why, true);
}

// WRITING A WORLD, IN THREE PIECES, because the quit path drives them a
// frame apart and the ordinary save runs all three in a row. Splitting
// it is the only way the screen in between can exist: the middle piece
// is the slow one, and nothing is drawn while it runs.
//
// 1. what the player is, into s_saved -- microseconds
// 2. the dirty chunks, through the worker and the card -- the slow one
// 3. level.smw, and the line that says what happened
static void save_world_state(void) {
    if (s_player_ready) {
        s_saved.x     = s_player.body.x;
        s_saved.y     = s_player.body.y;
        s_saved.z     = s_player.body.z;
        s_saved.yaw   = s_player.yaw;
        s_saved.pitch = s_player.pitch;
    }
    s_saved.health     = s_player.food.health;
    s_saved.hunger     = s_player.food.hunger;
    s_saved.saturation = s_player.food.saturation;
    // Only once they have stood somewhere real: saving during the
    // entering freeze must not turn the spawn guess into a position.
    s_saved.placed = s_saved.placed || s_player_ready;
    s_saved.has_inv = true;
    memcpy(s_saved.inv, s_player.inv.slot, sizeof(s_saved.inv));
    memcpy(s_saved.seen, s_player.inv.seen, sizeof(s_saved.seen));
    s_saved.inv_selected = s_player.inv.selected;
    memcpy(s_saved.equip, s_player.equip, sizeof(s_saved.equip));
    int64_t const now    = (int64_t)time(NULL);
    if (now > 0) s_meta.last_played = now;
    // Which dimension the next session opens in. The only field
    // `level.smw` gains for Part M, and the only one it needs: there is
    // one spawn point and it is the overworld's (D-145).
    s_meta.dimension = (int32_t)dimension_current();
}

static void save_world_level(char const* why, int chunks, bool waited) {
    s_items.n     = item_entity_copy(s_items.e, ITEM_ENTITY_MAX);
    bool const ok = worldstore_save(&s_meta, &s_saved, &s_items);
    ESP_LOGI(TAG, "saved (%s): %d chunk(s)%s, level.smw %s", why, chunks, waited ? "" : " queued",
             ok ? "written" : "FAILED");
    menu_status(ok ? "Saved" : "SAVING FAILED");
}

static void save_world_ex(char const* why, bool wait) {
    if (s_app != APP_PLAY) return;
    save_world_state();
    int const chunks = wait ? save_dirty_chunks() : request_dirty_chunks();
    save_world_level(why, chunks, wait);
}

// --- Loading ---------------------------------------------------------------
//
// Every chunk the next screen will look at is generated BEFORE it
// starts (D-57): the title writes its letters into the world and a
// player must not stand on terrain that is still arriving. The streamer
// asks for four chunks a frame on purpose -- it is built so that walking
// never stalls -- but "never stalls" and "is complete" are different
// promises, and an opening needs the second one.
//
// So the worker runs inline and the streamer is driven to completion --
// a slice of it each frame, with a frame drawn in between, so the player
// watches a progress bar fill instead of a frozen screen (5.5). A new
// world's spawn is 56 ms a chunk to generate (F-23), which is seconds.

#define LOAD_SLICE_US 60000  // generation per frame; the bar redraws in between
#define LOAD_GUARD    2000   // streamer rounds before giving up on "complete"

static struct {
    double      wx, wz;
    app_state_t next;
    char const* what;
    int64_t     t0;
    int         rounds;
    float       progress;  // 0..1, for the bar
    load_gate_t gate;
} s_load;

// --- Saving, and leaving ---------------------------------------------------
//
// Writing a world is the slowest thing the game does on purpose, and
// the user watched it: **"when the player selects save and quit to
// title, show a saving screen so the player doesn't think the game
// hangs if saving takes a bit longer"**. Done inside the menu's key
// handler, the last frame left on the glass is the pause menu with a
// highlighted button -- which is precisely what a hang looks like.
//
// So it is a STATE, like loading, for the same reason loading is one:
// a frame can only be drawn between two pieces of work, never during
// one. The words go up first and nothing blocks until they have; then
// the chunks are written, a frame is drawn, then level.smw.
//
// The bar moves AS the chunks go out, because the chunks go out a handful
// a frame rather than all at once. That is the whole point of the round
// budget below: draining the worker's queue is the blocking part of a
// save, so how many writes are in flight decides how long this screen can
// go without being drawn.
//
// SAVE_FRAME_CHUNKS is that budget, picked from the two numbers this file
// has measured. On a healthy card a chunk write is 6.6 ms and 21.5 ms
// (F-26), so eight of them is under a frame's worth of stall. On a card
// that is REFUSING, a chunk costs the loader's five tries, 372 ms of
// backoff and this file's own 100 ms pace -- ~520 ms (F-153) -- so eight
// is about four seconds, which is the longest this screen will sit on one
// round before it draws again.
//
// The old shape did all of it in one call: 49 chunks, eight sweeps, and
// 200 s of a screen that had been drawn exactly once.
#define SAVE_BAR_CHUNKS 0.25f  // how far the bar reaches while the chunks go out
#define SAVE_FRAME_CHUNKS 8    // writes in flight per frame
#define SAVE_MAX_ROUNDS 64     // ... enough for every slot the store can hold
#define SAVE_REPORT_S 2.0      // how long a refusal stays on the glass
static struct {
    int    step;    // 0 the chunks are still going out, 1 they are done
    int    total;   // chunks that differed from the card, counted once
    int    chunks;  // ... how many the card actually took
    int    left;    // ... the card refused, and they are only in memory
    int    rounds;  // frames that asked for writes
    int    drawn;   // frames the screen has actually had
    double report;  // showtime() until which `left` is on the glass
    float  progress;
} s_save;

static void start_saving(void) {
    s_save = (typeof(s_save)){.step = 0, .total = 0, .chunks = 0, .left = 0, .rounds = 0, .drawn = 0,
                              .report = 0.0, .progress = 0.0f};
    menu_close();
    s_app = APP_SAVING;
}

static void saving_step(void) {
    // NOT UNTIL THE SCREEN HAS BEEN DRAWN. The whole point is that the
    // words are on the glass before anything blocks, and only the
    // render side knows that they are.
    if (s_save.drawn == 0) return;

    if (s_save.step == 0) {
        // The player's own record, once, BEFORE the card is involved. It
        // is microseconds, and it is the part that must survive even if
        // the rounds below run out on a card that will not write.
        if (s_save.rounds == 0) save_world_state();

        chunk_pass_t p;
        save_pass(&p, SAVE_FRAME_CHUNKS);
        if (s_save.rounds == 0) s_save.total = p.dirty;  // the whole job, seen once
        s_save.rounds++;
        s_save.chunks += p.saved;
        s_save.left    = p.left;
        s_save.progress =
            s_save.total > 0 ? SAVE_BAR_CHUNKS * (float)s_save.chunks / (float)s_save.total : SAVE_BAR_CHUNKS;

        // THE TWO WAYS OUT, the same two save_dirty_chunks() has. A round
        // that asked for nothing means there is nothing left to write. A
        // round that saved nothing means the CARD is refusing, and asking
        // the same chunks again is cost with the answer already known
        // (F-153) -- so the screen stops trying rather than spending
        // another 25 s on it.
        bool const refused = (p.asked > 0) && (p.saved == 0);
        if (p.asked > 0 && !refused && s_save.rounds < SAVE_MAX_ROUNDS) return;
        if (refused)
            ESP_LOGE(TAG, "a whole round of %d chunk(s) was refused -- stopping rather than asking again", p.asked);
        if (s_save.left > 0) {
            ESP_LOGE(TAG, "%d chunk(s) COULD NOT BE WRITTEN and are still only in memory -- the card is failing",
                     s_save.left);
            // And say it on the glass, for long enough to be read. A bar
            // that stops short of full with no word under it is the same
            // "is it hung?" question this screen was built to answer.
            s_save.report = showtime_now() + SAVE_REPORT_S;
        }
        s_save.step = 1;
        return;
    }

    // The refusal is on the screen; let it be seen before the title takes
    // the world away.
    if (s_save.left > 0 && showtime_now() < s_save.report) return;

    save_world_level("quitting to the title", s_save.chunks, true);
    s_save.progress = 1.0f;
    // On success this becomes APP_LOADING (enter_title -> start_loading).
    // On failure it must not stay APP_SAVING, or the world is written
    // again every frame for ever.
    if (!enter_title()) {
        ESP_LOGE(TAG, "the title world would not open; staying in the world that was just saved");
        s_app = APP_PLAY;
    }
}

// --- The bed ----------------------------------------------------------
//
// Two things, and the first happens whether or not the second can:
//
//   * it SETS THE SPAWN POINT. level.smw has had the fields since step
//     5.10 and nothing has ever written them (worldstore.h, bed_x). It
//     is where the player will wake up when death arrives in step 13,
//     and it is worth doing now because a bed somebody slept in and a
//     bed that did nothing look identical;
//   * AT NIGHT it sleeps through to morning. The user's rule -- "can
//     only sleep at night" -- so by day it says so rather than doing
//     nothing, which is the same argument as every other refusal here.
//
// The night is the daytime curve's own answer (game/daytime.h) rather
// than a pair of tick numbers, so a change to when the sun sets moves
// this with it.
#define BED_NIGHT_DAYLIGHT 0.25f

// One line on the HUD for a couple of seconds. The screenshot's
// message already works this way and there is no reason for a second
// mechanism (s_shot_msg, drawn at the bottom of render()).
static void hud_say(char const* text) {
    snprintf(s_shot_msg, sizeof(s_shot_msg), "%s", text != NULL ? text : "");
    s_shot_msg_until = showtime_now() + 2.5;
}

// WHERE THE PLAYER COMES BACK TO: the bed they last slept in, or the
// column the world was created around. The same pair the compass calls
// HOME (render()), because they are the same answer to the same
// question and two of them would eventually disagree.
static void home_column(double* x, double* z) {
    int32_t hx, hy, hz;
    worldstore_spawn(&s_meta, &s_saved, &hx, &hy, &hz);
    *x = (double)hx + 0.5;
    *z = (double)hz + 0.5;
}

// DEATH, which fall damage and starvation made reachable in step 11.
// The design has said since day one what it does (Part A): you wake up
// at your spawn WITH HALF YOUR HEALTH and you keep what you were
// carrying -- this game does not scatter an inventory on the ground and
// never will, which is the user's call from D-08.
//
// HUNGER GOES BACK TO FULL, which the design does not say and which the
// one obvious alternative makes necessary: waking up starving is waking
// up two seconds from dying again, and a death loop is not a penalty,
// it is a bug with a story.
static void player_died(void) {
    trace_note("X died at %.1f %.1f %.1f", s_player.body.x, s_player.body.y, s_player.body.z);
    // The column AND the cell, from the one place that owns both
    // (worldstore_spawn). `home_column` above is the same call with the
    // height dropped, because a compass only needs the column.
    int32_t      hx, hy, hz;
    bool const   known  = worldstore_spawn(&s_meta, &s_saved, &hx, &hy, &hz);
    double const home_x = (double)hx + 0.5;
    double const home_z = (double)hz + 0.5;

    // D-145: ONE spawn point, and it is the overworld's, because no bed
    // can be set down there. So dying in the Deep Mine is a crossing as
    // much as a respawn -- the same order as a shaft, because the store
    // changes identity, and the same refusal. A death that crossed over by
    // dropping a chunk the card had not taken would be data loss, so it
    // wakes up where it fell instead and tries again after the player
    // steps out of the frame.
    bool const up_here = dimension_current() == DIM_OVERWORLD;
    bool const crossed = up_here || cross_to(DIM_OVERWORLD, home_x, home_z, false, known ? hy : ARRIVAL_Y_UNKNOWN);

    // ASKED BEFORE THE CROSSING, AND IT MATTERS. `cross_to()` ends with the
    // overworld as the current dimension, so a test on `dimension_current()`
    // afterwards cannot tell "no crossing was needed" from "we just crossed" --
    // and the second one has to be left alone, because the store it would have
    // placed the player into is empty until the nine chunks arrive (F-160).
    if (!crossed) {
        ESP_LOGW(TAG, "died in the %s and could not cross back; waking up where they fell",
                 dimension_name(dimension_current()));
        trace_note("X could not cross home: %s", dimension_name(dimension_current()));
        player_spawn(&s_player, s_player.body.x, s_player.body.z, s_player.yaw);
    } else if (up_here) {
        // Already up here: the ordinary respawn, no crossing, no loading
        // screen. Down there the position has to wait for the nine chunks
        // around the home column, because there is nothing to stand on yet
        // (settle_player, D-26).
        // A known cell is used as it was slept in, and only the column is
        // handed to `world_ground()`. That is the difference between waking
        // in your bed and waking on the roof of the house you built over
        // it: `world_ground()` looks for the highest solid block in the
        // column, and a roof is more solid than a bed.
        bool const exact = known && player_place(&s_player, home_x, (double)hy, home_z, s_player.yaw, s_player.pitch);
        if (!exact) player_spawn(&s_player, home_x, home_z, s_player.yaw);
    }

    food_reset(&s_player.food);
    s_player.food.health = FOOD_HEALTH_MAX / 2;
    hud_say(T(SM_STR_FOOD_RESPAWN));
    sfx_play(SFX_DENY);
}

static void use_bed(int32_t x, int32_t y, int32_t z) {
    // NO BED DOWN THERE (D-145). Placing one is already refused
    // (interact.c), so this is the other end of the same rule: a bed that
    // somehow exists in the cave -- a world saved before the rule, a bed
    // carried in as an item -- must not move the spawn point, because the
    // spawn point is where a death in the Deep Mine crosses you back TO, and
    // a bed down here would make that a crossing into a place with nothing
    // to stand on.
    if (dimension_current() != DIM_OVERWORLD) {
        hud_say(T(SM_STR_BED_NO_HERE));
        sfx_play(SFX_DENY);
        return;
    }

    // THE FOOT IS WHERE YOU WAKE UP, whichever end was used: one bed,
    // one spawn point.
    int32_t fx = x, fy = y, fz = z;
    if (world_block(x, y, z) == BLK_BED_HEAD) {
        int32_t ox, oy, oz;
        if (interact_bed_other(x, y, z, &ox, &oy, &oz) && world_block(ox, oy, oz) == BLK_BED_FOOT) {
            fx = ox;
            fy = oy;
            fz = oz;
        }
    }
    bool const moved = !s_saved.has_bed || s_saved.bed_x != fx || s_saved.bed_y != fy || s_saved.bed_z != fz;
    s_saved.has_bed = true;
    s_saved.bed_x   = fx;
    s_saved.bed_y   = fy;
    s_saved.bed_z   = fz;

    daytime_t const now = daytime_at(s_meta.time_of_day);
    if (now.day > BED_NIGHT_DAYLIGHT) {
        // Daylight: the spawn still moves, and the refusal says why
        // nothing else happened.
        hud_say(T(moved ? SM_STR_BED_SPAWN_SET : SM_STR_BED_DAYTIME));
        return;
    }

    // Morning, and no further: whatever day it is, wind the clock on to
    // the next DAY_START rather than adding a fixed amount, or sleeping
    // at four in the morning would put the sun back where it was.
    int64_t const day = s_meta.time_of_day / DAY_TICKS;
    int64_t       next = day * DAY_TICKS + DAY_START;
    if (next <= s_meta.time_of_day) next += DAY_TICKS;
    s_meta.time_of_day = next;
    hud_say(T(SM_STR_BED_SLEPT));
    sfx_play(SFX_CLICK);
}

static void start_loading(double wx, double wz, app_state_t next, char const* what, load_gate_t gate) {
    // Stop asking the coprocessor for routes the moment the world starts
    // changing under it (claudeplans/pathfinding.md). Every world change in this
    // app goes through here -- title, world, crossing, death, replay -- so this
    // is the one place that can promise the LP core is asleep while the chunk
    // store is being swapped out, and that no answer to a request about the
    // world the player is leaving arrives in the world he is entering.
    pathfind_set_active(false);
    // A test that sets the clock needs the whole view present, because a
    // frame it photographs may look anywhere (D-59). Its reproducibility
    // beats a fast entry it is not timing.
    if (devtest_deterministic()) gate = LOAD_GATE_ALL;
    s_load =
        (typeof(s_load)){.wx = wx, .wz = wz, .next = next, .what = what, .t0 = esp_timer_get_time(), .gate = gate};
    chunk_worker_set_synchronous(true);
    s_app = APP_LOADING;
}

// THE CROSSING (Part M, D-141). Steps 1-4 and 6 are world/dimension_switch.h;
// this is step 5, the part only the app can do: where the player lands, and
// the nine chunks around it, loaded synchronously, with physics frozen until
// they are there -- Part K's entry sequence, verbatim.
//
// `wx`, `wz` is the column to arrive in: the player's own for a shaft,
// because the pairing is by column and 1:1 (D-142); the home column for a
// death (D-145).
//
// `known_y` is the cell to arrive in when the caller knows one (the bed a
// death wakes in), or ARRIVAL_Y_UNKNOWN to take the terrain's own answer.
//
// False means nothing was changed, and the caller stays where it is.
// Refusing is the right answer for the same reason Part P refuses on
// eviction: a chunk the card never took is something the player made.
static bool cross_to(dimension_t to, double wx, double wz, bool far_end, int known_y) {
    int32_t const cx = (int32_t)floor(wx), cz = (int32_t)floor(wz);
    if (!dimension_switch(cx, cz, to)) return false;

    // The arrival height is the same question in both dimensions: the
    // first air above that column's ground. It has to be answerable before
    // the chunk exists, because the store is empty at this moment -- which
    // is the only reason a 1:1 pairing can be stateless at all.
    //
    // `known_y` wins when the caller has a height it actually knows. The
    // estimate is the surface of the UNDECORATED column, so a bed on a
    // platform or under a roof has the player arrive in the turf beside it
    // -- or fail to fit and get put on the highest solid block in the
    // column, which is the roof (F-159).
    int const ay = known_y >= 0 ? known_y : mineshaft_arrival_y(cx, cz, s_meta.seed, (int)to);

    s_saved.x = (double)cx + 0.5;
    s_saved.y = (double)ay;
    s_saved.z = (double)cz + 0.5;
    // THE CENTRE OF THE SHAFT, and it is a real position. `ay` is the cell
    // the player stands in -- the trigger cell, the middle of the frame --
    // so settling has to use it rather than re-derive a height from the
    // column. `world_ground()` looks for the highest solid block, and down
    // there the highest solid block is the sealed ceiling: a crossing that
    // settled through `player_spawn()` put the player on top of the world.
    s_saved.placed = true;
    s_player_ready = false;

    // The far end of this column is not there yet, and it cannot be built
    // now -- the store has just been emptied, so there is no chunk to write
    // into. It gets built on the first tick after the nine chunks arrive
    // (open_crossed_shaft).
    s_cross_stamp = far_end;
    s_cross_sx    = cx;
    s_cross_sz    = cz;
    s_cross_tries = far_end ? CROSS_TRIES : 0;

    // THE TRIGGER IS RELEASED HERE, not by whichever caller fired it. Every
    // crossing arrives in a cell the shape test says yes to -- the pairing is
    // by column, so the arrival cell is a shaft too -- and the player has to
    // step out before it can fire again. Doing it only in check_crossing left
    // a DEATH armed, which bounced a player back down into the cave the
    // moment they woke up, whenever their home column holds a shaft.
    s_cross_armed = false;
    s_cross_said  = false;
    s_cross_wait  = 0;

    start_loading(s_saved.x, s_saved.z, APP_PLAY, T(SM_STR_LOADING_CROSSING), LOAD_GATE_3X3);
    hud_say(T(to == DIM_DEEP_MINE ? SM_STR_HUD_DEEP_MINE : SM_STR_HUD_SURFACE));
    sfx_play(SFX_CLICK);
    return true;
}

// THE FAR END OF THE COLUMN, built once.
//
// The pairing is by column (D-142), so a shaft only works both ways if the
// same column has one in each dimension -- and the generator cannot know
// which column the player built in, because a generator that remembered
// what the player did would have to read a chunk, which Part T's determinism
// rules forbid. So the crossing builds the far end the first time a column
// is used, and from then on the shape test answers in both directions with
// no record anywhere: the record is the shaft.
//
// On the first tick after the nine chunks are here, because nothing can be
// written to a chunk that is not resident (D-14) -- which is why
// `loading_step` calls it as soon as the gate is met, before the player is
// settled: the frame has to be standing in the cell they are about to be put
// in, or they arrive in an empty 5x5 and the way back does not exist.
//
// False means "not yet", and the stamp stays: the next tick tries again, up
// to CROSS_TRIES times.
static bool open_crossed_shaft(void) {
    if (!s_cross_stamp) return true;

    int32_t const x = s_cross_sx, z = s_cross_sz;

    // ONE IS ALREADY STANDING HERE -- the one the player built, most of the
    // time, and it is standing where THEY put it, which is not necessarily
    // where the pure estimate says the surface is. Land them in the frame
    // that exists, not in the frame the estimate imagined.
    int const standing = mineshaft_trigger_y(x, z);
    if (standing >= 0) {
        s_saved.y    = (double)standing;
        s_cross_stamp = false;
        return true;
    }

    // THE FAR END. `ay` is the estimate; the frame goes where the terrain
    // actually lets it, and the player goes with the frame. `settle_player`
    // runs later in this same frame (loading_step), so correcting the saved
    // height here is what puts them in the cell they can cross back from.
    int const ay   = mineshaft_arrival_y(x, z, s_meta.seed, (int)dimension_current());
    int const base = mineshaft_open_near(x, ay - 1, z);
    if (base >= 0) {
        trace_edit('P', x, base, z, "mine shaft", 16);
        s_saved.y = (double)(base + 1);
        s_cross_stamp = false;
        return true;
    }

    if (--s_cross_tries <= 0) {
        // Nothing was written, and nothing more will be. The player can
        // still walk out, but this column has no way back, and a player who
        // cannot get home should be able to find out why.
        trace_note("crossed column %ld,%ld: the far end had no room for its frame", (long)x, (long)z);
        s_cross_stamp = false;
        return true;
    }
    return false;
}

// THE TRIGGER HAS TO BE RELEASED BEFORE IT CAN FIRE AGAIN.
//
// The pairing is stateless, so the cell the player arrives in is a shaft
// too -- the same test, in the other dimension, says yes on the next tick,
// and the player bounces back for ever. One flag is the whole guard, and it
// reads like a door: it has to close before it can open again. The player
// has to step out of the centre cell first.
static bool check_crossing(void) {
    if (s_app != APP_PLAY || s_cam_mode != CAM_PLAYER || !s_player_ready) return false;
    // A replay plays back a session that was recorded in one dimension.
    // The recorder does not store crossings yet (step 48), so a playback
    // that made one would end up in the wrong world and disagree with the
    // file from that tick on.
    if (replay_playing()) return false;

    open_crossed_shaft();  // retries, if the load left it to do

    int32_t const x = (int32_t)floor(s_player.body.x);
    int32_t const y = (int32_t)floor(s_player.body.y);
    int32_t const z = (int32_t)floor(s_player.body.z);

    if (!mineshaft_is_trigger(x, y, z)) {
        s_cross_armed = true;
        s_cross_said  = false;
        return false;
    }
    if (!s_cross_armed) return false;
    if (s_cross_wait > 0) {
        s_cross_wait--;
        return false;
    }

    dimension_t const to = dimension_current() == DIM_DEEP_MINE ? DIM_OVERWORLD : DIM_DEEP_MINE;
    if (!cross_to(to, (double)x, (double)z, true, ARRIVAL_Y_UNKNOWN)) {
        // A refusal now means a genuine one: a chunk that could not reach
        // the card, or a chunk still being filled. The switch drains what
        // it has already started before it decides (dimension_switch.c), so
        // a busy queue is no longer a reason to say this -- and the message
        // should only ever be the thing the player has to act on.
        if (!s_cross_said) {
            s_cross_said = true;
            hud_say(T(SM_STR_HUD_SHAFT_REFUSED));
            sfx_play(SFX_DENY);
        }
        s_cross_wait = CROSS_RETRY_TICKS;
        return false;
    }
    // cross_to() released it, for every crossing and not only this one.
    return true;
}

// Generating the bench world is a WALK, not a flight: the cursor stops
// at every point until the whole view distance around it is resident,
// so the corridor comes out complete rather than however much a moving
// camera managed to keep up with. Nothing here writes anything --
// freshly generated chunks are already CF_EDITED (chunk_worker.c), so
// eviction writes them as the cursor moves on and the terrain saves
// itself. Returns true while there is still path left to walk.
static bool bench_gen_step(int resident, int missing) {
    ESP_LOGI(TAG, "bench: %.0f/%.0f blocks, %d resident (%d missing)", s_bench_gen_d, BENCH_DIST, resident, missing);
    if (s_bench_gen_d >= BENCH_DIST) return false;

    s_bench_gen_d += BENCH_GEN_STEP;
    if (s_bench_gen_d > BENCH_DIST) s_bench_gen_d = BENCH_DIST;
    double wx, wz;
    bench_path_at(s_bench_gen_d / BENCH_SPEED, &wx, &wz, NULL);
    start_loading(wx, wz, APP_PLAY, "Generating the bench world", LOAD_GATE_ALL);
    return true;
}

// The bench world is up: either it has just been generated, in which
// case write it and stop, or it is ready to be flown over.
static void bench_ready(void) {
    if (s_bench_gen) {
        // The walk's chunks were written as they were evicted; this
        // writes what is still resident, and the level file that says
        // which seed the terrain on the card belongs to.
        save_world("bench world generated");
        ESP_LOGI(TAG, "bench: world ready -- %.0f blocks, seed %u. Now run `bench`.", BENCH_DIST,
                 (unsigned)BENCH_SEED);
        devtest_content_done();
        return;
    }
    // Loading can run more than once (LOAD_GUARD gives up and lets play
    // start incomplete). Restarting the clock half way along the path
    // would be worse than an incomplete world, so it happens once.
    if (s_bench_settled) return;
    // THIS is t = 0. Everything before it was the card being read, and
    // averaging that into a rasteriser measurement is exactly how a
    // renderer comparison ends up reporting a loading screen (F-91).
    s_content_t0    = showtime_now();
    s_time_off      = s_content_t0;
    s_bench_settled = true;
    devtest_perf_restart();
    ESP_LOGI(TAG, "bench: settled -- flying %.0f blocks over %.0f s", BENCH_DIST, BENCH_SECS);
}

static void loading_step(void) {
    int64_t const t0      = esp_timer_get_time();
    int           missing = 0, resident = 0;
    bool          ready   = false;
    int           nine    = 0;
    do {
        chunk_render_stream(s_load.wx, s_load.wz);
        chunk_render_stats(NULL, NULL, &resident, &missing);
        s_load.rounds++;
        if (s_load.gate == LOAD_GATE_3X3) {
            nine  = chunk_render_nine(s_load.wx, s_load.wz);
            ready = nine == 9;
        } else {
            ready = missing == 0;
        }
        // A test that sets the clock renders a frame or two per moment:
        // for it, loading is one step, however long it takes.
    } while (!ready && s_load.rounds < LOAD_GUARD &&
             (devtest_deterministic() || esp_timer_get_time() - t0 < LOAD_SLICE_US));
    // The bar measures what is being WAITED for, not what will eventually
    // arrive: gated on nine chunks it must not crawl across the whole
    // view distance and then jump.
    if (s_load.gate == LOAD_GATE_3X3) {
        s_load.progress = (float)nine / 9.0f;
    } else {
        s_load.progress = resident + missing > 0 ? (float)resident / (float)(resident + missing) : 1.0f;
    }
    if (!ready && s_load.rounds < LOAD_GUARD) return;

    // Still walking the bench path: stop here, generate, move on.
    if (s_bench_gen && bench_gen_step(resident, missing)) return;

    // Done. Back to streaming on core 1 -- unless a test wants the
    // world to be exactly reproducible (D-59).
    chunk_worker_set_synchronous(devtest_deterministic());
    ESP_LOGI(TAG, "loaded (%s): %d chunks resident (%d missing) in %d rounds, %lld ms%s", s_load.what, resident,
             missing, s_load.rounds, (long long)((esp_timer_get_time() - s_load.t0) / 1000),
             ready ? (s_load.gate == LOAD_GATE_3X3 && missing > 0 ? " -- the rest streams in behind the player" : "")
                   : " (INCOMPLETE)");
    s_app = s_load.next;
    if (s_app == APP_TITLE) {
        // THE FIRST TIME EVER, or after SM_TITLE_GEN moves: the world
        // exists but has no word in it. Write the letters now that the
        // chunks are all resident, put the lot on the card, and only
        // THEN mark it -- so an interrupted first boot leaves an
        // unmarked world that is generated again rather than a title
        // with half a word in it (worldstore.h).
        if (title_is_fresh()) {
            int const     n  = title_write_letters();
            int64_t const t0 = esp_timer_get_time();
            int const     chunks = save_dirty_chunks();
            bool const lvl = worldstore_save(&s_meta, &s_saved, NULL);
            bool const mrk = lvl && worldstore_title_mark(SM_TITLE_GEN);
            ESP_LOGI(TAG, "title world built: %d letter block(s), %d chunk(s) written in %.1f s, %s", n, chunks,
                     (double)(esp_timer_get_time() - t0) / 1000000.0, mrk ? "marked" : "NOT MARKED");
        }
        // A test that picked a moment of the title keeps its own clock.
        if (!devtest_running()) s_title_t0 = showtime_now();
        if (!menu_active()) menu_open_title();
        ESP_LOGI(TAG, "title");
    } else {
        tick_reset(&s_tick, showtime_now());
        // A replay's first tick is now -- or, under a test, the moment the
        // test called t = 0, so its clock and the replay's agree.
        s_replay_t0 = devtest_running() ? s_content_t0 : showtime_now();
        // THE FAR END, built before the player is settled. The gate this
        // loading waited on is the nine chunks around the column, so the
        // cells the frame needs are resident right now -- and `settle_player`
        // runs later in this same frame, which is the moment the player is
        // put into the cell the frame is standing in. Build it after that and
        // they spend a tick in a hole with no shaft in it; build it here and
        // they arrive in the shaft.
        open_crossed_shaft();
    }
    if (s_bench_scene) bench_ready();
}

// The saving screen: the same furniture as the loading one, because it
// is the same promise -- something is happening, here is how far along.
static void draw_saving(pax_buf_t* fb) {
    pax_background(fb, 0xFF14181Eu);
    float const       w   = (float)DISPLAY_LOG_W, h = (float)DISPLAY_LOG_H;
    char const* const msg = T(SM_STR_LOADING_SAVING);
    pax_vec2f const   sz  = rendertext_size(NULL, 30.0f, msg);
    rendertext_draw(fb, 0xFFFFFFFFu, NULL, 30.0f, (w - sz.x) * 0.5f, h * 0.40f, msg);
    if (s_meta.name[0] != '\0' && s_meta.name[0] != '(') {
        pax_vec2f const nz = rendertext_size(NULL, 18.0f, s_meta.name);
        rendertext_draw(fb, 0xFFA0A8B0u, NULL, 18.0f, (w - nz.x) * 0.5f, h * 0.40f + 42.0f, s_meta.name);
    }
    float const bw = 420.0f, bh = 14.0f, bx = (w - bw) * 0.5f, by = h * 0.62f;
    pax_simple_rect(fb, 0xFF3A4048u, bx, by, bw, bh);
    pax_simple_rect(fb, 0xFF6CC24Au, bx, by, bw * s_save.progress, bh);
    // Chunks the card would not take. They are still in memory and still
    // marked dirty -- nothing is lost -- but the world on the card is
    // part-written, and a warning that only reaches a console nobody has
    // while playing is a warning nobody sees.
    if (s_save.left > 0) {
        char line[96];
        i18n_fmt(line, sizeof line, SM_STR_LOADING_SAVING_REFUSED, s_save.left);
        pax_vec2f const lz = rendertext_size(NULL, 18.0f, line);
        rendertext_draw(fb, 0xFFE08A66u, NULL, 18.0f, (w - lz.x) * 0.5f, by + bh + 16.0f, line);
    }
    // Counted HERE, not in the update, because "has the player seen it"
    // is a question only the side that draws can answer.
    if (s_save.drawn < 1000) s_save.drawn++;
}

// The loading screen: what is happening, and how far along it is.
static void draw_loading(pax_buf_t* fb) {
    pax_background(fb, 0xFF14181Eu);
    float const       w   = (float)DISPLAY_LOG_W, h = (float)DISPLAY_LOG_H;
    char const* const msg = s_load.what != NULL ? s_load.what : T(SM_STR_LOADING_PLAIN);
    pax_vec2f const   sz  = rendertext_size(NULL, 30.0f, msg);
    rendertext_draw(fb, 0xFFFFFFFFu, NULL, 30.0f, (w - sz.x) * 0.5f, h * 0.40f, msg);
    // The world's name -- not a scratch world's placeholder.
    if (s_load.next == APP_PLAY && s_meta.name[0] != '\0' && s_meta.name[0] != '(') {
        pax_vec2f const nz = rendertext_size(NULL, 18.0f, s_meta.name);
        rendertext_draw(fb, 0xFFA0A8B0u, NULL, 18.0f, (w - nz.x) * 0.5f, h * 0.40f + 42.0f, s_meta.name);
    }
    float const bw = 420.0f, bh = 14.0f, bx = (w - bw) * 0.5f, by = h * 0.62f;
    pax_simple_rect(fb, 0xFF3A4048u, bx, by, bw, bh);
    pax_simple_rect(fb, 0xFF6CC24Au, bx, by, bw * s_load.progress, bh);
}

// Fill the world in before drawing, for a test that must be exactly
// reproducible.
//
// Synchronous loading alone is not enough: the streamer asks for four
// chunks a frame on purpose, so a `shots` run -- which renders a
// handful of frames at a clock it SET -- would photograph whichever
// quarter of the world had arrived. That is not "the world at t", it
// is "the world at t on this machine on this day", and hashing it
// would be worse than not hashing it at all.
//
// So when determinism is asked for, the streamer is run to completion
// first. Slow, and irrelevant: a shots run is not measuring time.
static void settle_world(double wx, double wz) {
    for (int guard = 0; guard < 600; guard++) {
        chunk_render_stream(wx, wz);
        int missing = 0;
        chunk_render_stats(NULL, NULL, NULL, &missing);
        if (missing == 0) return;
    }
    ESP_LOGW(TAG, "the world would not settle; a shot will be incomplete");
}

// The ground under the player has to exist before they may fall
// through it (D-26). Frozen until the chunk they are standing in is
// resident, which on entering a world is the first thing that arrives.
//
// BEFORE the frame's ticks, not after: settling puts the player back at
// their saved position, and done after the ticks it would undo them. One
// frame of that is invisible in play; a test that jumps the clock runs a
// hundred ticks in that frame, and lost them all.
static void settle_player(cam_mode_t mode) {
    if (mode != CAM_PLAYER || menu_active()) return;
    bool const standing =
        chunk_find(chunk_of((int32_t)floor(s_player.body.x)), chunk_of((int32_t)floor(s_player.body.z))) != NULL;
    tick_freeze(&s_tick, !standing);
    if (standing && !s_player_ready) {
        // The terrain is here, so the position can be settled: put a
        // returning player back exactly where they left, and a new one --
        // or one whose spot is now inside something -- on the ground at
        // their column.
        bool const exact =
            s_saved.placed && player_place(&s_player, s_saved.x, s_saved.y, s_saved.z, s_saved.yaw, s_saved.pitch);
        if (!exact) player_spawn(&s_player, s_saved.x, s_saved.z, s_player.yaw);
        s_player_ready = true;
        ESP_LOGI(TAG, "player standing at %.1f, %.1f, %.1f", s_player.body.x, s_player.body.y, s_player.body.z);
        // The play scene's animals, once, on the ground that has just
        // arrived. Here and not in enter_play because they are placed with
        // world_ground(), which answers 0 for a chunk that is not resident
        // yet -- and a cow in the air is a cow that falls.
        if (s_in_play && !s_play_seeded) {
            s_play_seeded = true;
            play_seed_animals();
        }
    }
}

// WHAT THE OPTIONAL EXTERNAL DISPLAY SHOWS (vfd.h). In a world it is the
// item in the player's hand, the same name the HUD prints; everywhere else --
// the title screen, the loading and saving screens, and every menu -- it is the
// game's name. A menu is asked about before the world is, because the pause menu
// is not mining any more: the tube should say what the player is looking at.
static void publish_vfd(void) {
    if (s_app == APP_PLAY && !menu_active()) {
        inv_slot_t const* const held  = inv_held(&s_player.inv);
        int const               label = (held->item != 0 && held->count != 0) ? (int)item_label(held->item)
                                                                             : VFD_NO_ITEM;
        vfd_show(VFD_SHOW_ITEM, label);
        return;
    }
    vfd_show(VFD_SHOW_TITLE, VFD_NO_ITEM);
}

// Per frame. `dt` is seconds since the last frame, already clamped --
// unused for now: the content is drawn from the show clock instead.
static void on_update(float dt, void* user) {
    (void)user;
    showtime_frame();
    devtest_update();
    // THE COPROCESSOR RUNS WHILE THE GAME LOOP RUNS, AND NOWHERE ELSE
    // (claudeplans/pathfinding.md). A menu pauses the world, and a low power
    // core solving routes for a paused world is a core writing waypoints
    // nobody will read into a mailbox the next world then misreads; the title,
    // the loading screens and the free camera are the same case. Cheap to ask
    // every frame -- pathfind_set_active does nothing when the answer has not
    // changed -- and asked here rather than at each of the five places the game
    // changes state, so there is one rule instead of five chances to forget one.
    pathfind_set_active(s_app == APP_PLAY && s_cam_mode == CAM_PLAYER && !menu_active());
    // The music's long silences are counted in real seconds, not ticks:
    // it is not part of the world and a paused game should not freeze
    // mid-piece. Reads the card when a new piece is due, which is why it
    // is here on the game thread and not in the mixer (music.h).
    sm_audio_frame(dt);

    // Published BEFORE the early returns below, so a loading or saving screen
    // gets its word on the tube too. Cheap: one aligned word (vfd.h).
    publish_vfd();

    // Writing the world out before leaving it, a piece a frame.
    if (s_app == APP_SAVING) {
        saving_step();
        return;
    }

    // Generating what the next screen needs, a slice a frame.
    if (s_app == APP_LOADING) {
        loading_step();
        // Still loading: nothing else to do. Just finished: carry on with
        // this frame, or it is drawn with a camera that was never set --
        // which is the frame a test that sets the clock photographs.
        if (s_app == APP_LOADING) return;
    }

    // A `shots` test SETS the clock instead of running it, so a frame
    // has to be able to draw a world that arrived in no time at all.
    // Synchronous chunk loading is what D-15 put there for exactly
    // this: generation happens inline, the frame waits, and the picture
    // is of the world rather than of the sky it had not loaded yet
    // (F-45). Slow -- 56 ms a chunk -- and that is fine, because a
    // shots run is not measuring time.
    {
        bool const want_sync = devtest_deterministic();
        if (want_sync != chunk_worker_synchronous()) chunk_worker_set_synchronous(want_sync);
    }

    // The crafting book. A screen like the menus, but it changes only
    // the inventory, so it needs no command back: it does its own work
    // and main.c's part is to freeze the player while it is up.
    if (craft_ui_active()) craft_ui_update(&s_player.inv);
    // The furnace runs on the world's own clock, not on wall time: it
    // never ticks, it catches up (game/furnace.h).
    if (furnace_ui_active()) furnace_ui_update(&s_player.inv, (uint32_t)s_meta.time_of_day);
    // The trashcan empties by the same clock, and for the same reason.
    if (chest_ui_active()) chest_ui_update(&s_player.inv, (uint32_t)s_meta.time_of_day);
    // And the composter, which is the furnace's trick with a longer
    // number: a day a unit, worked out when somebody looks at it.
    if (composter_ui_active()) composter_ui_update(&s_player.inv, (uint32_t)s_meta.time_of_day);
    // The cheese maker and the sausage maker: the same trick again, a
    // day and a minute (game/maker.h).
    if (maker_ui_active()) maker_ui_update(&s_player.inv, (uint32_t)s_meta.time_of_day);
    if (stove_ui_active()) stove_ui_update(&s_player.inv, (uint32_t)s_meta.time_of_day);
    // The smithing forge, which is the one machine here that stops by
    // itself (game/forge.h): looking at it IS it running, and not looking
    // at it is what a job waits through.
    if (smith_ui_active()) smith_ui_update(&s_player.inv, (uint32_t)s_meta.time_of_day);
    if (bench_ui_active()) bench_ui_update(&s_player.inv);
    if (cheat_ui_active()) cheat_ui_update(&s_player.inv);
    s_player.ui_open = craft_ui_active() || furnace_ui_active() || chest_ui_active() || bench_ui_active() ||
                       cheat_ui_active() || composter_ui_active() || maker_ui_active() || stove_ui_active() ||
                       smith_ui_active();

    // The menus. Whatever changes the world or the game's running state
    // comes back as a command and is acted on here, in one place.
    if (menu_active()) {
        menu_cmd_t const cmd = menu_update();
        switch (cmd.kind) {
            case MENU_CMD_PLAY: enter_world(cmd.slot, false, NULL, 0); break;
            case MENU_CMD_CREATE: enter_world(cmd.slot, true, cmd.name, cmd.seed); break;
            case MENU_CMD_RESUME:
                menu_close();
                // Owed nothing for the time spent in the menu.
                tick_reset(&s_tick, showtime_now());
                break;
            case MENU_CMD_SAVE: save_world("from the pause menu"); break;
            case MENU_CMD_SAVE_QUIT:
                stop_recording();
                replay_stop();
                // NOT HERE. The screen goes up first and the writing
                // happens under it (start_saving, APP_SAVING).
                start_saving();
                break;
            case MENU_CMD_LEAVE:
                ESP_LOGI(TAG, "leaving for the launcher");
                sm_audio_shutdown();  // a speaker left running across the restart squeals
                vfd_shutdown();       // and a tube left burning on a battery
                bsp_device_restart_to_launcher();
                break;
            case MENU_CMD_GRAPHICS:
                chunk_render_set_textured(settings_textured());
                chunk_render_set_water_blend(settings_water_blend());
                if (s_app == APP_PLAY) {
                    sm_view_t const v = sm_view_preset(view_setting());
                    chunk_render_set_view(&v);
                }
                break;
            default: break;
        }
    }

    // The title has its own camera and its own world. It streams like
    // any other, which is the point: it is a real view of the game.
    if (s_app == APP_TITLE) {
        double const       t = showtime_now() - s_title_t0;
        title_view_t const v = title_camera(t);
        // The chunks the letters stand in must exist before a letter
        // can be written into one: world_set() no-ops on a chunk that
        // is not resident. Live, the title retries every frame and they
        // fill in within a second; for a shot there is only one frame,
        // so the world is settled first.
        if (devtest_deterministic()) settle_world(v.wx, v.wz);
        title_update(t);

        s_cam.wx        = v.wx;
        s_cam.wy        = v.wy;
        s_cam.wz        = v.wz;
        s_cam.yaw       = v.yaw;
        s_cam.pitch     = v.pitch;
        s_cam_effective = CAM_SCRIPTED;  // nothing of the player's is drawn
        s_ticks_last_frame = 0;
        chunk_worker_collect(CHUNK_RESULTS_PER_FRAME);
        chunk_render_stream(s_cam.wx, s_cam.wz);
        return;
    }

    // A test drives the camera as a scripted flight -- except on the two
    // scenes whose whole point is the player's own camera: a replay, which is
    // a recorded walk, and `play`, which is the simulation itself.
    cam_mode_t const mode = devtest_running() && !s_in_replay && !s_in_play ? CAM_SCRIPTED : s_cam_mode;
    s_cam_effective       = mode;
    settle_player(mode);

    // Where the camera will be this frame decides what has to exist.
    if (mode == CAM_SCRIPTED) {
        float yaw;
        fly_pose(fly_time(), &s_cam.wx, &s_cam.wz, &yaw);
        s_cam.yaw        = yaw;
        s_cam.pitch      = s_fl_scene ? -0.12f : FLY_PITCH;  // the wall wants looking up at
        // Follows the ground, so the flight stays over the terrain
        // rather than through it.
        int const ground = world_ground((int32_t)floor(s_cam.wx), (int32_t)floor(s_cam.wz));
        s_cam.wy         = (float)(ground > 0 ? ground : CH_SEA_LEVEL) + FLY_EYE_H;
        s_ticks_last_frame = 0;
    } else if (mode == CAM_FREE) {
        if (!s_free_ready) {
            // Start where the player is, so switching to the free
            // camera looks at what the player was looking at.
            flycam_reset(&s_free, s_player.body.x, s_player.body.z, (float)s_player.body.y + PHYS_PLAYER_EYE,
                         s_player.yaw);
            s_free.placed = true;
            s_free_ready  = true;
        }
        flycam_update(&s_free, dt);
        s_cam.wx    = s_free.wx;
        s_cam.wz    = s_free.wz;
        s_cam.wy    = s_free.wy;
        s_cam.yaw   = s_free.yaw;
        s_cam.pitch = s_free.pitch;
        s_ticks_last_frame = 0;
    } else if (menu_active()) {
        // Paused. The world holds still and the camera with it; chunks
        // keep streaming below, so nothing is missing on resume.
        s_ticks_last_frame = 0;
    } else {
        // THE SIMULATION. A fixed number of whole 20 Hz ticks, from the
        // show clock so the testkit can drive it; the frame then draws
        // between the last two (D-02).
        // Turning the badge, added up over the frame; the ticks below
        // hand it to the look along with the cursor keys. Only while the
        // player is actually looking round -- not reading the inventory,
        // not frozen waiting for ground.
        input_gyro_frame(dt, settings_gyro() && s_player_ready && !s_player.inv.open && !replay_playing());
        int n = tick_due(&s_tick, showtime_now());
        if (replay_playing() && devtest_deterministic()) {
            // A test that SETS the clock gets exactly the ticks that
            // belong to that moment, however many -- not five a frame
            // with the rest forgiven.
            int const want = (int)((showtime_now() - s_replay_t0) * (double)TICK_HZ);
            n              = want > replay_position() ? want - replay_position() : 0;
        }
        for (int i = 0; i < n; i++) {
            sm_actions_t mask;
            if (replay_playing()) {
                uint32_t m  = 0;
                float    gy = 0.0f, gp = 0.0f;
                if (!replay_next(&m, &gy, &gp)) ESP_LOGI(TAG, "replay finished after %d ticks", replay_length());
                mask = input_feed(m);
                input_gyro_set_owed(gy, gp);
            } else if (s_in_play && devtest_running()) {
                // The scripted walk, so the scene is reproducible with
                // nobody at a keyboard: the same ticks, the same turns, the
                // same world. Through input_feed() rather than the keyboard
                // path so the edge detection is the same one a replay gets.
                mask = input_feed(play_input(s_play_tick++));
            } else {
                mask = input_sample();
                if (replay_recording()) {
                    float gy = 0.0f, gp = 0.0f;
                    input_gyro_owed(&gy, &gp);
                    replay_record_tick(mask, gy, gp);
                }
            }
            // THE WORLD'S OWN PHYSICS, before the player moves in it:
            // water that has somewhere to go, and one day sand with
            // nothing under it. Costs nothing at all when the queue is
            // empty, which is almost always (world/blockupdate.h).
            blockupdate_tick();
            // AND THE SLOW HALF OF THE SAME IDEA: one chunk slot's worth
            // of things that take minutes -- crops today (world/crops.h).
            // A slot with nothing growing in it is a flag test, so this
            // is free in a world nobody has farmed.
            crops_tick((uint32_t)s_meta.time_of_day);
            // AND THE MACHINES, on the same clock and for the same
            // reason (world/blockent.h). A furnace across the world is
            // not in the chunk slot this tick sweeps, so it is not
            // advanced here -- it is advanced in one go when somebody
            // walks into it or its chunk arrives, exactly as crops are.
            // What this pass buys is the visible half: the forge that
            // is burning, the composter that has finished, the cheese
            // that has turned while nobody was looking.
            blockent_tick((uint32_t)s_meta.time_of_day);
            // THE ROUTES, before the creatures that walk them. pathfind_update
            // collects the answer the low power core sent and puts its waypoints
            // on the creature that asked, then hands the next creature that needs
            // a route to the coprocessor (claudeplans/pathfinding.md). Before
            // mob_tick and not after, because the waypoints are what the
            // creatures are about to walk on: asking afterwards would make every
            // route one tick stale and every animal start each route standing
            // still. It never blocks -- a search takes the other core milliseconds
            // and this only looks at whether an answer has arrived.
            pathfind_update(&s_player.body, (uint32_t)s_meta.time_of_day);
            // The play scene reports on its own clock, five seconds apart:
            // it is the scene that exists to show the coprocessor working,
            // and the game's own ten-second cadence is too coarse for a test
            // that only runs for twenty.
            if (s_in_play && (s_play_tick % 100) == 0) play_report();
            // THE ANIMALS, before the player moves: they read where he
            // was last tick, which is what every other creature in
            // every other game does and what keeps the order fixed for
            // a replay.
            // AND WHAT THEY DID TO HIM (D-156). mob_tick REPORTS the
            // damage instead of applying it, because game/mob.c has no
            // business knowing what health is -- the same split as
            // used_block, and for the same reason: the consequence
            // belongs to the world, the cause belongs to the creature.
            int const dealt = mob_tick((uint32_t)s_meta.time_of_day, &s_player.body,
                                       inv_held(&s_player.inv)->item);
            if (dealt > 0) player_hurt(&s_player, dealt, PLAYER_HURT_MOB);
            sm_audio_mob_tick(s_player.body.x, s_player.body.z);
            player_tick(&s_player, mask, input_pressed());
            sm_audio_player_tick(&s_player);  // footsteps and landings, AFTER the tick
            // AND WHETHER THAT TICK KILLED HIM. Checked here rather than
            // in player.c for the reason used_block is: respawning is a
            // decision about the world and the save, and player.c knows
            // about neither.
            if (s_player.food.health <= 0) player_died();
            // THE SHAFT, and the tick it may end. A crossing moves the
            // frame to the loading screen, so nothing after this point
            // belongs to the world the player is standing in any more:
            // the store has just been re-keyed and the nine chunks
            // around the arrival column are not there yet. Reading them
            // this tick would read the wrong world.
            if (check_crossing()) break;
            // A block the player opened. The registry says WHICH blocks
            // open something (BF2_USABLE); what each one opens is here.
            // Only if it is not already showing: OPENING a screen
            // resets its cursor and empties its search box, so a
            // repeated "use" must not reach it. player.c clears
            // used_block every tick now, and this is the second lock on
            // the same door -- it was worth two.
            if (s_player.used_block == BLK_CRAFTING_TABLE && !craft_ui_active()) {
                s_player.inv.open = false;
                craft_ui_open(RS_TABLE);
            } else if (s_player.used_block == BLK_FURNACE && !furnace_ui_active()) {
                s_player.inv.open = false;
                furnace_ui_open(s_player.aim.x, s_player.aim.y, s_player.aim.z);
            } else if (s_player.used_block == BLK_STOVE && !stove_ui_active()) {
                s_player.inv.open = false;
                stove_ui_open(s_player.aim.x, s_player.aim.y, s_player.aim.z);
            } else if (s_player.used_block == BLK_SMITH && !smith_ui_active()) {
                s_player.inv.open = false;
                smith_ui_open(s_player.aim.x, s_player.aim.y, s_player.aim.z);
            } else if ((s_player.used_block == BLK_CHEST || s_player.used_block == BLK_TRASH ||
                        // THE STOVE'S OWN CHEST IS A CHEST (D-110): the
                        // same record, the same screen. Walking up to
                        // the chest end of your kitchen and finding it
                        // inert would be a puzzle with no answer.
                        s_player.used_block == BLK_STOVE_CHEST ||
                        s_player.used_block == BLK_SMITH_CHEST) &&
                       !chest_ui_active()) {
                s_player.inv.open = false;
                chest_ui_open(s_player.aim.x, s_player.aim.y, s_player.aim.z);
            } else if (s_player.used_block == BLK_COMPOSTER && !composter_ui_active()) {
                s_player.inv.open = false;
                composter_ui_open(s_player.aim.x, s_player.aim.y, s_player.aim.z);
            } else if (s_player.used_block == BLK_BED_FOOT || s_player.used_block == BLK_BED_HEAD) {
                use_bed(s_player.aim.x, s_player.aim.y, s_player.aim.z);
            } else if ((s_player.used_block == BLK_CHEESE_MAKER || s_player.used_block == BLK_SAUSAGE_MAKER) &&
                       !maker_ui_active()) {
                s_player.inv.open = false;
                maker_ui_open(s_player.aim.x, s_player.aim.y, s_player.aim.z);
            } else if (s_player.used_block == BLK_BENCH && !bench_ui_active()) {
                s_player.inv.open = false;
                bench_ui_open();
            }
            s_meta.time_of_day++;  // the world's clock is its own ticks (D-51)
        }
        s_ticks_last_frame = n;

        double x, y, z;
        float  yaw, pitch;
        player_eye(&s_player, tick_alpha(&s_tick), &x, &y, &z, &yaw, &pitch);
        s_cam.wx    = x;
        s_cam.wy    = (float)y;
        s_cam.wz    = z;
        s_cam.yaw   = yaw;
        s_cam.pitch = pitch;

        // Fred's animation: a stride that follows how fast he is going,
        // a walk cycle that runs with it, and a swing while he mines.
        float const speed = sqrtf(s_player.body.vx * s_player.body.vx + s_player.body.vz * s_player.body.vz);
        float const want  = s_player.body.on_ground ? fminf(speed / PL_WALK, 1.0f) : 0.0f;
        s_stride += (want - s_stride) * fminf(dt * 8.0f, 1.0f);
        s_walk += dt * 9.0f * s_stride;
        s_swing_t = s_player.mining ? s_swing_t + dt * FRED_STROKES : 0.0f;
        // A swing the player just landed: start the arm and play the sound
        // that matches whether anything was there.  Only a HIGHER count is
        // a new swing -- a lower one is player_reset() starting a life over,
        // which must not clang.
        if (s_player.attack_anim > s_attack_seen) {
            s_attack_seen = s_player.attack_anim;
            s_attack_t    = 0.0f;
            sfx_play(s_player.attack_hit ? SFX_CLANG : SFX_SWING);
        } else if (s_player.attack_anim != s_attack_seen) {
            s_attack_seen = s_player.attack_anim;
        }
        if (s_attack_t < 1.0f) s_attack_t += dt * FRED_STROKES;

        // THIRD PERSON: behind him along the line he looks down, pulled
        // in when something is in the way so the camera never ends up in
        // a wall -- the ray is cast back from his eyes, and the camera
        // stops a little short of whatever it hits.
        if (third_person()) {
            float fx, fy, fz;
            ray_forward(yaw, pitch, &fx, &fy, &fz);
            float     back = FRED_BACK;
            ray_hit_t h;
            if (ray_pick(x, y, z, -fx, -fy, -fz, FRED_BACK, RAY_SOLID, &h)) back = fmaxf(h.dist - 0.3f, 0.4f);
            s_cam.wx = x - (double)(fx * back);
            s_cam.wy = (float)y - fy * back;
            s_cam.wz = z - (double)(fz * back);
        }
    }

    // Take delivery of what core 1 finished, with a budget so a burst
    // cannot blow a frame, then ask for what is still missing.
    chunk_worker_collect(CHUNK_RESULTS_PER_FRAME);
    chunk_render_stream(s_cam.wx, s_cam.wz);
    if (devtest_deterministic()) settle_world(s_cam.wx, s_cam.wz);

}

// Whatever the engine did not consume itself (it takes volume, the
// audio jack, and F1 while f1_exits is set). Scancodes arrive for the
// release too, with BSP_INPUT_SCANCODE_RELEASE_MODIFIER set, so an exact
// match fires on the press only.
//
// Movement is NOT here: flycam.h polls the keys it wants, because a key
// held down is a state and not an event. What is here is the handful of
// things that toggle, which is exactly what an event is for.
//
//   F  walk <-> fly (the debug camera; the player is the default)
//   P  pause the scripted flight (nothing else has anything to pause)
//   T  textures <-> flat mean colours
//   V  view distance: near / medium / far
//
// The PLAYER's own keys are not here: they are bindings, polled once a
// tick (input.h), because a key being held is a state and not an event.
static void on_input(bsp_input_event_t const* ev, void* user) {
    (void)user;
    // A menu that is showing has the keyboard, all of it.
    if (menu_active()) {
        menu_event(ev);
        return;
    }
    // ... and so does the crafting book, because every letter typed
    // goes into its search box.
    // The "how many?" modal sits OVER a screen and takes the keyboard
    // from it, so it is asked about before the screen underneath.
    if (amount_active()) {
        amount_event(ev);
        return;
    }
    if (cheat_ui_active()) {
        cheat_ui_event(ev);
        return;
    }
    if (craft_ui_active()) {
        craft_ui_event(ev);
        return;
    }
    if (composter_ui_active()) {
        composter_ui_event(ev);
        return;
    }
    if (stove_ui_active()) {
        stove_ui_event(ev);
        return;
    }
    if (smith_ui_active()) {
        smith_ui_event(ev);
        return;
    }
    if (maker_ui_active()) {
        maker_ui_event(ev);
        return;
    }
    if (furnace_ui_active()) {
        furnace_ui_event(ev);
        return;
    }
    if (chest_ui_active()) {
        chest_ui_event(ev);
        return;
    }
    if (bench_ui_active()) {
        bench_ui_event(ev);
        return;
    }
    if (ev->type != INPUT_EVENT_TYPE_SCANCODE) return;
    uint16_t const sc = ev->args_scancode.scancode;
    if ((sc & BSP_INPUT_SCANCODE_RELEASE_MODIFIER) != 0) return;
    if (s_app != APP_PLAY) return;

    // PAUSE: the bound key, and Esc whatever it is bound to -- a player
    // who rebinds Pause must not lose the way out. The inventory closes
    // first, the way it does everywhere else. Opening the menu SAVES:
    // on a handheld, pausing is what people do before switching it off.
    if (sc == input_key(SM_PAUSE) || sc == BSP_INPUT_SCANCODE_ESC) {
        if (s_player.inv.open) {
            s_player.inv.open = false;
            return;
        }
        if (s_cam_mode == CAM_FREE) {
            s_cam_mode = CAM_PLAYER;
            tick_reset(&s_tick, showtime_now());
        }
        // Queued, not waited for: see request_dirty_chunks().
        save_world_ex("pausing", false);
        menu_open_pause();
        return;
    }

    // The crafting book, on its own binding. An event and not a polled
    // binding, like the overlay below: opening a screen happens once,
    // when the key goes down.
    if (sc == input_key(SM_CRAFT)) {
        s_player.inv.open = false;  // one full-screen thing at a time
        craft_ui_open(RS_INVENTORY);
        return;
    }

    // The position overlay, on its own binding.
    if (sc == input_key(SM_INFO)) {
        s_info = !s_info;
        return;
    }

    // A screenshot: taken at the end of the frame being drawn, once
    // everything including the HUD is on it (on_render).
    if (sc == input_key(SM_SCREENSHOT)) {
        s_shot_wanted = true;
        return;
    }

    // The debug keys stand aside for a key a player has bound to
    // something: binding Jump to F must not also start the flying camera.
    if (input_key_bound(sc)) return;
    switch (sc) {
        case BSP_INPUT_SCANCODE_GRAVE:
            // The cheat console, where a console goes.
            s_player.inv.open = false;
            cheat_ui_open();
            return;
        case BSP_INPUT_SCANCODE_R:
            // Record a replay: from here, until R again. Written to
            // replays/last.smr; copy it to test.smr to make it the one
            // the `replay` scene plays.
            if (replay_recording()) {
                stop_recording();
            } else if (!replay_playing()) {
                replay_start_t st = {
                    .seed        = s_meta.seed,
                    .time_of_day = s_meta.time_of_day,
                    .x           = s_player.body.x,
                    .y           = s_player.body.y,
                    .z           = s_player.body.z,
                    .yaw         = s_player.yaw,
                    .pitch       = s_player.pitch,
                    .selected    = s_player.inv.selected,
                };
                memcpy(st.inv, s_player.inv.slot, sizeof(st.inv));
                bool const ok = replay_record_begin(&st);
                ESP_LOGI(TAG, "replay recording %s", ok ? "started (R to stop)" : "could not start");
            }
            break;

        case BSP_INPUT_SCANCODE_F:
            s_cam_mode   = (s_cam_mode == CAM_PLAYER) ? CAM_FREE : CAM_PLAYER;
            s_free_ready = false;  // re-place the free camera where the player is
            // Whichever was not running has a stale clock; start it
            // clean so the player does not get a tick's worth of
            // movement owed from however long they were flying.
            tick_reset(&s_tick, showtime_now());
            ESP_LOGI(TAG, "camera: %s", s_cam_mode == CAM_PLAYER ? "player" : "free flight");
            break;

        case BSP_INPUT_SCANCODE_M: {
            // Water: the cut-out checkerboard (D-86) or a real 50/50
            // blend. A switch rather than a decision -- the cost is
            // entirely a function of how much water is on screen, and
            // the only way to judge either half is to flip between them
            // standing in the same place.
            // The SETTING, not just the renderer: one source of truth,
            // so the Graphics screen and this key can never disagree
            // and a comparison survives leaving the world.
            bool const want = !settings_water_blend();
            if (!chunk_render_set_water_blend(want)) {
                ESP_LOGW(TAG, "water: blended needs water_blend.png -- run `make install`");
            } else {
                settings_set_water_blend(want);
                ESP_LOGI(TAG, "water: %s", want ? "BLENDED (50/50, drawn last)" : "cut-out checkerboard");
                // Into the trace as well, or a session that was flipped
                // half way through averages the two frame rates
                // together and the number belongs to neither.
                trace_event("water %s", want ? "blended" : "cutout");
            }
            break;
        }

        case BSP_INPUT_SCANCODE_N: {
            // Testing: the world's clock a quarter of a day on -- morning,
            // noon, evening, midnight -- so night can be looked at without
            // waiting ten minutes for it. Saved like any other time.
            s_meta.time_of_day += DAY_TICKS / 4;
            int hh = 0, mm = 0;
            daytime_clock(s_meta.time_of_day, &hh, &mm);
            ESP_LOGI(TAG, "time of day: %02d:%02d", hh, mm);
        } break;

        case BSP_INPUT_SCANCODE_P:
            if (s_flying) {
                s_paused_at = showtime_now();
            } else {
                s_time_off += showtime_now() - s_paused_at;
            }
            s_flying = !s_flying;
            ESP_LOGI(TAG, "scripted flight %s", s_flying ? "on" : "off");
            break;

        default:
            break;
    }
}

// The position overlay: where the player is, which way they face, the
// world's time, and whether a replay is being made or played.
//
// THE COMPASS: +z is north and +x east. The engine's camera turns right
// from +z towards +x (forward (sin yaw, cos yaw), right (cos yaw,
// -sin yaw)), which is north-to-east on a map with north up; and the sun
// rises at +x (game/daytime.c), so east is where it should be.
// --- Screenshots (SM_SCREENSHOT, 0 by default) ---------------------------
//
// The player's own, not the test kit's: the frame as they see it, HUD and
// all, into /sd/synthminer/screenshots/shotNNN.png -- next to the worlds,
// so it comes off the card with them. The "saved" line shows on the frames
// AFTER the capture, so it is never in the picture.

static void take_screenshot(pax_buf_t* fb) {
    char dir[160], path[192];
    snprintf(dir, sizeof(dir), "%s/screenshots", SM_DATA_DIR);
    sm_mkdir_p(dir);
    // The next free number. The stdio here has no stat(), so "free" is
    // "does not open".
    int n = 1;
    for (; n < 1000; n++) {
        snprintf(path, sizeof(path), "%s/shot%03d.png", dir, n);
        FILE* f = fopen(path, "rb");
        if (f == NULL) break;
        fclose(f);
    }
    bool const ok = n < 1000 && screenshot_capture_to(fb, path);
    if (ok) {
        i18n_fmt(s_shot_msg, sizeof(s_shot_msg), SM_STR_SHOT_SAVED, n);
    } else {
        snprintf(s_shot_msg, sizeof(s_shot_msg), "%s", T(n < 1000 ? SM_STR_SHOT_FAILED : SM_STR_SHOT_FULL));
    }
    ESP_LOGI(TAG, "screenshot: %s", s_shot_msg);
    s_shot_msg_until = showtime_now() + 2.5;
}

static void draw_info(pax_buf_t* fb) {
    static sm_str_t const NAMES[8] = {SM_STR_DIR_N,  SM_STR_DIR_NE, SM_STR_DIR_E,  SM_STR_DIR_SE,
                                      SM_STR_DIR_S,  SM_STR_DIR_SW, SM_STR_DIR_W,  SM_STR_DIR_NW};
    float deg = s_player.yaw * (180.0f / 3.14159265f);
    deg       = fmodf(deg, 360.0f);
    if (deg < 0.0f) deg += 360.0f;
    int const octant = (int)((deg + 22.5f) / 45.0f) & 7;

    int hh = 0, mm = 0;
    daytime_clock(s_meta.time_of_day, &hh, &mm);

    char pos[64], face[48], clock[48], extra[48], drops[64];
    i18n_fmt(pos, sizeof(pos), SM_STR_INFO_POSITION, (double)s_player.body.x, (double)s_player.body.y,
             (double)s_player.body.z);
    i18n_fmt(face, sizeof(face), SM_STR_INFO_FACING, T(NAMES[octant]), (int)(deg + 0.5f) % 360);
    i18n_fmt(clock, sizeof(clock), SM_STR_INFO_CLOCK, hh, mm, (long long)(s_meta.time_of_day / DAY_TICKS) + 1);
    extra[0] = '\0';
    if (replay_recording()) snprintf(extra, sizeof(extra), "%s", T(SM_STR_INFO_RECORDING));
    if (replay_playing()) i18n_fmt(extra, sizeof(extra), SM_STR_INFO_REPLAY, replay_position(), replay_length());
    // A full list drops in submission order, so anything here is a hole
    // in the picture. It is logged too, but the console is exactly what
    // a player does not have -- and a dense forest overflows the
    // textured list by more than twice over, which is why this line
    // exists at all rather than living only in `make monitor`.
    int dtri = 0, dttri = 0;
    scene_drop_stats(&dtri, &dttri);
    drops[0] = '\0';
    if (dtri > 0 || dttri > 0) i18n_fmt(drops, sizeof(drops), SM_STR_INFO_DROPPED, dtri, dttri);

    bool const        msg      = showtime_now() < s_shot_msg_until;
    char const* const lines[6] = {pos, face, clock, drops, extra, msg ? s_shot_msg : NULL};
    hud_text_lines(fb, lines, 6);
}

// The engine clears the framebuffer to cfg.backdrop_argb every frame
// when no backdrop callback is registered -- a full 800x480 CPU fill.
// The upscaled layer covers every pixel of it, so that clear is pure
// waste. Registering this empty callback is how a game says "I paint
// all of it myself".
static void on_backdrop(pax_buf_t* fb, void* user) {
    (void)fb;
    (void)user;
}

// Per frame, after the engine has cleared the backdrop.
static void on_render(pax_buf_t* fb, void* user) {
    (void)user;
    if (s_app == APP_SAVING) {
        draw_saving(fb);
        se_stream_frame(fb);
        devtest_after_render(fb, 0);
        frame_stats();
        return;
    }
    if (s_app == APP_LOADING) {
        draw_loading(fb);
        // The loading screen is a screen like any other, and it is the
        // one the stream would otherwise freeze on for the longest:
        // generating a world takes seconds, and the bench world the best
        // part of a minute. This branch returns, so the offer has to be
        // made here as well as at the end.
        se_stream_frame(fb);
        devtest_after_render(fb, 0);
        frame_stats();
        return;
    }

    // Everything is submitted relative to an integer origin near the
    // camera, so the floats the rasteriser sees stay small however far
    // out this is (D-01). The camera goes into the same space.
    trace_set_time((double)(esp_timer_get_time() - s_world_t0_us) / 1000000.0);
    chunk_render_animate(showtime_now());
    chunk_render_set_origin((int32_t)floor(s_cam.wx), (int32_t)floor(s_cam.wz));
    int32_t ox, oz;
    chunk_render_origin(&ox, &oz);

    float rx, ry, rz;
    chunk_render_rel(ox, oz, s_cam.wx, (double)s_cam.wy, s_cam.wz, &rx, &ry, &rz);
    render_set_camera_6dof(rx, ry, rz, s_cam.yaw, s_cam.pitch, 0.0f);

    // The time of day: the sky, the fog, the sun, and how bright each
    // light level is. Cheap -- a 256-entry table -- so every frame.
    // Down there the clock is not in the picture (D-139): the ceiling is
    // the geometry where the sky would be, so the frame asks for the
    // fixed pose a sealed cave has instead of a time of day.
    s_day = dimension_has_sky(dimension_current())
                ? daytime_at(s_app == APP_PLAY ? s_meta.time_of_day : s_title_time)
                : daytime_deep_mine();
    daytime_light_lut(s_day.day, s_lut);
    mesh_set_light_lut(s_force_nolight ? NULL : s_lut);

    // --- Under the water (D-86) ---------------------------------------
    //
    // Water swallows red first and green next and leaves blue, so
    // everything drawn takes a blue cast: se_scene_set_tint() scales the
    // red and green of every triangle down and the blue hardly at all.
    // The sky is not sky from down here either -- it is the colour of
    // more water -- and the sun, the moon, the clouds and the stars are
    // not in the picture at all.
    //
    // A RENDER-side test, not a tick one: what the camera is inside of
    // must never reach the simulation (Part T).
    bool const eye_wet =
        block_liquid(world_block((int32_t)floor(s_cam.wx), (int32_t)floor((double)s_cam.wy),
                                 (int32_t)floor(s_cam.wz)));
    if (eye_wet) {
        se_scene_set_tint(WATER_TINT_RG, WATER_TINT_B);
        s_day.sky_argb = WATER_ARGB;
        s_day.fog_argb = WATER_ARGB;
    } else {
        se_scene_set_tint(32, 32);
    }
    chunk_render_set_fog(s_day.fog_argb);
    {
        // The directional light comes from whichever of the sun and the
        // moon is up, far off along its direction, so it models the
        // sides of blocks by day and by night alike. How BRIGHT it is
        // belongs to the light table, not to this.
        vec3_t const d = s_day.sun_dir.y > -0.05f ? s_day.sun_dir : v3_scale(s_day.sun_dir, -1.0f);
        // Under a ceiling there is no sun to be far away along: the
        // directional light is the cave's own even glow, and a much
        // dimmer one, so faces still read as faces without the sky.
        float const bright = dimension_has_sky(dimension_current()) ? 0.45f : DEEP_DIR_LIGHT;
        se_light_set(&(se_light_t){
            .x = rx + d.x * 5000.0f, .y = ry + d.y * 5000.0f, .z = rz + d.z * 5000.0f, .brightness = bright});
    }

    bool const       half   = s_half_ok && settings_half_res() && !s_force_fullres;
    pax_buf_t* const target = half ? &s_half.buf : fb;
    scene_set_render_scale(half ? 2 : 1);

    // The sky. The engine clears `fb`, but the scene is drawing into the
    // half-size layer, so that is what needs filling -- whatever it does
    // not cover is what shows through after the upscale.
    prof_begin(PROF_FILL);
    if (half) {
        se_ppa_fill(target, 0, 0, DISPLAY_LOG_H / 2, s_day.sky_argb);
        se_ppa_wait_job(0);
    } else {
        // Full resolution draws straight into the framebuffer, which
        // the empty on_backdrop left as it was: the sky goes in here.
        // A CPU clear, not a PPA fill: the CPU draws into this buffer
        // next, and a DMA fill under its cache is a coherence problem
        // this path is not worth having.
        pax_background(fb, s_day.sky_argb);
    }
    prof_end(PROF_FILL);

    scene_begin(target);

    prof_begin(PROF_SUBMIT);
    mesh_submit_counters_reset();
    // The sky first -- sun or moon, clouds, stars -- so the world draws
    // over it wherever they overlap.
    // No clouds on the title: its letters stand at the height they fly at.
    if (!eye_wet && dimension_has_sky(dimension_current())) {
        voxel_sky_submit((float)showtime_now(), s_day.sun_dir, s_day.fog_argb, s_day.day, ox, oz,
                         settings_clouds() && !s_force_noclouds && s_app == APP_PLAY);
    }
    chunk_render_submit(s_cam.wx, s_cam.wz);
    // The box round the block the crosshair found, while the player is
    // the one aiming. It is an edge, so the engine draws it after every
    // triangle and depth-tests it without writing depth.
    if (s_cam_effective == CAM_PLAYER && s_player.aim_valid) {
        hud_block_outline(s_player.aim.x, s_player.aim.y, s_player.aim.z);
    }
    hud_dropped_items();
    hud_creatures(s_player.body.x, s_player.body.z);
    hud_float(&s_player.fish);
    // Fred: his arm and what it holds in first person, all of him in
    // third. Lit by the cell he is in, like the world round him.
    if (s_app == APP_PLAY && s_cam_effective == CAM_PLAYER) {
        fred_hold_t const hold  = fred_hold_for(inv_held(&s_player.inv)->item);
        float swing = s_player.mining ? fred_stroke(s_swing_t) : 0.0f;
        // An attack swing takes the arm through the same arc; whichever of
        // the two is further along wins, so mining and hitting never fight.
        if (s_attack_t < 1.0f) swing = fmaxf(swing, fred_stroke(s_attack_t));
        // What he is wearing (D-158): the shells go over his existing parts,
        // each in the colour of the metal it is made of, so an iron chest
        // with titanium boots looks like that.
        static uint8_t const ARM_BIT[EQUIP_SLOTS] = {FRED_ARM_HEAD, FRED_ARM_CHEST, FRED_ARM_LEGS, FRED_ARM_FEET};
        uint8_t  armour = 0;
        uint32_t argb[EQUIP_SLOTS] = {0, 0, 0, 0};
        for (int i = 0; i < EQUIP_SLOTS; i++) {
            inv_slot_t const* e = &s_player.equip[i];
            if (e->item == 0) continue;
            armour |= ARM_BIT[i];
            argb[i]  = item_def(e->item).argb;
        }
        if (third_person()) {
            double px, py, pz;
            float  pyaw, ppitch;
            player_eye(&s_player, tick_alpha(&s_tick), &px, &py, &pz, &pyaw, &ppitch);
            // player_eye's y is the EYE and the crouch is already in
            // it; his feet are that much further back up, or a
            // sneaking Fred sinks into the ground (game/player.h).
            float const crouch = player_crouch(&s_player, tick_alpha(&s_tick));
            double const feet = py - (double)PHYS_PLAYER_EYE + (double)(PL_SNEAK_DROP * crouch);
            float rfx, rfy, rfz;
            chunk_render_rel(ox, oz, px, feet, pz, &rfx, &rfy, &rfz);
            xform_t const     root = {mat3_rot_y(pyaw), v3(rfx, rfy, rfz), 1.0f};
            fred_pose_t const pose = {
                .walk        = s_walk,
                .stride      = s_stride,
                .swing       = swing,
                .head_pitch  = ppitch,
                .hold        = hold,
                .left_handed = left_handed(),
                .crouch      = crouch,
                .armour      = armour,
                .armour_argb = {argb[0], argb[1], argb[2], argb[3]}};
            fred_submit(&root, &pose,
                        world_light((int32_t)floor(px), (int32_t)floor(py - 0.6), (int32_t)floor(pz)));
        } else {
            float const bob = 0.03f * s_stride * fabsf(sinf(s_walk));
            fred_submit_fp_arm(swing, &hold, bob,
                               world_light((int32_t)floor(s_cam.wx), (int32_t)floor(s_cam.wy), (int32_t)floor(s_cam.wz)),
                               left_handed());
        }
    }
    prof_end(PROF_SUBMIT);

    prof_begin(PROF_PREPARE);
    scene_prepare(SE_RENDER_ZBUFFER);
    prof_end(PROF_PREPARE);

    prof_begin(PROF_RASTER);
    int64_t const t0 = esp_timer_get_time();
    scene_rasterize(SE_RENDER_ZBUFFER);
    int64_t const rast_us = esp_timer_get_time() - t0;
    prof_end(PROF_RASTER);

    if (half) {
        prof_begin(PROF_WAIT);
        // The CPU's pixels have to reach PSRAM before the PPA's DMA
        // reads them: the layer is small enough to sit in cache.
        se_ppa_layer_sync(&s_half);
        if (se_ppa_blit_scaled(fb, JOB_UPSCALE, &s_half, 2)) {
            se_ppa_wait_job(JOB_UPSCALE);
            se_ppa_buf_invalidate(fb);  // the screenshot path reads fb
        }
        prof_end(PROF_WAIT);
    }

    // After the upscale, so it is drawn at full resolution rather than
    // doubled up with the world. Before the shot is taken, so a
    // screenshot shows what the player saw.
    // Not while the debug camera is flying, where it would mean
    // nothing -- but yes during a test, so a reference screenshot
    // covers the overlay as well as the world.
    // Not while the debug camera is flying, where they belong to
    // nobody -- but yes during a test, so a reference shot covers the
    // overlay as well as the world.
    if (s_app == APP_TITLE) {
        prof_begin(PROF_HUD);
        menu_draw(fb);
        prof_end(PROF_HUD);
    } else if (menu_active()) {
        prof_begin(PROF_HUD);
        menu_draw(fb);
        prof_end(PROF_HUD);
    } else if (s_cam_effective != CAM_FREE) {
        prof_begin(PROF_HUD);
        // In third person the pick ray still starts at his eyes, so a
        // crosshair in the middle of a camera behind him would point at
        // the wrong thing: the block outline shows what he aims at.
        if (!third_person()) hud_crosshair(fb);
        hud_mine_progress(fb, player_mine_progress(&s_player));
        // The compass, and HOME on it: the bed if one has been slept
        // in, the column the world put them at otherwise. Both are the
        // same answer to "where do I come back to", which is what the
        // mark is for -- use_bed() moves it and this follows.
        {
            double hx, hz;
            home_column(&hx, &hz);
            float cyaw = s_player.yaw;
            player_eye(&s_player, tick_alpha(&s_tick), NULL, NULL, NULL, &cyaw, NULL);
            hud_compass(fb, cyaw, s_player_ready, hx - s_player.body.x, hz - s_player.body.z);
        }
        hud_player(fb, &s_player);
        hud_inventory(fb, &s_player);
        if (craft_ui_active()) craft_ui_draw(fb, &s_player.inv);
        if (furnace_ui_active()) furnace_ui_draw(fb, &s_player.inv);
        if (composter_ui_active()) composter_ui_draw(fb, &s_player.inv, (uint32_t)s_meta.time_of_day);
        if (maker_ui_active()) maker_ui_draw(fb, &s_player.inv, (uint32_t)s_meta.time_of_day);
        if (stove_ui_active()) stove_ui_draw(fb, &s_player.inv, (uint32_t)s_meta.time_of_day);
        if (smith_ui_active()) smith_ui_draw(fb, &s_player.inv, (uint32_t)s_meta.time_of_day);
        if (chest_ui_active()) chest_ui_draw(fb, &s_player.inv);
        if (bench_ui_active()) bench_ui_draw(fb, &s_player.inv);
        if (cheat_ui_active()) cheat_ui_draw(fb);
        if (s_player.needs_tool != 0) {
            char line[96];
            i18n_fmt(line, sizeof(line), SM_STR_HUD_NEEDS_TOOL, T(item_label(s_player.needs_tool)));
            char const* const lines = line;
            hud_text_lines(fb, &lines, 1);
        } else if (s_player.use_msg_ticks > 0) {
            // WHY A USE DID NOTHING (game/interact.h). The reason lives
            // on the player as a small number and the words live here,
            // because player.c has no business knowing a language.
            sm_str_t key = SM_STR_FARM_NEEDS_SOIL;
            switch (s_player.use_msg) {
                case USE_CANNOT_TILL: key = SM_STR_FARM_CANNOT_TILL; break;
                case USE_TOO_DRY: key = SM_STR_FARM_TOO_DRY; break;
                case USE_NEEDS_WATER: key = SM_STR_FARM_NEEDS_WATER; break;
                case USE_ALREADY_RIPE: key = SM_STR_FARM_ALREADY_RIPE; break;
                case USE_NOT_HUNGRY: key = SM_STR_FOOD_NOT_HUNGRY; break;
                case USE_NEEDS_GROUND: key = SM_STR_FARM_NEEDS_GROUND; break;
                // A SHAFT, A BED AND A STOVE ALL WANT MORE THAN THE ONE CELL
                // the crosshair is on. This case was missing, so the default
                // answered for them -- and the default is a farming line,
                // which is why building a shaft in the Deep Mine was told to
                // want tilled soil. A reason with no case is the same bug as
                // a use with no message.
                case USE_NO_ROOM: key = SM_STR_USE_NO_ROOM; break;
                case USE_NO_BED: key = SM_STR_BED_NO_HERE; break;
                case USE_NEEDS_SOIL:
                default: break;
            }
            char const* const line = T(key);
            hud_text_lines(fb, &line, 1);
        } else if (s_player.equip_msg_ticks > 0) {
            // WHAT A PRESS OF ENTER IN THE INVENTORY DID (Part S, D-158).
            // Same argument as every line above: putting a chestplate on and
            // failing to put it on look identical from the world, and this is
            // the only screen where the difference is even possible.
            static char line[96];
            char const* p = T(SM_STR_EQUIP_NOT_ARMOUR);
            switch (s_player.equip_msg) {
                case EQUIP_MSG_ON:
                    i18n_fmt(line, sizeof(line), SM_STR_EQUIP_ON, T(item_label(s_player.equip_msg_item)));
                    p = line;
                    break;
                case EQUIP_MSG_OFF:
                    i18n_fmt(line, sizeof(line), SM_STR_EQUIP_OFF, T(item_label(s_player.equip_msg_item)));
                    p = line;
                    break;
                case EQUIP_MSG_NO_ROOM: p = T(SM_STR_EQUIP_NO_ROOM); break;
                case EQUIP_MSG_BROKE:
                    i18n_fmt(line, sizeof(line), SM_STR_EQUIP_BROKE, T(item_label(s_player.equip_msg_item)));
                    p = line;
                    break;
                case EQUIP_MSG_NOT_ARMOUR:
                default: break;
            }
            hud_text_lines(fb, &p, 1);
        } else if (s_player.hurt_msg_ticks > 0 &&
                   !(s_player.hurt_msg == PLAYER_HURT_MOB && mob_attacker_kind() == MOB_NONE)) {
            // WHY THE HEALTH JUST WENT DOWN (game/player.h). Health is a
            // bar, and a bar that drops with no reason next to it is a
            // mystery: the player can see the number move and not what
            // moved it, which is unfixable from the inside.
            //
            // Above the hunger line. Starving is a condition that will be
            // there again in four seconds; this is the one that just
            // happened and is about to stop being there.
            //
            // The guard on the first condition: the mob line NAMES its
            // attacker, and `mob_attacker_kind` is re-set by every
            // mob_tick. A hit from two ticks ago whose next tick had no
            // attacker in it has no name left to print -- and printing
            // the format string with nothing to fill it is worse than
            // printing nothing.
            char line[96];
            char const* msg = T(SM_STR_HURT_FALL);
            switch (s_player.hurt_msg) {
                case PLAYER_HURT_LAVA: msg = T(SM_STR_HURT_LAVA); break;
                case PLAYER_HURT_MOB: {
                    // NAMED, because a zombie and a skeleton are different
                    // problems -- one walks at you, one keeps its distance.
                    uint8_t const who = mob_attacker_kind();
                    i18n_fmt(line, sizeof(line), SM_STR_HURT_MOB,
                             T(mob_def(who)->label));
                    msg = line;
                    break;
                }
                case PLAYER_HURT_FALL:
                default: break;
            }
            hud_text_lines(fb, &msg, 1);
        } else if (s_player.food_msg_ticks > 0) {
            // STARVING, AND DYING OF IT. Above the creature line,
            // because an empty stomach matters more than what is under
            // the crosshair -- and below needs_tool and use_msg, which
            // are both answers to a key the player has just pressed.
            char const* const line = T(s_player.food_msg == FOOD_DIED ? SM_STR_FOOD_DIED : SM_STR_FOOD_STARVING);
            hud_text_lines(fb, &line, 1);
        } else if (s_player.mob_msg_ticks > 0) {
            // ... and the same for a creature: milking, feeding and
            // taming all look like a key that did not register unless
            // the screen says otherwise.
            sm_str_t key = SM_STR_ANIMAL_FED;
            switch (s_player.mob_msg) {
                case MOB_USE_MILKED: key = SM_STR_ANIMAL_MILKED; break;
                case MOB_USE_TAMED: key = SM_STR_ANIMAL_TAMED; break;
                case MOB_USE_SIT: key = SM_STR_ANIMAL_SITS; break;
                case MOB_USE_STAND: key = SM_STR_ANIMAL_STANDS; break;
                case MOB_USE_BUSY: key = SM_STR_ANIMAL_BUSY; break;
                case MOB_USE_SHORN: key = SM_STR_ANIMAL_SHORN; break;
                case MOB_USE_BARE: key = SM_STR_ANIMAL_BARE; break;
                default: break;
            }
            char const* const line = T(key);
            hud_text_lines(fb, &line, 1);
        } else if (s_player.fish_msg_ticks > 0) {
            static char line[96];
            char const* p = line;
            switch (s_player.fish_msg) {
                case FISH_CAST: p = T(SM_STR_FISH_CAST); break;
                case FISH_NO_WORM: p = T(SM_STR_FISH_NO_WORM); break;
                case FISH_NO_WATER: p = T(SM_STR_FISH_NO_WATER); break;
                case FISH_TOO_SOON: p = T(SM_STR_FISH_TOO_SOON); break;
                case FISH_REELED: p = T(SM_STR_FISH_REELED); break;
                case FISH_CAUGHT:
                    i18n_fmt(line, sizeof(line), SM_STR_FISH_CAUGHT, T(item_label(s_player.fish_caught)));
                    break;
                default: p = ""; break;
            }
            hud_text_lines(fb, &p, 1);
        } else if (s_player.hit_mob >= 0) {
            // WHAT IS UNDER THE CROSSHAIR, when it is alive. The block
            // outline says which block is aimed at; nothing said which
            // animal was, and "why did my swing miss" is the question
            // that follows.
            mob_t const* const m = mob_at(s_player.hit_mob);
            if (m != NULL) {
                // AND WHAT STATE IT IS IN, which is the half that was
                // missing (F-124): "fed" and "not fed" looked exactly
                // the same, so feeding the same animal twice was
                // indistinguishable from feeding two. A young one says
                // so too -- feeding it only grows it up.
                static char line[96];
                char const* p = line;
                if (m->baby) {
                    i18n_fmt(line, sizeof(line), SM_STR_MOB_YOUNG, T(mob_def(m->kind)->label));
                } else if (m->love > 0) {
                    i18n_fmt(line, sizeof(line), SM_STR_MOB_READY, T(mob_def(m->kind)->label));
                } else if (m->breed_cd > 0) {
                    i18n_fmt(line, sizeof(line), SM_STR_MOB_RESTING, T(mob_def(m->kind)->label));
                } else {
                    p = T(mob_def(m->kind)->label);
                }
                // Under that, when the swing could not have hurt anything:
                // a pickaxe or a shovel is not a weapon (D-158), and "why did
                // my swing miss" is answered by saying so out loud.
                char const* lines[2] = {p, NULL};
                int         n        = 1;
                if (!item_is_weapon(inv_held(&s_player.inv)->item)) {
                    lines[n++] = T(SM_STR_ANIMAL_TOOL);
                }
                hud_text_lines(fb, lines, n);
            }
        } else if (s_info || replay_recording()) {
            draw_info(fb);
        } else if (showtime_now() < s_shot_msg_until) {
            char const* const line = s_shot_msg;
            hud_text_lines(fb, &line, 1);
        }
        prof_end(PROF_HUD);
    }

    // Last, so the shot has everything the player sees on it.
    if (s_shot_wanted) {
        s_shot_wanted = false;
        take_screenshot(fb);
    }

    // And the same frame to OBS, if the player has asked for that
    // (se_stream.h). HERE, not after the present: this is the last
    // moment the frame is ours, because the engine flips pages and the
    // next one is drawn into a different buffer while this is still on
    // the glass. A no-op, and one compare, when the stream is off.
    se_stream_frame(fb);

    devtest_after_render(fb, rast_us);
    frame_stats();
}

void app_main(void) {
#if SM_BOOT_DELAY_S > 0
    // Not an ordinary build (CMakeLists.txt, SM_BOOT_DELAY_S). Hold here
    // so the console can be attached before the lines that print once go
    // past: the engine says which memory its triangle lists landed in
    // the first time a texture is loaded, and that answer decides
    // whether a cap can be raised. Counted down out loud, so attaching
    // halfway through still shows how much time is left.
    for (int left = SM_BOOT_DELAY_S; left > 0; left--) {
        ESP_LOGW(TAG, "boot delay %d s -- measurement build, SM_BOOT_DELAY_S", left);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif
    static se_app_config_t const cfg = {
        // F1-F6 are the hotbar (D-05), so the engine does not get F1.
        // Leaving is Esc, which becomes the pause menu in step 5.3 --
        // and that menu saves before it quits, which is the reason the
        // key had to come back from the engine in the first place.
        .f1_exits      = false,
        .backdrop_argb = 0xFF6EA8D8u,  // a flat daylight sky, for now
    };
    static se_app_callbacks_t const cb = {
        .on_init     = on_init,
        .on_backdrop = on_backdrop,
        .on_input    = on_input,
        .on_update   = on_update,
        .on_render   = on_render,
    };
    se_run(&cfg, &cb, NULL);  // no user context yet: the state is static
}
