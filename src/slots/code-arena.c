/*
 * Executable RAM arena for slot driver PIC.
 *
 * Zephyr's SRAM MPU region is execute-never under CONFIG_XIP, so the arena is
 * kept out of it: boards/<board>.overlay shrinks the kernel SRAM (sram0) and
 * places the arena directly above it. No static MPU region covers the arena,
 * and Zephyr enables the MPU with PRIVDEFENA, so the background memory map
 * applies there: normal, cacheable memory, executable for privileged code.
 * The SoC's or Zephyr's own MPU region table stays in place.
 */

#include "colibri/code-arena.h"
#include "colibri-sdk/colibri-io-eeprom.h"

#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/sys/util.h>

BUILD_ASSERT(SLOT_CODE_SIZE >= sizeof(((eeprom_layout_t *)0)->pic_arm),
	     "per-slot code window is smaller than the EEPROM pic_arm region");

uint8_t slot_code[MAX_SLOTS][SLOT_CODE_SIZE]
	Z_GENERIC_SECTION(LINKER_DT_NODE_REGION_NAME(SLOT_CODE_ARENA_NODE)) __aligned(8);

BUILD_ASSERT(sizeof(slot_code) == SLOT_CODE_ARENA_SIZE,
	     "slot_code must fill the arena exactly");

/*
 * The SRAM region starts at CONFIG_SRAM_BASE_ADDRESS. On ARMv7-M (Cortex-M7)
 * its size is CONFIG_SRAM_SIZE rounded up to a power of two (REGION_SRAM_SIZE),
 * so CONFIG_SRAM_SIZE must be a power of two for the region to end at the
 * kernel's SRAM end. ARMv8-M regions have byte-granular limits.
 */
#if defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE) && !defined(CONFIG_ARMV8_M_MAINLINE)
BUILD_ASSERT(IS_POWER_OF_TWO(CONFIG_SRAM_SIZE),
	     "the SRAM MPU region would extend past the kernel SRAM, over the arena");
#endif
BUILD_ASSERT(SLOT_CODE_ARENA_BASE >= CONFIG_SRAM_BASE_ADDRESS + KB(CONFIG_SRAM_SIZE),
	     "the arena must lie above the (execute-never) SRAM MPU region");
