/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * Placement of large static buffers. On boards with DTCM (MCU6) they go there,
 * so the main SRAM stays free for the C library heap (Hakkas). On boards
 * without it (MCU7) they stay in ordinary RAM: a DTCM section there has no
 * output region and would be linked into flash.
 */

#ifndef COLIBRI_MEMORY_H
#define COLIBRI_MEMORY_H

#include <zephyr/devicetree.h>
#include <zephyr/linker/section_tags.h>

#if DT_NODE_HAS_STATUS_OKAY(DT_CHOSEN(zephyr_dtcm))
/* Zero-initialized at boot. */
#define COLIBRI_FAST_BSS __dtcm_bss_section
/* Not initialized at boot. */
#define COLIBRI_FAST_NOINIT __dtcm_noinit_section
#else
#define COLIBRI_FAST_BSS
#define COLIBRI_FAST_NOINIT __noinit
#endif

#endif /* COLIBRI_MEMORY_H */
