// SPDX-License-Identifier: Apache-2.0
// xpvk: with debug.vendor.xpvk.log=1, what the speed patches found to do in this app, as one line in the log a few seconds after anything changed (adb logcat -s xpvk).
// Counted where shaders, images, pipelines and devices are made, never where commands are recorded; without the switch nothing is counted and there is no thread.
// Android's own menus, which use Vulkan in the app's process, are left out. "Matrix products" are vertex shaders that spv_mat.c looks at, also when it is off.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include "spv.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

xp_counts g_cnt;

static void app_name(char *p, size_t n)
{
	FILE *f = fopen("/proc/self/cmdline", "r"); p[0] = 0; if (f) { if (!fgets(p, (int)n, f)) p[0] = 0; fclose(f); }
}

static void *counter(void *arg)
{
	(void)arg; char app[128]; xp_counts was; memset(&was, 0, sizeof was); pthread_setname_np(pthread_self(), "xpvk-count"); app_name(app, sizeof app);
	for (;;) {
		sleep(5); xp_counts c; atomic_uint *a = (atomic_uint *)&g_cnt; unsigned *b = (unsigned *)&c; for (size_t i = 0; i < sizeof c / sizeof *b; i++) b[i] = atomic_load_explicit(&a[i], memory_order_relaxed);
		if (!memcmp(&c, &was, sizeof c)) continue;
		was = c;
#define N(f) atomic_load_explicit(&c.f, memory_order_relaxed)
		xp_log("%s: vertex shaders %u, %u with matrix products, %u reordered; fragment %u, compute %u, other %u; new kinds: 8/16-bit %u, 64-bit atomics %u, logic operations %u", app, N(vert), N(mats), N(reordered), N(frag), N(comp), N(other), N(small), N(at64), N(logicop));
		xp_log("%s: images %u, %u drawn to; alias %u, made fast %u (%u drawn to); several formats without a list %u, made fast %u (%u drawn to)", app, N(images), N(targets), N(alias), N(alias_fast), N(alias_rt), N(mut), N(mut_fast), N(mut_rt));
		xp_log("%s: graphics pipelines %u; with state that changes nothing, switched off: blending %u, stencil %u, depth bounds or sample shading %u", app, N(pipes), N(noblend), N(nostencil), N(noother));
		if (N(relist) || N(restrip)) xp_log("%s: pipelines with primitive restart: on lists %u, taken off %u; on strips and fans %u. Passes that mostly use them are drawn without tiles", app, N(relist), N(relist_off), N(restrip));
		xp_log("%s: devices %u; robust access asked for by %u, taken off %u; two devices at once: %s; pipelines from the last start: %u KB", app, N(devices), N(robust), N(robust_off), N(two) ? "yes, fast path" : "no", N(kept_kb));
		if (N(ord_seen)) xp_log("%s: machine code of %u shaders, %u put in a better order: %u cycles instead of %u; %u with fewer registers, so that more waves run at once; %u known from before, the others took %u ms", app, N(ord_seen), N(ord_done), N(ord_now), N(ord_was), N(ord_few), N(ord_hit), N(ord_us) / 1000);
	}
	return NULL;
}

static void start(void) { pthread_t t; if (!pthread_create(&t, NULL, counter, NULL)) pthread_detach(t); }
void xp_count(atomic_uint *c, unsigned n)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT; atomic_fetch_add_explicit(c, n, memory_order_relaxed); pthread_once(&once, start);
}

/* a shader as the app gave it */
void xp_count_shader(const uint32_t *w, size_t n)
{
	for (size_t i = 5; i + 1 < n && w[i] >> 16; i += w[i] >> 16) if ((w[i] & 0xffff) == 15 /* EntryPoint */) {
		xp_count(w[i + 1] == 0 ? &g_cnt.vert : w[i + 1] == 4 ? &g_cnt.frag : w[i + 1] == 5 ? &g_cnt.comp : &g_cnt.other, 1); if (!w[i + 1] && xpvk_mat_chain(w, n)) xp_count(&g_cnt.mats, 1); return;
	}
}

/* an image as the app asked for it, and as tile.c made it */
void xp_count_image(const VkImageCreateInfo *app, const VkImageCreateInfo *made)
{
	int rt = !!(app->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)); const VkBaseInStructure *s = app->pNext; while (s && s->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) s = s->pNext;
	xp_count(&g_cnt.images, 1); if (rt) xp_count(&g_cnt.targets, 1);
	if (app->flags & VK_IMAGE_CREATE_ALIAS_BIT) { xp_count(&g_cnt.alias, 1); if (!(made->flags & VK_IMAGE_CREATE_ALIAS_BIT)) { xp_count(&g_cnt.alias_fast, 1); if (rt) xp_count(&g_cnt.alias_rt, 1); } }
	if (app->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT && !s) { xp_count(&g_cnt.mut, 1); if (!(made->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) || made->pNext != app->pNext) { xp_count(&g_cnt.mut_fast, 1); if (rt) xp_count(&g_cnt.mut_rt, 1); } }
}
