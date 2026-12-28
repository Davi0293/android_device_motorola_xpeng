// SPDX-License-Identifier: Apache-2.0
// xpvk: compiled pipelines stay on disk. A pipeline whose shaders were never seen takes the driver about 6 ms on xpeng, one out of a pipeline cache 0.15 to 0.2 ms.
// Whether anything is left of that work at the next start is up to the app, and many keep nothing: they make their pipelines without a cache, or with one that
// starts empty every time. So what the driver compiled goes to code_cache/xpvk_pipelines_* in the app's folder and
// - pipelines without a cache find it in the device's own cache (virt.c, cache_or),
// - an app's cache that is made empty is made from it. A cache that the app fills itself is left alone.
// A thread of low priority writes the file once no pipeline was made for QUIET seconds, and only if there is something new. A call that makes pipelines pays one
// atomic add. Android empties code_cache when the app or the system is updated; the key in the file covers the rest: driver, this library, driver settings.
// All of it is written every time, so the next time waits until this one was at most a hundredth of the time that passed (up to a minute).
// A start that does not get as far as the first quiet moment is counted; after TRIES of them the file goes, should what is in it be the reason.
// Not for the menus Android draws, it keeps their pipelines itself. debug.vendor.xpvk.keep=0: off
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <cutils/properties.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { QUIET = 3, ROUNDS = 10, TRIES = 3, APPS = 16, MOST = 64 << 20 };	/* ROUNDS: an app that makes pipelines all the time: saved after that many QUIETs */
typedef struct { char magic[8]; uint64_t key, size, sum; uint32_t tries, pad[7]; } head;
_Static_assert(sizeof(head) == 64, "head");
typedef struct { VkPipelineCache c; size_t was; } src;	/* was: the size of its data when it was made or last written */
struct xp_keep {
	char path[256]; uint64_t key;
	uint8_t *map; size_t size; int checked;	/* the file as found: header and data */
	pthread_mutex_t lock; pthread_cond_t cond; pthread_t th; int up, stop, proven;
	atomic_uint made; atomic_int awake;
	src app[APPS], own, bag; size_t given;	/* own: the device's cache, bag: what was in caches the app destroyed */
};
int xp_keep_on;

static uint64_t mix(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = p; uint64_t w;
	for (; n >= 8; n -= 8, b += 8) { memcpy(&w, b, 8); h = (h ^ w) * 0x9e3779b97f4a7c15ull; h ^= h >> 29; }
	w = n; memcpy(&w, b, n); h = (h ^ w ^ (uint64_t)n << 56) * 0x9e3779b97f4a7c15ull; return h ^ h >> 32;
}

/* a file in the folder for code of the app whose process this is; 0: this is no app */
int xp_app_file(char *p, size_t n, const char *name)
{
	char app[128] = ""; FILE *f = fopen("/proc/self/cmdline", "r"); if (f) { if (!fgets(app, sizeof app, f)) app[0] = 0; fclose(f); }
	app[strcspn(app, ":")] = 0; if (!app[0] || strchr(app, '/') || !strchr(app, '.')) return 0;
	return (size_t)snprintf(p, n, "/data/user/%u/%s/code_cache/%s", (unsigned)getuid() / 100000, app, name) < n;
}

/* ---- what the compiled code depends on besides the shader ---- */
typedef struct { uintptr_t at; uint64_t h; int code; } build;
static int build_id(struct dl_phdr_info *i, size_t sz, void *p)
{
	build *b = p; int in = 0, id = 0; (void)sz;
	for (int k = 0; k < i->dlpi_phnum; k++) in |= i->dlpi_phdr[k].p_type == PT_LOAD && b->at - (i->dlpi_addr + i->dlpi_phdr[k].p_vaddr) < i->dlpi_phdr[k].p_memsz;
	if (!in) return 0;
	for (int pass = 0; pass < 2 && !id; pass++) for (int k = 0; k < i->dlpi_phnum; k++) {	/* a library without a build id: all of its code, if asked for */
		const ElfW(Phdr) *q = &i->dlpi_phdr[k]; const char *m = (const char *)i->dlpi_addr + q->p_vaddr;
		if (!pass && q->p_type == PT_NOTE) {
			for (size_t at = 0; at + sizeof(ElfW(Nhdr)) <= q->p_memsz;) { const ElfW(Nhdr) *h = (const void *)(m + at); id |= h->n_type == NT_GNU_BUILD_ID && h->n_namesz == 4; at += sizeof *h + ((h->n_namesz + 3u) & ~3u) + ((h->n_descsz + 3u) & ~3u); }
			b->h = mix(b->h, m, q->p_memsz);
		}
		if (pass && b->code && q->p_type == PT_LOAD && q->p_flags & PF_X) b->h = mix(b->h, m, q->p_filesz);
	}
	return 1;
}

static uint64_t key_of(const xp_device *d)
{
	VkPhysicalDeviceProperties p; d->inst->GetPhysicalDeviceProperties(d->pd, &p);
	build b = { (uintptr_t)d->CreateGraphicsPipelines, mix(1, p.pipelineCacheUUID, VK_UUID_SIZE) ^ p.driverVersion, 0 };
	dl_iterate_phdr(build_id, &b); b.at = (uintptr_t)key_of; b.code = 1; dl_iterate_phdr(build_id, &b);
	char buf[16384]; int fd = open("/data/vendor/gpu/qgl_config.txt", O_RDONLY | O_CLOEXEC); ssize_t n; if (fd >= 0) { while ((n = read(fd, buf, sizeof buf)) > 0) b.h = mix(b.h, buf, (size_t)n); close(fd); }
	static const char *const props[] = { "debug.vendor.xpvk.qgl", "debug.vendor.xpvk.qgl1" };
	for (int i = 0; i < 2; i++) { char v[PROPERTY_VALUE_MAX]; property_get(props[i], v, ""); b.h = mix(b.h, v, strlen(v)); }
	return b.h;
}

uint64_t xp_self_id(void) { build b = { (uintptr_t)xp_self_id, 1, 1 }; dl_iterate_phdr(build_id, &b); return b.h; }

/* ---- the file ---- */
static void count_start(struct xp_keep *k, uint32_t tries)
{
	int fd = open(k->path, O_WRONLY | O_CLOEXEC); if (fd < 0) return;
	if (pwrite(fd, &tries, sizeof tries, offsetof(head, tries)) < 0) ALOGE("%s: not writable", k->path);
	close(fd);
}

/* the data for a new cache; with the lock */
static const void *data_of(struct xp_keep *k, size_t *n)
{
	*n = 0; if (!k->map) return NULL;
	const head *h = (const void *)k->map;
	if (!k->checked) {
		k->checked = 1; madvise(k->map, k->size, MADV_WILLNEED);
		int ok = !memcmp(h->magic, "xpvkpipe", 8) && h->key == k->key && h->size == k->size - sizeof *h && h->tries < TRIES && h->sum == mix(h->key, h + 1, h->size);
		if (!ok) { ALOGI("%s is of another build, damaged or did not get the app started: gone", k->path); unlink(k->path); munmap(k->map, k->size); k->map = NULL; return NULL; }
		count_start(k, h->tries + 1); if (g_log) xp_count(&g_cnt.kept_kb, (unsigned)(h->size >> 10));
	}
	*n = k->size - sizeof *h; return h + 1;
}

static void write_file(struct xp_keep *k, const void *data, size_t n)
{
	char tmp[280]; snprintf(tmp, sizeof tmp, "%s.%d", k->path, (int)gettid()); head h = { "xpvkpipe", k->key, n, mix(k->key, data, n), 0, { 0 } };
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600), ok = fd >= 0 && write(fd, &h, sizeof h) == (ssize_t)sizeof h; if (fd < 0) return;
	for (size_t at = 0; ok && at < n;) { ssize_t w = write(fd, (const char *)data + at, n - at); if (w <= 0) ok = 0; else at += (size_t)w; }
	close(fd); if (!ok || rename(tmp, k->path)) unlink(tmp); else if (g_log) xp_log("%s: %zu bytes", k->path, n);
}

/* everything there is, if any of it is new; with the lock */
static void save(xp_device *d, struct xp_keep *k)
{
	VkPipelineCache s[APPS + 2], all = VK_NULL_HANDLE; uint32_t n = 0; int fresh = 0;
	for (int i = 0; i < APPS + 2; i++) {
		src *x = i < APPS ? &k->app[i] : i == APPS ? &k->own : &k->bag; size_t z = 0; if (!x->c || d->GetPipelineCacheData(d->dev, x->c, &z, NULL) != VK_SUCCESS || z <= sizeof(VkPipelineCacheHeaderVersionOne)) continue;
		s[n++] = x->c; fresh |= z != x->was; x->was = z;
	}
	if (fresh) {
		VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO }; size_t z = 0; void *p = NULL;
		if (n > 1 && (d->CreatePipelineCache(d->dev, &ci, NULL, &all) != VK_SUCCESS || d->MergePipelineCaches(d->dev, all, n, s) != VK_SUCCESS)) n = 0;
		if (n && d->GetPipelineCacheData(d->dev, n > 1 ? all : s[0], &z, NULL) == VK_SUCCESS && z <= MOST && (p = malloc(z)) && d->GetPipelineCacheData(d->dev, n > 1 ? all : s[0], &z, p) == VK_SUCCESS) write_file(k, p, z);
		free(p); if (all) d->DestroyPipelineCache(d->dev, all, NULL);
	} else if (!k->proven && k->map) count_start(k, 0);
	k->proven = 1;
}

static void *keeper(void *p)
{
	xp_device *d = p; struct xp_keep *k = d->keep; setpriority(PRIO_PROCESS, (id_t)gettid(), 10); pthread_setname_np(pthread_self(), "xpvk-keep");
	int rest = QUIET; pthread_mutex_lock(&k->lock);
	while (!k->stop) {
		if (!atomic_load(&k->awake)) { pthread_cond_wait(&k->cond, &k->lock); continue; }
		unsigned seen; int r = 0;
		do {
			seen = atomic_load(&k->made); struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); t.tv_sec += r ? QUIET : rest;
			while (!k->stop && !pthread_cond_timedwait(&k->cond, &k->lock, &t)) ;
		} while (!k->stop && atomic_load(&k->made) != seen && ++r < ROUNDS);
		struct timespec a, b; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a); seen = atomic_load(&k->made); save(d, k); xp_code_save(); clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
		const int64_t ms = (int64_t)(b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000; rest = ms / 10 > 60 ? 60 : ms / 10 > QUIET ? (int)(ms / 10) : QUIET;
		atomic_store(&k->awake, 0); if (atomic_load(&k->made) != seen) atomic_store(&k->awake, 1);
	}
	pthread_mutex_unlock(&k->lock);
	return NULL;
}

/* ---- the hooks ---- */
void xp_keep_init(xp_device *d)
{
	char name[40]; struct xp_keep *k; if (!xp_keep_on || d->inst->hwui || !d->GetPipelineCacheData || !d->MergePipelineCaches || !d->CreatePipelineCache || !(k = calloc(1, sizeof *k))) return;
	snprintf(name, sizeof name, "xpvk_pipelines_%08x", d->inst->who);
	if (!xp_app_file(k->path, sizeof k->path, name)) { free(k); return; }
	char *e = strrchr(k->path, '/'); *e = 0; int no = access(k->path, W_OK | X_OK); *e = '/'; if (no) { free(k); return; }
	k->key = key_of(d); pthread_mutex_init(&k->lock, NULL);
	pthread_condattr_t a; pthread_condattr_init(&a); pthread_condattr_setclock(&a, CLOCK_MONOTONIC); pthread_cond_init(&k->cond, &a); pthread_condattr_destroy(&a);
	struct stat st; int fd = open(k->path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (!fstat(fd, &st) && st.st_size > (off_t)sizeof(head) && st.st_size <= MOST + (off_t)sizeof(head)) {
			void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0); if (m != MAP_FAILED) { k->map = m; k->size = (size_t)st.st_size; }
		}
		close(fd);
	}
	d->keep = k;
}

/* a cache that starts empty: from the file instead. Returns what vkCreatePipelineCache returned */
VkResult xp_keep_cache(xp_device *d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *out, int own)
{
	struct xp_keep *k = d->keep; if (!k || ci->initialDataSize) return d->CreatePipelineCache(d->dev, ci, a, out);
	pthread_mutex_lock(&k->lock);
	VkPipelineCacheCreateInfo c = *ci; src *x = own ? &k->own : NULL; for (int i = 0; !x && i < APPS; i++) if (!k->app[i].c) x = &k->app[i];
	size_t n = 0; const void *p = x && (own || k->given + k->size <= MOST) ? data_of(k, &n) : NULL; VkResult r = VK_INCOMPLETE;
	if (p) { c.initialDataSize = n; c.pInitialData = p; r = d->CreatePipelineCache(d->dev, &c, a, out); if (!own) k->given += n; }
	if (r != VK_SUCCESS) { n = 0; r = d->CreatePipelineCache(d->dev, ci, a, out); }
	if (r == VK_SUCCESS && x) { x->c = *out; x->was = n; }
	pthread_mutex_unlock(&k->lock);
	return r;
}

/* the app destroys a cache: what is new in it goes to the bag */
void xp_keep_gone(xp_device *d, VkPipelineCache c)
{
	struct xp_keep *k = d->keep; size_t z = 0; if (!k || !c) return;
	pthread_mutex_lock(&k->lock);
	for (int i = 0; i < APPS; i++) if (k->app[i].c == c) {
		VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
		if (d->GetPipelineCacheData(d->dev, c, &z, NULL) == VK_SUCCESS && z != k->app[i].was && z > sizeof(VkPipelineCacheHeaderVersionOne) && (k->bag.c || d->CreatePipelineCache(d->dev, &ci, NULL, &k->bag.c) == VK_SUCCESS)) d->MergePipelineCaches(d->dev, k->bag.c, 1, &c);
		k->app[i].c = VK_NULL_HANDLE; break;
	}
	pthread_mutex_unlock(&k->lock);
}

void xp_keep_wake(xp_device *d)
{
	struct xp_keep *k = d->keep; if (atomic_exchange(&k->awake, 1)) return;
	pthread_mutex_lock(&k->lock);
	if (!k->up) { pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 256 << 10); k->up = pthread_create(&k->th, &a, keeper, d) ? -1 : 1; pthread_attr_destroy(&a); }
	pthread_cond_signal(&k->cond);
	pthread_mutex_unlock(&k->lock);
}
void xp_keep_made(xp_device *d) { atomic_fetch_add_explicit(&d->keep->made, 1, memory_order_relaxed); if (!atomic_load_explicit(&d->keep->awake, memory_order_relaxed)) xp_keep_wake(d); }

/* before the device's cache goes */
void xp_keep_end(xp_device *d)
{
	struct xp_keep *k = d->keep; if (!k) return;
	pthread_mutex_lock(&k->lock); k->stop = 1; pthread_cond_signal(&k->cond); pthread_mutex_unlock(&k->lock);
	if (k->up > 0) pthread_join(k->th, NULL);	/* it writes what is new before it ends */
	if (k->bag.c) d->DestroyPipelineCache(d->dev, k->bag.c, NULL);
	if (k->map) munmap(k->map, k->size);
	pthread_mutex_destroy(&k->lock); pthread_cond_destroy(&k->cond); d->keep = NULL; free(k);
}
