// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

import vendor.qti.hardware.vpp.IVppCallbacks;
import vendor.qti.hardware.vpp.VppBuffer;
import vendor.qti.hardware.vpp.VppCtrlAie;
import vendor.qti.hardware.vpp.VppCtrlAis;
import vendor.qti.hardware.vpp.VppCtrlCade;
import vendor.qti.hardware.vpp.VppCtrlCnr;
import vendor.qti.hardware.vpp.VppCtrlDi;
import vendor.qti.hardware.vpp.VppCtrlEar;
import vendor.qti.hardware.vpp.VppCtrlFrc;
import vendor.qti.hardware.vpp.VppCtrlMeas;
import vendor.qti.hardware.vpp.VppCtrlQbr;
import vendor.qti.hardware.vpp.VppCtrlSplitScreen;
import vendor.qti.hardware.vpp.VppCtrlTnr;
import vendor.qti.hardware.vpp.VppPortParam;
import vendor.qti.hardware.vpp.VppRequirements;

@VintfStability
interface IVpp {
    int closeSession();
    int drain();
    int flush(int port);
    VppRequirements getRequirements(in VppPortParam input, in VppPortParam output);
    int initSession(int flags, IVppCallbacks callbacks);
    int openSession();
    int queueBuf(int port, in VppBuffer buffer);
    int reconfigure(in VppPortParam input, in VppPortParam output);
    int setCtrlAie(in VppCtrlAie ctrl);
    int setCtrlAis(in VppCtrlAis ctrl);
    int setCtrlCade(in VppCtrlCade ctrl);
    int setCtrlCnr(in VppCtrlCnr ctrl);
    int setCtrlDi(in VppCtrlDi ctrl);
    int setCtrlEar(in VppCtrlEar ctrl);
    int setCtrlFrc(in VppCtrlFrc ctrl);
    int setCtrlMeas(in VppCtrlMeas ctrl);
    int setCtrlQbr(in VppCtrlQbr ctrl);
    int setCtrlSplitScreen(in VppCtrlSplitScreen ctrl);
    int setCtrlTnr(in VppCtrlTnr ctrl);
    int setCtrlVppMode(int mode);
    int setParameter(int port, in VppPortParam param);
    int setVidPropCodec(int codec);
    int setVidPropNonRealTime(int nonRealTime);
    int setVidPropOperatingRate(int rate);
    int setVidPropPriority(int priority);
    void termSession();
}
