/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_USB_CDC_NCM_H
#define A20_DRIVERS_USB_CDC_NCM_H

#define USB_CLASS_CDC_COMM          0x02U
#define USB_CLASS_CDC_DATA          0x0AU
#define USB_CDC_SUBCLASS_NCM        0x0DU
#define USB_CDC_SUBCLASS_ECM        0x06U

#define USB_VENDOR_REALTEK          0x0BDAU
#define USB_PRODUCT_RTL8156BG       0x8156U
#define USB_PRODUCT_RTL8153         0x8153U

#define USB_NCM_NTH16_SIG           0x484D434EU /* "NCMH" LE */
#define USB_NCM_NDP16_SIG_NOCRC     0x304D434EU /* "NCM0" LE */

#endif
