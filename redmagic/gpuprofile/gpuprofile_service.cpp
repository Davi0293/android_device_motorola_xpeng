// SPDX-License-Identifier: Apache-2.0
//
// Carries Game Space's per-game GPU settings (MSAA, anisotropy, texture quality, LOD bias) to the Adreno driver.
//
// NubiaGPUDrivers writes a profile per game and hands it to the QSPM HAL, which keeps it in /data/vendor/gaming.
// Two links of that chain are missing on xpeng:
//  1. The app asks vendor.qti.snapdragonServices.ISnapdragonServices/default for the QSPM HAL's binder. NX819J has it
//     in qnextgen-api-fwk-mgr; without it the app waits forever and no setting is ever saved.
//  2. xpeng's Adreno 863.1 driver reads the profile over HIDL, vendor.qti.qspmhal@1.0::IQspmhal, when it creates a
//     GLES or Vulkan context. AOSPA's QSPM HAL only speaks AIDL.
// This service provides both. A game only ever gets its own profile: the caller's pid decides, not the argument.
//
// It also lets the heat protection follow the performance mode (Eco, Balanced, Rise, Diablo), see followThermalProfile().

#define LOG_TAG "gpuprofile-xpeng"

#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_process.h>
#include <android/binder_stability.h>
#include <android/binder_status.h>
#include <cutils/ashmem.h>
#include <cutils/native_handle.h>
#include <cutils/properties.h>
#include <dirent.h>
#include <fcntl.h>
#include <hidl/HidlTransportSupport.h>
#include <hwbinder/IPCThreadState.h>
#include <log/log.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vendor/qti/qspmhal/1.0/IQspmhal.h>

#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>

namespace {

using android::sp;
using android::hardware::hidl_memory;
using android::hardware::hidl_string;
using android::hardware::Return;
using android::hardware::Void;
using vendor::qti::qspmhal::V1_0::Command;
using vendor::qti::qspmhal::V1_0::IQspmhal;
using vendor::qti::qspmhal::V1_0::Status;

constexpr const char* kProfileDir = "/data/vendor/gaming/";
constexpr off_t kMaxProfile = 1 << 20;

// ---- 1. ISnapdragonServices (AIDL): only connectService(), only for the QSPM HAL

constexpr const char* kDescriptor = "vendor.qti.snapdragonServices.ISnapdragonServices";
constexpr const char* kInstance = "vendor.qti.snapdragonServices.ISnapdragonServices/default";
constexpr const char* kQspm = "vendor.qti.qspmhal.IQspmhal";
constexpr const char* kQspmInstance = "vendor.qti.qspmhal.IQspmhal/default";
constexpr int32_t kVersion = 2;
constexpr const char* kHash = "fa8a284df93958e702608f165f1212577070520b";

constexpr transaction_code_t kTxnConnectService = FIRST_CALL_TRANSACTION + 1;
constexpr transaction_code_t kTxnGetInterfaceHash = LAST_CALL_TRANSACTION - 1;
constexpr transaction_code_t kTxnGetInterfaceVersion = LAST_CALL_TRANSACTION;

bool readString(const AParcel* in, std::string* out) {
    return AParcel_readString(in, out, [](void* data, int32_t length, char** buffer) -> bool {
               auto* s = static_cast<std::string*>(data);
               if (length < 1) return false;
               s->resize(static_cast<size_t>(length));  // length counts the terminator
               *buffer = s->data();
               return true;
           }) == STATUS_OK && (out->resize(strlen(out->c_str())), true);
}

binder_status_t writeStatus(AParcel* out, AStatus* st) {
    binder_status_t rc = AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
    return rc;
}

binder_status_t onTransact(AIBinder*, transaction_code_t code, const AParcel* in, AParcel* out) {
    switch (code) {
        case kTxnConnectService: {
            std::string name;
            if (!readString(in, &name)) return STATUS_BAD_VALUE;
            AIBinder* qspm = nullptr;
            if (name == kQspm || name == kQspmInstance) qspm = AServiceManager_checkService(kQspmInstance);
            if (qspm == nullptr) {
                ALOGW("connectService(%s): not available", name.c_str());
                return writeStatus(out, AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
            }
            binder_status_t rc = writeStatus(out, AStatus_newOk());
            if (rc == STATUS_OK) rc = AParcel_writeStrongBinder(out, qspm);
            AIBinder_decStrong(qspm);
            return rc;
        }
        case kTxnGetInterfaceVersion: {
            binder_status_t rc = writeStatus(out, AStatus_newOk());
            return rc == STATUS_OK ? AParcel_writeInt32(out, kVersion) : rc;
        }
        case kTxnGetInterfaceHash: {
            binder_status_t rc = writeStatus(out, AStatus_newOk());
            return rc == STATUS_OK ? AParcel_writeString(out, kHash, static_cast<int32_t>(strlen(kHash))) : rc;
        }
        default:
            if (code >= FIRST_CALL_TRANSACTION && code <= FIRST_CALL_TRANSACTION + 3)
                return writeStatus(out, AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

bool registerSnapdragonServices() {
    AIBinder_Class* clazz = AIBinder_Class_define(
            kDescriptor, [](void* args) { return args; }, [](void*) {}, onTransact);
    if (clazz == nullptr) return false;
    AIBinder* binder = AIBinder_new(clazz, nullptr);  // kept for the life of the process
    AIBinder_markVintfStability(binder);
    binder_exception_t e = AServiceManager_addService(binder, kInstance);
    if (e != EX_NONE) ALOGE("cannot register %s: %d", kInstance, e);
    return e == EX_NONE;
}

// ---- 2. IQspmhal@1.0 (HIDL): the driver's side

// Package of the calling process: /proc/<pid>/cmdline without the ":process" suffix.
std::string callerPackage(pid_t pid) {
    char buf[256];
    std::string path = "/proc/" + std::to_string(pid) + "/cmdline";
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    ssize_t n = TEMP_FAILURE_RETRY(read(fd, buf, sizeof(buf) - 1));
    close(fd);
    if (n <= 0) return {};
    buf[n] = '\0';
    std::string name(buf);
    name.resize(name.find(':') == std::string::npos ? name.size() : name.find(':'));
    for (char c : name)
        if (!isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_') return {};
    return name[0] == '.' ? std::string() : name;
}

struct GpuProfile : public IQspmhal {
    Return<void> getGpuProf(uint32_t, getGpuProf_cb cb) override {
        const auto fail = [&cb] { cb(hidl_memory(), 0, "", "", "", Status::FAILURE); return Void(); };
        const std::string pkg = callerPackage(android::hardware::IPCThreadState::self()->getCallingPid());
        if (pkg.empty()) return fail();

        int file = open((kProfileDir + pkg + "-gpu").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (file < 0) return fail();  // no settings for this app: the usual case
        struct stat st;
        int shm = -1;
        void* map = MAP_FAILED;
        if (fstat(file, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= kMaxProfile) {
            const auto size = static_cast<size_t>(st.st_size);
            shm = ashmem_create_region("gpuprofile", size);
            if (shm >= 0) map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
            if (map != MAP_FAILED) {
                const ssize_t n = TEMP_FAILURE_RETRY(read(file, map, size));
                munmap(map, size);
                if (n != st.st_size) map = MAP_FAILED;
            }
        }
        close(file);
        if (map == MAP_FAILED) {
            ALOGE("cannot share the profile of %s: %s", pkg.c_str(), strerror(errno));
            if (shm >= 0) close(shm);
            return fail();
        }
        native_handle_t* handle = native_handle_create(1, 0);
        handle->data[0] = shm;
        ALOGI("GPU settings for %s: %lld bytes", pkg.c_str(), static_cast<long long>(st.st_size));
        cb(hidl_memory("ashmem", handle, static_cast<uint64_t>(st.st_size)), static_cast<uint32_t>(st.st_size), pkg,
           "0", std::to_string(st.st_mtime), Status::SUCCESS);
        native_handle_close(handle);
        native_handle_delete(handle);
        return Void();
    }
    Return<void> getCpuProf(const hidl_string&, getCpuProf_cb cb) override {
        cb(hidl_memory(), 0, "", "", Status::FAILURE);
        return Void();
    }
    Return<void> setAppInfoH(uint32_t, const hidl_string&, const hidl_string&) override { return Void(); }
    Return<void> setAppProfile(const hidl_memory&, uint32_t, const hidl_string&, Command) override { return Void(); }
};

}  // namespace

// ---- 3. Performance mode -> thermal-engine profile
// The active game profile (system_ext/etc/cube) writes a number to the kernel bridge, 0 when it ends.
// thermal-engine restarts with thermal-engine-xpeng-<name>.conf when vendor.xpeng.thermal_active changes.

constexpr const char* kThermalNode = "/sys/kernel/ifas/thermal_profile";
constexpr const char* kThermalNames[] = {"", "cool", "balanced", "gaming", "performance"};

static void followThermalProfile() {
    const int fd = open(kThermalNode, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("cannot open %s: %s", kThermalNode, strerror(errno));
        return;
    }
    int last = -1;
    for (;;) {
        char buf[16] = {};
        const int profile = pread(fd, buf, sizeof(buf) - 1, 0) > 0 ? atoi(buf) : 0;
        if (profile != last && profile >= 0 && profile < static_cast<int>(std::size(kThermalNames))) {
            char name[PROPERTY_VALUE_MAX];
            if (profile == 0) property_get("persist.vendor.xpeng.thermal_profile", name, "balanced");
            else strlcpy(name, kThermalNames[profile], sizeof(name));
            if (property_set("vendor.xpeng.thermal_active", name) != 0) ALOGE("cannot set thermal profile %s", name);
            else ALOGI("thermal profile: %s", name);
            last = profile;
        }
        pollfd p{fd, POLLPRI | POLLERR, 0};
        poll(&p, 1, -1);
        usleep(500 * 1000);  // switching between a game and another app writes several times
    }
}

int main() {
    if (DIR* d = opendir(kProfileDir)) {
        while (const dirent* e = readdir(d))
            if (e->d_name[0] != '.') ALOGI("stored: %s", e->d_name);
        closedir(d);
    }
    std::thread(followThermalProfile).detach();
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();
    if (!registerSnapdragonServices()) return 1;

    android::hardware::configureRpcThreadpool(2, true /*callerWillJoin*/);
    if (sp<IQspmhal> hal = new GpuProfile(); hal->registerAsService() != android::OK) {
        ALOGE("cannot register IQspmhal@1.0");
        return 1;
    }
    ALOGI("ready");
    android::hardware::joinRpcThreadpool();
    return 1;
}
