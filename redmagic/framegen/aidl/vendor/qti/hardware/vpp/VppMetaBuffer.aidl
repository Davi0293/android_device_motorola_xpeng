// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

import android.hardware.common.NativeHandle;

@VintfStability
parcelable VppMetaBuffer {
    @utf8InCpp String name;
    NativeHandle handle;
    int size;
    vendor.qti.hardware.vpp.VppPortParam param;
}
