// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#include <stddef.h>
enum { XPC_8BIT = 1, XPC_EXPECT = 2, XPC_INTERLOCK = 4, XPC_DRAWPARAMS = 8, XPC_INT64 = 16, XPC_COORD = 32, XPC_RAYQUERY = 64 };
uint32_t xpvk_frag_coord(const uint32_t *code, size_t nwords);
int xpvk_reads_draw_index(const uint32_t *code, size_t nwords);
uint32_t xpvk_caps(const uint32_t *code, size_t nwords);	/* what a module declares that needs a pass (reads its first words only) */
