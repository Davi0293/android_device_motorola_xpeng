// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

import android.hardware.common.NativeHandle;

@VintfStability
parcelable VppMemBuffer {
    NativeHandle handle;
    int offset;
    int allocLen;
    int filledLen;
    int validDataLen;
}
