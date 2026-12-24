// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

@VintfStability
parcelable VppRequirements {
    int error;
    vendor.qti.hardware.vpp.VppKeyValueInt[] ints;
    vendor.qti.hardware.vpp.VppKeyValueDouble[] doubles;
    vendor.qti.hardware.vpp.VppKeyValueFloat[] floats;
    vendor.qti.hardware.vpp.VppKeyValueString[] strings;
}
