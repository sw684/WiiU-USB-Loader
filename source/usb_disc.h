#pragma once
#include <mocha/disc_interface.h>
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// USB drive for libfat, read in the drive's sector size (see usb_disc.c).
extern const DISC_INTERFACE UsbLdr_usb_disc_interface;
uint32_t usbDiscSectorSize(void);            // block size reads use now (default 512)
void usbDiscSetSectorSize(uint32_t size);    // 512..4096, power of two
uint32_t usbDiscQuerySectorSize(void);       // IOSU's answer, 0 if unknown
extern uint32_t gUsbDiscReads; // how many reads so far, for the logs
bool usbDiscRead(uint64_t sector, uint32_t count, void *buf); // like the interface's, but also past sector 2^32
const char *usbDiscDevicePath(void);         // "/dev/usb01" and so on, once started
#define USB_DISC_MAX 8                       // drives looked for: /dev/usb01 to /dev/usb08
void usbDiscSelect(const char *device);      // closes the open drive; startup() then opens this one (NULL: the first)
#ifdef __cplusplus
}
#endif
