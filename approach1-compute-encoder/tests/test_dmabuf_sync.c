/* A separate Vulkan device supplies a pending fence on a shared DMA-BUF. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "gpu_compute.h"

#ifdef __linux__
#include <errno.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#define TEST_SKIP 77

#if defined(DMA_BUF_IOCTL_IMPORT_SYNC_FILE) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
static int check_fence(gpu_context_t *gpu, VkDevice producer, VkQueue queue,
                       PFN_vkGetSemaphoreFdKHR get_fd, int format)
{
    gpu_image_t image;
    gpu_memory_t memory;
    assert(gpu_compute_create_image(gpu, 64, 64, format, &image, &memory) == 0);
    int dmabuf_fd = -1;
    assert(gpu_compute_export_nv12_dmabuf(gpu, memory, &dmabuf_fd) == 0);

    /* Submit actual GPU work on another device before exporting its binary
     * completion semaphore. The producer writes a private scratch buffer.
     * Attaching that fence to the DMA-BUF tests ordering, independent of the
     * separate pixel and layout round-trips in test_va_api. */
    const VkDeviceSize size = 16 * 1024 * 1024;
    VkBuffer buffer;
    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    assert(vkCreateBuffer(producer, &buffer_info, NULL, &buffer) == VK_SUCCESS);
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(producer, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties properties;
    vkGetPhysicalDeviceMemoryProperties(gpu->physical_device, &properties);
    uint32_t type = 0;
    for (; type < properties.memoryTypeCount; type++) {
        if ((requirements.memoryTypeBits & (1u << type)) &&
            (properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            break;
    }
    assert(type < properties.memoryTypeCount);
    VkDeviceMemory buffer_memory;
    VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size, .memoryTypeIndex = type,
    };
    assert(vkAllocateMemory(producer, &allocation, NULL, &buffer_memory) == VK_SUCCESS);
    assert(vkBindBufferMemory(producer, buffer, buffer_memory, 0) == VK_SUCCESS);
    VkCommandPool pool;
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = gpu->compute_queue_family,
    };
    assert(vkCreateCommandPool(producer, &pool_info, NULL, &pool) == VK_SUCCESS);
    VkCommandBuffer command;
    VkCommandBufferAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    assert(vkAllocateCommandBuffers(producer, &allocate, &command) == VK_SUCCESS);
    VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    assert(vkBeginCommandBuffer(command, &begin) == VK_SUCCESS);
    const VkMemoryBarrier transfer = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    for (uint32_t pass = 0; pass < 768; pass++) {
        vkCmdFillBuffer(command, buffer, 0, size, pass);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &transfer, 0, NULL, 0, NULL);
    }
    assert(vkEndCommandBuffer(command) == VK_SUCCESS);

    VkSemaphore completion;
    VkExportSemaphoreCreateInfo export = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkSemaphoreCreateInfo create = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &export,
    };
    assert(vkCreateSemaphore(producer, &create, NULL, &completion) == VK_SUCCESS);
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &command,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &completion,
    };
    assert(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
    VkSemaphoreGetFdInfoKHR get = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = completion,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    int sync_fd = -1;
    assert(get_fd(producer, &get, &sync_fd) == VK_SUCCESS);
    struct pollfd pending = { .fd = sync_fd, .events = POLLIN };
    int imported = -1;
    if (sync_fd >= 0 && poll(&pending, 1, 0) == 0) {
        struct dma_buf_import_sync_file write_fence = { .flags = DMA_BUF_SYNC_WRITE, .fd = sync_fd };
        imported = ioctl(dmabuf_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &write_fence);
        if (imported != 0)
            assert(errno == ENOTTY || errno == ENOSYS || errno == EOPNOTSUPP);
    }
    close(dmabuf_fd);

    int slot = gpu->current_buf;
    bool pending_after_submit = false;
    if (imported == 0) {
        int host_wait = gpu_compute_wait_for_image_ready_host(gpu, memory);
        if (poll(&pending, 1, 0) == 0)
            assert(host_wait == -1);
        assert(gpu_compute_wait_for_image_ready(gpu, memory) == 0);
        assert(gpu->has_pending_wait_semaphore);
        assert(gpu_compute_begin_picture(gpu, image) == 0);
        assert(gpu_compute_end_picture(gpu) == 0);
        assert(!gpu->has_pending_wait_semaphore);
        VkResult consumer = vkGetFenceStatus(gpu->device, gpu->fences[slot]);
        pending_after_submit = poll(&pending, 1, 0) == 0;
        if (pending_after_submit)
            assert(consumer == VK_NOT_READY);
    }

    assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
    if (sync_fd >= 0)
        close(sync_fd);
    if (imported == 0) {
        assert(vkWaitForFences(gpu->device, 1, &gpu->fences[slot], VK_TRUE,
                               2000000000) == VK_SUCCESS);
        assert(gpu_compute_wait_for_image_ready_host(gpu, memory) == 0);
        if (pending_after_submit)
            printf("[PASS] %s pending synthetic DMA-BUF fence and consumer completion checked\n",
                   format == GPU_IMAGE_P010 ? "P010" : "NV12");
    }

    vkDestroySemaphore(producer, completion, NULL);
    vkDestroyCommandPool(producer, pool, NULL);
    vkDestroyBuffer(producer, buffer, NULL);
    vkFreeMemory(producer, buffer_memory, NULL);
    gpu_compute_destroy_image(gpu, image, memory);
    return pending_after_submit ? 0 : TEST_SKIP;
}

static int check_cross_context(gpu_context_t *gpu)
{
    VkPhysicalDeviceExternalSemaphoreInfo handle = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkExternalSemaphoreProperties properties = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
    };
    vkGetPhysicalDeviceExternalSemaphoreProperties(gpu->physical_device, &handle, &properties);
    const VkExternalSemaphoreFeatureFlags required =
        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
    if ((properties.externalSemaphoreFeatures & required) != required)
        return TEST_SKIP;

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = gpu->compute_queue_family, .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const char *extension = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension,
    };
    VkDevice producer;
    assert(vkCreateDevice(gpu->physical_device, &device_info, NULL, &producer) == VK_SUCCESS);
    VkQueue queue;
    vkGetDeviceQueue(producer, gpu->compute_queue_family, 0, &queue);
    PFN_vkGetSemaphoreFdKHR get_fd =
        (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(producer, "vkGetSemaphoreFdKHR");
    assert(get_fd);

    int status = check_fence(gpu, producer, queue, get_fd, GPU_IMAGE_NV12);
    if (status == 0)
        status = check_fence(gpu, producer, queue, get_fd, GPU_IMAGE_P010);
    vkDestroyDevice(producer, NULL);
    return status;
}
#endif

int main(void)
{
    const gpu_memory_t unshared = {0};
    gpu_context_t gpu = {0};
    assert(gpu_compute_wait_for_image_ready(&gpu, unshared) == -1);
    assert(gpu_compute_wait_for_image_ready_host(&gpu, unshared) == -1);
    puts("[PASS] no explicit wait is queued without an external surface");
    assert(!gpu.has_pending_wait_semaphore);

#if defined(DMA_BUF_IOCTL_IMPORT_SYNC_FILE) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
    if (gpu_compute_init(&gpu) != 0) {
        puts("[SKIP] no usable Vulkan device");
        return TEST_SKIP;
    }
    int status = TEST_SKIP;
    if (gpu.get_memory_fd_khr && gpu.have_external_semaphore_fd) {
        assert(setenv("BC250_GPU_TIMEOUT_MS", "1", 1) == 0);
        status = check_cross_context(&gpu);
    }
    gpu_compute_terminate(&gpu);
    if (status == TEST_SKIP)
        puts("[SKIP] DMA-BUF sync-file sharing or an observable pending producer fence is unavailable");
    return status;
#else
    puts("[SKIP] build headers lack DMA-BUF sync-file ioctls");
    return TEST_SKIP;
#endif
}
