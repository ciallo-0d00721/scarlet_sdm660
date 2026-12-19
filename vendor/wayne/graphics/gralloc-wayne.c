// SPDX-License-Identifier: MIT
#include "wayne-buffer.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct imported_buffer {
    struct imported_buffer *next;
    buffer_handle_t handle;
    size_t size;
    void *mapping;
    unsigned references;
    unsigned locks;
    uint64_t sync_flags;
};

static pthread_mutex_t imports_lock = PTHREAD_MUTEX_INITIALIZER;
static struct imported_buffer *imports;

static struct imported_buffer **find_import(buffer_handle_t handle)
{
    struct imported_buffer **slot = &imports;
    while (*slot && (*slot)->handle != handle)
        slot = &(*slot)->next;
    return slot;
}

static int import_buffer(const gralloc_module_t *module, buffer_handle_t handle)
{
    (void)module;
    struct wayne_buffer_info info;
    if (!wayne_buffer_info(handle, &info) ||
        lseek(handle->data[WAYNE_BUFFER_FD], 0, SEEK_END) < (off_t)info.size)
        return -EINVAL;

    pthread_mutex_lock(&imports_lock);
    struct imported_buffer **slot = find_import(handle);
    struct imported_buffer *buffer = *slot;
    if (!buffer) {
        buffer = calloc(1, sizeof(*buffer));
        if (!buffer) {
            pthread_mutex_unlock(&imports_lock);
            return -ENOMEM;
        }
        buffer->handle = handle;
        buffer->size = (size_t)info.size;
        *slot = buffer;
    }
    buffer->references++;
    pthread_mutex_unlock(&imports_lock);
    return 0;
}

static int release_buffer(const gralloc_module_t *module, buffer_handle_t handle)
{
    (void)module;
    pthread_mutex_lock(&imports_lock);
    struct imported_buffer **slot = find_import(handle);
    struct imported_buffer *buffer = *slot;
    if (!buffer || buffer->locks) {
        pthread_mutex_unlock(&imports_lock);
        return buffer ? -EBUSY : -EINVAL;
    }
    if (--buffer->references == 0) {
        *slot = buffer->next;
        if (buffer->mapping)
            munmap(buffer->mapping, buffer->size);
        free(buffer);
    }
    pthread_mutex_unlock(&imports_lock);
    return 0;
}

static int sync_buffer(buffer_handle_t handle, uint64_t flags)
{
    struct dma_buf_sync request = {.flags = flags};
    int result;
    do {
        result = ioctl(handle->data[WAYNE_BUFFER_FD], DMA_BUF_IOCTL_SYNC, &request);
    } while (result < 0 && errno == EINTR);
    return result < 0 ? -errno : 0;
}

static int lock_buffer(const gralloc_module_t *module, buffer_handle_t handle, int usage, int left,
                       int top, int width, int height, void **pixels)
{
    (void)module;
    struct wayne_buffer_info info;
    if (!pixels || !wayne_buffer_info(handle, &info) || left < 0 || top < 0 || width < 0 ||
        height < 0 || left > info.width || top > info.height || width > info.width - left ||
        height > info.height - top)
        return -EINVAL;

    uint64_t flags = 0;
    if (usage & GRALLOC_USAGE_SW_READ_MASK)
        flags |= DMA_BUF_SYNC_READ;
    if (usage & GRALLOC_USAGE_SW_WRITE_MASK)
        flags |= DMA_BUF_SYNC_WRITE;
    if (!flags)
        return -EINVAL;

    pthread_mutex_lock(&imports_lock);
    struct imported_buffer *buffer = *find_import(handle);
    int result = -EINVAL;
    if (!buffer)
        goto done;
    if (buffer->locks && ((flags | buffer->sync_flags) & DMA_BUF_SYNC_WRITE)) {
        result = -EBUSY;
        goto done;
    }
    if (!buffer->mapping) {
        void *address = mmap(NULL, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                             handle->data[WAYNE_BUFFER_FD], 0);
        if (address == MAP_FAILED) {
            result = -errno;
            goto done;
        }
        buffer->mapping = address;
    }
    result = buffer->locks ? 0 : sync_buffer(handle, DMA_BUF_SYNC_START | flags);
    if (!result) {
        buffer->locks++;
        buffer->sync_flags = flags;
        *pixels = buffer->mapping;
    }
done:
    pthread_mutex_unlock(&imports_lock);
    return result;
}

static int unlock_buffer(const gralloc_module_t *module, buffer_handle_t handle)
{
    (void)module;
    pthread_mutex_lock(&imports_lock);
    struct imported_buffer *buffer = *find_import(handle);
    int result = -EINVAL;
    if (buffer && buffer->locks) {
        buffer->locks--;
        result = buffer->locks ? 0 : sync_buffer(handle, DMA_BUF_SYNC_END | buffer->sync_flags);
    }
    pthread_mutex_unlock(&imports_lock);
    return result;
}

static int allocate_buffer(alloc_device_t *device, int width, int height, int format, int usage,
                           buffer_handle_t *result, int *stride_out)
{
    int bytes = wayne_pixel_bytes(format);
    if (!result || !stride_out || !bytes || width <= 0 || height <= 0 || width > INT_MAX - 63 ||
        (format == HAL_PIXEL_FORMAT_BLOB && height != 1) || (usage & GRALLOC_USAGE_PROTECTED))
        return -EINVAL;
    int stride = format == HAL_PIXEL_FORMAT_BLOB ? width : (width + 63) & ~63;
    uint64_t size = (uint64_t)stride * height * bytes;
    if (size > INT_MAX)
        return -EOVERFLOW;

    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap < 0)
        return -errno;
    struct dma_heap_allocation_data request = {.len = size, .fd_flags = O_RDWR | O_CLOEXEC};
    int status = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &request) < 0 ? -errno : 0;
    close(heap);
    if (status)
        return status;

    native_handle_t *handle = native_handle_create(1, WAYNE_BUFFER_FIELDS - 1);
    if (!handle) {
        close((int)request.fd);
        return -ENOMEM;
    }
    handle->data[WAYNE_BUFFER_FD] = (int)request.fd;
    handle->data[WAYNE_BUFFER_MAGIC] = WAYNE_BUFFER_ID;
    handle->data[WAYNE_BUFFER_WIDTH] = width;
    handle->data[WAYNE_BUFFER_HEIGHT] = height;
    handle->data[WAYNE_BUFFER_STRIDE] = stride;
    handle->data[WAYNE_BUFFER_FORMAT] = format;
    handle->data[WAYNE_BUFFER_SIZE] = (int)size;
    status = import_buffer((const gralloc_module_t *)device->common.module, handle);
    if (status) {
        native_handle_close(handle);
        native_handle_delete(handle);
        return status;
    }
    *result = handle;
    *stride_out = stride;
    return 0;
}

static int free_buffer(alloc_device_t *device, buffer_handle_t handle)
{
    int status = release_buffer((const gralloc_module_t *)device->common.module, handle);
    if (status)
        return status;
    native_handle_close(handle);
    native_handle_delete((native_handle_t *)handle);
    return 0;
}

static int close_device(hw_device_t *device)
{
    free(device);
    return 0;
}

static int open_device(const hw_module_t *module, const char *name, hw_device_t **result)
{
    if (strcmp(name, GRALLOC_HARDWARE_GPU0))
        return -EINVAL;
    alloc_device_t *device = calloc(1, sizeof(*device));
    if (!device)
        return -ENOMEM;
    device->common.tag = HARDWARE_DEVICE_TAG;
    device->common.module = (hw_module_t *)module;
    device->common.close = close_device;
    device->alloc = allocate_buffer;
    device->free = free_buffer;
    *result = &device->common;
    return 0;
}

static hw_module_methods_t methods = {.open = open_device};

__attribute__((visibility("default"))) gralloc_module_t HAL_MODULE_INFO_SYM = {
    .common =
        {
            .tag = HARDWARE_MODULE_TAG,
            .module_api_version = GRALLOC_MODULE_API_VERSION_0_1,
            .hal_api_version = HARDWARE_HAL_API_VERSION,
            .id = GRALLOC_HARDWARE_MODULE_ID,
            .name = "Wayne DMA-BUF graphics allocator",
            .author = "Wayne Linux bring-up",
            .methods = &methods,
        },
    .registerBuffer = import_buffer,
    .unregisterBuffer = release_buffer,
    .lock = lock_buffer,
    .unlock = unlock_buffer,
};
