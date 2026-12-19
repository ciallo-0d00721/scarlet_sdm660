// SPDX-License-Identifier: MIT
#ifndef WAYNE_BUFFER_H
#define WAYNE_BUFFER_H

#include <hardware/gralloc.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

enum wayne_buffer_field {
    WAYNE_BUFFER_FD,
    WAYNE_BUFFER_MAGIC,
    WAYNE_BUFFER_WIDTH,
    WAYNE_BUFFER_HEIGHT,
    WAYNE_BUFFER_STRIDE,
    WAYNE_BUFFER_FORMAT,
    WAYNE_BUFFER_SIZE,
    WAYNE_BUFFER_FIELDS,
};

enum { WAYNE_BUFFER_ID = 0x574e4231 };

struct wayne_buffer_info {
    int width;
    int height;
    int stride;
    int format;
    int size;
};

static inline int wayne_pixel_bytes(int format)
{
    switch (format) {
    case HAL_PIXEL_FORMAT_RGBA_8888:
    case HAL_PIXEL_FORMAT_RGBX_8888:
    case HAL_PIXEL_FORMAT_BGRA_8888:
    case HAL_PIXEL_FORMAT_RGBA_1010102:
        return 4;
    case HAL_PIXEL_FORMAT_RGBA_FP16:
        return 8;
    case HAL_PIXEL_FORMAT_RGB_888:
        return 3;
    case HAL_PIXEL_FORMAT_RGB_565:
        return 2;
    case HAL_PIXEL_FORMAT_BLOB:
        return 1;
    default:
        return 0;
    }
}

static inline bool wayne_buffer_info(buffer_handle_t handle, struct wayne_buffer_info *info)
{
    if (!handle || handle->version != sizeof(native_handle_t) || handle->numFds != 1 ||
        handle->numInts != WAYNE_BUFFER_FIELDS - 1 || handle->data[WAYNE_BUFFER_FD] < 0 ||
        handle->data[WAYNE_BUFFER_MAGIC] != WAYNE_BUFFER_ID)
        return false;

    struct wayne_buffer_info value = {
        .width = handle->data[WAYNE_BUFFER_WIDTH],
        .height = handle->data[WAYNE_BUFFER_HEIGHT],
        .stride = handle->data[WAYNE_BUFFER_STRIDE],
        .format = handle->data[WAYNE_BUFFER_FORMAT],
        .size = handle->data[WAYNE_BUFFER_SIZE],
    };
    int bytes = wayne_pixel_bytes(value.format);
    if (!bytes || value.width <= 0 || value.height <= 0 || value.stride < value.width ||
        value.size <= 0 || (uint64_t)value.stride * value.height * bytes != (uint64_t)value.size ||
        (value.format == HAL_PIXEL_FORMAT_BLOB && value.height != 1))
        return false;

    *info = value;
    return true;
}

#endif
