// SPDX-License-Identifier: Apache-2.0
//
// Custom vendor AIDL V2 implementation of
// vendor.qti.hardware.display.ztedisp.IZteDisplay/default
// for running RedMagic OS 12 (NX819J) SurfaceFlinger on Moto g200 (xpeng).

#define LOG_TAG "ztedisp-xpeng"

#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_process.h>
#include <android/binder_stability.h>
#include <android/binder_status.h>
#include <log/log.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr const char* kDescriptor = "vendor.qti.hardware.display.ztedisp.IZteDisplay";
constexpr const char* kInstance   = "vendor.qti.hardware.display.ztedisp.IZteDisplay/default";
constexpr int32_t     kVersion    = 2;
constexpr const char* kHash       = "b7de74306bedd1a216958029f94d986eba6112ef";

constexpr transaction_code_t kTxnEnablePanelDim     = FIRST_CALL_TRANSACTION + 0; // 1
constexpr transaction_code_t kTxnUpdateAodBacklight = FIRST_CALL_TRANSACTION + 1; // 2
constexpr transaction_code_t kTxnUpdateAcl          = FIRST_CALL_TRANSACTION + 2; // 3
constexpr transaction_code_t kTxnGameLimit          = FIRST_CALL_TRANSACTION + 3; // 4
constexpr transaction_code_t kTxnUpdateDigdim       = FIRST_CALL_TRANSACTION + 4; // 5
constexpr transaction_code_t kTxnSetDispFeature     = FIRST_CALL_TRANSACTION + 5; // 6
constexpr transaction_code_t kTxnGetInterfaceHash   = LAST_CALL_TRANSACTION - 1;  // 0x00fffffe
constexpr transaction_code_t kTxnGetInterfaceVer    = LAST_CALL_TRANSACTION;      // 0x00ffffff

void writeProcInt(const char* path, int32_t value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%d\n", value);
    if (n > 0) {
        (void)write(fd, buf, static_cast<size_t>(n));
    }
    close(fd);
}

binder_status_t writeOkStatus(AParcel* out) {
    AStatus* st = AStatus_newOk();
    binder_status_t rc = AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
    return rc;
}

void* onCreate(void* args) { return args; }
void  onDestroy(void* /*userData*/) {}

binder_status_t onTransact(AIBinder* /*binder*/,
                           transaction_code_t code,
                           const AParcel* in,
                           AParcel* out) {
    switch (code) {
        case kTxnEnablePanelDim: {
            int32_t dispId = 0;
            bool enable = false;
            (void)AParcel_readInt32(in, &dispId);
            (void)AParcel_readBool(in, &enable);
            ALOGD("enablePanelDim(disp=%d, enable=%d)", dispId, enable ? 1 : 0);
            return writeOkStatus(out);
        }
        case kTxnUpdateAodBacklight: {
            int32_t dispId = 0, level = 0;
            (void)AParcel_readInt32(in, &dispId);
            (void)AParcel_readInt32(in, &level);
            writeProcInt("/proc/driver/lcd_aod_bl", level);
            return writeOkStatus(out);
        }
        case kTxnUpdateAcl: {
            int32_t dispId = 0, level = 0;
            (void)AParcel_readInt32(in, &dispId);
            (void)AParcel_readInt32(in, &level);
            writeProcInt("/proc/driver/lcd_acl", level);
            return writeOkStatus(out);
        }
        case kTxnGameLimit: {
            int32_t dispId = 0, limit = 0;
            (void)AParcel_readInt32(in, &dispId);
            (void)AParcel_readInt32(in, &limit);
            ALOGD("gameLimit(disp=%d, limit=%d)", dispId, limit);
            if (limit > 0) writeProcInt("/proc/driver/lcd_fps", limit);
            return writeOkStatus(out);
        }
        case kTxnUpdateDigdim: {
            int32_t dispId = 0;
            bool enable = false;
            (void)AParcel_readInt32(in, &dispId);
            (void)AParcel_readBool(in, &enable);
            return writeOkStatus(out);
        }
        case kTxnSetDispFeature: {
            int32_t dispId = 0, feature = 0, value = 0;
            (void)AParcel_readInt32(in, &dispId);
            (void)AParcel_readInt32(in, &feature);
            (void)AParcel_readInt32(in, &value);
            ALOGD("setDispFeature(disp=%d, feature=%d, value=%d)", dispId, feature, value);
            return writeOkStatus(out);
        }
        case kTxnGetInterfaceVer: {
            binder_status_t rc = writeOkStatus(out);
            if (rc != STATUS_OK) return rc;
            return AParcel_writeInt32(out, kVersion);
        }
        case kTxnGetInterfaceHash: {
            binder_status_t rc = writeOkStatus(out);
            if (rc != STATUS_OK) return rc;
            return AParcel_writeString(out, kHash, static_cast<int32_t>(strlen(kHash)));
        }
        default:
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    AIBinder_Class* clazz = AIBinder_Class_define(kDescriptor, onCreate, onDestroy, onTransact);
    if (!clazz) {
        ALOGE("Failed to define AIBinder_Class for %s", kDescriptor);
        return EXIT_FAILURE;
    }

    AIBinder* binder = AIBinder_new(clazz, nullptr);
    if (!binder) {
        ALOGE("Failed to create AIBinder for %s", kDescriptor);
        return EXIT_FAILURE;
    }
    AIBinder_markVintfStability(binder);

    binder_exception_t rc = AServiceManager_addService(binder, kInstance);
    AIBinder_decStrong(binder);
    if (rc != EX_NONE) {
        ALOGE("Failed to register %s: rc=%d", kInstance, rc);
        return EXIT_FAILURE;
    }

    ALOGI("Registered %s (V%d, hash=%s)", kInstance, kVersion, kHash);
    ABinderProcess_joinThreadPool();
    return EXIT_SUCCESS;
}
