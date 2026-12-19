#
# SPDX-License-Identifier: Apache-2.0
#

ifeq ($(TARGET_DEVICE),xpeng)
ifneq ($(TARGET_PREBUILT_KERNEL),)

# $(PRODUCT_OUT)/kernel (INSTALLED_KERNEL_TARGET: boot.img, target_files) is only made by
# vendor/qcom/build/tasks/kernel_definitions.mk, which skips itself when TARGET_PREBUILT_KERNEL
# is set. Install the prebuilt Image here, as LineageOS' kernel.mk did. A make rule and not
# PRODUCT_COPY_FILES: that list is a Soong variable, so changing it redoes the Soong analysis.
$(PRODUCT_OUT)/kernel: $(TARGET_PREBUILT_KERNEL)
	$(copy-file-to-target)

# The source-built QTI HALs (audio primary-hal, mm-audio, post_proc, ...) include from and depend on
# $(TARGET_OUT_INTERMEDIATES)/KERNEL_OBJ/usr, which only AOSPA's kernelscripts create (source-built
# kernels). Provide it from the uapi headers build-prebuilt.sh staged next to the prebuilt kernel:
#   usr/include                -> kernel + techpack uapi headers
#   usr/techpack/audio/include -> the audio techpack uapi headers
XPENG_KERNEL_HEADERS_SRC := $(TARGET_BOARD_KERNEL_HEADERS)
XPENG_KERNEL_USR := $(TARGET_OUT_INTERMEDIATES)/KERNEL_OBJ/usr

$(XPENG_KERNEL_USR): $(sort $(shell find $(XPENG_KERNEL_HEADERS_SRC) -type f))
	$(hide) rm -rf $@
	$(hide) mkdir -p $@/techpack/audio
	$(hide) cp -a $(XPENG_KERNEL_HEADERS_SRC) $@/include
	$(hide) cp -a $(XPENG_KERNEL_HEADERS_SRC)/audio $@/techpack/audio/include

endif
endif
