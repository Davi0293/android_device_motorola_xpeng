// Driver settings for tests: debug.vendor.xpvk.qgl (and qgl1) = "0x788644e5=2,0x..." are read by the driver as if they were at the start of its
// qgl_config.txt. debug.vendor.xpvk.driver_app limits it to processes with that text in their name. Without the property nothing is touched.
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
#include <unistd.h>
#include "xpvk.h"

static char g_extra[2 * PROPERTY_VALUE_MAX + 2];

static FILE *qgl_fopen(const char *path, const char *mode)
{
	FILE *f = fopen(path, mode); size_t n = strlen(path), k = strlen("qgl_config.txt");
	if (!f || n < k || strcmp(path + n - k, "qgl_config.txt")) return f;
	size_t cap = strlen(g_extra) + (1 << 16), len = strlen(g_extra); char *b = malloc(cap); if (!b) return f;
	memcpy(b, g_extra, len); len += fread(b + len, 1, cap - len, f);
	int fd = memfd_create("qgl_config", MFD_CLOEXEC); FILE *m = fd < 0 ? NULL : fdopen(fd, "w+"); if (!m) { free(b); rewind(f); return f; }	/* a real file: the driver asks for its size */
	fwrite(b, 1, len, m); fflush(m); rewind(m); free(b); fclose(f); ALOGI("driver settings added: %s", g_extra); return m;
}

void xp_qgl_init(void *base)
{
	char a[PROPERTY_VALUE_MAX], b[PROPERTY_VALUE_MAX]; property_get("debug.vendor.xpvk.qgl", a, ""); property_get("debug.vendor.xpvk.qgl1", b, "");
	if (!a[0] && !b[0]) return;
	snprintf(g_extra, sizeof g_extra, "%s%s%s\n", a, a[0] && b[0] ? "," : "", b); for (char *p = g_extra; *p; p++) if (*p == ',') *p = '\n';
	Elf64_Ehdr *e = base; Elf64_Phdr *p = (void *)((char *)base + e->e_phoff); Elf64_Dyn *d = NULL;
	for (int i = 0; i < e->e_phnum; i++) if (p[i].p_type == PT_DYNAMIC) d = (void *)((char *)base + p[i].p_vaddr);
	Elf64_Rela *r = NULL; Elf64_Sym *s = NULL; const char *str = NULL; size_t nr = 0;
	for (; d && d->d_tag != DT_NULL; d++) switch (d->d_tag) {
	case DT_JMPREL: r = (void *)((char *)base + d->d_un.d_ptr); break;
	case DT_PLTRELSZ: nr = d->d_un.d_val / sizeof *r; break;
	case DT_SYMTAB: s = (void *)((char *)base + d->d_un.d_ptr); break;
	case DT_STRTAB: str = (char *)base + d->d_un.d_ptr; break;
	}
	if (!r || !s || !str) return;
	for (size_t i = 0; i < nr; i++) if (!strcmp(str + s[ELF64_R_SYM(r[i].r_info)].st_name, "fopen")) {
		void **slot = (void **)((char *)base + r[i].r_offset); size_t ps = getpagesize(); void *page = (void *)((uintptr_t)slot & ~(ps - 1));
		if (mprotect(page, ps, PROT_READ | PROT_WRITE)) { ALOGE("driver settings: import table not writable"); return; }
		*slot = (void *)qgl_fopen; mprotect(page, ps, PROT_READ); return;
	}
}
