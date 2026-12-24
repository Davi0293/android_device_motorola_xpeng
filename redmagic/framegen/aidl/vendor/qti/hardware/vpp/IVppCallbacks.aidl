// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

import vendor.qti.hardware.vpp.FlushDone;
import vendor.qti.hardware.vpp.ReconfigDone;
import vendor.qti.hardware.vpp.VppBuffer;

@VintfStability
interface IVppCallbacks {
    int eventDrainDone();
    int eventError(int error);
    int eventFlushDone(in FlushDone done);
    int eventReconfigDone(in ReconfigDone done);
    int inputBufferDone(in VppBuffer buffer);
    int outputBufferDone(in VppBuffer buffer);
}
