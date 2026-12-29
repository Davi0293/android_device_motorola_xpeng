// Driver settings for tests: debug.vendor.xpvk.qgl (and qgl1) = "0x788644e5=2,0x..." are read by the driver as if they were at the end of its
// qgl_config.txt, so they also win over a line that is already there. debug.vendor.xpvk.driver_app limits it to processes with that text in their name. Without the property nothing is touched.
// debug.vendor.xpvk.trace="SEC:N": N submits to the GPU, SEC seconds after the first, go to Android/data/APP/files/xpvk/trace.txt, if the image has hw/xpvk.trace.so (tools/xpvk-test/cmdtrace.c).
// The driver's own fopen is redirected in its import table; the numbers come from tools/adreno-setting-hash.py.
#define _GNU_SOURCE
#define LOG_TAG "xpvk"
#include <cutils/properties.h>
#include <dlfcn.h>
#include <elf.h>
#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "xpvk.h"

static char g_extra[2 * PROPERTY_VALUE_MAX + 2];

static FILE *qgl_fopen(const char *path, const char *mode)
{
	FILE *f = fopen(path, mode); size_t n = strlen(path), k = strlen("qgl_config.txt");
	if (!f || n < k || strcmp(path + n - k, "qgl_config.txt")) return f;
	size_t x = strlen(g_extra), cap = x + (1 << 16), len; char *b = malloc(cap + 1); if (!b) return f;
	len = fread(b, 1, cap - x, f); b[len++] = '\n'; memcpy(b + len, g_extra, x); len += x;	/* at the end: the last line for a setting counts */
	int fd = memfd_create("qgl_config", MFD_CLOEXEC); FILE *m = fd < 0 ? NULL : fdopen(fd, "w+"); if (!m) { free(b); rewind(f); return f; }	/* a real file: the driver asks for its size */
	fwrite(b, 1, len, m); fflush(m); rewind(m); free(b); fclose(f); ALOGI("driver settings added: %s", g_extra); return m;
}

static void trace_init(void)
{
	char v[PROPERTY_VALUE_MAX], app[200] = "", n[300]; int sec = 0, cnt = 0; property_get("debug.vendor.xpvk.trace", v, ""); if (sscanf(v, "%d:%d", &sec, &cnt) != 2 || cnt < 1) return;
	FILE *f = fopen("/proc/self/cmdline", "r"); if (f) { if (!fgets(app, sizeof app, f)) app[0] = 0; fclose(f); }
	app[strcspn(app, ":")] = 0;
	void *h = dlopen("xpvk.trace.so", RTLD_NOW); void (*go)(const char *, int, int) = h ? (void (*)(const char *, int, int))dlsym(h, "xp_trace") : NULL; if (!go || !app[0]) { ALOGE("trace: %s", h ? "no xp_trace" : dlerror()); return; }
	snprintf(n, sizeof n, "/sdcard/Android/data/%s/files/xpvk", app); mkdir(n, 0770); strcat(n, "/trace.txt"); go(n, sec, cnt); ALOGI("trace: %d submits after %d s to %s", cnt, sec, n);
}

/* the import name of the library at base goes to another function; 0: it has no such import, or it cannot be changed */
int xp_import(void *base, const char *name, void *to)
{
	Elf64_Ehdr *e = base; Elf64_Phdr *p = (void *)((char *)base + e->e_phoff); Elf64_Dyn *d = NULL;
	for (int i = 0; i < e->e_phnum; i++) if (p[i].p_type == PT_DYNAMIC) d = (void *)((char *)base + p[i].p_vaddr);
	Elf64_Rela *r = NULL; Elf64_Sym *s = NULL; const char *str = NULL; size_t nr = 0;
	for (; d && d->d_tag != DT_NULL; d++) switch (d->d_tag) {
	case DT_JMPREL: r = (void *)((char *)base + d->d_un.d_ptr); break;
	case DT_PLTRELSZ: nr = d->d_un.d_val / sizeof *r; break;
	case DT_SYMTAB: s = (void *)((char *)base + d->d_un.d_ptr); break;
	case DT_STRTAB: str = (char *)base + d->d_un.d_ptr; break;
	}
	if (!r || !s || !str) return 0;
	for (size_t i = 0; i < nr; i++) if (!strcmp(str + s[ELF64_R_SYM(r[i].r_info)].st_name, name)) {
		void **slot = (void **)((char *)base + r[i].r_offset); size_t ps = getpagesize(); void *page = (void *)((uintptr_t)slot & ~(ps - 1));
		if (mprotect(page, ps, PROT_READ | PROT_WRITE)) { ALOGE("%s: import table not writable", name); return 0; }
		__atomic_store_n(slot, to, __ATOMIC_RELEASE); mprotect(page, ps, PROT_READ); return 1;
	}
	return 0;
}

void xp_qgl_init(void *base)
{
	trace_init();
	char a[PROPERTY_VALUE_MAX], b[PROPERTY_VALUE_MAX]; property_get("debug.vendor.xpvk.qgl", a, ""); property_get("debug.vendor.xpvk.qgl1", b, "");
	if (!a[0] && !b[0]) return;
	snprintf(g_extra, sizeof g_extra, "%s%s%s\n", a, a[0] && b[0] ? "," : "", b); for (char *p = g_extra; *p; p++) if (*p == ',') *p = '\n';
	xp_import(base, "fopen", (void *)qgl_fopen);
}
