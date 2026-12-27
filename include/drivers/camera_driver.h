#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

bool camera_init();
void camera_deinit();
bool camera_capture(uint8_t** buf, size_t* len);
// Timestamp of the first DMA buffer, in microseconds since boot.
bool camera_capture_after(uint8_t** buf, size_t* len, int64_t after_us);
void camera_release();
bool camera_is_ready();
void camera_set_brightness(int val);
bool camera_set_focus(int pos);
