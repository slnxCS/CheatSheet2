#pragma once

#include <stdint.h>
#include <stddef.h>

// Report encoded dimensions and the Exif orientation, without decoding pixels.
bool jpeg_info(const uint8_t* data, size_t len, int* w, int* h, int* orientation);

// scale is a divisor of 1, 2, 4 or 8. Transpose swaps the output axes.
bool jpeg_decode_to_rgb565(const uint8_t* data, size_t len,
                          uint8_t* out, int out_w, int out_h,
                          uint32_t stride, int scale,
                          int* actual_w, int* actual_h, bool transpose = false);
