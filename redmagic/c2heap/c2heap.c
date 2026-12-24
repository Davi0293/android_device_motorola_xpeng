// SPDX-License-Identifier: Apache-2.0
//
// xpeng's codec store (libqcodec2_core.so) predates C2StoreDmaBufUsageInfo. When the system asks it which dma-buf heap
// to use, it returns an error. AOSPA falls back to the "system" heap (rom-patches/codec2-dmabuf-usage-fallback.patch),
// RedMagic's libcodec2_vndk does not: every MediaCodec.start() fails with NO_MEMORY, so nothing plays.
//
// This library is a DT_NEEDED of vendor.qti.media.c2@1.0-service and linked with -z global, so its config_sm replaces
// the one in the store's vtable. It answers that single question and passes everything else on.

#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CONFIG_SM                                                                                                 \
    "_ZN3qc217QC2ComponentStore9config_smERKNSt3__16vectorIP7C2ParamNS1_9allocatorIS4_EEEEPNS2_INS1_10unique_ptr" \
    "I15C2SettingResultNS1_14default_deleteISB_EEEENS5_ISE_EEEE"

#define C2_CORRUPTED 38               // what the store itself returns without an interface
#define DMABUF_USAGE_TYPE 0xe0014019  // C2StoreDmaBufUsageInfo::PARAM_TYPE

struct dmabuf_usage {  // C2StoreDmaBufUsageInfo
    uint32_t size;
    uint32_t index;
    uint64_t usage;
    uint32_t capacity;
    int32_t alloc_flags;
    char heap_name[];
};

struct param_vector {  // std::vector<C2Param*>
    struct dmabuf_usage** begin;
    struct dmabuf_usage** end;
    struct dmabuf_usage** cap;
};

typedef int (*config_sm_t)(void* store, const struct param_vector* params, void* failures);

__attribute__((visibility("default"))) int c2heap_config_sm(void* store, const struct param_vector* params,
                                                             void* failures) __asm__(CONFIG_SM);

int c2heap_config_sm(void* store, const struct param_vector* params, void* failures) {
    static const char heap[] = "system";
    static config_sm_t next;

    if (params->end - params->begin == 1) {
        struct dmabuf_usage* p = *params->begin;
        if (p && p->index == DMABUF_USAGE_TYPE && p->size >= offsetof(struct dmabuf_usage, heap_name) + sizeof(heap)) {
            memcpy(p->heap_name, heap, sizeof(heap));
            p->alloc_flags = 0;
            return 0;
        }
    }

    if (!next) {
        // The store is dlopen()ed as RTLD_LOCAL, so RTLD_NEXT does not find it.
        void* lib = dlopen("libqcodec2_core.so", RTLD_NOW | RTLD_NOLOAD);
        if (lib) next = (config_sm_t)dlsym(lib, CONFIG_SM);
        if (!next) return C2_CORRUPTED;
    }
    return next(store, params, failures);
}
