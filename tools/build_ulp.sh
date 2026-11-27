#!/usr/bin/env bash
# =====================================================================
#  SynthMiner  --  build the ULP program (the LP core's binary)
# ---------------------------------------------------------------------
#  build/ulp/pathfind.bin is an ordinary file in the app directory,
#  listed in metadata.json and loaded by the app at startup through
#  graceloader_ulp_load_file(). It is not part of app.so and it is not
#  built by cmake: it is a bare-metal RV32 image for a different core,
#  linked at absolute addresses inside a slice of LPRAM, against a
#  different libc (picolibc) and a different linker script. CMake has no
#  way to express "half of these sources are for the other CPU", and a
#  build system that could would still need this exact list of ESP-IDF
#  support sources, because the LP core has no OS to link against -- the
#  pieces of the ulp component it needs are compiled in here, by hand.
#
#  THE THREE THINGS THAT HAVE TO AGREE, and the reason this script reads
#  them out of the tree instead of writing them down:
#
#    1. CONFIG_ULP_COPROC_RESERVE_MEM. The linker script places the
#       mailbox at (base + reserve - shared - mailbox bytes) and
#       graceloader_ulp_mailbox() computes the same address from
#       graceloader's own config. Different numbers, two addresses, and a
#       game that talks to a mailbox the coprocessor is not looking at.
#       So the reserve comes from include/sdkconfig.h, which is the copy
#       of graceloader's config the app already compiles app.so against.
#    2. main/graceloader_ulp.h on the graceloader side and
#       include/graceloader_ulp.h here. Same file, copied by
#       graceloader's tools/update-template.sh and vendored into this
#       repository; this script copies it into the ULP build's include
#       directory rather than reaching into a sibling checkout.
#    3. main/game/pathfind_core.c, which is compiled here AND by
#       tools/pathfindcheck.c on the host. The badge and the host check
#       run byte-identical search code.
#
#  Usage: tools/build_ulp.sh [--verbose]
# =====================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${ULP_BUILD_DIR:-$ROOT/build/ulp}"
VERBOSE=0
for arg in "$@"; do
    case "$arg" in
        --verbose) VERBOSE=1 ;;
        *) echo "build_ulp.sh: unknown argument: $arg" >&2; exit 2 ;;
    esac
done

# The same two paths the Makefile resolves, in the same order the
# toolchain file (toolchain-app.cmake) resolves the compiler: an explicit
# environment variable, the .IDF_PATH / .IDF_TOOLS_PATH files, the
# esp-idf / esp-idf-tools directories `make sdk` creates, and finally
# whatever is on PATH because somebody sourced export.sh.
#
# IDF_PATH is the ESP-IDF SOURCE TREE, not just the toolchain, and the
# ULP build needs it for a reason the app build does not: the LP core has
# no OS, so its startup, vector, interrupt, print and shared-memory
# support code is compiled here straight out of components/ulp.
IDF_PATH="${IDF_PATH:-$(cat "$ROOT/.IDF_PATH" 2>/dev/null || true)}"
IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-$(cat "$ROOT/.IDF_TOOLS_PATH" 2>/dev/null || true)}"
[ -z "$IDF_PATH" ] && [ -d "$ROOT/esp-idf" ] && IDF_PATH="$ROOT/esp-idf"
[ -z "$IDF_TOOLS_PATH" ] && [ -d "$ROOT/esp-idf-tools" ] && IDF_TOOLS_PATH="$ROOT/esp-idf-tools"

CC=""
if [ -n "$IDF_TOOLS_PATH" ] && [ -d "$IDF_TOOLS_PATH" ]; then
    CC=$(find "$IDF_TOOLS_PATH/tools/riscv32-esp-elf" -maxdepth 6 -type f \
             -name riscv32-esp-elf-gcc 2>/dev/null | sort | tail -1)
fi
if [ -z "$CC" ] && command -v riscv32-esp-elf-gcc >/dev/null 2>&1; then
    CC=$(command -v riscv32-esp-elf-gcc)
    # ... and the tools directory, read back out of the compiler's own
    # path: <tools>/riscv32-esp-elf/<version>/riscv32-esp-elf/bin/gcc.
    [ -z "$IDF_TOOLS_PATH" ] && IDF_TOOLS_PATH=$(dirname "$(dirname "$(dirname "$(dirname "$CC")")")")
fi

if [ -z "$CC" ]; then
    echo "build_ulp.sh: no riscv32-esp-elf-gcc found" >&2
    echo "  Set IDF_TOOLS_PATH, write it to .IDF_TOOLS_PATH, or run 'make sdk'." >&2
    exit 1
fi
if [ -z "$IDF_PATH" ] || [ ! -d "$IDF_PATH" ]; then
    echo "build_ulp.sh: no ESP-IDF source tree found (IDF_PATH, .IDF_PATH or esp-idf/)" >&2
    echo "  The ULP build compiles ESP-IDF's LP core support sources, so it needs" >&2
    echo "  the sources and not only the toolchain." >&2
    exit 1
fi
OBJCOPY="$(dirname "$CC")/riscv32-esp-elf-objcopy"
NM="$(dirname "$CC")/riscv32-esp-elf-nm"

SDKCONFIG_SRC="$ROOT/include/sdkconfig.h"
ABI_SRC="$ROOT/include/graceloader_ulp.h"
for f in "$SDKCONFIG_SRC" "$ABI_SRC"; do
    if [ ! -f "$f" ]; then
        echo "build_ulp.sh: missing $f" >&2
        echo "  The app's vendored graceloader SDK is out of date; sync it from the template." >&2
        exit 1
    fi
done

# --- 1. The config the blob is built against -------------------------
# Straight out of the vendored graceloader sdkconfig.h, so the reserve
# size, the shared-memory block and the LP ROM options are the ones the
# graceloader that will load this binary was itself built with.
RESERVE=$(sed -n 's/^#define CONFIG_ULP_COPROC_RESERVE_MEM \([0-9]\{1,\}\)$/\1/p' "$SDKCONFIG_SRC")
if [ -z "$RESERVE" ]; then
    echo "build_ulp.sh: include/sdkconfig.h has no CONFIG_ULP_COPROC_RESERVE_MEM" >&2
    echo "  This graceloader has no ULP support; the app cannot have a coprocessor." >&2
    exit 1
fi
if ! grep -q '^#define CONFIG_ULP_COPROC_TYPE_LP_CORE 1$' "$SDKCONFIG_SRC"; then
    echo "build_ulp.sh: this graceloader's ULP coprocessor is not the LP core" >&2
    exit 1
fi

mkdir -p "$BUILD/cfg"
grep -v "CONFIG_ULP_COPROC" "$SDKCONFIG_SRC" > "$BUILD/cfg/sdkconfig.h"
{
    echo '#define CONFIG_ULP_COPROC_ENABLED 1'
    echo '#define CONFIG_ULP_COPROC_TYPE_LP_CORE 1'
    echo '#define CONFIG_ULP_COPROC_RESERVE_MEM '"$RESERVE"
} >> "$BUILD/cfg/sdkconfig.h"
cp "$ABI_SRC" "$BUILD/cfg/graceloader_ulp.h"

# --- 2. Include directories ------------------------------------------
# The LP core has no OS, so the ulp component's support sources are
# compiled below and their headers listed here. This is the include set
# the ulp component itself gets when ESP-IDF builds it, written out
# because nothing here is an ESP-IDF build.
#
# Two of these are not obvious and both were found by failing:
#   - register/hw_ver1, because graceloader selects ESP32P4 rev < v3;
#     hw_ver3's lp_iomux_dev_t has no lp_pad_hold and lp_core_utils.c
#     does not compile against it.
#   - esp_hal_i2s, because lp_core_utils.c pulls in hal/lp_i2s_ll.h for
#     the VAD hooks even though nothing here uses the I2S.
INCS=(
    "$BUILD/cfg"
    "$ROOT/main"
    "$IDF_PATH/components/esp_libc/platform_include"
    "$IDF_PATH/components/esp_hw_support/include"
    "$IDF_PATH/components/esp_hw_support/include/soc"
    "$IDF_PATH/components/esp_hw_support/ldo/include"
    "$IDF_PATH/components/esp_hw_support/debug_probe/include"
    "$IDF_PATH/components/esp_hw_support/etm/include"
    "$IDF_PATH/components/esp_hw_support/mspi_timing_tuning/include"
    "$IDF_PATH/components/esp_hw_support/mspi_timing_tuning/tuning_scheme_impl/include"
    "$IDF_PATH/components/esp_hw_support/power_supply/include"
    "$IDF_PATH/components/esp_hw_support/modem/include"
    "$IDF_PATH/components/esp_hw_support/port/esp32p4/."
    "$IDF_PATH/components/esp_hw_support/port/esp32p4/include"
    "$IDF_PATH/components/esp_hw_support/port/esp32p4/private_include"
    "$IDF_PATH/components/esp_hw_support/mspi_timing_tuning/port/esp32p4/."
    "$IDF_PATH/components/heap/include"
    "$IDF_PATH/components/heap/tlsf"
    "$IDF_PATH/components/log/include"
    "$IDF_PATH/components/soc/include"
    "$IDF_PATH/components/soc/esp32p4"
    "$IDF_PATH/components/soc/esp32p4/include"
    "$IDF_PATH/components/soc/esp32p4/register/hw_ver1"
    "$IDF_PATH/components/hal/platform_port/include"
    "$IDF_PATH/components/hal/esp32p4/include"
    "$IDF_PATH/components/hal/include"
    "$IDF_PATH/components/esp_rom/include"
    "$IDF_PATH/components/esp_rom/esp32p4/include"
    "$IDF_PATH/components/esp_rom/esp32p4/include/esp32p4"
    "$IDF_PATH/components/esp_rom/esp32p4"
    "$IDF_PATH/components/esp_common/include"
    "$IDF_PATH/components/esp_system/include"
    "$IDF_PATH/components/esp_system/port/soc"
    "$IDF_PATH/components/esp_system/port/include/riscv"
    "$IDF_PATH/components/esp_system/port/include/private"
    "$IDF_PATH/components/esp_stdio/include"
    "$IDF_PATH/components/riscv/include"
    "$IDF_PATH/components/esp_hal_gpio/include"
    "$IDF_PATH/components/esp_hal_gpio/esp32p4/include"
    "$IDF_PATH/components/esp_hal_usb/include"
    "$IDF_PATH/components/esp_hal_usb/esp32p4/include"
    "$IDF_PATH/components/esp_hal_pmu/include"
    "$IDF_PATH/components/esp_hal_pmu/esp32p4/include"
    "$IDF_PATH/components/esp_hal_ana_conv/include"
    "$IDF_PATH/components/esp_hal_ana_conv/esp32p4/include"
    "$IDF_PATH/components/esp_hal_dma/include"
    "$IDF_PATH/components/esp_hal_dma/esp32p4/include"
    "$IDF_PATH/components/ulp/ulp_common/include"
    "$IDF_PATH/components/ulp/lp_core/include"
    "$IDF_PATH/components/ulp/lp_core/shared/include"
    "$IDF_PATH/components/esp_driver_uart/include"
    "$IDF_PATH/components/esp_hal_uart/include"
    "$IDF_PATH/components/esp_hal_uart/esp32p4/include"
    "$IDF_PATH/components/vfs/include"
    "$IDF_PATH/components/esp_hal_i2s/include"
    "$IDF_PATH/components/esp_hal_i2s/esp32p4/include"
    "$IDF_PATH/components/esp_driver_i2s/include"
    "$IDF_PATH/components/esp_hal_i2c/include"
    "$IDF_PATH/components/esp_hal_i2c/esp32p4/include"
    "$IDF_PATH/components/esp_hal_gpspi/include"
    "$IDF_PATH/components/esp_hal_gpspi/esp32p4/include"
    "$IDF_PATH/components/esp_hal_rtc_timer/include"
    "$IDF_PATH/components/esp_hal_rtc_timer/esp32p4/include"
    "$IDF_PATH/components/esp_hal_clock/include"
    "$IDF_PATH/components/esp_hal_clock/esp32p4/include"
    "$IDF_PATH/components/ulp/lp_core/lp_core/include"
    "$IDF_PATH/components/esp_system/ld"
)
IARGS=()
for d in "${INCS[@]}"; do IARGS+=("-I$d"); done

# The LP core is RV32IMAC. -mdiv is not in the march string and picolibc
# needs it (division in its printf); without it the link fails on a
# __udivsi3 nobody provided. -specs=picolibc.specs has to be on the
# COMPILE line as well as the link line: without it the C library headers
# are the toolchain's newlib ones and picolibc's _mbstate_t disagrees
# with them.
ARCH="-march=rv32imac_zicsr_zifencei_zaamo_zalrsc"
BASEFLAGS="-Os -ggdb $ARCH -mdiv -fdata-sections -ffunction-sections -DIS_ULP_COCPU -std=gnu11 -specs=picolibc.specs"
# ESP-IDF's own support sources are compiled -w: they are not this
# repository's code, they are the pieces of the ulp component a bare-metal
# link has to pull in by hand, and a wall of unused-parameter noise from
# somebody else's component is how a real warning in ulp/ or main/game/
# stops being noticed.
IDFFLAGS="$BASEFLAGS -w"
CFLAGS="$BASEFLAGS -Wall -Wextra"
if [ "${ULP_LP_PRINT:-0}" != "0" ]; then
    CFLAGS="$CFLAGS -DSYNTHMINER_ULP_LP_PRINT=1"
fi

MBOX_BYTES=$(sed -n 's/^#define GRACELOADER_ULP_MBOX_BYTES \([0-9]\{1,\}\)u$/\1/p' "$ABI_SRC")
if [ -z "$MBOX_BYTES" ]; then
    MBOX_BYTES=$(sed -n 's/^#define GRACELOADER_ULP_MBOX_BYTES \([0-9]\{1,\}\)$/\1/p' "$ABI_SRC")
fi
if [ -z "$MBOX_BYTES" ]; then
    echo "build_ulp.sh: could not read GRACELOADER_ULP_MBOX_BYTES from $ABI_SRC" >&2
    exit 1
fi

# --- 3. The linker script ---------------------------------------------
# Preprocessed, because it is a C preprocessor file: it needs sdkconfig.h
# for the reserve size and soc.h for the LPRAM base. ulp/ld/... is IDF's
# lp_core_riscv.ld with a second memory region carved out of the top of
# the ram region for the mailbox, and __stack_top lowered to match --
# otherwise the stack grows down into the mailbox and a deep search
# quietly scribbles over the request it is working on.
$CC -D__ASSEMBLER__ -E -P -xc -o "$BUILD/lp_core_riscv.ld" "${IARGS[@]}" \
    "-DGRACELOADER_ULP_MBOX_BYTES=$MBOX_BYTES" "$ROOT/ulp/ld/lp_core_riscv_mbox.ld"

# --- 4. Sources ---------------------------------------------------------
# The ESP-IDF side of the LP core runtime, source by source: startup and
# vectors, the interrupt/exception plumbing, the print and panic helpers,
# the mailbox and shared-memory helpers, the LP timer and the LP UART the
# ROM expects. Then the game's own search, and the game's own main().
SRCS=(
    "$ROOT/ulp/ulp_main.c"
    "$ROOT/main/game/pathfind_core.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/start.S"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/vector.S"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/port/esp32p4/vector_table.S"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/lp_core_startup.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/lp_core_utils.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/lp_core_print.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/lp_core_panic.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/lp_core_interrupt.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/lp_core_mailbox.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/port/lp_core_mailbox_impl_hw.c"
    "idf:$IDF_PATH/components/ulp/lp_core/lp_core/lp_core_uart.c"
    "idf:$IDF_PATH/components/esp_hal_uart/uart_hal_iram.c"
    "idf:$IDF_PATH/components/esp_hal_uart/uart_hal.c"
    "idf:$IDF_PATH/components/esp_driver_uart/src/uart_wakeup.c"
    "idf:$IDF_PATH/components/ulp/lp_core/shared/ulp_lp_core_memory_shared.c"
    "idf:$IDF_PATH/components/ulp/lp_core/shared/ulp_lp_core_lp_uart_shared.c"
    "idf:$IDF_PATH/components/ulp/lp_core/shared/ulp_lp_core_lp_timer_shared.c"
    "idf:$IDF_PATH/components/ulp/lp_core/shared/ulp_lp_core_critical_section_shared.c"
)

OBJS=()
for s in "${SRCS[@]}"; do
    flags="$CFLAGS"
    case "$s" in
        idf:*) flags="$IDFFLAGS"; s="${s#idf:}" ;;
    esac
    o="$BUILD/$(basename "$s").o"
    if [ "$VERBOSE" = "1" ]; then echo "  CC  $s"; fi
    $CC $flags "${IARGS[@]}" -c "$s" -o "$o"
    OBJS+=("$o")
done

# --- 5. Link ------------------------------------------------------------
# nano.specs + nosys.specs rather than picolibc.specs: picolibc wants a
# board-level syscall set (sbrk, _write, ...) that a blob with no heap and
# no file descriptors has no business providing, and --specs=nosys
# supplies the stubs instead. The LP ROM ld scripts give the ROM routines
# the print helpers call.
$CC $ARCH --specs=nano.specs --specs=nosys.specs -nostartfiles \
    -Wl,--no-warn-rwx-segments -Wl,--gc-sections -Wl,-Map="$BUILD/pathfind.map" \
    -T "$BUILD/lp_core_riscv.ld" \
    "$IDF_PATH/components/soc/esp32p4/ld/esp32p4.peripherals.ld" \
    "$IDF_PATH/components/esp_rom/esp32p4/ld/esp32p4lp.rom.ld" \
    "$IDF_PATH/components/esp_rom/esp32p4/ld/esp32p4lp.rom.newlib.ld" \
    "$IDF_PATH/components/esp_rom/esp32p4/ld/esp32p4lp.rom.version.ld" \
    "$IDF_PATH/components/esp_rom/esp32p4/ld/esp32p4lp.rom.api.ld" \
    "${OBJS[@]}" -o "$BUILD/pathfind.elf"

$OBJCOPY -O binary "$BUILD/pathfind.elf" "$BUILD/pathfind.bin"

# --- 6. Report ----------------------------------------------------------
# The two numbers that matter are the size against the reserve (a blob
# bigger than the reserve is rejected by ulp_lp_core_load_binary() at
# runtime, which is a bad way to find out) and where the mailbox landed
# (it has to be the address graceloader_ulp_mailbox() computes).
BIN_SIZE=$(stat -c %s "$BUILD/pathfind.bin")
# The mailbox object is the only thing in .ulp_mbox, so its address IS the
# region's address, and it has to be the one graceloader_ulp_mailbox()
# computes at runtime: (start of the IDF shared-memory block) - mailbox
# bytes. Printing it is how a mismatch gets seen instead of suspected.
MBOX_ADDR=$($NM "$BUILD/pathfind.elf" | awk '$3=="s_mbox"{print $1; exit}')
STACK_ADDR=$($NM "$BUILD/pathfind.elf" | awk '$3=="__stack_top"{print $1; exit}')
SHARED_ADDR=$($NM "$BUILD/pathfind.elf" | awk '$3=="s_shared_mem"{print $1; exit}')

echo "=== ULP program: build/ulp/pathfind.bin ==="
echo "  reserve   $RESERVE bytes (CONFIG_ULP_COPROC_RESERVE_MEM, from include/sdkconfig.h)"
echo "  mailbox   $MBOX_BYTES bytes at 0x$MBOX_ADDR (shared block 0x$SHARED_ADDR - $MBOX_BYTES)"
echo "  stack top 0x$STACK_ADDR (must not pass the mailbox)"
echo "  binary    $BIN_SIZE bytes"
if [ "$BIN_SIZE" -gt "$RESERVE" ]; then
    echo "build_ulp.sh: the blob is bigger than the reserved LPRAM" >&2
    exit 1
fi
