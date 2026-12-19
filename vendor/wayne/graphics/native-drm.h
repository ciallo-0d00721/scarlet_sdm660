/* SPDX-License-Identifier: MIT */
#ifndef WAYNE_NATIVE_DRM_H
#define WAYNE_NATIVE_DRM_H
#include <drm/drm_mode.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct wayne_drm {
    int fd;
    uint32_t connector, crtc, handle, fb, pitch;
    uint64_t size;
    void *map;
    bool active;
    struct drm_mode_modeinfo mode;
};
int wayne_drm_open(struct wayne_drm *drm);
int wayne_drm_present(struct wayne_drm *drm, const void *pixels, uint32_t width, uint32_t height,
                      uint32_t stride, int format);
void wayne_drm_close(struct wayne_drm *drm);
#endif
