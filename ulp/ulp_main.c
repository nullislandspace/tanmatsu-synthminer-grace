// SPDX-License-Identifier: MIT
// =====================================================================
//  SynthMiner  --  the ULP program, i.e. everything the LP core does
// ---------------------------------------------------------------------
//  The low power core is a third physical core in the P4: RV32IMAC, no
//  FPU, no FreeRTOS, no allocator, no PSRAM and no flash. It is not a
//  thread the game schedules; it is a second machine that happens to
//  share 32 KiB of RAM with it, and the only thing it and the game can
//  talk through is that RAM.
//
//  So this program is a loop, and the loop is the whole design:
//
//      wait for the HP core to wake me
//      if there is a new request, search it
//      write the answer, publish it, go back to sleep
//
//  Between requests it is in wfi and costs nothing. That is the point
//  of the LP core existing at all: a pathfinder that only runs when a
//  creature actually needs a route, on a core that is asleep the rest
//  of the time, at 17.5 MHz, in memory the HP cores are not using.
//
//  WHY THE MAILBOX IS AN OBJECT AND NOT A POINTER. The linker script
//  (ulp/ld/lp_core_riscv_mbox.ld) carves GRACELOADER_ULP_MBOX_BYTES out
//  of the top of the reserved LPRAM, just below the block ESP-IDF uses
//  for its own LP/HP shared state, and puts .ulp_mbox there. The HP side
//  computes the same address from the reserve size. Neither side can be
//  told where the mailbox is, because neither side is in the other's
//  build; what they can both do is agree on a rule, and this section
//  attribute plus that linker region is the rule. See graceloader_ulp.h.
//
//  WHAT THIS FILE MAY NOT DO. No float (no FPU), no malloc (no heap),
//  no recursion (the stack ends where the mailbox begins), no printf on
//  the hot path (the LP UART is not wired to anything a player can see;
//  the counters in ctl are the debug channel, and the HP side prints
//  them). Everything that is actually searched lives in
//  game/pathfind_core.c, which is the same source the host check builds.
// =====================================================================

// The mailbox layout, and nothing else: no esp_err.h, no API
// declarations. This is the bare-metal half of the ABI.
#define GRACELOADER_ULP_LAYOUT_ONLY 1
#include "graceloader_ulp.h"

#include "ulp_lp_core_interrupts.h"
#include "ulp_lp_core_utils.h"

#include "game/pathfind_core.h"

// SYNTHMINER_ULP_LP_PRINT=1 in the ULP build turns on lp_core_printf.
// Off by default, and the reason it is off is that the LP core's UART is
// not the console the badge logs to: prints here go nowhere visible, and
// the bytes they cost come out of the same 32 KiB the search needs. The
// counters below are the debug channel; this is the escape hatch for
// bring-up on a board with the LP UART actually wired out.
#if SYNTHMINER_ULP_LP_PRINT
#include "ulp_lp_core_print.h"
#define ULP_LOG(...) lp_core_printf(__VA_ARGS__)
#else
#define ULP_LOG(...) ((void)0)
#endif

// The mailbox. Exactly one object with this section, because the linker
// script maps the region once and graceloader_ulp_mailbox() points at
// the same address; two of them would be two mailboxes and one of them
// would be silently ignored.
static graceloader_ulp_mbox_t s_mbox __attribute__((section(".ulp_mbox"), aligned(8)));

// THE WAKEUP. graceloader_ulp_path_submit() raises a software interrupt
// from the HP core to the LP core, which arrives as a PMU interrupt. The
// handler has one job: clear it, so ulp_lp_core_wait_for_intr() returns
// and the loop below gets to look at the request. Doing anything here
// would mean doing it on an interrupt stack with the search's arrays
// already half-written by a previous run.
void LP_CORE_ISR_ATTR ulp_lp_core_lp_pmu_intr_handler(void) {
    ulp_lp_core_sw_intr_from_hp_clear();
}

// Which answers count as a failure, for ctl.errors. FOUND is the only
// one that is not: NOT_FOUND and LIMIT are the search doing its job on
// ground it could not cross, and NO_START / NO_GOAL / BAD_REQUEST are
// the game asking for something impossible. They are counted all the
// same, because "the coprocessor is answering" and "the coprocessor is
// finding routes" are two different questions and the first one has to
// be answerable on a badge that has no routes in it yet.
static bool is_failure(uint16_t status) {
    return status != GRACELOADER_ULP_PATH_FOUND;
}

int main(void) {
    ulp_lp_core_intr_enable();
    ulp_lp_core_sw_intr_from_hp_enable(true);

    // The handshake graceloader_ulp_start() waits for. An app that loads
    // the wrong blob, a blob built against a different reserve size, or a
    // blob that traps before it gets here all show up as "the mailbox
    // never got its magic" instead of a mailbox that quietly never
    // answers, which is the difference between a ten second diagnosis and
    // an afternoon.
    s_mbox.ctl.magic       = GRACELOADER_ULP_ABI_MAGIC;
    s_mbox.ctl.version     = GRACELOADER_ULP_ABI_VERSION;
    s_mbox.ctl.boot_cycles = ulp_lp_core_get_cpu_cycles();
    s_mbox.ctl.busy        = 0;
    ULP_LOG("synthminer ulp: booted, mbox %x\n", (unsigned)(uintptr_t)&s_mbox);

    for (;;) {
        // A request is "new" when its sequence number is not the one the
        // last answer was published under. One request in flight, which
        // graceloader_ulp_path_submit() also enforces on the HP side so
        // that a request cannot be overwritten while it is being read.
        if (s_mbox.req.req_seq != s_mbox.res.res_seq) {
            s_mbox.ctl.busy    = 1;
            s_mbox.ctl.wakeups++;

            uint32_t const t0 = ulp_lp_core_get_cpu_cycles();
            pathfind_core_solve(&s_mbox.req, &s_mbox.res);
            // Stamped before publishing, not after: res_seq is the flag
            // that makes the rest of the reply readable, so anything
            // written after it is a race the HP core may well lose.
            s_mbox.res.cycles = ulp_lp_core_get_cpu_cycles() - t0;
            pathfind_core_publish(&s_mbox.req, &s_mbox.res);

            if (is_failure(s_mbox.res.status)) s_mbox.ctl.errors++;
            else s_mbox.ctl.solves++;

            s_mbox.ctl.busy = 0;
            // Cycles, not microseconds: dividing by the 17.5 MHz clock would
            // pull a soft-float routine into a core that has no FPU, and the
            // HP side already prints the same number as microseconds.
            ULP_LOG("ulp solve: status %x cells %x cycles %x\n", (unsigned)s_mbox.res.status,
                    (unsigned)s_mbox.res.expansions, (unsigned)s_mbox.res.cycles);
        }
        ulp_lp_core_wait_for_intr();
    }
}
