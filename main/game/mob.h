#pragma once
// =====================================================================
//  SynthMiner  --  the creatures
// ---------------------------------------------------------------------
//  Pigs, cows and dogs -- and after them, in step 13, the things that
//  fight back. item_entity.h said its shape was "the shape every pig,
//  cow and zombie will reuse" and this is that promise being kept: a
//  fixed pool, a tick over the live ones, no allocation, and a registry
//  row per kind rather than a file per creature.
//
//  WHAT A CREATURE IS is one row in MOBS[] (mob.c): how big it is, how
//  much it can take, what it drops, what it eats and what it says. A
//  zombie is a row plus whatever "wants to reach the player" turns out
//  to cost; nothing here is about pigs in particular.
//
//  SAVED WITH THE CHUNK IT STANDS IN (D-33), in the entities section
//  the chunk format has had a number for since step 1.3 and never
//  written a byte into (chunk_codec.h, SECTION_ENTITIES). So a cow left
//  in a field is in that field tomorrow, and a herd in a chunk nobody
//  has visited costs nothing at all -- the records are on the card and
//  not in the pool.
//
//  A CREATURE CANNOT LEAVE THE RESIDENT WORLD. An unloaded chunk is
//  solid (D-14), so a pig walking west stops at the edge of what is
//  loaded exactly as the player does. That is what makes "saved with
//  its chunk" safe: nothing can wander into a chunk that is not there
//  and be lost when the one it came from is written.
//
//  EVERY RANDOM NUMBER IS A HASH (Part T). Which way a pig turns, when
//  it grunts, how much pork it drops and where a herd generates all
//  come from sm_hash3/sm_rand3 over the world tick and the creature's
//  own id -- never rand(), so a replay reproduces a whole farm.
//
//  Pure: no engine, no allocation, no audio. A creature that wants to
//  be heard sets `say` and the caller (main.c) makes the noise, for the
//  same reason interact.c reports what it did instead of playing it.
// =====================================================================

#include <stdbool.h>
#include <stdint.h>

#include "game/physics.h"
#include "i18n/strings_gen.h"
#include "items/inventory.h"
#include "world/chunk.h"

// LIVE CREATURES ACROSS THE WHOLE RESIDENT RING, and this number stops
// the world when it is too small (F-125).
//
// It was 48, which is a farm and a wild valley -- and that is not what
// it has to hold. Every chunk the player has loaded keeps its animals
// in here, and a player at a normal view distance is standing in well
// over a hundred chunks. Measured: the pool filled after 43 chunks of
// real terrain, and after that NOTHING spawned anywhere ever again --
// which is what "I walked a long way and met no new animals" is, and
// why the rare creatures (dogs) never turned up at all: they lose the
// race to the cap.
//
// 128 against a herd rate of about half an animal a chunk leaves room
// for the ring twice over. It costs ~13 KiB of static memory, which is
// in line with the item pool beside it, and it bounds the tick: the
// separation pass is the only thing here that is quadratic.
#define MOB_MAX 128

typedef enum {
    MOB_NONE = 0,
    MOB_PIG,
    MOB_COW,
    MOB_DOG,
    // The fourth, and the first that is worth keeping rather than
    // killing: a sheep SHEARS. Everything else an animal gives, it
    // gives once (game/mob.c, MOBS[]).
    MOB_SHEEP,
    // THE THINGS THAT FIGHT BACK, and the only ones the game has (D-137).
    // They live in the Deep Mine and nowhere else (Part M): the overworld
    // has no hostile mobs at all. Two rows because a row is a kind --
    // which other ones exist is still undecided.
    MOB_ZOMBIE,
    MOB_SKELETON,
    MOB_KIND_COUNT
} mob_kind_t;

// What a creature wants this moment. Deliberately small: the difference
// between an animal and a mob (step 13) is which of these it can be in
// and what puts it there, not a different kind of mind.
typedef enum {
    MOB_STAND = 0,
    MOB_WANDER,  // ambling in a direction it picked
    MOB_FLEE,    // just been hit, running from where the blow came
    MOB_FOLLOW,  // after a player: the food they are holding, or its owner
    MOB_SEEK,    // fed, and walking to the nearest other fed one of its kind
    // THE FIFTH, and the one only a hostile row can be in (D-156): it has
    // picked somebody and wants to reach them and hit them. Deliberately
    // not "MOB_ATTACK", because nothing here attacks -- it walks to
    // within reach, and the swing is what that reach buys.
    MOB_HUNT,
} mob_intent_t;

// What it wants to say, drained once a tick by the caller. Never played
// here: this file is pure.
typedef enum {
    MOB_SAY_NONE = 0,
    MOB_SAY_IDLE,
    MOB_SAY_HURT,
    MOB_SAY_DIE,
    MOB_SAY_TAMED,
} mob_say_t;

typedef struct {
    char const* name;   // stable id on disk; never translated, never changed
    sm_str_t    label;  // what the player reads
    float       w, h;   // the body box, in blocks
    int16_t     health_max;
    float       speed;       // blocks a tick while ambling
    uint16_t    drop_item;   // what it leaves when it dies (ITEM_NONE for none)
    uint8_t     drop_min, drop_max;
    // WHAT IT EATS, and it is the same key for two locks: offering this
    // to an adult puts it in the mood to breed, and a young one follows
    // whoever is holding it. Two, because a pig takes potatoes or beans.
    uint16_t    feed[2];
    // WHAT TAMES IT, or 0 for an animal that is nobody's. A bone, for a
    // dog -- which is the user's own answer and is why the sausage
    // maker has a second output slot.
    uint16_t    tame_item;

    // WHAT SHEARING IT GIVES, and how much: wool, for a sheep, and
    // nothing for anything else. A column rather than a rule, so the
    // day something else carries a coat it is a row.
    uint16_t    shear_item;
    uint8_t     shear_min, shear_max;
    // HOSTILE. One column rather than a second table, because a mob is
    // not a different kind of mind (see the note above mob_intent_t): it
    // is a row that can be in MOB_FOLLOW when nothing else can. What it
    // changes is which table generation draws from -- HERDS[] for an
    // animal, PACKS[] for these -- and which intent the caller is
    // allowed to put it in.
    bool        hostile;

    // WHAT A SWING OF ITS'S IS WORTH, in health points, and 0 for a
    // creature that does not swing at all. A column rather than a rule
    // about hostile kinds, because "it is hostile" and "it hurts you for
    // three" are two questions and the day something is hostile and
    // harmless (a mob that only chases you off) it is a row, not a
    // special case.
    uint8_t     attack;

    uint32_t    argb;  // the flat colour it draws as when textures are off
} mob_def_t;

extern mob_def_t const MOBS[MOB_KIND_COUNT];

static inline mob_def_t const* mob_def(uint8_t kind) {
    return &MOBS[kind < MOB_KIND_COUNT ? kind : MOB_NONE];
}

typedef struct {
    bool        alive;
    uint8_t     kind;
    phys_body_t body;
    float       yaw;       // which way it faces, and walks
    int16_t     health;
    uint32_t    id;        // unique while it lives: the seed of its own randomness
    uint8_t     intent;    // mob_intent_t
    uint16_t    intent_for;  // ticks left of it
    float       flee_x, flee_z;  // the direction it is running

    // WHO IT IS AGGRESSIVE AGAINST (D-156): nobody, the player, or one
    // other creature. Zero or one, never a list -- the user's rule.
    //
    // A pool INDEX is the obvious thing to store and the wrong one: a
    // creature that dies frees its slot and the next one born takes it,
    // so a zombie chasing "slot 7" ends up chasing something that was
    // not there a second ago. Ids are unique while a world is open
    // (mob_spawn hands them out in order), so the id is stored and the
    // index is looked up afresh every tick.
    //
    // TRANSIENT, like turn_cd: a creature that comes back off the card
    // has nobody to be angry at, which is the honest answer and the one
    // that needs no new tag in the entity record.
    uint8_t  target_kind;  // mob_target_t
    uint32_t target_id;    // the creature's id, when target_kind is MOB
    uint8_t  attack_cd;    // ticks before it may swing again
    uint8_t  lava_cd;      // ticks before the next burn (physics.h)

    // AGE IN TICKS ELAPSED, never a timestamp (D-51): a calf left in an
    // unloaded chunk does not grow up while nobody is looking, which is
    // the same rule a dropped item's despawn follows.
    uint32_t    age;
    bool        baby;
    uint16_t    love;      // ticks left of being ready to breed
    uint16_t    breed_cd;  // ticks before it can be again

    bool        tame;
    bool        sitting;
    // SHORN, and how long until the coat is back. A sheared sheep is a
    // different picture (fred/beast.c) and gives nothing until it has
    // grown its fleece again -- otherwise a flock of two is an endless
    // supply of string and a bed costs nothing.
    bool        shorn;
    uint32_t    age_shorn;  // ticks since the fleece came off
    uint8_t     hurt;      // ticks left of the flinch, and of being unhittable
    // TICKS BEFORE IT MAY MAKE ANOTHER BIG TURN (MOB_TURN_COOLDOWN).
    // Never saved: a creature that comes back off the card faces
    // wherever it was facing and may turn at once, which nobody can tell
    // from the alternative.
    uint8_t     turn_cd;
    // --- The route it is walking (claudeplans/pathfinding.md) ----------
    //
    // THE WAYPOINTS, not the pathfinding. Which cell a creature is walking to
    // and how many are left is written here by game/pathfind.c and read here;
    // the search that produced them runs on the low power core and this file
    // never sees it. That split is what keeps mob.c pure: it steers towards a
    // number somebody else computed, exactly as it steers towards a mate or a
    // player it can see.
    //
    // WHO IT IS WALKING TO, as an id and not an index, for the same reason
    // target_id is: 0 is the player, MOB_ROUTE_NONE is nobody, anything else
    // is a creature's id. game/pathfind.c reads this to decide who to ask a
    // route for and to notice that the mate a cow was after is now a different
    // cow in the same slot.
    //
    // TRANSIENT, like turn_cd. A creature that comes back off the card is
    // standing where it was standing and has no route, which is the honest
    // answer and needs no new tag in the entity record.
    uint32_t    route_goal;
    float       route_x, route_z;  // the cell centre it is walking to
    int16_t     route_y;           // its own level, for the report
    uint8_t     route_left;        // waypoints queued, counting this one; 0 = none
    // SET HERE when the body gets close enough to the waypoint, and acted on
    // by game/pathfind.c on the next update. This is the whole reason a
    // creature re-asks for a route once instead of every tick: nothing is
    // re-solved while it still has waypoints it has not walked.
    uint8_t     route_reached;
    uint8_t     say;       // mob_say_t, drained by the caller each tick
} mob_t;

// How long a calf takes to grow up: ten minutes of PLAYING at 20 Hz,
// like the trashcan's ten minutes and for the same reason -- it is a
// wait somebody sits through, not a thing the world's clock does.
#define MOB_BABY_TICKS  12000u
// How long being fed lasts, and how long before it counts again.
#define MOB_LOVE_TICKS  600u
#define MOB_BREED_CD    6000u
// How close two of them have to be, and how far a creature will follow
// somebody holding its food.
//
// THE FOLLOW RANGE IS 12 AND NOT 7 (the user, 2026-10-01: "maybe the max
// distance between a player and an animal to make it follow/detect the
// player should also increase a bit"). Seven blocks is inside the fog on
// a handheld: an animal noticed you only once you were nearly on top of
// it, which made leading a herd anywhere a matter of walking into each
// one in turn.
#define MOB_BREED_RANGE 2.5f
#define MOB_FOLLOW_RANGE 12.0f

// ... AND HOW CLOSE IT COMES BEFORE IT STOPS WALKING (F-138). A lured
// animal walked at the player at 1.4x its own speed, and the shove that
// is supposed to keep bodies apart moves it back at a third of that --
// so it won every time and stood INSIDE the player, which is what the
// user saw ("animals also still merge into the player when following").
//
// Two blocks is outside both bodies and well inside the 4.5-block reach,
// so the animal is still there to be fed, milked or sheared. It is also
// what a dog's heel distance already assumed.
#define MOB_FOLLOW_STANDOFF 2.0f

// --- Aggression (D-156) ------------------------------------------------

// WHO A CREATURE IS AGGRESSIVE AGAINST. The player is a kind of their
// own because they are not in the pool.
typedef enum {
    MOB_TARGET_NONE = 0,
    MOB_TARGET_PLAYER,
    MOB_TARGET_MOB,
} mob_target_t;

// HOW NEAR THE PLAYER HAS TO COME TO BE NOTICED, and how far away before
// it is forgotten.
//
// Sixteen blocks, which is the same distance an animal will walk to a
// mate (MOB_SEEK_RANGE) and about the depth of the fog on a handheld: a
// zombie at the far end of a lit corridor is already walking towards you
// by the time you can see it. The forget range is wider than the aggro
// range on purpose -- a target acquired at 16 must not be dropped the
// moment the player steps to 17, or a mob would give up mid-chase every
// time it took a corner.
//
// All four numbers here are provisional, like the rest of Part M: the
// user's rule is that they get tuned after playing, not before.
#define MOB_AGGRO_RANGE  16.0f
#define MOB_FORGET_RANGE 26.0f

// WHAT A SWING REACHES, and how often one may be made.
//
// A body is 0.6 wide, so two of them touching are 0.6 apart: 1.7 is a
// comfortable swing with room to be standing slightly off, and short
// enough that a mob has to actually come to you rather than hit you
// across a room. One second between swings, which is the same beat
// MOB_TURN_COOLDOWN rations turns on -- a hostile mob that could swing
// every tick would take 60 health a second and there are only 20.
#define MOB_ATTACK_RANGE    1.7f
#define MOB_ATTACK_COOLDOWN 20u

// HOW CLOSE TO THE WAY IT IS FACING a swing counts as hitting something,
// as a dot product of the direction to the body and the direction it
// looks. 0.5 is 60 degrees either side: wide enough that a bystander who
// steps between two fighting mobs gets hit -- which IS the user's "by
// accident" -- and narrow enough that it cannot hit what is behind it.
#define MOB_ATTACK_ARC 0.5f

// HOW OFTEN A CREATURE MAY CHANGE ITS MIND ABOUT WHICH WAY IT FACES, and
// what counts as changing it (the user, 2026-10-01: "it might be
// reasonable to make sure an animal can't turn more than once a second").
//
// An animal in water re-asked shore_dir() EVERY TICK, and the answer
// flips when two shores are equidistant and the body drifts between
// them -- so it spun 180 degrees a frame and went nowhere. The same
// shape of thing happens to anything that reacts to what is in front of
// it: hazard_ahead turns it 2.2 radians and the next tick turns it back.
//
// So a BIG turn is rationed and a small one is not: tracking a mate or a
// player is a few degrees a tick and never blocked, while a reversal
// costs a second's commitment to the direction already chosen.
#define MOB_TURN_COOLDOWN 20u    // ticks: one second at 20 Hz
#define MOB_TURN_BIG      0.7f   // radians: about 40 degrees

// --- Coprocessor routes (claudeplans/pathfinding.md) ---------------------

// Nobody this creature is trying to reach.
#define MOB_ROUTE_NONE 0xFFFFFFFFu

// HOW CLOSE TO A WAYPOINT counts as having arrived at it.
//
// Three quarters of a block, which is a body's width: a 0.9-wide cow is
// already touching the cell it is walking to at that distance, and asking it
// to reach the exact centre of a cell is how a creature spends a second
// nudging against the corner of the block it is standing on. Waypoints are
// cell centres, so this is the distance from the body to the middle of the
// cell it is in or the next one over.
#define MOB_ROUTE_ARRIVE 0.75f

// HOW FAR AN ANIMAL IN THE WATER LOOKS FOR DRY LAND. Six blocks was the
// width of a pond it could not see out of; ten is far enough to cross
// most of what the generator puts in the way (the user: "it should
// ignore the water as a hazard and just head to the nearest shore if one
// is in a reasonable detection range").
#define MOB_SHORE_RANGE 10

// ... AND HOW LONG IT COMMITS TO A HEADING WHEN THERE IS NO SHORE IN
// RANGE AT ALL. This is the case that actually spun: shore_dir() returns
// "nowhere", the swim branch does nothing, and the ordinary wander
// re-rolls a random direction every twenty ticks -- a random walk, which
// measured 1.9 reversals a second in open water and never gets out of a
// lake. Three seconds of holding one heading is a straight line, and a
// straight line reaches a bank.
#define MOB_SWIM_COMMIT 60u
// A tamed dog that has been left behind gives up walking and appears
// beside its owner. Minecraft's rule, and the one that stops a dog
// being a thing you lose to a cliff.
#define MOB_DOG_TELEPORT 18.0f
#define MOB_HURT_TICKS  10u

// HOW LONG A FLEECE TAKES TO GROW BACK: an in-game day, which is the
// composter's and the cheese maker's number and the one this game
// already means by "a while". Ticks elapsed, like every other duration
// here (D-51), so a flock in a chunk nobody has visited does not grow
// wool while nobody is looking.
//
// This is a choice rather than the user's: they said a sheep can be
// sheared and what wool is for, not how often.
#define MOB_REGROW_TICKS 24000u

// HOW MUCH BIGGER A CREATURE IS TO AIM AT THAN TO WALK INTO. Pointing
// and colliding are different questions: a pig is 0.9 blocks tall and
// an eye is at 1.62, so without this you have to look twenty degrees
// down to touch one at two paces (F-124).
#define MOB_AIM_MARGIN 0.25f

// HOW FAR AN ANIMAL IN THE MOOD WILL WALK TO FIND A PARTNER. Without
// this, breeding depends on two fed animals happening to stand within
// MOB_BREED_RANGE of each other before the mood wears off, which is
// what made it look like feeding pigs did nothing at all.
#define MOB_SEEK_RANGE 16.0f

// WHAT A SWING IS WORTH against a creature, by what is in the hand.
// Arithmetic over `tool` and `tool_level` rather than a column in
// items.c: the day a weapon exists it becomes a column with something
// to put in it.
int mob_damage_of(uint16_t item);

// How many animals could not be put into the world because the pool
// was full. It must be 0: see MOB_MAX, and F-125 for what it looks
// like when it is not.
uint32_t mob_refused(void);

void mob_reset(void);
int  mob_live(void);
mob_t const* mob_at(int i);
mob_t*       mob_at_mut(int i);

// Put one into the world. Returns its index, or -1 if the pool is full.
int mob_spawn(uint8_t kind, double x, double y, double z, bool baby);

// One tick of every creature in a resident chunk: falling, ambling,
// fleeing, following, growing up and breeding.
//
// THE PLAYER'S BODY, NOT A POSITION, because creatures SHOVE: two cows
// in a doorway push each other apart and a cow walking into the player
// moves them both. That is the one thing an animal does TO the player
// rather than because of them, and it needs somewhere to write. NULL is
// allowed -- the host checks run herds with nobody about.
//
// RETURNS how much damage the hostile ones did to that body this tick,
// which is reported rather than applied for the same reason used_block
// is: player.c has no business knowing what a mob is, and main.c is
// what owns health, death and respawn. 0 when nothing hit anybody, which
// is every overworld tick there has ever been.
int mob_tick(uint32_t now, phys_body_t* player, uint16_t held);

// WHICH KIND hit the player during the last mob_tick, or MOB_NONE if
// nothing did. The damage is a number and a number is not a reason:
// "you are hurt" is the same mystery as a swing that did nothing, and
// the HUD wants the name of the thing that did it.
uint8_t mob_attacker_kind(void);

// HOW HARD THEY SHOVE. Blocks a tick, and the most one shove can move
// anything: a soft separation rather than a wall, so two animals in a
// pen slide past each other instead of locking solid, and a body wedged
// by the world is never forced through it (every push goes through
// phys_move like any other movement).
#define MOB_PUSH        0.045f
// ... and the share of it the PLAYER takes when a creature walks into
// them. Less than half, because being shoved about by livestock is
// annoying in a way that shoving them is not.
#define MOB_PUSH_PLAYER 0.35f

// --- What the player does to them -------------------------------------

// The creature the ray from (ex, ey, ez) along (dx, dy, dz) hits first
// within `reach`, or -1. `dist` gets how far away it was, so the caller
// can prefer whichever of the block and the creature is nearer.
int mob_pick(double ex, double ey, double ez, float dx, float dy, float dz, float reach, float* dist);

// Hit one for `damage`, knocked back from (fx, fz). True if it died --
// in which case its drops are already on the ground.
bool mob_hit(int i, int damage, double fx, double fz);

// What a use on a creature did, so the caller can change the hand and
// say what happened (the shape interact.h's use_result_t has).
typedef enum {
    MOB_USE_NOTHING = 0,
    MOB_USE_MILKED,
    MOB_USE_FED,
    MOB_USE_TAMED,
    MOB_USE_SIT,
    MOB_USE_STAND,
    // IT WANTS THIS FOOD BUT NOT NOW: it has already been fed and is
    // looking for a partner, or it is resting after breeding. The
    // user's rule (2026-09-29), and it is what stops a handful of
    // potatoes disappearing into one pig that was already fed.
    //
    // It counts as HANDLED even though nothing changed -- otherwise the
    // use falls through to the world and a potato offered to a pig
    // answers "plant this in tilled soil", which is a worse lie than
    // saying nothing.
    MOB_USE_BUSY,
    // Shears on a sheep. MOB_USE_BARE is the same shears on one that
    // has nothing to give yet.
    MOB_USE_SHORN,
    MOB_USE_BARE,
} mob_use_t;

typedef struct {
    uint8_t  what;     // mob_use_t
    uint16_t becomes;  // what the held stack turns into, 0 to leave it
    bool     consume;  // take one from the held stack
    bool     wear;     // the tool in hand did a job (shears)
} mob_use_result_t;

mob_use_result_t mob_use(int i, uint16_t item);

// --- Where they come from ---------------------------------------------

// Populate a chunk that has just been GENERATED -- never one read back
// from the card, which brings its own animals with it. Deterministic in
// (cx, cz, seed): the same world always puts the same herd in the same
// field, which is what lets a host check count them (the user's
// "generated with the land").
void mob_populate_chunk(int32_t cx, int32_t cz, uint32_t seed);

// --- Saving ------------------------------------------------------------

// The creatures of (cx, cz) as a SECTION_ENTITIES section, header
// included. 0 if there are none.
size_t mob_encode_chunk(int32_t cx, int32_t cz, uint8_t* out, size_t cap);

// Read one back; `data`/`len` are the section's contents. A kind this
// build does not know is skipped, which is what the tagged format is
// for.
void mob_decode_section(uint8_t const* data, size_t len);

// Forget every creature in a chunk: what EVICTION does, after the save.
void mob_drop_chunk(int32_t cx, int32_t cz);

// How many are in one chunk, for the save path and the checks.
int mob_count_in(int32_t cx, int32_t cz);
