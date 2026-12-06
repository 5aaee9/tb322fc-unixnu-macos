// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reusable runtime-adopted IOHIDDevice factory for TB322FC macOS 27.3 static kernel archives.
// Zero IOHIDFamily link symbols; usable by both Tb322fcInput (buttons) and Tb322fcTouch.
#pragma once
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <stdint.h>

struct Tb322fcHidConfig {
    const char *transport;
    const char *manufacturer;
    const char *product;
    uint32_t vendorId;
    uint32_t productId;
    uint32_t locationId;
    uint32_t primaryUsagePage;
    uint32_t primaryUsage;
    const uint8_t *reportDescriptor;
    uint32_t reportDescriptorLen;
    bool digitizer;
};

extern "C" bool tb322fc_hid_ensure_ready(void);
extern "C" bool tb322fc_hid_register_event_driver_match(uint32_t vendorId, uint32_t productId, bool digitizer);
extern "C" IOService *tb322fc_hid_create_device(IOService *provider, const Tb322fcHidConfig *cfg);
extern "C" IOReturn tb322fc_hid_handle_report(IOService *dev, IOMemoryDescriptor *report,
                                              uint32_t reportType = 0, IOOptionBits options = 0);
