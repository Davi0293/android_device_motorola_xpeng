// SPDX-License-Identifier: Apache-2.0
// xpvk: the finished machine code of every shader passes here on its way to the GPU, and order.c gives it a better order: fewer empty cycles, same results.
//
// The driver has its shaders compiled by libllvm-qgl.so, or takes them from a pipeline cache through libllvm-glnext.so. Both copy the machine code out of the compiler's output with the
// same few lines around one memcpy. That memcpy is redirected in their import tables (as qgl.c does with fopen), and the copy from exactly that place is put in order after it was made.
// What the driver keeps in its caches stays as the compiler wrote it, so switching this off leaves nothing behind.
//
// The number of registers a wave gets is worked out earlier, from a copy of the compiler's whole output that both libraries make for themselves. Where order.c gets a shader below one of the
// limits for more waves at once, the new code and the lower number go into that copy, right after it was made: whole().
//
// In another build of the two libraries the place is somewhere else: the instructions behind the memcpy are compared, and nothing is touched when they differ. What is copied has to have the
// compiler's own table in front of it that names it as machine code. order.c leaves alone what it does not know and checks its own work.
//
// Ordering takes about half a millisecond for a common shader and some for a long one, far less than compiling it, but more than reading it from a cache. So the results stay in memory and go
// to code_cache/xpvk_order in the app's folder, whenever keep.c writes there; a later start takes them from there. Another build of this library starts anew.
// debug.vendor.xpvk.order=0: off, =1: on (default); persist.vendor.xpvk.order overrides the default. To find out what is wrong with a picture: 2 leaves out the work from behind branches, 3 the
// other registers as well; both, like debug.vendor.xpvk.trim=0 and weave=0 with 1, leave out what came later: trim: instructions nobody needs go, and work from behind the place where several
// ways meet runs earlier; weave: order and registers chosen together. debug.vendor.xpvk.copies=0 keeps copies from one register to another where one for both would do. debug.vendor.xpvk.regs=0
// leaves every shader its number of registers, 1 (default) lowers it where more waves at once are worth the cycles it costs (4 % more from 14 to 16 waves, up to 14 % from 4 to 6: worth_() in
// order.c), 2 up to twice as many; persist.vendor.xpvk.regs too. debug.vendor.xpvk.waits=0 never does that where a shader then waits for its texture reads more often; else a small model says
// whether more waves make up for that (pays() in order.c). debug.vendor.xpvk.tex=0 lets every level put waits between texture reads that the compiler sends off in one go, as it was
// before. debug.vendor.xpvk.order_range=0-500 orders only the shaders whose number (made from their code, 0 to 999) is from 0 up to but not 500, and so on
#define _GNU_SOURCE
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include "order.h"
#include <cutils/properties.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { LEAST = 64, BACK = 1 << 14, MOST = 32 << 20 };	/* bytes of code worth a look; how many words in front of the code the table may start; size of the file */
static const uint64_t END = 0x0300000000000000ull, SYNC = 3ull << 59;
static int g_on, g_from, g_to = 1000; static const char *g_site[5];	/* where the memcpys return to, see hook(); 4: where the function returns to that 2 is in */

/* ---- results ---- */
typedef struct { uint64_t a, b; const uint64_t *code; uint32_t n, was, now, used, regs; } item;	/* two hashes of what came in; what goes out, n words; n 0: it stays as it is; its cycles before and after; regs: full registers it uses now, half ones << 16, 0: as many as before */
typedef struct { char magic[8]; uint64_t key, size, sum; } head;
typedef struct { uint64_t a, b; uint32_t n, was, now, regs; } entry;	/* in the file, the code behind it */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; static item *g_tab; static size_t g_cap, g_num, g_new; static int g_read;

static uint64_t mix(uint64_t h, uint64_t v) { h = (h ^ v) * 0x9e3779b97f4a7c15ull; return h ^ h >> 29; }
static uint64_t sum(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; uint64_t w; for (; n >= 8; n -= 8, b += 8) { memcpy(&w, b, 8); h = mix(h, w); } w = n; memcpy(&w, b, n); return mix(h, w ^ (uint64_t)n << 56); }

/* with the lock */
static item *slot(uint64_t a, uint64_t b) { size_t i = a & (g_cap - 1); while (g_tab[i].a | g_tab[i].b && (g_tab[i].a != a || g_tab[i].b != b)) i = (i + 1) & (g_cap - 1); return &g_tab[i]; }
static item *put(uint64_t a, uint64_t b, const uint64_t *code, uint32_t n, uint32_t before, uint32_t after, uint32_t regs)
{
	if (g_num * 2 >= g_cap) {
		size_t was = g_cap, cap = was ? was * 2 : 1024; item *old = g_tab, *t = calloc(cap, sizeof *t); if (!t) return NULL;
		g_tab = t; g_cap = cap; for (size_t i = 0; i < was; i++) if (old[i].a | old[i].b) *slot(old[i].a, old[i].b) = old[i]; free(old);
	}
	item *x = slot(a, b); if (x->a | x->b) return NULL; *x = (item){ a, b, code, n, before, after, 0, regs }; g_num++; return x;
}
static void read_file(void)
{
	char p[256]; struct stat st; int fd; g_read = 1; if (!xp_app_file(p, sizeof p, "xpvk_order") || (fd = open(p, O_RDONLY | O_CLOEXEC)) < 0) return;
	void *m = MAP_FAILED; if (!fstat(fd, &st) && st.st_size > (off_t)sizeof(head) && st.st_size <= MOST + (off_t)sizeof(head)) m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
	close(fd); if (m == MAP_FAILED) return; const head *h = m; size_t z = (size_t)st.st_size - sizeof *h; const uint8_t *q = (const void *)(h + 1);
	if (memcmp(h->magic, "xpvkordr", 8) || h->key != xp_self_id() || h->size != z || h->sum != sum(h->key, q, z)) { munmap(m, (size_t)st.st_size); unlink(p); return; }
	for (size_t at = 0; at + sizeof(entry) <= z;) { const entry *e = (const void *)(q + at); at += sizeof *e; if (e->n > (z - at) / 8) break; put(e->a, e->b, (const void *)(q + at), e->n, e->was, e->now, e->regs); at += (size_t)e->n * 8; }
}
/* writes what there is, if any of it is new: first what this start used, then the rest while it fits. Called by the thread that writes the pipelines (keep.c) */
void xp_code_save(void)
{
	char p[256], tmp[280]; if (!g_on || !xp_app_file(p, sizeof p, "xpvk_order")) return;
	pthread_mutex_lock(&g_lock); uint8_t *b = NULL; size_t z = 0;
	if (g_new) {
		size_t all = 0; for (size_t i = 0; i < g_cap; i++) if (g_tab[i].a | g_tab[i].b) all += sizeof(entry) + (size_t)g_tab[i].n * 8;
		b = malloc(sizeof(head) + all); for (int used = 1; b && used >= 0; used--) for (size_t i = 0; i < g_cap; i++) { const item *x = &g_tab[i]; size_t n = (size_t)x->n * 8; if (!(x->a | x->b) || (int)x->used != used || z + sizeof(entry) + n > MOST) continue; entry e = { x->a, x->b, x->n, x->was, x->now, x->regs }; uint8_t *to = b + sizeof(head) + z; memcpy(to, &e, sizeof e); if (n) memcpy(to + sizeof e, x->code, n); z += sizeof e + n; }
		if (b) g_new = 0;
	}
	pthread_mutex_unlock(&g_lock); if (!b) return;
	head h = { "xpvkordr", xp_self_id(), z, 0 }; h.sum = sum(h.key, b + sizeof h, z); memcpy(b, &h, sizeof h); z += sizeof h; snprintf(tmp, sizeof tmp, "%s.%d", p, (int)gettid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600), ok = fd >= 0; for (size_t at = 0; ok && at < z;) { ssize_t w = write(fd, b + at, z - at); if (w <= 0) ok = 0; else at += (size_t)w; }
	if (fd >= 0) { close(fd); if (!ok || rename(tmp, p)) unlink(tmp); else if (g_log) xp_log("%s: %zu bytes", p, z); }
	free(b);
}

/* ---- one shader ---- */
/* whether the page that p is in can be read; asks the kernel, which gives an error where a load would end the app */
static int readable(const void *p)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; static int fd[2] = { -1, -1 }; char c; int ok = 0; pthread_mutex_lock(&lock);
	if (fd[0] >= 0 || !pipe2(fd, O_CLOEXEC | O_NONBLOCK)) { ok = write(fd[1], p, 1) == 1; if (ok && read(fd[0], &c, 1) != 1) ok = 0; }
	pthread_mutex_unlock(&lock); return ok;
}
/* The start of the compiler's output for the shader whose machine code is at s, n bytes: a table of parts at [5], [6] of them, five words each: what it is, where, bytes, how many, bytes of
 * one. The code is part 10, the shader's results part 3. NULL: this is no machine code out of such an output. */
static const uint32_t *output_of(const uint32_t *s, size_t n)
{
	const uintptr_t page = (uintptr_t)getpagesize() - 1; uintptr_t known = (uintptr_t)s & ~page;
	for (uint32_t i = 12; i < BACK; i++) {
		const uint32_t *h = s - i; if (((uintptr_t)h & ~page) != known) { known = (uintptr_t)h & ~page; if (!readable(h)) return NULL; }
		if (h[1] != 0xe74f4751) continue;
		uint32_t at = h[5], num = h[6], off = i * 4; if (at % 4 || num > 256 || at > off || num * 20 > off - at) continue;
		const uint32_t *t = h + at / 4; int code = 0, fine = 1; for (uint32_t k = 0; k < num; k++, t += 5) { if (t[0] == 10) code = t[1] == off && t[2] == n && t[4] == 8 && t[3] == n / 8; if (t[0] == 3) fine = t[1] % 4 == 0 && t[1] <= off && t[2] <= off - t[1]; }
		if (code && fine) return h;
	}
	return NULL;
}

static uint64_t word(const uint32_t *s, int i) { return s[2 * i] | (uint64_t)s[2 * i + 1] << 32; }
/* Part id of an output of z bytes (0: not known), num and size of its entries as given: its words, or NULL */
static uint32_t *part_of(const uint32_t *h, uint32_t id, uint32_t size, size_t z, uint32_t *num)
{
	const uint32_t *t = h + h[5] / 4; for (uint32_t k = 0; k < h[6]; k++, t += 5) if (t[0] == id) { if (t[4] != size || t[1] % 4 || t[2] != t[3] * size || (z && (t[1] > z || t[2] > z - t[1]))) return NULL; *num = t[3]; return (uint32_t *)(uintptr_t)(h + t[1] / 4); } return NULL;
}
/* An empty part that stands in every output: what would be the size of its entries says that whole() was here */
enum { SPARE = 71, DONE = 0x4b505658 };
static uint32_t *mark_of(const uint32_t *h) { const uint32_t *t = h + h[5] / 4; for (uint32_t k = 0; k < h[6]; k++, t += 5) if (t[0] == SPARE && !t[2] && !t[3]) return (uint32_t *)(uintptr_t)&t[4]; return NULL; }
/* s: the compiler's machine code, d: where it goes, maybe memory that the CPU writes slowly: so only once, here (1) or by the caller (0: it goes there as it is).
 * in: the start of the output it is in, whose number of registers may still change: this does it; NULL: not known, and too late for that */
static int pass(void *d, const uint32_t *s, size_t bytes, uint32_t *in)
{
	int words = (int)(bytes / 8), n = words; if (bytes % 8 || (uintptr_t)s % 4 || (!in && (uintptr_t)d % 8)) return 0;
	while (n && words - n < 16 && (word(s, n - 1) & ~(SYNC | 1ull << 44 | 7ull << 40)) == 0) n--;	/* behind the end there may be a few nops; never skip real instructions (e.g. merged GS chsh/chmask epilogue) */
	if (!n || (word(s, n - 1) & ~SYNC) != END) return 0;
	const uint32_t *h = in ? in : output_of(s, bytes), *mark; if (!h || (!in && (mark = mark_of(h)) && *mark == DONE)) return 0;
	uint32_t num = 0, *regs = in ? part_of(in, 1, 128, 0, &num) : NULL; if (num != 1) regs = NULL; const int steps = xpvk_order_steps & (regs ? -1 : 63);	/* its words 3, 4: how many full and half registers a wave gets */
	uint64_t a = mix(1, (uint64_t)words), b = mix(2, (uint64_t)steps << 32 | (uint64_t)words); for (int i = 0; i < n; i++) { uint64_t v = word(s, i); a = mix(a, v); b = mix(b ^ v >> 32, v); }
	const uint32_t *t = h + h[5] / 4; for (uint32_t k = 0; k < h[6]; k++, t += 5) if (t[0] == 3) { a = sum(a, h + t[1] / 4, t[2]); b = mix(b, a); }	/* which registers hold the results */
	if (regs) { b = mix(b, regs[3] | (uint64_t)regs[4] << 32); static const uint8_t in_[] = { 2, 8, 27 }; for (size_t k = 0; k < sizeof in_; k++) { const uint32_t *o = part_of(h, in_[k], 168, 0, &num); for (uint32_t j = 0; o && j < num; j++, o += 42) b = sum(b, o + 23, 28); } }	/* and which the shader starts with */
	if ((int)(a % 1000) < g_from || (int)(a % 1000) >= g_to) return 0;
	pthread_mutex_lock(&g_lock); if (!g_read) read_file();
	item *x = g_cap ? slot(a, b) : NULL; int hit = x && (x->a | x->b); const uint64_t *code = hit ? x->code : NULL; uint32_t m = 0, few = 0; int32_t was = 0, now = 0; if (hit) m = x->n, few = x->regs, was = (int32_t)x->was, now = (int32_t)x->now, x->used = 1;
	pthread_mutex_unlock(&g_lock);
	if (!hit) {
		struct timespec t0, t1; if (g_log) clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t0);
		uint64_t *w = malloc((size_t)words * 8); if (!w) return 0; memcpy(w, s, (size_t)words * 8);
		int full = regs ? (int)regs[3] : 0, half = regs ? (int)regs[4] : 0; if (xpvk_order(w, n, words, h, &was, &now, regs ? &full : NULL, regs ? &half : NULL)) { m = (uint32_t)words; while (m > 1 && !w[m - 1]) m--; code = w; } else { free(w); w = NULL; }
		pthread_mutex_lock(&g_lock); if (m && regs && full) few = (uint32_t)full | (uint32_t)half << 16; x = put(a, b, code, m, (uint32_t)was, (uint32_t)now, few); if (x) { x->used = 1; g_new++; } pthread_mutex_unlock(&g_lock);
		if (g_log) { clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t1); xp_count(&g_cnt.ord_us, (unsigned)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000)); }
		if (m) { memcpy(d, w, (size_t)m * 8); memset((uint64_t *)d + m, 0, (size_t)(words - (int)m) * 8); if (!x) free(w); }	/* x NULL: another thread was faster */
	} else if (m > (uint32_t)words) m = 0;
	else if (m) { memcpy(d, code, (size_t)m * 8); memset((uint64_t *)d + m, 0, (size_t)(words - (int)m) * 8); }
	if (m && few && regs) {	/* 9, 10: how many of their components it uses */
		const uint32_t f = few & 0xffff, z = few >> 16; if (regs[3] > f) regs[3] = f; if (regs[4] > z) regs[4] = z; if (regs[9] > 4 * f) regs[9] = 4 * f; if (regs[10] > 4 * z) regs[10] = 4 * z;
	}
	if (g_log) { xp_count(&g_cnt.ord_seen, 1); if (m) { xp_count(&g_cnt.ord_done, 1); xp_count(&g_cnt.ord_was, (unsigned)was); xp_count(&g_cnt.ord_now, (unsigned)now); } if (m && few) xp_count(&g_cnt.ord_few, 1); if (hit) xp_count(&g_cnt.ord_hit, 1); }
	return m != 0;
}

/* h: the driver's own copy of a whole output, n bytes, before it makes its registers' contents from that and sends the code to the GPU */
static void whole(uint32_t *h, size_t n)
{
	if (n < 1024 || (uintptr_t)h % 4 || h[1] != 0xe74f4751 || h[5] % 4 || h[6] > 256 || h[5] > n || h[6] * 20 > n - h[5]) return; uint32_t num, *code = part_of(h, 10, 8, n, &num), *mark = mark_of(h); if (!code || !mark || *mark || num < LEAST / 8) return;
	static const uint8_t all[] = { 1, 2, 3, 8, 27 }; for (size_t k = 0; k < sizeof all; k++) { uint32_t z; if (!part_of(h, all[k], all[k] == 1 ? 128 : 168, n, &z)) return; }	/* all of it lies inside */
	pass(code, code, (size_t)num * 8, h); *mark = DONE;	/* so that pass() leaves it alone on its way to the GPU */
}
/* This is memcpy for the two libraries. It also tells where it returns to, and where the caller's stack is */
void *xp_code_memcpy(void *d, const void *s, size_t n); void *xp_code_copy(void *d, const void *s, size_t n, const char *back, const char *const *stack);
__asm__(".text\n.p2align 2\n.hidden xp_code_memcpy\n.globl xp_code_memcpy\n.type xp_code_memcpy, %function\nxp_code_memcpy:\n\thint #34\n\tmov x3, x30\n\tmov x4, sp\n\tb xp_code_copy\n.size xp_code_memcpy, . - xp_code_memcpy\n");
__attribute__((used, visibility("hidden"))) void *xp_code_copy(void *d, const void *s, size_t n, const char *back, const char *const *stack)
{
	if (n >= LEAST) {
		if (back == g_site[0] || back == g_site[1]) { if (pass(d, s, n, NULL)) return d; }
		else if (back == g_site[3] || (back == g_site[2] && *stack == g_site[4])) { memcpy(d, s, n); whole(d, n); return d; }
	}
	return memcpy(d, s, n);
}

/* ---- the way in ---- */
/* the n instructions at this place are these, in code */
static int is(const char *base, size_t at, const uint32_t *w, size_t n)
{
	const Elf64_Ehdr *e = (const void *)base; const Elf64_Phdr *p = (const void *)(base + e->e_phoff); int in = 0; for (int i = 0; i < e->e_phnum; i++) in |= p[i].p_type == PT_LOAD && p[i].p_flags & PF_X && at - 4 >= p[i].p_vaddr && at + n * 4 <= p[i].p_vaddr + p[i].p_filesz;
	return in && !memcmp(base + at, w, n * 4);
}
static int call(const char *base, size_t at) { return *(const uint32_t *)(base + at - 4) >> 26 == 0x25; }	/* and a call stands in front of it */
/* The library that symbol is in, 0: libllvm-qgl.so, 1: libllvm-glnext.so: its memcpy, if behind the one that copies the code to the GPU stand the instructions known from 863.1. The same for the one that makes the
 * driver's copy of a whole output. In libllvm-qgl.so that is in a function of its own, which keeps where it returns to on top of the stack: only the copy that is made at one place is the right one, another
 * goes to the pipeline cache */
static void hook(const void *symbol, int which)
{
	static const uint32_t up[] = { 0xf94006b0, 0x2a1f03e1, 0x8b1002e0, 0xcb100302 };	/* ldr x16, [x21, #8]; mov w1, wzr; add x0, x23, x16; sub x2, x24, x16 */
	static const uint32_t copy0[] = { 0x2a1303e0, 0xa8c14ffe, 0xd65f03c0 }, copy1[] = { 0x52800703, 0x9100075a, 0x9105037b, 0x9ba352c0 }, enter[] = { 0xa9bf4ffe }, caller[] = { 0xb940628f, 0x71002abf, 0xa914bf37 };	/* mov w0, w19; ldp x30, x19, [sp], #16; ret - mov w3, #56; add x26, x26, #1; add x27, x27, #320; umaddl - stp x30, x19, [sp, #-16]! - ldr w15, [x20, #96]; cmp w21, #10; stp x23, x15, [x25, #328] */
	const size_t at = which ? 0x1ac358 : 0x14bfcb8, copy = which ? 0xd7c3c : 0x102d8a8, from = 0x107177c; Dl_info di; if (g_site[which] || !symbol || !dladdr(symbol, &di) || !di.dli_fbase) return;
	const char *base = di.dli_fbase, *name = which ? "libllvm-glnext.so" : "libllvm-qgl.so"; if (!is(base, at, up, 4) || !call(base, at)) { ALOGI("%s is another build: its machine code stays as it is", name); return; }
	const int fine = which ? is(base, copy, copy1, 4) && call(base, copy) : is(base, copy, copy0, 3) && call(base, copy) && is(base, copy - 40, enter, 1) && is(base, from, caller, 3) && call(base, from);
	if (xpvk_order_steps & (64 | 128 | 256)) { if (fine) { if (!which) g_site[4] = base + from; g_site[2 + which] = base + copy; } else ALOGI("%s is another build: shaders keep their number of registers", name); }
	g_site[which] = base + at; if (!xp_import(di.dli_fbase, "memcpy", (void *)xp_code_memcpy)) g_site[which] = g_site[2 + which] = NULL;
}
/* that library loads the compiler when it first needs it */
static void *code_dlsym(void *lib, const char *name)
{
	void *p = dlsym(lib, name); if (p && name && !strcmp(name, "LoadQCC")) hook(p, 0); return p;
}
/* a part of the ordering that has a switch of its own; on unless one of them says 0 */
static int part(const char *name)
{
	char a[64], b[64]; snprintf(a, sizeof a, "debug.vendor.xpvk.%s", name); snprintf(b, sizeof b, "persist.vendor.xpvk.%s", name); return property_get_bool(a, property_get_bool(b, 1));
}
/* after the driver was loaded, before it is used */
void xp_code_init(void)
{
	int how = property_get_int32("debug.vendor.xpvk.order", property_get_int32("persist.vendor.xpvk.order", 1)); if (how < 1 || how > 3 || property_get_bool("persist.vendor.xpvk.disable", 0)) return;
	char range[PROPERTY_VALUE_MAX]; property_get("debug.vendor.xpvk.order_range", range, ""); if (range[0] && sscanf(range, "%d-%d", &g_from, &g_to) != 2) { g_from = 0; g_to = 1000; }
	xpvk_order_steps = how == 1 ? 3 : how == 2 ? 1 : 0; if (how == 1 && part("trim")) xpvk_order_steps |= 4 | 8; if (how == 1 && part("weave")) xpvk_order_steps |= 16; if (part("tex")) xpvk_order_steps |= 32; if (how == 1 && part("waits")) xpvk_order_steps |= 512; if (how == 1 && part("copies")) xpvk_order_steps |= 256; const int regs = property_get_int32("debug.vendor.xpvk.regs", property_get_int32("persist.vendor.xpvk.regs", 1)); if (how == 1 && regs) xpvk_order_steps |= regs == 2 ? 128 : 64;
	void *lib = dlopen("libllvm-glnext.so", RTLD_NOW | RTLD_NOLOAD), *load = lib ? dlsym(lib, "LoadACC") : NULL; Dl_info di; if (!load || !dladdr(load, &di)) { ALOGI("libllvm-glnext.so is not there: machine code stays as it is"); return; }
	g_on = 1; hook(load, 1); xp_import(di.dli_fbase, "dlsym", (void *)code_dlsym); dlclose(lib);	/* the driver itself keeps it */
}
