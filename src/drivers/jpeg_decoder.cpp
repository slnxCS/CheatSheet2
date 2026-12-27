#include "drivers/jpeg_decoder.h"
#include <JPEGDEC.h>
#include <algorithm>
#include <cstring>
#include <mutex>

struct DecodeCtx {
    uint8_t* buf;
    int width;
    int height;
    uint32_t stride;
    bool transpose;
};

static std::mutex decoder_mutex;
static JPEGDEC decoder;

static int jpeg_draw_cb(JPEGDRAW* draw) {
    const auto& ctx = *(const DecodeCtx*)draw->pUser;
    const int width = std::min(draw->iWidthUsed, (ctx.transpose ? ctx.height : ctx.width) - draw->x);
    const int height = std::min(draw->iHeight, (ctx.transpose ? ctx.width : ctx.height) - draw->y);

    if (ctx.transpose) {
        for (int col = 0; col < width; col++) {
            auto* dst = (uint16_t*)(ctx.buf + (draw->x + col) * ctx.stride) + draw->y;
            const uint16_t* src = draw->pPixels + col;
            for (int row = 0; row < height; row++) {
                dst[row] = src[row * draw->iWidth];
            }
        }
    } else if (width > 0) {
        for (int row = 0; row < height; row++) {
            memcpy(ctx.buf + (draw->y + row) * ctx.stride + draw->x * 2,
                   draw->pPixels + row * draw->iWidth, width * sizeof(uint16_t));
        }
    }
    return 1;
}

bool jpeg_info(const uint8_t* data, size_t len, int* w, int* h, int* orientation) {
    const std::lock_guard<std::mutex> lock(decoder_mutex);
    if (!decoder.openRAM((uint8_t*)data, (int)len, jpeg_draw_cb)) return false;
    *w = decoder.getWidth();
    *h = decoder.getHeight();
    *orientation = decoder.getOrientation();
    decoder.close();
    return *w > 0 && *h > 0;
}

bool jpeg_decode_to_rgb565(const uint8_t* data, size_t len,
                          uint8_t* out, int out_w, int out_h,
                          uint32_t stride, int scale,
                          int* actual_w, int* actual_h, bool transpose) {
    if (scale != 1 && scale != 2 && scale != 4 && scale != 8) return false;
    const std::lock_guard<std::mutex> lock(decoder_mutex);
    if (!decoder.openRAM((uint8_t*)data, (int)len, jpeg_draw_cb)) return false;

    const int options = scale == 8 ? JPEG_SCALE_EIGHTH :
                        scale == 4 ? JPEG_SCALE_QUARTER :
                        scale == 2 ? JPEG_SCALE_HALF : 0;
    int w = (decoder.getWidth() + scale - 1) / scale;
    int h = (decoder.getHeight() + scale - 1) / scale;
    if (transpose) std::swap(w, h);

    DecodeCtx ctx{out, out_w, out_h, stride, transpose};
    decoder.setUserPointer(&ctx);
    const bool ok = w <= out_w && h <= out_h && decoder.decode(0, 0, options) > 0;
    decoder.close();

    if (actual_w) *actual_w = w;
    if (actual_h) *actual_h = h;
    return ok;
}
