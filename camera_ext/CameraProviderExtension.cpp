/*
 * SPDX-FileCopyrightText: 2024 The LibreMobileOS Foundation
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "CameraProviderExtensionXpeng"

#include "common/CameraProviderExtension.h"

#include <android-base/file.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <log/log.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <string>

namespace {

// camera.ko scales Moto CamX's 60 mA/LED torch request by this percentage (1..100).
// PM8350C torch channels step in 5 mA increments (qcom,ires-ua = 5000), so 12 levels
// map 1:1 onto the 12 hardware steps (5..60 mA per LED), with default 6 (50% = 30 mA).
constexpr const char* kTorchStrengthPath = "/sys/module/camera/parameters/torch_strength";
constexpr int32_t kMinStrengthLevel = 1;
constexpr int32_t kDefaultStrengthLevel = 6;
constexpr int32_t kMaxStrengthLevel = 12;

std::atomic<bool> gTorchEnabled{false};

int32_t levelToPercent(int32_t level) {
    level = std::clamp(level, kMinStrengthLevel, kMaxStrengthLevel);
    return (level * 100 + kMaxStrengthLevel / 2) / kMaxStrengthLevel;
}

int32_t percentToLevel(int32_t pct) {
    return std::clamp((pct * kMaxStrengthLevel + 50) / 100, kMinStrengthLevel, kMaxStrengthLevel);
}

}  // namespace

bool supportsTorchStrengthControlExt() {
    if (access(kTorchStrengthPath, R_OK | W_OK) != 0) {
        ALOGW("Torch strength node %s is not accessible", kTorchStrengthPath);
        return false;
    }
    return true;
}

int32_t getTorchDefaultStrengthLevelExt() {
    return kDefaultStrengthLevel;
}

int32_t getTorchMaxStrengthLevelExt() {
    return kMaxStrengthLevel;
}

int32_t getTorchStrengthLevelExt() {
    if (!gTorchEnabled.load(std::memory_order_relaxed)) {
        return kDefaultStrengthLevel;
    }

    std::string content;
    if (!android::base::ReadFileToString(kTorchStrengthPath, &content)) {
        ALOGE("Failed to read %s", kTorchStrengthPath);
        return kDefaultStrengthLevel;
    }

    int32_t pct = 0;
    if (!android::base::ParseInt(android::base::Trim(content), &pct)) {
        ALOGE("Failed to parse torch strength '%s'", content.c_str());
        return kDefaultStrengthLevel;
    }

    return percentToLevel(pct);
}

void setTorchStrengthLevelExt(int32_t torchStrength, bool enabled) {
    gTorchEnabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        // Keep the last written percentage in camera.ko while off so the next
        // turnOnTorchWithStrengthLevel() starts directly at the requested level
        // without a brief spike when setTorchMode(true) runs before this hook.
        return;
    }

    const int32_t pct = levelToPercent(torchStrength);
    if (!android::base::WriteStringToFile(std::to_string(pct), kTorchStrengthPath)) {
        ALOGE("Failed to write %d to %s", pct, kTorchStrengthPath);
    }
}
