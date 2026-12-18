// Raptor experiment — Xbox Communicator ("Hawk", from the Eagle project) as two
// extra vendor-class (0x78) interfaces in the camera's configuration.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "tusb.h"

// Endpoints must not collide with the camera's iso IN 0x81. The S3 has IN 1-4.
#define HAWK_EP_HEADPHONE_OUT  0x04
#define HAWK_EP_MIC_IN         0x82
#define HAWK_ISO_MAXPKT        50

#define HAWK_RATE_COUNT        5
typedef struct {
    uint16_t sample_rate;
    uint8_t  bytes_per_frame;
    uint8_t  extra_interval;
} hawk_rate_info_t;
extern const hawk_rate_info_t hawk_rates[HAWK_RATE_COUNT];
#define HAWK_RATE_INDEX_DEFAULT 2

extern const usbd_class_driver_t hawk_class_driver;
bool hawk_vendor_control(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request);
bool hawk_stream_active(void);
