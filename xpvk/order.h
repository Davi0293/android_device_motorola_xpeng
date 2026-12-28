#pragma once
#include <stdint.h>
/* Orders the n instructions of a finished A6xx shader again, in place; 1: changed, and faster. There is room for a few more behind them (room, counted from the start). table: the start of the compiler's
 * output that the code comes from, or NULL. before, after: the cycles a wave needs for it, every instruction once (may be NULL) */
extern int xpvk_order_steps;	/* 1: also other registers for results inside a block, 2: also work from behind branches; 3 (both) unless set otherwise. 4: also fewer instructions, 8 (with 2): also work
			 * from behind the place where several ways meet, 16: also order and registers chosen together, 32 (with any): no more waits between texture reads than
			 * the compiler has */
int xpvk_order(uint64_t *code, int n, int room, const uint32_t *table, int32_t *before, int32_t *after);
