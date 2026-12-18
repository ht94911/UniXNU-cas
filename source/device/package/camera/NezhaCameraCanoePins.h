/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_CANOE_PINS_H
#define NEZHA_CAMERA_CANOE_PINS_H

/* Canoe pinctrl adds its GPIO window to the DT controller resource.
 * Expanded to GPIOs 0..116 so all 4 Xiaomi 17 Ultra cameras share one TLMM map:
 *   cam-sensor0 (Wide  OVX10500U): MCLK0=89, RST=106, LDO=107, CCI0M1=111/112, AF=116
 *   cam-sensor1 (Front OV50M):     MCLK2=91, RST=3,   QUP2SE1 I2C=4/5
 *   cam-sensor2 (Ultra S5KJN5):    MCLK4=93, RST=7,   QUP2SE0 I2C=0/1
 *   cam-sensor3 (Tele  S5KHPE):    MCLK3=92, RST=105, PWR=113, CCI0M0=109/110
 */
enum {
    NezhaCameraTlmmResource = 0x0f000000,
    NezhaCameraTlmmGpioWindow = 0x100000,
    NezhaCameraGpioStride = 0x1000,
    NezhaCameraGpioFirst = 0,
    NezhaCameraGpioLast = 116,
    NezhaCameraGpioOffset = NezhaCameraGpioFirst * NezhaCameraGpioStride,
    NezhaCameraGpioPhysical = NezhaCameraTlmmResource + NezhaCameraTlmmGpioWindow + NezhaCameraGpioOffset,
    NezhaCameraGpioBytes = (NezhaCameraGpioLast - NezhaCameraGpioFirst + 1) * NezhaCameraGpioStride,
};

#endif
