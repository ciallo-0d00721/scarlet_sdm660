// SPDX-License-Identifier: MIT
/* Generic DRM/KMS dumb-buffer scanout, including native Linux simpledrm. */
#include "native-drm.h"
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef WAYNE_DRM_STANDALONE
#include <stdarg.h>
static void drm_log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    printf("WayneNativeDRM: ");
    vprintf(format, args);
    printf("\n");
    va_end(args);
}
#define LOG(...) drm_log(__VA_ARGS__)
#else
extern int __android_log_print(int, const char *, const char *, ...);
#define LOG(...) __android_log_print(4, "WayneNativeHWC", __VA_ARGS__)
#endif

static int set_crtc(struct wayne_drm *d)
{
    struct drm_mode_crtc c = {0};
    c.set_connectors_ptr = (uintptr_t)&d->connector;
    c.count_connectors = 1;
    c.crtc_id = d->crtc;
    c.fb_id = d->fb;
    c.mode_valid = 1;
    c.mode = d->mode;
    return ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &c);
}

void wayne_drm_close(struct wayne_drm *d)
{
    if (d->fd < 0)
        return;
    if (d->map && d->map != MAP_FAILED)
        munmap(d->map, (size_t)d->size);
    if (d->fb)
        ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &d->fb);
    if (d->handle) {
        struct drm_mode_destroy_dumb cmd = {.handle = d->handle};
        ioctl(d->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &cmd);
    }
    close(d->fd);
    memset(d, 0, sizeof(*d));
    d->fd = -1;
}

int wayne_drm_open(struct wayne_drm *d)
{
    struct drm_mode_card_res r = {0};
    uint32_t crtcs[16], connectors[32];
    struct drm_mode_create_dumb create = {0};
    struct drm_mode_map_dumb map = {0};
    struct drm_mode_fb_cmd2 fb = {0};
    int saved;
    const char *stage = "open card0";
    memset(d, 0, sizeof(*d));
    d->fd = -1;
    d->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (d->fd < 0) {
        saved = errno;
        LOG("DRM_OPEN_FAILED stage=%s uid=%u gid=%u: %s", stage, (unsigned)getuid(),
            (unsigned)getgid(), strerror(saved));
        return -saved;
    }
    stage = "resources count";
    if (ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &r) < 0)
        goto failed;
    if (!r.count_crtcs || r.count_crtcs > 16 || !r.count_connectors || r.count_connectors > 32) {
        errno = ENODEV;
        goto failed;
    }
    r.crtc_id_ptr = (uintptr_t)crtcs;
    r.connector_id_ptr = (uintptr_t)connectors;
    /* Count queries return capacities for all arrays; request only the two supplied. */
    r.count_fbs = 0;
    r.count_encoders = 0;
    stage = "resources arrays";
    if (ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &r) < 0)
        goto failed;
    if (r.count_crtcs > 16 || r.count_connectors > 32) {
        errno = EAGAIN;
        goto failed;
    }
    for (uint32_t n = 0; n < r.count_connectors && !d->connector; n++) {
        struct drm_mode_get_connector c = {.connector_id = connectors[n]};
        struct drm_mode_modeinfo modes[128];
        uint32_t encoders[32];
        if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0)
            continue;
        /* DRM_MODE_CONNECTED is 1 in the connector UAPI. */
        if (c.connection != 1 || !c.count_modes || c.count_modes > 128 || c.count_encoders > 32)
            continue;
        c.modes_ptr = (uintptr_t)modes;
        c.encoders_ptr = (uintptr_t)encoders;
        c.count_props = 0;
        if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0)
            continue;
        if (!c.count_modes || c.count_modes > 128 || c.count_encoders > 32)
            continue;
        uint32_t chosen_crtc = 0;
        for (uint32_t e = 0; e < c.count_encoders && !chosen_crtc; e++) {
            struct drm_mode_get_encoder encoder = {.encoder_id = encoders[e]};
            if (ioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &encoder) < 0)
                continue;
            for (uint32_t j = 0; j < r.count_crtcs; j++) {
                if (encoder.possible_crtcs & (1U << j)) {
                    chosen_crtc = crtcs[j];
                    break;
                }
            }
        }
        if (!chosen_crtc)
            continue;
        d->mode = modes[0];
        for (uint32_t m = 0; m < c.count_modes; m++)
            if (modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                d->mode = modes[m];
                break;
            }
        d->connector = c.connector_id;
        d->crtc = chosen_crtc;
    }
    if (!d->connector || !d->mode.hdisplay || !d->mode.vdisplay) {
        errno = ENODEV;
        goto failed;
    }
    create.width = d->mode.hdisplay;
    create.height = d->mode.vdisplay;
    create.bpp = 32;
    stage = "create dumb";
    if (ioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) < 0)
        goto failed;
    d->handle = create.handle;
    d->pitch = create.pitch;
    d->size = create.size;
    if (d->size > SIZE_MAX || d->pitch < create.width * 4U ||
        d->size < (uint64_t)d->pitch * create.height) {
        errno = EOVERFLOW;
        goto failed;
    }
    fb.width = create.width;
    fb.height = create.height;
    fb.pixel_format = DRM_FORMAT_XRGB8888;
    fb.handles[0] = d->handle;
    fb.pitches[0] = d->pitch;
    stage = "add framebuffer";
    if (ioctl(d->fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
        fb.pixel_format = DRM_FORMAT_ARGB8888;
        if (ioctl(d->fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0)
            goto failed;
    }
    d->fb = fb.fb_id;
    map.handle = d->handle;
    stage = "map dumb";
    if (ioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0)
        goto failed;
    stage = "mmap dumb";
    d->map = mmap(0, (size_t)d->size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, (off_t)map.offset);
    if (d->map == MAP_FAILED)
        goto failed;
    memset(d->map, 0, (size_t)d->size);
    if (ioctl(d->fd, DRM_IOCTL_SET_MASTER, 0) < 0)
        LOG("SET_MASTER: %s", strerror(errno));
    LOG("DRM_READY connector=%u crtc=%u %ux%u pitch=%u", d->connector, d->crtc, create.width,
        create.height, d->pitch);
    return 0;
failed:
    saved = errno;
    LOG("DRM_OPEN_FAILED stage=%s: %s", stage, strerror(saved));
    wayne_drm_close(d);
    return -saved;
}

int wayne_drm_present(struct wayne_drm *d, const void *pixels, uint32_t width, uint32_t height,
                      uint32_t stride, int format)
{
    if (d->fd < 0 || !d->map)
        return -ENODEV;
    if (pixels) {
        if (width != d->mode.hdisplay || height != d->mode.vdisplay || stride < width ||
            stride > 65536)
            return -EINVAL;
        /* Android RGBA8888=1, RGBX8888=2, BGRA8888=5. */
        if (format != 1 && format != 2 && format != 5)
            return -EINVAL;
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t *src = (const uint8_t *)pixels + (size_t)y * stride * 4U;
            uint8_t *dst = (uint8_t *)d->map + (size_t)y * d->pitch;
            for (uint32_t x = 0; x < width; x++) {
                dst[4 * x] = src[4 * x + (format == 5 ? 0 : 2)];
                dst[4 * x + 1] = src[4 * x + 1];
                dst[4 * x + 2] = src[4 * x + (format == 5 ? 2 : 0)];
                dst[4 * x + 3] = 255;
            }
        }
    }
    if (!d->active) {
        if (set_crtc(d) < 0)
            return -errno;
        d->active = true;
    }
    struct drm_mode_fb_dirty_cmd dirty = {.fb_id = d->fb};
    if (ioctl(d->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) < 0) {
        /* Drivers without dirtyfb still support the legacy KMS commit. */
        if (set_crtc(d) < 0)
            return -errno;
    }
    return 0;
}
