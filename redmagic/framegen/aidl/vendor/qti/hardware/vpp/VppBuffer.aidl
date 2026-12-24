// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

@VintfStability
parcelable VppBuffer {
    vendor.qti.hardware.vpp.VppMemBuffer pixel;
    vendor.qti.hardware.vpp.VppMemBuffer extradata;
    vendor.qti.hardware.vpp.VppMetaBuffer[] metabufs;
    int flags;
    long timestamp;
    long cookieInToOut;
    long cookie;
}
