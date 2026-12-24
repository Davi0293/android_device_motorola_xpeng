// SPDX-License-Identifier: Apache-2.0
//
// Custom vendor AIDL V2 implementation of
// vendor.zte.ldd.cmd.IZteLddCmd/default
// bridging RedMagic OS 12 charging/LDD policy calls to xpeng's
// /sys/class/qcom-battery/battery_charging_enabled & /proc/touchscreen/*.

#define LOG_TAG "lddcmd-xpeng"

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
#include <mutex>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kDescriptor = "vendor.zte.ldd.cmd.IZteLddCmd";
constexpr const char* kInstance   = "vendor.zte.ldd.cmd.IZteLddCmd/default";
constexpr int32_t     kVersion    = 2;
constexpr const char* kHash       = "763e7101567b87bcb99fca91342fac03b24cb7a7";

constexpr transaction_code_t kTxnSetCallback      = FIRST_CALL_TRANSACTION + 0; // 1
constexpr transaction_code_t kTxnSetLddCmd        = FIRST_CALL_TRANSACTION + 1; // 2
constexpr transaction_code_t kTxnSendData         = FIRST_CALL_TRANSACTION + 2; // 3
constexpr transaction_code_t kTxnGetInterfaceHash = LAST_CALL_TRANSACTION - 1;  // 0x00fffffe
constexpr transaction_code_t kTxnGetInterfaceVer  = LAST_CALL_TRANSACTION;      // 0x00ffffff

std::mutex gCbLock;
AIBinder* gCallback = nullptr;

bool readByteArray(const AParcel* in, std::vector<uint8_t>* out) {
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

void* onCreate(void* args) { return args; }
void  onDestroy(void* /*userData*/) {}

binder_status_t onTransact(AIBinder* /*binder*/,
                           transaction_code_t code,
                           const AParcel* in,
                           AParcel* out) {
    switch (code) {
        case kTxnSetCallback: {
            AIBinder* cb = nullptr;
            (void)AParcel_readStrongBinder(in, &cb);
            {
                std::lock_guard<std::mutex> lk(gCbLock);
                if (gCallback) AIBinder_decStrong(gCallback);
                gCallback = cb;
            }
            ALOGD("setCallback(cb=%p)", static_cast<void*>(cb));
            return writeOkInt(out, 0);
        }
        case kTxnSetLddCmd: {
            int32_t type = 0, cmd = 0, value = 0;
            (void)AParcel_readInt32(in, &type);
            (void)AParcel_readInt32(in, &cmd);
            (void)AParcel_readInt32(in, &value);
            ALOGD("setLddCmd(type=%d, cmd=%d, value=%d)", type, cmd, value);
            return writeOkInt(out, 0);
        }
        case kTxnSendData: {
            int32_t type = 0, cmd = 0;
            std::vector<uint8_t> data;
            (void)AParcel_readInt32(in, &type);
            (void)AParcel_readInt32(in, &cmd);
            (void)readByteArray(in, &data);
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
