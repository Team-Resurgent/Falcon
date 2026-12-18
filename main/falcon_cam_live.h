// Falcon -- live camera source for the OV519 emulation (ESP32-S3 + OV2640).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Bring up the camera and the capture/encode task. Safe to call once at boot.
void falcon_live_start(void);

// Ask for a new output size (160x120 / 320x240 / 640x480); applied by the task.
void falcon_live_set_size(unsigned w, unsigned h);

// Latch the newest complete JPEG (already in the Xbox segment order) for streaming.
// Returns false until the first frame has been encoded. The buffer stays valid
// until falcon_live_release().
bool falcon_live_acquire(const uint8_t **data, uint32_t *len);
void falcon_live_release(void);

// Counters for the heartbeat log.
void falcon_live_stats(uint32_t *frames, uint32_t *last_len, uint32_t *last_ms, uint32_t *drops);
