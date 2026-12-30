#pragma once
#include <stdint.h>
/* Orders the n instructions of a finished A6xx shader again, in place; 1: changed. There is room for a few more behind them (room, counted from the start). table: the start of the compiler's
 * output that the code comes from, or NULL. before, after: the cycles a wave needs for it, every instruction once (may be NULL). full, half: how many full and half registers the compiler says it
 * uses (-1: not known); behind it how many it uses now if those are fewer, and 0 if nothing is to change there. NULL for both: that number is fixed */
extern int xpvk_order_steps;	/* 1: also other registers for results inside a block, 2: also work from behind branches; 3 (both) unless set otherwise. 4: also fewer instructions, 8 (with 2): also work
			 * from behind the place where several ways meet, 16: also order and registers chosen together, 32 (with any): no more waits between texture reads than
			 * the compiler has, 64: fewer registers where more waves can run at once then, if they are worth the cycles it costs, 128: the same for up to twice as many,
			 * 256: no copies from one register to another where both can be the same one, 512 (with 64
			 * or 128): fewer registers also where that costs more waits, if more waves make up for them; the last four only if the number of registers is known */
int xpvk_order(uint64_t *code, int n, int room, const uint32_t *table, int32_t *before, int32_t *after, int *full, int *half);
