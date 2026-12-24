// SPDX-License-Identifier: Apache-2.0
package vendor.qti.hardware.vpp;

import vendor.qti.hardware.vpp.IVpp;

@VintfStability
interface IVppService {
    IVpp getNewVppSession(int flags);
}
