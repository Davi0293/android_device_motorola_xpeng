// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

@VintfStability
parcelable VppCtrlFrcSegment {
    int mode;
    int level;
    int interp;
    long tsStart;
    boolean frameCopyOnFallback;
    boolean frameCopyInput;
    int smartFallback;
    vendor.qti.hardware.vpp.VppFrcInterpRatio ratio;
    int engine;
}
