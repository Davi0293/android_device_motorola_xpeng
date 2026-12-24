// SPDX-License-Identifier: Apache-2.0
//
// Custom vendor AIDL V1 implementation of
// vendor.zte.tpdautotest.touchhal.IZteTouchHal/default
// bridging RedMagic OS 12 gaming touch commands to xpeng's nova_0flash_mmi
// driver via /proc/touchscreen/*.

#define LOG_TAG "touchhal-xpeng"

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
#include <string>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kDescriptor = "vendor.zte.tpdautotest.touchhal.IZteTouchHal";
constexpr const char* kInstance   = "vendor.zte.tpdautotest.touchhal.IZteTouchHal/default";
constexpr int32_t     kVersion    = 1;
constexpr const char* kHash       = "78b44690f97b7a1dc1b497db2cd51ebe5278c984";

constexpr transaction_code_t kTxnSetLddCmd        = FIRST_CALL_TRANSACTION + 0; // 1
constexpr transaction_code_t kTxnSendData         = FIRST_CALL_TRANSACTION + 1; // 2
constexpr transaction_code_t kTxnGetInterfaceHash = LAST_CALL_TRANSACTION - 1;  // 0x00fffffe
constexpr transaction_code_t kTxnGetInterfaceVer  = LAST_CALL_TRANSACTION;      // 0x00ffffff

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

bool readStdString(const AParcel* in, std::string* out) {
    struct AllocCtx { std::string* s; } ctx{out};
    auto allocator = [](void* stringData, int32_t length, char** buffer) -> bool {
        auto* c = static_cast<AllocCtx*>(stringData);
        if (length < 0) {
            c->s->clear();
            *buffer = nullptr;
            return true;
        }
        c->s->resize(static_cast<size_t>(length));
        *buffer = length > 0 ? &(*c->s)[0] : nullptr;
        return true;
    };
    return AParcel_readString(in, &ctx, allocator) == STATUS_OK;
}

bool skipByteArray(const AParcel* in, std::vector<uint8_t>* out) {
    auto allocator = [](void* arrayData, int32_t length, int8_t** outBuffer) -> bool {
        auto* v = static_cast<std::vector<uint8_t>*>(arrayData);
        if (length <= 0) {
            v->clear();
            *outBuffer = nullptr;
            return true;
        }
        v->resize(static_cast<size_t>(length));
        *outBuffer = reinterpret_cast<int8_t*>(v->data());
        return true;
    };
    return AParcel_readByteArray(in, out, allocator) == STATUS_OK;
}

binder_status_t writeOkInt(AParcel* out, int32_t result) {
    AStatus* st = AStatus_newOk();
    binder_status_t rc = AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
    if (rc != STATUS_OK) return rc;
    return AParcel_writeInt32(out, result);
}

void applyTouchCmd(int32_t type, int32_t cmd, int32_t value, const std::string& extra) {
    ALOGD("setLddCmd(type=%d, cmd=%d, value=%d, str=%s)", type, cmd, value, extra.c_str());
    // Forward string-keyed or known touch node commands to /proc/touchscreen/*
    if (extra.find("play_game") != std::string::npos) {
        writeProcInt("/proc/touchscreen/play_game", value);
    } else if (extra.find("report_rate") != std::string::npos) {
        writeProcInt("/proc/touchscreen/tp_report_rate", value);
    } else if (extra.find("sens") != std::string::npos) {
        writeProcInt("/proc/touchscreen/sensibility", value);
    } else if (extra.find("stab") != std::string::npos) {
        writeProcInt("/proc/touchscreen/stability_level", value);
    } else if (extra.find("edge") != std::string::npos) {
        writeProcInt("/proc/touchscreen/edge_report_limit", value);
    } else if (extra.find("rot") != std::string::npos) {
        writeProcInt("/proc/touchscreen/rotation_limit_level", value);
    }
}

void* onCreate(void* args) { return args; }
void  onDestroy(void* /*userData*/) {}

binder_status_t onTransact(AIBinder* /*binder*/,
                           transaction_code_t code,
                           const AParcel* in,
                           AParcel* out) {
    switch (code) {
        case kTxnSetLddCmd: {
            int32_t type = 0, cmd = 0, value = 0;
            std::string str;
            (void)AParcel_readInt32(in, &type);
            (void)AParcel_readInt32(in, &cmd);
            (void)AParcel_readInt32(in, &value);
            (void)readStdString(in, &str);
            applyTouchCmd(type, cmd, value, str);
            return writeOkInt(out, 0);
        }
        case kTxnSendData: {
            int32_t type = 0, cmd = 0;
            std::vector<uint8_t> data;
            (void)AParcel_readInt32(in, &type);
            (void)AParcel_readInt32(in, &cmd);
            (void)skipByteArray(in, &data);
            ALOGD("sendData(type=%d, cmd=%d, len=%zu)", type, cmd, data.size());
            return writeOkInt(out, 0);
        }
        case kTxnGetInterfaceVer:
            return writeOkInt(out, kVersion);
        case kTxnGetInterfaceHash: {
            AStatus* st = AStatus_newOk();
            binder_status_t rc = AParcel_writeStatusHeader(out, st);
            AStatus_delete(st);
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
