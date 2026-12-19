// SPDX-License-Identifier: MIT
/* Minimal HWC2 client composition backend using native DRM/KMS and DMA-BUF. */
#include "native-drm.h"
#include "wayne-buffer.h"
#include <errno.h>
#include <fcntl.h>
#include <hardware/hwcomposer2.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
extern int __android_log_print(int, const char *, const char *, ...);
#define LOG(...) __android_log_print(4, "WayneNativeHWC", __VA_ARGS__)
static void marker(const char *format, ...)
{
    char text[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    LOG("%s", text);
}
#define DISPLAY 1
#define LAYERS 128
#define PERIOD 16666667LL
struct layer {
    bool used;
    int32_t type;
};
struct composer {
    hwc2_device_t base;
    pthread_mutex_t mutex;
    pthread_t thread;
    bool thread_started, stopping, vsync_enabled, validated;
    int32_t power;
    HWC2_PFN_VSYNC vsync;
    hwc2_callback_data_t vsync_data;
    HWC2_PFN_REFRESH refresh;
    hwc2_callback_data_t refresh_data;
    HWC2_PFN_HOTPLUG hotplug;
    hwc2_callback_data_t hotplug_data;
    struct layer layers[LAYERS];
    struct wayne_drm drm;
    const gralloc_module_t *gralloc;
    buffer_handle_t target;
    int target_fence;
    unsigned frames;
    bool sampled_client_target;
};
static struct composer *ctx(hwc2_device_t *d)
{
    return (struct composer *)d;
}
static int valid_display(hwc2_display_t d)
{
    return d == DISPLAY ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_DISPLAY;
}
static int valid_layer(struct composer *c, hwc2_layer_t l)
{
    return l && l <= LAYERS && c->layers[l - 1].used;
}
static int wait_fence(int fd)
{
    if (fd < 0)
        return 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int rc;
    do {
        rc = poll(&p, 1, 3000);
    } while (rc < 0 && errno == EINTR);
    close(fd);
    return rc > 0 && (p.revents & POLLIN) && !(p.revents & (POLLERR | POLLNVAL)) ? 0 : -ETIMEDOUT;
}
static void *vsync_loop(void *opaque)
{
    struct composer *c = opaque;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        next.tv_nsec += PERIOD;
        if (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, 0) == EINTR) {
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > next.tv_sec ||
            (now.tv_sec == next.tv_sec && now.tv_nsec > next.tv_nsec + PERIOD))
            next = now;
        pthread_mutex_lock(&c->mutex);
        bool stop = c->stopping;
        bool enabled = c->vsync_enabled && c->power == HWC2_POWER_MODE_ON;
        HWC2_PFN_VSYNC callback = c->vsync;
        hwc2_callback_data_t data = c->vsync_data;
        pthread_mutex_unlock(&c->mutex);
        if (stop)
            break;
        if (enabled && callback)
            callback(data, DISPLAY, (int64_t)next.tv_sec * 1000000000LL + next.tv_nsec);
    }
    return 0;
}
static void capabilities(hwc2_device_t *d, uint32_t *n, int32_t *caps)
{
    (void)d;
    (void)caps;
    *n = 0;
}
static uint32_t virtual_count(hwc2_device_t *d)
{
    (void)d;
    return 0;
}
static int32_t create_virtual(hwc2_device_t *d, uint32_t w, uint32_t h, int32_t *f,
                              hwc2_display_t *out)
{
    (void)d;
    (void)w;
    (void)h;
    (void)f;
    (void)out;
    return HWC2_ERROR_UNSUPPORTED;
}
static int32_t destroy_virtual(hwc2_device_t *d, hwc2_display_t display)
{
    (void)d;
    (void)display;
    return HWC2_ERROR_BAD_DISPLAY;
}
static void dump(hwc2_device_t *d, uint32_t *size, char *out)
{
    char text[256];
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    unsigned n = (unsigned)snprintf(
        text, sizeof(text), "Wayne native DRM client composition %ux%u frames=%u; software vsync\n",
        c->drm.mode.hdisplay, c->drm.mode.vdisplay, c->frames);
    pthread_mutex_unlock(&c->mutex);
    if (!out)
        *size = n;
    else {
        if (*size > n)
            *size = n;
        memcpy(out, text, *size);
    }
}
static int32_t register_callback(hwc2_device_t *d, int32_t descriptor, hwc2_callback_data_t data,
                                 hwc2_function_pointer_t pointer)
{
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    switch (descriptor) {
    case HWC2_CALLBACK_HOTPLUG:
        c->hotplug = (HWC2_PFN_HOTPLUG)pointer;
        c->hotplug_data = data;
        break;
    case HWC2_CALLBACK_REFRESH:
        c->refresh = (HWC2_PFN_REFRESH)pointer;
        c->refresh_data = data;
        break;
    case HWC2_CALLBACK_VSYNC:
        c->vsync = (HWC2_PFN_VSYNC)pointer;
        c->vsync_data = data;
        break;
    default:
        pthread_mutex_unlock(&c->mutex);
        return HWC2_ERROR_BAD_PARAMETER;
    }
    pthread_mutex_unlock(&c->mutex);
    if (descriptor == HWC2_CALLBACK_HOTPLUG && pointer)
        ((HWC2_PFN_HOTPLUG)pointer)(data, DISPLAY, HWC2_CONNECTION_CONNECTED);
    return HWC2_ERROR_NONE;
}
static int32_t create_layer(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t *out)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    for (unsigned i = 0; i < LAYERS; i++)
        if (!c->layers[i].used) {
            c->layers[i] = (struct layer){.used = true, .type = HWC2_COMPOSITION_INVALID};
            *out = i + 1;
            c->validated = false;
            pthread_mutex_unlock(&c->mutex);
            return HWC2_ERROR_NONE;
        }
    pthread_mutex_unlock(&c->mutex);
    return HWC2_ERROR_NO_RESOURCES;
}
static int32_t destroy_layer(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    if (!valid_layer(c, l)) {
        pthread_mutex_unlock(&c->mutex);
        return HWC2_ERROR_BAD_LAYER;
    }
    c->layers[l - 1].used = false;
    c->validated = false;
    pthread_mutex_unlock(&c->mutex);
    return HWC2_ERROR_NONE;
}
static int32_t changed_types(hwc2_device_t *d, hwc2_display_t display, uint32_t *n,
                             hwc2_layer_t *layers, int32_t *types)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    if ((!layers) != (!types))
        return HWC2_ERROR_BAD_PARAMETER;
    struct composer *c = ctx(d);
    uint32_t count = 0, cap = layers ? *n : 0;
    pthread_mutex_lock(&c->mutex);
    for (unsigned i = 0; i < LAYERS; i++)
        if (c->layers[i].used && c->layers[i].type != HWC2_COMPOSITION_CLIENT) {
            if (layers && count < cap) {
                layers[count] = i + 1;
                types[count] = HWC2_COMPOSITION_CLIENT;
            }
            count++;
        }
    *n = layers && count > cap ? cap : count;
    pthread_mutex_unlock(&c->mutex);
    return HWC2_ERROR_NONE;
}
static int32_t accept_changes(hwc2_device_t *d, hwc2_display_t display)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    for (unsigned i = 0; i < LAYERS; i++)
        if (c->layers[i].used)
            c->layers[i].type = HWC2_COMPOSITION_CLIENT;
    c->validated = true;
    pthread_mutex_unlock(&c->mutex);
    return HWC2_ERROR_NONE;
}
static int32_t validate(hwc2_device_t *d, hwc2_display_t display, uint32_t *types,
                        uint32_t *requests)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    struct composer *c = ctx(d);
    uint32_t n = 0;
    pthread_mutex_lock(&c->mutex);
    for (unsigned i = 0; i < LAYERS; i++)
        if (c->layers[i].used && c->layers[i].type != HWC2_COMPOSITION_CLIENT)
            n++;
    *types = n;
    *requests = 0;
    c->validated = !n;
    pthread_mutex_unlock(&c->mutex);
    return n ? HWC2_ERROR_HAS_CHANGES : HWC2_ERROR_NONE;
}
static int32_t get_configs(hwc2_device_t *d, hwc2_display_t display, uint32_t *n,
                           hwc2_config_t *out)
{
    (void)d;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    if (!out)
        *n = 1;
    else if (*n) {
        out[0] = 0;
        *n = 1;
    }
    return HWC2_ERROR_NONE;
}
static int32_t active_config(hwc2_device_t *d, hwc2_display_t display, hwc2_config_t *out)
{
    (void)d;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    *out = 0;
    return HWC2_ERROR_NONE;
}
static int32_t set_config(hwc2_device_t *d, hwc2_display_t display, hwc2_config_t config)
{
    (void)d;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    return config ? HWC2_ERROR_BAD_CONFIG : HWC2_ERROR_NONE;
}
static int32_t attribute(hwc2_device_t *d, hwc2_display_t display, hwc2_config_t config,
                         int32_t attr, int32_t *out)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    if (config)
        return HWC2_ERROR_BAD_CONFIG;
    switch (attr) {
    case HWC2_ATTRIBUTE_WIDTH:
        *out = ctx(d)->drm.mode.hdisplay;
        break;
    case HWC2_ATTRIBUTE_HEIGHT:
        *out = ctx(d)->drm.mode.vdisplay;
        break;
    case HWC2_ATTRIBUTE_CONFIG_GROUP:
        *out = 0;
        break;
    case HWC2_ATTRIBUTE_VSYNC_PERIOD:
        *out = PERIOD;
        break;
    case HWC2_ATTRIBUTE_DPI_X:
    case HWC2_ATTRIBUTE_DPI_Y:
        *out = 440000;
        break;
    default:
        return HWC2_ERROR_BAD_PARAMETER;
    }
    return HWC2_ERROR_NONE;
}
static int32_t display_name(hwc2_device_t *d, hwc2_display_t display, uint32_t *n, char *out)
{
    (void)d;
    const char name[] = "Wayne Native DRM";
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    uint32_t len = sizeof(name) - 1;
    if (!out)
        *n = len;
    else {
        if (*n > len)
            *n = len;
        memcpy(out, name, *n);
    }
    return HWC2_ERROR_NONE;
}
static int32_t display_type(hwc2_device_t *d, hwc2_display_t display, int32_t *out)
{
    (void)d;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    *out = HWC2_DISPLAY_TYPE_PHYSICAL;
    return HWC2_ERROR_NONE;
}
static int32_t doze(hwc2_device_t *d, hwc2_display_t display, int32_t *out)
{
    (void)d;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    *out = 0;
    return HWC2_ERROR_NONE;
}
static int32_t hdr(hwc2_device_t *d, hwc2_display_t display, uint32_t *n, int32_t *types,
                   float *max, float *avg, float *min)
{
    (void)d;
    (void)types;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    *n = 0;
    *max = *avg = *min = 0;
    return HWC2_ERROR_NONE;
}
static int32_t color_modes(hwc2_device_t *d, hwc2_display_t display, uint32_t *n, int32_t *out)
{
    (void)d;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    if (!out)
        *n = 1;
    else if (*n) {
        out[0] = HAL_COLOR_MODE_NATIVE;
        *n = 1;
    }
    return HWC2_ERROR_NONE;
}
static int32_t set_color(hwc2_device_t *d, hwc2_display_t display, int32_t mode)
{
    (void)d;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    return mode == HAL_COLOR_MODE_NATIVE ? HWC2_ERROR_NONE : HWC2_ERROR_UNSUPPORTED;
}
static int32_t color_transform(hwc2_device_t *d, hwc2_display_t display, const float *matrix,
                               int32_t hint)
{
    (void)d;
    (void)matrix;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    return hint == HAL_COLOR_TRANSFORM_IDENTITY ? HWC2_ERROR_NONE : HWC2_ERROR_UNSUPPORTED;
}
static int32_t client_support(hwc2_device_t *d, hwc2_display_t display, uint32_t w, uint32_t h,
                              int32_t format, int32_t dataspace)
{
    (void)dataspace;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    return w == ctx(d)->drm.mode.hdisplay && h == ctx(d)->drm.mode.vdisplay &&
                   (format == HAL_PIXEL_FORMAT_RGBA_8888 || format == HAL_PIXEL_FORMAT_RGBX_8888 ||
                    format == HAL_PIXEL_FORMAT_BGRA_8888)
               ? HWC2_ERROR_NONE
               : HWC2_ERROR_UNSUPPORTED;
}
static int32_t display_requests(hwc2_device_t *d, hwc2_display_t display, int32_t *requests,
                                uint32_t *n, hwc2_layer_t *layers, int32_t *layer_requests)
{
    (void)d;
    (void)layers;
    (void)layer_requests;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    *requests = 0;
    *n = 0;
    return HWC2_ERROR_NONE;
}
static int32_t release_fences(hwc2_device_t *d, hwc2_display_t display, uint32_t *n,
                              hwc2_layer_t *layers, int32_t *fences)
{
    (void)d;
    (void)layers;
    (void)fences;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    *n = 0;
    return HWC2_ERROR_NONE;
}
static int32_t set_vsync(hwc2_device_t *d, hwc2_display_t display, int32_t enabled)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    if (enabled != HWC2_VSYNC_ENABLE && enabled != HWC2_VSYNC_DISABLE)
        return HWC2_ERROR_BAD_PARAMETER;
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    c->vsync_enabled = enabled == HWC2_VSYNC_ENABLE;
    pthread_mutex_unlock(&c->mutex);
    return HWC2_ERROR_NONE;
}
static int32_t set_power(hwc2_device_t *d, hwc2_display_t display, int32_t mode)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    if (mode != HWC2_POWER_MODE_ON && mode != HWC2_POWER_MODE_OFF)
        return HWC2_ERROR_UNSUPPORTED;
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    c->power = mode;
    pthread_mutex_unlock(&c->mutex);
    return HWC2_ERROR_NONE;
}
static void release_target(struct composer *composer)
{
    if (!composer->target)
        return;
    composer->gralloc->unregisterBuffer(composer->gralloc, composer->target);
    native_handle_close(composer->target);
    native_handle_delete((native_handle_t *)composer->target);
    composer->target = NULL;
}

static int32_t set_target(hwc2_device_t *device, hwc2_display_t display, buffer_handle_t target,
                          int32_t fence, int32_t dataspace, hwc_region_t damage)
{
    (void)dataspace;
    (void)damage;
    if (valid_display(display)) {
        if (fence >= 0)
            close(fence);
        return HWC2_ERROR_BAD_DISPLAY;
    }

    struct composer *composer = ctx(device);
    pthread_mutex_lock(&composer->mutex);
    native_handle_t *clone = NULL;
    if (target) {
        struct wayne_buffer_info info;
        if (wayne_buffer_info(target, &info))
            clone = native_handle_clone(target);
        if (!clone || composer->gralloc->registerBuffer(composer->gralloc, clone)) {
            if (clone) {
                native_handle_close(clone);
                native_handle_delete(clone);
            }
            if (fence >= 0)
                close(fence);
            pthread_mutex_unlock(&composer->mutex);
            return HWC2_ERROR_NO_RESOURCES;
        }
    }
    release_target(composer);
    if (composer->target_fence >= 0)
        close(composer->target_fence);
    composer->target = clone;
    composer->target_fence = fence;
    pthread_mutex_unlock(&composer->mutex);
    return HWC2_ERROR_NONE;
}
static void sample_frame_pixels(struct composer *c, const void *pixels, uint32_t width,
                                uint32_t height, uint32_t stride, int32_t format)
{
    uint32_t src_hash = 2166136261U, dst_hash = 2166136261U;
    unsigned src_nonblack = 0, dst_nonblack = 0;
    if (!pixels || !width || !height || stride < width || stride > 16384 ||
        width != c->drm.mode.hdisplay || height != c->drm.mode.vdisplay ||
        c->drm.size < (uint64_t)c->drm.pitch * height)
        return;
    for (uint32_t iy = 0; iy < 32; iy++) {
        uint32_t y = (uint64_t)iy * (height - 1) / 31;
        for (uint32_t ix = 0; ix < 32; ix++) {
            uint32_t x = (uint64_t)ix * (width - 1) / 31;
            uint32_t src, dst;
            memcpy(&src, (const uint8_t *)pixels + ((size_t)y * stride + x) * 4, 4);
            memcpy(&dst, (const uint8_t *)c->drm.map + (size_t)y * c->drm.pitch + x * 4, 4);
            src &= 0xffffff;
            dst &= 0xffffff;
            src_nonblack += src != 0;
            dst_nonblack += dst != 0;
            src_hash = (src_hash ^ src) * 16777619U;
            dst_hash = (dst_hash ^ dst) * 16777619U;
        }
    }
    marker("WAYNE_HWC_PIXELS frame=%u format=%d src_nonblack=%u dst_nonblack=%u src_hash=%08x "
           "dst_hash=%08x samples=1024",
           c->frames + 1, format, src_nonblack, dst_nonblack, src_hash, dst_hash);
}

static int32_t present(hwc2_device_t *device, hwc2_display_t display, int32_t *out_fence)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    struct composer *composer = ctx(device);
    pthread_mutex_lock(&composer->mutex);
    *out_fence = -1;
    if (!composer->validated) {
        pthread_mutex_unlock(&composer->mutex);
        return HWC2_ERROR_NOT_VALIDATED;
    }

    int result = wait_fence(composer->target_fence);
    composer->target_fence = -1;
    struct wayne_buffer_info info = {
        .width = composer->drm.mode.hdisplay,
        .height = composer->drm.mode.vdisplay,
        .stride = composer->drm.mode.hdisplay,
        .format = HAL_PIXEL_FORMAT_RGBA_8888,
    };
    void *pixels = NULL;
    bool locked = false;
    if (!result && composer->target) {
        if (!wayne_buffer_info(composer->target, &info))
            result = -EINVAL;
        else {
            result = composer->gralloc->lock(composer->gralloc, composer->target,
                                             GRALLOC_USAGE_SW_READ_OFTEN, 0, 0, info.width,
                                             info.height, &pixels);
            locked = (result == 0);
        }
    }
    if (!result)
        result = wayne_drm_present(&composer->drm, pixels, info.width, info.height, info.stride,
                                   info.format);
    if (!result && pixels &&
        (!composer->sampled_client_target || (composer->frames + 1) % 600 == 0)) {
        sample_frame_pixels(composer, pixels, info.width, info.height, info.stride, info.format);
        composer->sampled_client_target = true;
    }
    if (locked) {
        int unlock_result = composer->gralloc->unlock(composer->gralloc, composer->target);
        if (!result)
            result = unlock_result;
    }
    if (result)
        LOG("PRESENT_FAILED rc=%d", result);
    else if (++composer->frames == 1 || composer->frames % 60 == 0)
        marker("WAYNE_HWC_PRESENT_OK frames=%u", composer->frames);

    pthread_mutex_unlock(&composer->mutex);
    return result ? HWC2_ERROR_NO_RESOURCES : HWC2_ERROR_NONE;
}
static int32_t layer_check(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    int good = valid_layer(c, l);
    pthread_mutex_unlock(&c->mutex);
    return good ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_LAYER;
}
static int32_t set_composition(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                               int32_t type)
{
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    struct composer *c = ctx(d);
    pthread_mutex_lock(&c->mutex);
    if (!valid_layer(c, l)) {
        pthread_mutex_unlock(&c->mutex);
        return HWC2_ERROR_BAD_LAYER;
    }
    c->layers[l - 1].type = type;
    c->validated = false;
    pthread_mutex_unlock(&c->mutex);
    return HWC2_ERROR_NONE;
}
static int32_t set_cursor(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, int32_t x,
                          int32_t y)
{
    (void)x;
    (void)y;
    return layer_check(d, display, l);
}
static int32_t set_blend(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, int32_t mode)
{
    (void)mode;
    return layer_check(d, display, l);
}
static int32_t set_layer_buffer(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                                buffer_handle_t buffer, int32_t fence)
{
    (void)buffer;
    if (fence >= 0)
        close(fence);
    return layer_check(d, display, l);
}
static int32_t set_layer_color(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                               hwc_color_t color)
{
    (void)color;
    return layer_check(d, display, l);
}
static int32_t set_dataspace(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                             int32_t dataspace)
{
    (void)dataspace;
    return layer_check(d, display, l);
}
static int32_t set_frame(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, hwc_rect_t frame)
{
    (void)frame;
    return layer_check(d, display, l);
}
static int32_t set_alpha(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, float alpha)
{
    (void)alpha;
    return layer_check(d, display, l);
}
static int32_t set_sideband(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                            const native_handle_t *stream)
{
    if (stream)
        return HWC2_ERROR_UNSUPPORTED;
    return layer_check(d, display, l);
}
static int32_t set_crop(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, hwc_frect_t crop)
{
    (void)crop;
    return layer_check(d, display, l);
}
static int32_t set_damage(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                          hwc_region_t damage)
{
    (void)damage;
    return layer_check(d, display, l);
}
static int32_t set_transform(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                             int32_t transform)
{
    (void)transform;
    return layer_check(d, display, l);
}
static int32_t set_visible(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l,
                           hwc_region_t visible)
{
    (void)visible;
    return layer_check(d, display, l);
}
static int32_t set_z(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, uint32_t order)
{
    (void)order;
    return layer_check(d, display, l);
}

static int32_t set_output(hwc2_device_t *d, hwc2_display_t display, buffer_handle_t buffer,
                          int32_t fence)
{
    (void)d;
    (void)display;
    (void)buffer;
    if (fence >= 0)
        close(fence);
    return HWC2_ERROR_BAD_DISPLAY;
}
static int composer_close(hw_device_t *device)
{
    struct composer *c = (struct composer *)device;
    pthread_mutex_lock(&c->mutex);
    c->stopping = true;
    pthread_mutex_unlock(&c->mutex);
    if (c->thread_started)
        pthread_join(c->thread, 0);
    release_target(c);
    if (c->target_fence >= 0)
        close(c->target_fence);
    wayne_drm_close(&c->drm);
    pthread_mutex_destroy(&c->mutex);
    free(c);
    return 0;
}
static int open_gralloc(struct composer *composer)
{
    const hw_module_t *module;
    int result = hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &module);
    if (result)
        return result;
    if (module->module_api_version < GRALLOC_MODULE_API_VERSION_0_1 ||
        module->module_api_version >= HARDWARE_MODULE_API_VERSION(1, 0))
        return -ENOSYS;
    const gralloc_module_t *gralloc = (const gralloc_module_t *)module;
    if (!gralloc->registerBuffer || !gralloc->unregisterBuffer || !gralloc->lock ||
        !gralloc->unlock)
        return -ENOSYS;
    composer->gralloc = gralloc;
    return 0;
}

/* Compile-time checks use the AOSP HWC2 signatures for every exported entry. */
static HWC2_PFN_ACCEPT_DISPLAY_CHANGES const abi_accept_changes __attribute__((unused)) =
    accept_changes;
static HWC2_PFN_CREATE_LAYER const abi_create_layer __attribute__((unused)) = create_layer;
static HWC2_PFN_CREATE_VIRTUAL_DISPLAY const abi_create_virtual __attribute__((unused)) =
    create_virtual;
static HWC2_PFN_DESTROY_LAYER const abi_destroy_layer __attribute__((unused)) = destroy_layer;
static HWC2_PFN_DESTROY_VIRTUAL_DISPLAY const abi_destroy_virtual __attribute__((unused)) =
    destroy_virtual;
static HWC2_PFN_DUMP const abi_dump __attribute__((unused)) = dump;
static HWC2_PFN_GET_ACTIVE_CONFIG const abi_active_config __attribute__((unused)) = active_config;
static HWC2_PFN_GET_CHANGED_COMPOSITION_TYPES const abi_changed_types __attribute__((unused)) =
    changed_types;
static HWC2_PFN_GET_CLIENT_TARGET_SUPPORT const abi_client_support __attribute__((unused)) =
    client_support;
static HWC2_PFN_GET_COLOR_MODES const abi_color_modes __attribute__((unused)) = color_modes;
static HWC2_PFN_GET_DISPLAY_ATTRIBUTE const abi_attribute __attribute__((unused)) = attribute;
static HWC2_PFN_GET_DISPLAY_CONFIGS const abi_get_configs __attribute__((unused)) = get_configs;
static HWC2_PFN_GET_DISPLAY_NAME const abi_display_name __attribute__((unused)) = display_name;
static HWC2_PFN_GET_DISPLAY_REQUESTS const abi_display_requests __attribute__((unused)) =
    display_requests;
static HWC2_PFN_GET_DISPLAY_TYPE const abi_display_type __attribute__((unused)) = display_type;
static HWC2_PFN_GET_DOZE_SUPPORT const abi_doze __attribute__((unused)) = doze;
static HWC2_PFN_GET_HDR_CAPABILITIES const abi_hdr __attribute__((unused)) = hdr;
static HWC2_PFN_GET_MAX_VIRTUAL_DISPLAY_COUNT const abi_virtual_count __attribute__((unused)) =
    virtual_count;
static HWC2_PFN_GET_RELEASE_FENCES const abi_release_fences __attribute__((unused)) =
    release_fences;
static HWC2_PFN_PRESENT_DISPLAY const abi_present __attribute__((unused)) = present;
static HWC2_PFN_REGISTER_CALLBACK const abi_register_callback __attribute__((unused)) =
    register_callback;
static HWC2_PFN_SET_ACTIVE_CONFIG const abi_set_config __attribute__((unused)) = set_config;
static HWC2_PFN_SET_CLIENT_TARGET const abi_set_target __attribute__((unused)) = set_target;
static HWC2_PFN_SET_COLOR_MODE const abi_set_color __attribute__((unused)) = set_color;
static HWC2_PFN_SET_COLOR_TRANSFORM const abi_color_transform __attribute__((unused)) =
    color_transform;
static HWC2_PFN_SET_CURSOR_POSITION const abi_set_cursor __attribute__((unused)) = set_cursor;
static HWC2_PFN_SET_LAYER_BLEND_MODE const abi_set_blend __attribute__((unused)) = set_blend;
static HWC2_PFN_SET_LAYER_BUFFER const abi_set_layer_buffer __attribute__((unused)) =
    set_layer_buffer;
static HWC2_PFN_SET_LAYER_COLOR const abi_set_layer_color __attribute__((unused)) = set_layer_color;
static HWC2_PFN_SET_LAYER_COMPOSITION_TYPE const abi_set_composition __attribute__((unused)) =
    set_composition;
static HWC2_PFN_SET_LAYER_DATASPACE const abi_set_dataspace __attribute__((unused)) = set_dataspace;
static HWC2_PFN_SET_LAYER_DISPLAY_FRAME const abi_set_frame __attribute__((unused)) = set_frame;
static HWC2_PFN_SET_LAYER_PLANE_ALPHA const abi_set_alpha __attribute__((unused)) = set_alpha;
static HWC2_PFN_SET_LAYER_SIDEBAND_STREAM const abi_set_sideband __attribute__((unused)) =
    set_sideband;
static HWC2_PFN_SET_LAYER_SOURCE_CROP const abi_set_crop __attribute__((unused)) = set_crop;
static HWC2_PFN_SET_LAYER_SURFACE_DAMAGE const abi_set_damage __attribute__((unused)) = set_damage;
static HWC2_PFN_SET_LAYER_TRANSFORM const abi_set_transform __attribute__((unused)) = set_transform;
static HWC2_PFN_SET_LAYER_VISIBLE_REGION const abi_set_visible __attribute__((unused)) =
    set_visible;
static HWC2_PFN_SET_LAYER_Z_ORDER const abi_set_z __attribute__((unused)) = set_z;
static HWC2_PFN_SET_OUTPUT_BUFFER const abi_set_output __attribute__((unused)) = set_output;
static HWC2_PFN_SET_POWER_MODE const abi_set_power __attribute__((unused)) = set_power;
static HWC2_PFN_SET_VSYNC_ENABLED const abi_set_vsync __attribute__((unused)) = set_vsync;
static HWC2_PFN_VALIDATE_DISPLAY const abi_validate __attribute__((unused)) = validate;
static int32_t connection_type(hwc2_device_t *device, hwc2_display_t display, uint32_t *out)
{
    (void)device;
    if (valid_display(display))
        return HWC2_ERROR_BAD_DISPLAY;
    if (!out)
        return HWC2_ERROR_BAD_PARAMETER;
    *out = HWC2_DISPLAY_CONNECTION_TYPE_INTERNAL;
    return HWC2_ERROR_NONE;
}
static HWC2_PFN_GET_DISPLAY_CONNECTION_TYPE const abi_connection_type __attribute__((unused)) =
    connection_type;

static hwc2_function_pointer_t function(hwc2_device_t *d, int32_t descriptor)
{
    (void)d;
    switch (descriptor) {
    case HWC2_FUNCTION_ACCEPT_DISPLAY_CHANGES:
        return (hwc2_function_pointer_t)accept_changes;
    case HWC2_FUNCTION_CREATE_LAYER:
        return (hwc2_function_pointer_t)create_layer;
    case HWC2_FUNCTION_CREATE_VIRTUAL_DISPLAY:
        return (hwc2_function_pointer_t)create_virtual;
    case HWC2_FUNCTION_DESTROY_LAYER:
        return (hwc2_function_pointer_t)destroy_layer;
    case HWC2_FUNCTION_DESTROY_VIRTUAL_DISPLAY:
        return (hwc2_function_pointer_t)destroy_virtual;
    case HWC2_FUNCTION_DUMP:
        return (hwc2_function_pointer_t)dump;
    case HWC2_FUNCTION_GET_ACTIVE_CONFIG:
        return (hwc2_function_pointer_t)active_config;
    case HWC2_FUNCTION_GET_CHANGED_COMPOSITION_TYPES:
        return (hwc2_function_pointer_t)changed_types;
    case HWC2_FUNCTION_GET_CLIENT_TARGET_SUPPORT:
        return (hwc2_function_pointer_t)client_support;
    case HWC2_FUNCTION_GET_COLOR_MODES:
        return (hwc2_function_pointer_t)color_modes;
    case HWC2_FUNCTION_GET_DISPLAY_CONNECTION_TYPE:
        return (hwc2_function_pointer_t)connection_type;
    case HWC2_FUNCTION_GET_DISPLAY_ATTRIBUTE:
        return (hwc2_function_pointer_t)attribute;
    case HWC2_FUNCTION_GET_DISPLAY_CONFIGS:
        return (hwc2_function_pointer_t)get_configs;
    case HWC2_FUNCTION_GET_DISPLAY_NAME:
        return (hwc2_function_pointer_t)display_name;
    case HWC2_FUNCTION_GET_DISPLAY_REQUESTS:
        return (hwc2_function_pointer_t)display_requests;
    case HWC2_FUNCTION_GET_DISPLAY_TYPE:
        return (hwc2_function_pointer_t)display_type;
    case HWC2_FUNCTION_GET_DOZE_SUPPORT:
        return (hwc2_function_pointer_t)doze;
    case HWC2_FUNCTION_GET_HDR_CAPABILITIES:
        return (hwc2_function_pointer_t)hdr;
    case HWC2_FUNCTION_GET_MAX_VIRTUAL_DISPLAY_COUNT:
        return (hwc2_function_pointer_t)virtual_count;
    case HWC2_FUNCTION_GET_RELEASE_FENCES:
        return (hwc2_function_pointer_t)release_fences;
    case HWC2_FUNCTION_PRESENT_DISPLAY:
        return (hwc2_function_pointer_t)present;
    case HWC2_FUNCTION_REGISTER_CALLBACK:
        return (hwc2_function_pointer_t)register_callback;
    case HWC2_FUNCTION_SET_ACTIVE_CONFIG:
        return (hwc2_function_pointer_t)set_config;
    case HWC2_FUNCTION_SET_CLIENT_TARGET:
        return (hwc2_function_pointer_t)set_target;
    case HWC2_FUNCTION_SET_COLOR_MODE:
        return (hwc2_function_pointer_t)set_color;
    case HWC2_FUNCTION_SET_COLOR_TRANSFORM:
        return (hwc2_function_pointer_t)color_transform;
    case HWC2_FUNCTION_SET_CURSOR_POSITION:
        return (hwc2_function_pointer_t)set_cursor;
    case HWC2_FUNCTION_SET_LAYER_BLEND_MODE:
        return (hwc2_function_pointer_t)set_blend;
    case HWC2_FUNCTION_SET_LAYER_BUFFER:
        return (hwc2_function_pointer_t)set_layer_buffer;
    case HWC2_FUNCTION_SET_LAYER_COLOR:
        return (hwc2_function_pointer_t)set_layer_color;
    case HWC2_FUNCTION_SET_LAYER_COMPOSITION_TYPE:
        return (hwc2_function_pointer_t)set_composition;
    case HWC2_FUNCTION_SET_LAYER_DATASPACE:
        return (hwc2_function_pointer_t)set_dataspace;
    case HWC2_FUNCTION_SET_LAYER_DISPLAY_FRAME:
        return (hwc2_function_pointer_t)set_frame;
    case HWC2_FUNCTION_SET_LAYER_PLANE_ALPHA:
        return (hwc2_function_pointer_t)set_alpha;
    case HWC2_FUNCTION_SET_LAYER_SIDEBAND_STREAM:
        return (hwc2_function_pointer_t)set_sideband;
    case HWC2_FUNCTION_SET_LAYER_SOURCE_CROP:
        return (hwc2_function_pointer_t)set_crop;
    case HWC2_FUNCTION_SET_LAYER_SURFACE_DAMAGE:
        return (hwc2_function_pointer_t)set_damage;
    case HWC2_FUNCTION_SET_LAYER_TRANSFORM:
        return (hwc2_function_pointer_t)set_transform;
    case HWC2_FUNCTION_SET_LAYER_VISIBLE_REGION:
        return (hwc2_function_pointer_t)set_visible;
    case HWC2_FUNCTION_SET_LAYER_Z_ORDER:
        return (hwc2_function_pointer_t)set_z;
    case HWC2_FUNCTION_SET_OUTPUT_BUFFER:
        return (hwc2_function_pointer_t)set_output;
    case HWC2_FUNCTION_SET_POWER_MODE:
        return (hwc2_function_pointer_t)set_power;
    case HWC2_FUNCTION_SET_VSYNC_ENABLED:
        return (hwc2_function_pointer_t)set_vsync;
    case HWC2_FUNCTION_VALIDATE_DISPLAY:
        return (hwc2_function_pointer_t)validate;
    default:
        return 0;
    }
}

static int composer_open(const hw_module_t *module, const char *name, hw_device_t **out)
{
    if (strcmp(name, HWC_HARDWARE_COMPOSER))
        return -EINVAL;
    struct composer *c = calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    c->target_fence = -1;
    c->drm.fd = -1;
    c->power = HWC2_POWER_MODE_ON;
    int rc = pthread_mutex_init(&c->mutex, 0);
    if (rc) {
        free(c);
        return -rc;
    }
    marker("WAYNE_HWC_OPEN stage=drm");
    rc = wayne_drm_open(&c->drm);
    if (rc)
        goto fail;
    marker("WAYNE_HWC_OPEN stage=gralloc");
    rc = open_gralloc(c);
    if (rc)
        goto fail;
    marker("WAYNE_HWC_OPEN stage=callbacks");
    c->base.common.tag = HARDWARE_DEVICE_TAG;
    c->base.common.version = HWC_DEVICE_API_VERSION_2_0;
    c->base.common.module = (hw_module_t *)module;
    c->base.common.close = composer_close;
    c->base.getCapabilities = capabilities;
    c->base.getFunction = function;
    rc = pthread_create(&c->thread, 0, vsync_loop, c);
    if (rc) {
        rc = -rc;
        goto fail;
    }
    c->thread_started = true;
    *out = &c->base.common;
    marker("WAYNE_NATIVE_HWC_READY standard DRM/KMS client composition");
    return 0;
fail:
    LOG("HWC_OPEN_FAILED rc=%d", rc);
    composer_close(&c->base.common);
    return rc;
}
static hw_module_methods_t module_methods = {.open = composer_open};
__attribute__((visibility("default"))) hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = HWC_MODULE_API_VERSION_0_1,
    .hal_api_version = HARDWARE_HAL_API_VERSION,
    .id = HWC_HARDWARE_MODULE_ID,
    .name = "Wayne Native DRM Composer",
    .author = "Wayne native Linux bring-up",
    .methods = &module_methods,
};
