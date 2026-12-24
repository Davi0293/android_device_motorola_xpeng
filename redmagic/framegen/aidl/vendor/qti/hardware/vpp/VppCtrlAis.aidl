// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

@VintfStability
parcelable VppCtrlAis {
    int mode;
    vendor.qti.hardware.vpp.AiScalerRoi roi;
    int classification;
    vendor.qti.hardware.vpp.VppKeyValueInt[] params;
}
