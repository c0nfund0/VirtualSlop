/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * whp_gpu_map - can the hypervisor map memory from the host's Vulkan
 * driver into a guest? The experiment of docs/WIN3D_STUDY.md ("the
 * deciding unknown"), written up with its results table in
 * docs/WHP_GPU_MAP.md.
 *
 * Venus (virtio-gpu Vulkan) gives the guest host-visible GPU memory as a
 * blob in the device's host-visible memory region. That needs the pointer
 * vkMapMemory returns mapped into guest physical memory: a KVM memslot on
 * Linux, WHvMapGpaRange (or WHvMapGpaRange2) on Windows. For every
 * HOST_VISIBLE memory type of the chosen GPU this program
 *   1. allocates 2 MB, maps it with vkMapMemory (on Windows also once more
 *      as an exportable allocation, VK_KHR_external_memory_win32, and tries
 *      MapViewOfFile on the exported handle),
 *   2. maps the pointer into a one-vCPU partition with 64 KB of RAM
 *      (WHvMapGpaRange; on Windows also WHvMapGpaRange2 with this
 *      process's own handle),
 *   3. runs a tiny 32-bit guest (whp_gpu_map_guest.S) that reads what the
 *      host CPU wrote, writes a pattern, reads again what the CPU and the
 *      GPU (vkCmdCopyBuffer) wrote, and times 1 MB of writes and reads,
 *   4. checks every direction: guest <- CPU, CPU <- guest, GPU <- guest,
 *      guest <- GPU,
 *   5. allocates and touches device-local memory beyond the GPU's own
 *      memory (-pressure), so the driver has to page, and runs 3-4 again.
 * VirtualAlloc'd memory (mmap on Linux) runs the same way as the control.
 *
 * Only this process is touched: its own partition, its own memory,
 * GetCurrentProcess() for WHvMapGpaRange2. Everything is unmapped from the
 * guest before it is freed, the partition deleted at the end.
 * vulkan-1.dll and WinHvPlatform.dll are loaded from System32 only, at run
 * time, so the program starts (and says what is missing) without either.
 *
 * Build (one file, no dependencies; x64 only):
 *   make probe-gpu-map
 * or by hand:
 *   x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -static -o build/whp_gpu_map.exe tools/probe/whp_gpu_map.c
 *   cc -O2 -Wall -Wextra -o build/whp_gpu_map tools/probe/whp_gpu_map.c -ldl   (Linux: KVM)
 * The Vulkan declarations below are a minimal copy; with
 *   -DWGM_VK_HEADER='"vulkan_core.h"' -I<dir of vulkan_core.h>
 * their layout is checked against the real header at compile time.
 *
 * Run:  whp_gpu_map.exe -o result.txt   (docs/WHP_GPU_MAP.md)
 */
#ifdef _WIN32
#define __USE_MINGW_ANSI_STDIO 1   /* %llu in printf */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhvplatform.h>
#include <io.h>
#include <sys/stat.h>
#else
#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/kvm.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#endif
#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define FMT_PRINTF gnu_printf
#else
#define FMT_PRINTF printf
#endif
_Static_assert(sizeof(void *) == 8, "x64 only: Vulkan handles are pointers here");

/* ------------------------------------------------------------ output */
static FILE *g_file;   /* -o FILE, or NULL */

static void out(const char *fmt, ...) __attribute__((format(FMT_PRINTF, 1, 2)));
static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (g_file) {
        va_start(ap, fmt);
        vfprintf(g_file, fmt, ap);
        va_end(ap);
    }
    fflush(stdout);
}

/* Text from the driver (device names) printed as plain ASCII only. */
static void ascii_copy(char *d, size_t n, const char *s)
{
    size_t i = 0;
    for (; i + 1 < n && s[i]; i++)
        d[i] = (s[i] >= 0x20 && s[i] < 0x7F) ? s[i] : '?';
    d[i] = 0;
}

/* ------------------------------------------------------------ the guest */
/* tools/probe/whp_gpu_map_guest.S, assembled (its header says how). */
static const uint8_t GUEST_CODE[] = {
    0xfc, 0x89, 0xf3, 0x66, 0xba, 0x10, 0x05, 0xbf, 0x00, 0x20, 0x00, 0x00,
    0xb9, 0x00, 0x04, 0x00, 0x00, 0xf3, 0xa5, 0x8d, 0xbb, 0x00, 0x10, 0x00,
    0x00, 0x31, 0xc9, 0x8d, 0x81, 0x00, 0x00, 0x00, 0x5a, 0x89, 0x04, 0x8f,
    0x41, 0x81, 0xf9, 0x00, 0x04, 0x00, 0x00, 0x72, 0xee, 0xb0, 0x01, 0xee,
    0x89, 0xde, 0xbf, 0x00, 0x30, 0x00, 0x00, 0xb9, 0x00, 0x04, 0x00, 0x00,
    0xf3, 0xa5, 0xb0, 0x02, 0xee, 0xb4, 0x03, 0x8d, 0xbb, 0x00, 0x00, 0x10,
    0x00, 0x89, 0xc5, 0xb8, 0xf0, 0xe1, 0xd2, 0xc3, 0xb9, 0x00, 0x00, 0x04,
    0x00, 0xf3, 0xab, 0x89, 0xe8, 0x88, 0xe0, 0xee, 0xfe, 0xc4, 0x80, 0xfc,
    0x05, 0x72, 0xe0, 0xbf, 0x00, 0x40, 0x00, 0x00, 0x8d, 0xb3, 0x00, 0x00,
    0x10, 0x00, 0xb9, 0x00, 0x00, 0x04, 0x00, 0x31, 0xed, 0x03, 0x2e, 0x83,
    0xc6, 0x04, 0x49, 0x75, 0xf8, 0x89, 0x2f, 0x83, 0xc7, 0x04, 0x88, 0xe0,
    0xee, 0xfe, 0xc4, 0x80, 0xfc, 0x07, 0x72, 0xdc, 0x88, 0xe0, 0xee, 0xf4,
    0xeb, 0xfd
};
#define G_RAM_SIZE   0x10000u      /* guest RAM at GPA 0 */
#define G_CODE       0x1000u
#define G_COPY1      0x2000u       /* phase 1's copy of region[0,4K) */
#define G_COPY2      0x3000u       /* phase 2's copy of region[0,4K) */
#define G_SUMS       0x4000u       /* phase 5 and 6 read sums */
#define G_PORT       0x510u
#define REGION_SIZE  0x200000u     /* each probe region: 2 MB */
#define REGION_GPA0  0x10000000ull /* first region; one every 4 MB */
#define REGION_STEP  0x400000ull
#define BULK_OFF     0x100000u     /* the 1 MB timed area */
#define BULK_VALUE   0xC3D2E1F0u
#define RUN_TIMEOUT_S 20

/* ------------------------------------------------------------ clock */
static double now_s(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
#endif
}

/* ------------------------------------------------------------ Vulkan (minimal) */
/* Only what this program calls, written from the Vulkan 1.1 headers; the
 * layouts are checked against the real header with -DWGM_VK_HEADER. */
typedef void *PVk;           /* every handle: x64 only */
typedef uint64_t PVkSize;
typedef int32_t PVkResult;
#define PVK_STYPE_APPLICATION_INFO          0
#define PVK_STYPE_INSTANCE_CREATE_INFO      1
#define PVK_STYPE_DEVICE_QUEUE_CREATE_INFO  2
#define PVK_STYPE_DEVICE_CREATE_INFO        3
#define PVK_STYPE_SUBMIT_INFO               4
#define PVK_STYPE_MEMORY_ALLOCATE_INFO      5
#define PVK_STYPE_MAPPED_MEMORY_RANGE       6
#define PVK_STYPE_FENCE_CREATE_INFO         8
#define PVK_STYPE_BUFFER_CREATE_INFO        12
#define PVK_STYPE_COMMAND_POOL_CREATE_INFO  39
#define PVK_STYPE_COMMAND_BUFFER_ALLOCATE_INFO 40
#define PVK_STYPE_COMMAND_BUFFER_BEGIN_INFO 42
#define PVK_STYPE_MEMORY_BARRIER            46
#define PVK_STYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO 1000072000
#define PVK_STYPE_EXPORT_MEMORY_ALLOCATE_INFO 1000072002
#define PVK_STYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR 1000073003
#define PVK_MEM_DEVICE_LOCAL   0x1u
#define PVK_MEM_HOST_VISIBLE   0x2u
#define PVK_MEM_HOST_COHERENT  0x4u
#define PVK_MEM_HOST_CACHED    0x8u
#define PVK_MEM_LAZILY         0x10u
#define PVK_MEM_PROTECTED      0x20u
#define PVK_HEAP_DEVICE_LOCAL  0x1u
#define PVK_HANDLE_OPAQUE_WIN32 0x2u
#define PVK_BUF_TRANSFER_SRC   0x1u
#define PVK_BUF_TRANSFER_DST   0x2u
#define PVK_STAGE_TRANSFER     0x1000u
#define PVK_STAGE_HOST         0x4000u
#define PVK_ACCESS_TRANSFER_WRITE 0x1000u
#define PVK_ACCESS_HOST_READ   0x2000u
#define PVK_POOL_RESET_CMDBUF  0x2u
#define PVK_CMDBUF_ONE_TIME    0x1u
#define PVK_DEV_INTEGRATED     1
#define PVK_DEV_DISCRETE       2
#define PVK_API_1_1            ((1u << 22) | (1u << 12))
#define PVK_MAX_TYPES 32
#define PVK_MAX_HEAPS 16

struct pvk_app_info { int32_t sType; const void *pNext; const char *pApplicationName; uint32_t applicationVersion;
                      const char *pEngineName; uint32_t engineVersion; uint32_t apiVersion; };
struct pvk_instance_ci { int32_t sType; const void *pNext; uint32_t flags; const struct pvk_app_info *pApplicationInfo;
                         uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
                         uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames; };
/* VkPhysicalDeviceProperties: the fields used, then room for the rest
 * (limits, sparse properties). */
struct pvk_phys_props { uint32_t apiVersion, driverVersion, vendorID, deviceID; int32_t deviceType;
                        char deviceName[256]; uint8_t pipelineCacheUUID[16]; uint8_t rest[2048]; };
struct pvk_mem_type { uint32_t propertyFlags, heapIndex; };
struct pvk_mem_heap { PVkSize size; uint32_t flags; };
struct pvk_mem_props { uint32_t memoryTypeCount; struct pvk_mem_type memoryTypes[PVK_MAX_TYPES];
                       uint32_t memoryHeapCount; struct pvk_mem_heap memoryHeaps[PVK_MAX_HEAPS]; };
struct pvk_queue_family { uint32_t queueFlags, queueCount, timestampValidBits; uint32_t granularity[3]; };
struct pvk_queue_ci { int32_t sType; const void *pNext; uint32_t flags, queueFamilyIndex, queueCount; const float *pQueuePriorities; };
struct pvk_device_ci { int32_t sType; const void *pNext; uint32_t flags; uint32_t queueCreateInfoCount;
                       const struct pvk_queue_ci *pQueueCreateInfos; uint32_t enabledLayerCount;
                       const char *const *ppEnabledLayerNames; uint32_t enabledExtensionCount;
                       const char *const *ppEnabledExtensionNames; const void *pEnabledFeatures; };
struct pvk_ext_props { char extensionName[256]; uint32_t specVersion; };
struct pvk_mem_alloc { int32_t sType; const void *pNext; PVkSize allocationSize; uint32_t memoryTypeIndex; };
struct pvk_mapped_range { int32_t sType; const void *pNext; PVk memory; PVkSize offset, size; };
struct pvk_export_alloc { int32_t sType; const void *pNext; uint32_t handleTypes; };
struct pvk_get_win32 { int32_t sType; const void *pNext; PVk memory; uint32_t handleType; };
struct pvk_ext_buffer_ci { int32_t sType; const void *pNext; uint32_t handleTypes; };
struct pvk_buffer_ci { int32_t sType; const void *pNext; uint32_t flags; PVkSize size; uint32_t usage;
                       int32_t sharingMode; uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; };
struct pvk_mem_req { PVkSize size, alignment; uint32_t memoryTypeBits; };
struct pvk_pool_ci { int32_t sType; const void *pNext; uint32_t flags, queueFamilyIndex; };
struct pvk_cmdbuf_ai { int32_t sType; const void *pNext; PVk commandPool; int32_t level; uint32_t commandBufferCount; };
struct pvk_cmdbuf_bi { int32_t sType; const void *pNext; uint32_t flags; const void *pInheritanceInfo; };
struct pvk_submit { int32_t sType; const void *pNext; uint32_t waitSemaphoreCount; const PVk *pWaitSemaphores;
                    const uint32_t *pWaitDstStageMask; uint32_t commandBufferCount; const PVk *pCommandBuffers;
                    uint32_t signalSemaphoreCount; const PVk *pSignalSemaphores; };
struct pvk_copy { PVkSize srcOffset, dstOffset, size; };
struct pvk_fence_ci { int32_t sType; const void *pNext; uint32_t flags; };
struct pvk_mem_barrier { int32_t sType; const void *pNext; uint32_t srcAccessMask, dstAccessMask; };

#ifdef WGM_VK_HEADER
#include WGM_VK_HEADER
#define SAME(mine, real, f) _Static_assert(offsetof(struct mine, f) == offsetof(real, f), #mine "." #f)
#define SIZE(mine, real) _Static_assert(sizeof(struct mine) == sizeof(real), #mine " size")
SIZE(pvk_app_info, VkApplicationInfo); SAME(pvk_app_info, VkApplicationInfo, apiVersion);
SAME(pvk_app_info, VkApplicationInfo, pEngineName);
SIZE(pvk_instance_ci, VkInstanceCreateInfo); SAME(pvk_instance_ci, VkInstanceCreateInfo, pApplicationInfo);
SAME(pvk_instance_ci, VkInstanceCreateInfo, ppEnabledExtensionNames);
_Static_assert(sizeof(struct pvk_phys_props) >= sizeof(VkPhysicalDeviceProperties), "props room");
SAME(pvk_phys_props, VkPhysicalDeviceProperties, deviceType); SAME(pvk_phys_props, VkPhysicalDeviceProperties, deviceName);
SAME(pvk_phys_props, VkPhysicalDeviceProperties, driverVersion);
SIZE(pvk_mem_props, VkPhysicalDeviceMemoryProperties); SAME(pvk_mem_props, VkPhysicalDeviceMemoryProperties, memoryHeaps);
SAME(pvk_mem_props, VkPhysicalDeviceMemoryProperties, memoryHeapCount);
SIZE(pvk_mem_heap, VkMemoryHeap); SIZE(pvk_mem_type, VkMemoryType);
SIZE(pvk_queue_family, VkQueueFamilyProperties);
SIZE(pvk_queue_ci, VkDeviceQueueCreateInfo); SAME(pvk_queue_ci, VkDeviceQueueCreateInfo, pQueuePriorities);
SIZE(pvk_device_ci, VkDeviceCreateInfo); SAME(pvk_device_ci, VkDeviceCreateInfo, pQueueCreateInfos);
SAME(pvk_device_ci, VkDeviceCreateInfo, ppEnabledExtensionNames); SAME(pvk_device_ci, VkDeviceCreateInfo, pEnabledFeatures);
SIZE(pvk_ext_props, VkExtensionProperties);
SIZE(pvk_mem_alloc, VkMemoryAllocateInfo); SAME(pvk_mem_alloc, VkMemoryAllocateInfo, memoryTypeIndex);
SIZE(pvk_mapped_range, VkMappedMemoryRange); SAME(pvk_mapped_range, VkMappedMemoryRange, size);
SIZE(pvk_export_alloc, VkExportMemoryAllocateInfo);
SIZE(pvk_ext_buffer_ci, VkExternalMemoryBufferCreateInfo);
/* VkMemoryGetWin32HandleInfoKHR (vulkan_win32.h) has the layout of
 * VkMemoryGetFdInfoKHR: sType, pNext, memory, handleType. */
SIZE(pvk_get_win32, VkMemoryGetFdInfoKHR); SAME(pvk_get_win32, VkMemoryGetFdInfoKHR, handleType);
SIZE(pvk_buffer_ci, VkBufferCreateInfo); SAME(pvk_buffer_ci, VkBufferCreateInfo, sharingMode);
SAME(pvk_buffer_ci, VkBufferCreateInfo, pQueueFamilyIndices);
SIZE(pvk_mem_req, VkMemoryRequirements);
SIZE(pvk_pool_ci, VkCommandPoolCreateInfo); SIZE(pvk_cmdbuf_ai, VkCommandBufferAllocateInfo);
SAME(pvk_cmdbuf_ai, VkCommandBufferAllocateInfo, commandBufferCount);
SIZE(pvk_cmdbuf_bi, VkCommandBufferBeginInfo);
SIZE(pvk_submit, VkSubmitInfo); SAME(pvk_submit, VkSubmitInfo, pCommandBuffers); SAME(pvk_submit, VkSubmitInfo, pSignalSemaphores);
SIZE(pvk_copy, VkBufferCopy); SIZE(pvk_fence_ci, VkFenceCreateInfo); SIZE(pvk_mem_barrier, VkMemoryBarrier);
#define SAMEV(a, b) _Static_assert((long long)(a) == (long long)(b), #a)
SAMEV(PVK_STYPE_APPLICATION_INFO, VK_STRUCTURE_TYPE_APPLICATION_INFO);
SAMEV(PVK_STYPE_INSTANCE_CREATE_INFO, VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
SAMEV(PVK_STYPE_DEVICE_QUEUE_CREATE_INFO, VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
SAMEV(PVK_STYPE_DEVICE_CREATE_INFO, VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
SAMEV(PVK_STYPE_SUBMIT_INFO, VK_STRUCTURE_TYPE_SUBMIT_INFO);
SAMEV(PVK_STYPE_MEMORY_ALLOCATE_INFO, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
SAMEV(PVK_STYPE_MAPPED_MEMORY_RANGE, VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
SAMEV(PVK_STYPE_FENCE_CREATE_INFO, VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
SAMEV(PVK_STYPE_BUFFER_CREATE_INFO, VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
SAMEV(PVK_STYPE_COMMAND_POOL_CREATE_INFO, VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
SAMEV(PVK_STYPE_COMMAND_BUFFER_ALLOCATE_INFO, VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
SAMEV(PVK_STYPE_COMMAND_BUFFER_BEGIN_INFO, VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
SAMEV(PVK_STYPE_MEMORY_BARRIER, VK_STRUCTURE_TYPE_MEMORY_BARRIER);
SAMEV(PVK_STYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
SAMEV(PVK_STYPE_EXPORT_MEMORY_ALLOCATE_INFO, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
SAMEV(PVK_STYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR);
SAMEV(PVK_MEM_DEVICE_LOCAL, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
SAMEV(PVK_MEM_HOST_VISIBLE, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
SAMEV(PVK_MEM_HOST_COHERENT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
SAMEV(PVK_MEM_HOST_CACHED, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
SAMEV(PVK_MEM_LAZILY, VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
SAMEV(PVK_MEM_PROTECTED, VK_MEMORY_PROPERTY_PROTECTED_BIT);
SAMEV(PVK_HEAP_DEVICE_LOCAL, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
SAMEV(PVK_HANDLE_OPAQUE_WIN32, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT);
SAMEV(PVK_BUF_TRANSFER_SRC, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
SAMEV(PVK_BUF_TRANSFER_DST, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
SAMEV(PVK_STAGE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT);
SAMEV(PVK_STAGE_HOST, VK_PIPELINE_STAGE_HOST_BIT);
SAMEV(PVK_ACCESS_TRANSFER_WRITE, VK_ACCESS_TRANSFER_WRITE_BIT);
SAMEV(PVK_ACCESS_HOST_READ, VK_ACCESS_HOST_READ_BIT);
SAMEV(PVK_POOL_RESET_CMDBUF, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);
SAMEV(PVK_CMDBUF_ONE_TIME, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
SAMEV(PVK_DEV_INTEGRATED, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
SAMEV(PVK_DEV_DISCRETE, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
SAMEV(PVK_API_1_1, VK_API_VERSION_1_1);
SAMEV(PVK_MAX_TYPES, VK_MAX_MEMORY_TYPES); SAMEV(PVK_MAX_HEAPS, VK_MAX_MEMORY_HEAPS);
#endif

typedef void (*PFN_void)(void);
static struct {
    PFN_void (*GetInstanceProcAddr)(PVk, const char *);
    PVkResult (*CreateInstance)(const struct pvk_instance_ci *, const void *, PVk *);
    void (*DestroyInstance)(PVk, const void *);
    PVkResult (*EnumeratePhysicalDevices)(PVk, uint32_t *, PVk *);
    void (*GetPhysicalDeviceProperties)(PVk, struct pvk_phys_props *);
    void (*GetPhysicalDeviceMemoryProperties)(PVk, struct pvk_mem_props *);
    void (*GetPhysicalDeviceQueueFamilyProperties)(PVk, uint32_t *, struct pvk_queue_family *);
    PVkResult (*EnumerateDeviceExtensionProperties)(PVk, const char *, uint32_t *, struct pvk_ext_props *);
    PVkResult (*CreateDevice)(PVk, const struct pvk_device_ci *, const void *, PVk *);
    PFN_void (*GetDeviceProcAddr)(PVk, const char *);
    void (*DestroyDevice)(PVk, const void *);
    void (*GetDeviceQueue)(PVk, uint32_t, uint32_t, PVk *);
    PVkResult (*AllocateMemory)(PVk, const struct pvk_mem_alloc *, const void *, PVk *);
    void (*FreeMemory)(PVk, PVk, const void *);
    PVkResult (*MapMemory)(PVk, PVk, PVkSize, PVkSize, uint32_t, void **);
    void (*UnmapMemory)(PVk, PVk);
    PVkResult (*FlushMappedMemoryRanges)(PVk, uint32_t, const struct pvk_mapped_range *);
    PVkResult (*InvalidateMappedMemoryRanges)(PVk, uint32_t, const struct pvk_mapped_range *);
    PVkResult (*CreateBuffer)(PVk, const struct pvk_buffer_ci *, const void *, PVk *);
    void (*DestroyBuffer)(PVk, PVk, const void *);
    void (*GetBufferMemoryRequirements)(PVk, PVk, struct pvk_mem_req *);
    PVkResult (*BindBufferMemory)(PVk, PVk, PVk, PVkSize);
    PVkResult (*CreateCommandPool)(PVk, const struct pvk_pool_ci *, const void *, PVk *);
    void (*DestroyCommandPool)(PVk, PVk, const void *);
    PVkResult (*AllocateCommandBuffers)(PVk, const struct pvk_cmdbuf_ai *, PVk *);
    PVkResult (*BeginCommandBuffer)(PVk, const struct pvk_cmdbuf_bi *);
    PVkResult (*EndCommandBuffer)(PVk);
    PVkResult (*ResetCommandBuffer)(PVk, uint32_t);
    void (*CmdCopyBuffer)(PVk, PVk, PVk, uint32_t, const struct pvk_copy *);
    void (*CmdFillBuffer)(PVk, PVk, PVkSize, PVkSize, uint32_t);
    void (*CmdPipelineBarrier)(PVk, uint32_t, uint32_t, uint32_t, uint32_t, const struct pvk_mem_barrier *,
                               uint32_t, const void *, uint32_t, const void *);
    PVkResult (*QueueSubmit)(PVk, uint32_t, const struct pvk_submit *, PVk);
    PVkResult (*CreateFence)(PVk, const struct pvk_fence_ci *, const void *, PVk *);
    void (*DestroyFence)(PVk, PVk, const void *);
    PVkResult (*WaitForFences)(PVk, uint32_t, const PVk *, uint32_t, uint64_t);
    PVkResult (*ResetFences)(PVk, uint32_t, const PVk *);
    PVkResult (*DeviceWaitIdle)(PVk);
    PVkResult (*GetMemoryWin32HandleKHR)(PVk, const struct pvk_get_win32 *, void **);   /* optional */
} vk;

static struct {
    void *lib;
    PVk inst, phys, dev, queue, pool, cmd, fence;
    uint32_t qfam;
    struct pvk_phys_props props;
    struct pvk_mem_props mem;
    int has_win32_ext;
    /* the staging buffer: 64 KB of HOST_VISIBLE|HOST_COHERENT memory the
     * GPU copies to and from */
    PVk st_mem, st_buf;
    uint32_t *st_ptr;
    int gpu_ok;   /* queue, pool, fence and staging buffer ready */
} V;

static const char *vk_err(PVkResult r)
{
    switch (r) {
    case 0: return "VK_SUCCESS";
    case 2: return "VK_TIMEOUT";
    case -1: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case -2: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case -3: return "VK_ERROR_INITIALIZATION_FAILED";
    case -4: return "VK_ERROR_DEVICE_LOST";
    case -5: return "VK_ERROR_MEMORY_MAP_FAILED";
    case -7: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case -9: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case -13: return "VK_ERROR_UNKNOWN";
    case -1000072003: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
    default: return "VkResult";
    }
}

static PFN_void lib_sym(void *lib, const char *name)
{
    PFN_void f;
#ifdef _WIN32
    FARPROC p = GetProcAddress((HMODULE)lib, name);
#else
    void *p = dlsym(lib, name);
#endif
    memcpy(&f, &p, sizeof f);
    return f;
}

/* Function pointers from the loader, stored without a cast between
 * function types. */
static int set_fn(void *slot, PFN_void f)
{
    memcpy(slot, &f, sizeof f);
    return f != NULL;
}
#define IPROC(n) set_fn(&vk.n, vk.GetInstanceProcAddr(V.inst, "vk" #n))
#define DPROC(n) set_fn(&vk.n, vk.GetDeviceProcAddr(V.dev, "vk" #n))

static void flags_str(char *b, size_t n, uint32_t f)
{
    snprintf(b, n, "%s%s%s%s%s%s", f & PVK_MEM_DEVICE_LOCAL ? "DEVICE_LOCAL " : "",
             f & PVK_MEM_HOST_VISIBLE ? "HOST_VISIBLE " : "", f & PVK_MEM_HOST_COHERENT ? "HOST_COHERENT " : "",
             f & PVK_MEM_HOST_CACHED ? "HOST_CACHED " : "", f & PVK_MEM_LAZILY ? "LAZILY " : "",
             f & PVK_MEM_PROTECTED ? "PROTECTED " : "");
    if (!f) snprintf(b, n, "(none)");
}

/* Short name for the table: DL+HV+HC+CA. */
static void flags_short(char *b, size_t n, uint32_t f)
{
    snprintf(b, n, "%s%s%s%s", f & PVK_MEM_DEVICE_LOCAL ? "DL+" : "", f & PVK_MEM_HOST_VISIBLE ? "HV" : "",
             f & PVK_MEM_HOST_COHERENT ? "+HC" : "", f & PVK_MEM_HOST_CACHED ? "+CA" : "");
}

static void print_driver_version(uint32_t vendor, uint32_t v)
{
    if (vendor == 0x10DE)   /* NVIDIA: 10.8.8.6 bits */
        out("%u.%u", v >> 22, (v >> 14) & 0xFF);
    else if (vendor == 0x8086)   /* Intel on Windows: 18.14 */
        out("%u.%u", v >> 14, v & 0x3FFF);
    else
        out("%u.%u.%u", v >> 22, (v >> 12) & 0x3FF, v & 0xFFF);
    out(" (raw 0x%08X)", v);
}

/* Instance, physical device (-gpu N, else the first discrete GPU, else
 * the first), device with one queue. 0 on success. */
static int vk_init(int want_gpu)
{
#ifdef _WIN32
    V.lib = LoadLibraryExA("vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!V.lib) { out("Vulkan: vulkan-1.dll not found in System32 (error %lu)\n", GetLastError()); return -1; }
#else
    V.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!V.lib) { out("Vulkan: libvulkan.so.1 not found (%s)\n", dlerror()); return -1; }
#endif
    if (!set_fn(&vk.GetInstanceProcAddr, lib_sym(V.lib, "vkGetInstanceProcAddr"))) {
        out("Vulkan: no vkGetInstanceProcAddr in the loader\n");
        return -1;
    }
    if (!IPROC(CreateInstance)) { out("Vulkan: no vkCreateInstance\n"); return -1; }
    struct pvk_app_info app = { PVK_STYPE_APPLICATION_INFO, NULL, "whp_gpu_map", 1, "vslop", 1, PVK_API_1_1 };
    struct pvk_instance_ci ici = { PVK_STYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
    PVkResult r = vk.CreateInstance(&ici, NULL, &V.inst);
    if (r) { V.inst = NULL; out("Vulkan: vkCreateInstance: %s (%d)\n", vk_err(r), r); return -1; }
    if (!IPROC(DestroyInstance) || !IPROC(EnumeratePhysicalDevices) || !IPROC(GetPhysicalDeviceProperties) ||
        !IPROC(GetPhysicalDeviceMemoryProperties) || !IPROC(GetPhysicalDeviceQueueFamilyProperties) ||
        !IPROC(EnumerateDeviceExtensionProperties) || !IPROC(CreateDevice) || !IPROC(GetDeviceProcAddr)) {
        out("Vulkan: an instance function is missing\n");
        return -1;
    }
    PVk pd[8];
    uint32_t n = 8;
    r = vk.EnumeratePhysicalDevices(V.inst, &n, pd);
    if (r < 0 || n == 0) { out("Vulkan: no physical device (%s %d)\n", vk_err(r), r); return -1; }
    if (n > 8) n = 8;
    int pick = -1;
    out("Vulkan devices:\n");
    for (uint32_t i = 0; i < n; i++) {
        static struct pvk_phys_props p;
        char name[128];
        memset(&p, 0, sizeof p);
        vk.GetPhysicalDeviceProperties(pd[i], &p);
        ascii_copy(name, sizeof name, p.deviceName);
        static const char *const types[] = { "other", "integrated", "discrete", "virtual", "cpu" };
        out("  [%u] %s, %s, vendor 0x%04X device 0x%04X, Vulkan %u.%u.%u, driver ", i, name,
            p.deviceType >= 0 && p.deviceType <= 4 ? types[p.deviceType] : "?", p.vendorID, p.deviceID,
            p.apiVersion >> 22, (p.apiVersion >> 12) & 0x3FF, p.apiVersion & 0xFFF);
        print_driver_version(p.vendorID, p.driverVersion);
        out("\n");
        if (want_gpu >= 0 ? (int)i == want_gpu : (pick < 0 && p.deviceType == PVK_DEV_DISCRETE)) pick = (int)i;
    }
    if (want_gpu >= (int)n) { out("Vulkan: there is no device %d\n", want_gpu); return -1; }
    if (pick < 0) pick = 0;
    V.phys = pd[pick];
    vk.GetPhysicalDeviceProperties(V.phys, &V.props);
    vk.GetPhysicalDeviceMemoryProperties(V.phys, &V.mem);
    if (V.mem.memoryTypeCount > PVK_MAX_TYPES) V.mem.memoryTypeCount = PVK_MAX_TYPES;
    if (V.mem.memoryHeapCount > PVK_MAX_HEAPS) V.mem.memoryHeapCount = PVK_MAX_HEAPS;
    out("Using device [%d]\n", pick);
    out("Memory heaps:\n");
    for (uint32_t i = 0; i < V.mem.memoryHeapCount; i++)
        out("  heap %u: %llu MB%s\n", i, (unsigned long long)(V.mem.memoryHeaps[i].size >> 20),
            V.mem.memoryHeaps[i].flags & PVK_HEAP_DEVICE_LOCAL ? ", DEVICE_LOCAL" : "");
    out("Memory types:\n");
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++) {
        char f[96];
        flags_str(f, sizeof f, V.mem.memoryTypes[i].propertyFlags);
        out("  type %2u: heap %u, %s\n", i, V.mem.memoryTypes[i].heapIndex, f);
    }

    /* queue family: any with transfer (graphics and compute imply it) */
    struct pvk_queue_family qf[16];
    uint32_t nq = 16;
    vk.GetPhysicalDeviceQueueFamilyProperties(V.phys, &nq, qf);
    V.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq && i < 16; i++)
        if ((qf[i].queueFlags & 0x7u) && qf[i].queueCount) { V.qfam = i; break; }
    static struct pvk_ext_props ext[1024];
    uint32_t ne = 1024;
    if (vk.EnumerateDeviceExtensionProperties(V.phys, NULL, &ne, ext) >= 0)
        for (uint32_t i = 0; i < ne && i < 1024; i++)
            if (!strncmp(ext[i].extensionName, "VK_KHR_external_memory_win32", 256)) V.has_win32_ext = 1;
    out("VK_KHR_external_memory_win32: %s\n", V.has_win32_ext ? "yes" : "no");
    if (V.qfam == UINT32_MAX) { out("Vulkan: no queue family with transfer\n"); return -1; }

    const float prio = 1.0f;
    struct pvk_queue_ci qci = { PVK_STYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, V.qfam, 1, &prio };
    const char *dext[1] = { "VK_KHR_external_memory_win32" };
    struct pvk_device_ci dci = { PVK_STYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL,
                                 V.has_win32_ext ? 1u : 0u, dext, NULL };
    r = vk.CreateDevice(V.phys, &dci, NULL, &V.dev);
    if (r) { out("Vulkan: vkCreateDevice: %s (%d)\n", vk_err(r), r); V.dev = NULL; return -1; }
    if (!DPROC(DestroyDevice) || !DPROC(GetDeviceQueue) || !DPROC(AllocateMemory) || !DPROC(FreeMemory) ||
        !DPROC(MapMemory) || !DPROC(UnmapMemory) || !DPROC(FlushMappedMemoryRanges) ||
        !DPROC(InvalidateMappedMemoryRanges) || !DPROC(CreateBuffer) || !DPROC(DestroyBuffer) ||
        !DPROC(GetBufferMemoryRequirements) || !DPROC(BindBufferMemory) || !DPROC(CreateCommandPool) ||
        !DPROC(DestroyCommandPool) || !DPROC(AllocateCommandBuffers) || !DPROC(BeginCommandBuffer) ||
        !DPROC(EndCommandBuffer) || !DPROC(ResetCommandBuffer) || !DPROC(CmdCopyBuffer) || !DPROC(CmdFillBuffer) ||
        !DPROC(CmdPipelineBarrier) || !DPROC(QueueSubmit) || !DPROC(CreateFence) || !DPROC(DestroyFence) ||
        !DPROC(WaitForFences) || !DPROC(ResetFences) || !DPROC(DeviceWaitIdle)) {
        out("Vulkan: a device function is missing\n");
        vk.DestroyDevice = NULL;   /* may be the missing one: main() then leaves the device to process exit */
        if (DPROC(DestroyDevice)) vk.DestroyDevice(V.dev, NULL);
        V.dev = NULL;
        return -1;
    }
    if (V.has_win32_ext && !DPROC(GetMemoryWin32HandleKHR)) V.has_win32_ext = 0;
    vk.GetDeviceQueue(V.dev, V.qfam, 0, &V.queue);
    return 0;
}

/* A buffer over the whole of an allocation, if the memory type allows one
 * (else NULL: the GPU checks are n/a). */
static PVk vk_buffer_on(PVk mem, uint32_t type, PVkSize size, int exported, char *why, size_t wn)
{
    struct pvk_ext_buffer_ci ebi = { PVK_STYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, PVK_HANDLE_OPAQUE_WIN32 };
    struct pvk_buffer_ci bci = { PVK_STYPE_BUFFER_CREATE_INFO, exported ? &ebi : NULL, 0, size,
                                 PVK_BUF_TRANSFER_SRC | PVK_BUF_TRANSFER_DST, 0, 0, NULL };
    PVk b = NULL;
    PVkResult r = vk.CreateBuffer(V.dev, &bci, NULL, &b);
    if (r) { snprintf(why, wn, "vkCreateBuffer %s (%d)", vk_err(r), r); return NULL; }
    struct pvk_mem_req req;
    memset(&req, 0, sizeof req);
    vk.GetBufferMemoryRequirements(V.dev, b, &req);
    if (!(req.memoryTypeBits & (1u << type)) || req.size > size) {
        snprintf(why, wn, "a buffer cannot use memory type %u (bits 0x%X, size %llu)", type, req.memoryTypeBits,
                 (unsigned long long)req.size);
        vk.DestroyBuffer(V.dev, b, NULL);
        return NULL;
    }
    r = vk.BindBufferMemory(V.dev, b, mem, 0);
    if (r) { snprintf(why, wn, "vkBindBufferMemory %s (%d)", vk_err(r), r); vk.DestroyBuffer(V.dev, b, NULL); return NULL; }
    return b;
}

static int vk_pick_type(uint32_t want, uint32_t avoid)
{
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++) {
        uint32_t f = V.mem.memoryTypes[i].propertyFlags;
        if ((f & want) == want && !(f & avoid)) return (int)i;
    }
    return -1;
}

/* Command pool, buffer, fence and the staging buffer. */
static void vk_gpu_init(void)
{
    struct pvk_pool_ci pci = { PVK_STYPE_COMMAND_POOL_CREATE_INFO, NULL, PVK_POOL_RESET_CMDBUF, V.qfam };
    if (vk.CreateCommandPool(V.dev, &pci, NULL, &V.pool)) { V.pool = NULL; out("GPU checks off: vkCreateCommandPool failed\n"); return; }
    struct pvk_cmdbuf_ai ai = { PVK_STYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, V.pool, 0, 1 };
    if (vk.AllocateCommandBuffers(V.dev, &ai, &V.cmd)) { out("GPU checks off: vkAllocateCommandBuffers failed\n"); return; }
    struct pvk_fence_ci fci = { PVK_STYPE_FENCE_CREATE_INFO, NULL, 0 };
    if (vk.CreateFence(V.dev, &fci, NULL, &V.fence)) { V.fence = NULL; out("GPU checks off: vkCreateFence failed\n"); return; }
    int t = vk_pick_type(PVK_MEM_HOST_VISIBLE | PVK_MEM_HOST_COHERENT, 0);
    if (t < 0) { out("GPU checks off: no HOST_COHERENT memory type for the staging buffer\n"); return; }
    struct pvk_mem_alloc ma = { PVK_STYPE_MEMORY_ALLOCATE_INFO, NULL, 0x10000, (uint32_t)t };
    if (vk.AllocateMemory(V.dev, &ma, NULL, &V.st_mem)) { V.st_mem = NULL; out("GPU checks off: staging allocation failed\n"); return; }
    void *p = NULL;
    if (vk.MapMemory(V.dev, V.st_mem, 0, 0x10000, 0, &p) || !p) { out("GPU checks off: staging map failed\n"); return; }
    V.st_ptr = p;
    char why[128];
    V.st_buf = vk_buffer_on(V.st_mem, (uint32_t)t, 0x10000, 0, why, sizeof why);
    if (!V.st_buf) { out("GPU checks off: staging buffer: %s\n", why); return; }
    V.gpu_ok = 1;
}

/* One copy (or fill when src is NULL) on the queue, then a barrier that
 * makes the transfer's writes visible to the host; waits up to 5 s. */
static PVkResult vk_gpu_run(PVk src, PVkSize so, PVk dst, PVkSize dof, PVkSize size, uint32_t fill)
{
    PVkResult r;
    if ((r = vk.ResetFences(V.dev, 1, &V.fence)) || (r = vk.ResetCommandBuffer(V.cmd, 0))) return r;
    struct pvk_cmdbuf_bi bi = { PVK_STYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, PVK_CMDBUF_ONE_TIME, NULL };
    if ((r = vk.BeginCommandBuffer(V.cmd, &bi))) return r;
    if (src) {
        struct pvk_copy c = { so, dof, size };
        vk.CmdCopyBuffer(V.cmd, src, dst, 1, &c);
    } else {
        vk.CmdFillBuffer(V.cmd, dst, dof, size, fill);
    }
    struct pvk_mem_barrier mb = { PVK_STYPE_MEMORY_BARRIER, NULL, PVK_ACCESS_TRANSFER_WRITE, PVK_ACCESS_HOST_READ };
    vk.CmdPipelineBarrier(V.cmd, PVK_STAGE_TRANSFER, PVK_STAGE_HOST, 0, 1, &mb, 0, NULL, 0, NULL);
    if ((r = vk.EndCommandBuffer(V.cmd))) return r;
    struct pvk_submit si = { PVK_STYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &V.cmd, 0, NULL };
    if ((r = vk.QueueSubmit(V.queue, 1, &si, V.fence))) return r;
    return vk.WaitForFences(V.dev, 1, &V.fence, 1, 5000000000ull);
}

static void vk_range(PVk mem, int flush)
{
    struct pvk_mapped_range mr = { PVK_STYPE_MAPPED_MEMORY_RANGE, NULL, mem, 0, ~0ull };
    if (flush) vk.FlushMappedMemoryRanges(V.dev, 1, &mr);
    else vk.InvalidateMappedMemoryRanges(V.dev, 1, &mr);
}

/* ------------------------------------------------------------ hypervisor */
/* The same calls on WHP and KVM: open (partition + one vCPU + RAM), map a
 * host range at a GPA, unmap it, set the vCPU to 32-bit flat mode at an
 * entry point, run until the next exit. */
enum { EX_PORT, EX_MEM, EX_TIMEOUT, EX_OTHER };
struct hv_exit { int kind; uint32_t value; uint64_t gpa; char text[96]; };

#ifdef _WIN32
typedef HRESULT (WINAPI *WHvMapGpaRange2_t)(WHV_PARTITION_HANDLE, HANDLE, VOID *, WHV_GUEST_PHYSICAL_ADDRESS, UINT64,
                                            WHV_MAP_GPA_RANGE_FLAGS);
static struct {
    HMODULE lib;
    WHV_PARTITION_HANDLE part;
    HRESULT (WINAPI *GetCapability)(WHV_CAPABILITY_CODE, VOID *, UINT32, UINT32 *);
    HRESULT (WINAPI *CreatePartition)(WHV_PARTITION_HANDLE *);
    HRESULT (WINAPI *SetupPartition)(WHV_PARTITION_HANDLE);
    HRESULT (WINAPI *DeletePartition)(WHV_PARTITION_HANDLE);
    HRESULT (WINAPI *SetPartitionProperty)(WHV_PARTITION_HANDLE, WHV_PARTITION_PROPERTY_CODE, const VOID *, UINT32);
    HRESULT (WINAPI *MapGpaRange)(WHV_PARTITION_HANDLE, VOID *, WHV_GUEST_PHYSICAL_ADDRESS, UINT64, WHV_MAP_GPA_RANGE_FLAGS);
    /* Windows 11 / Server 2022 and later; not in mingw-w64's header */
    WHvMapGpaRange2_t MapGpaRange2;
    HRESULT (WINAPI *UnmapGpaRange)(WHV_PARTITION_HANDLE, WHV_GUEST_PHYSICAL_ADDRESS, UINT64);
    HRESULT (WINAPI *CreateVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, UINT32);
    HRESULT (WINAPI *DeleteVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32);
    HRESULT (WINAPI *RunVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32);
    HRESULT (WINAPI *CancelRunVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, UINT32);
    HRESULT (WINAPI *SetVirtualProcessorRegisters)(WHV_PARTITION_HANDLE, UINT32, const WHV_REGISTER_NAME *, UINT32,
                                                   const WHV_REGISTER_VALUE *);
    int vp;
    HANDLE wd_event;
} H;

#define HSYM(n) set_fn(&H.n, lib_sym(H.lib, "WHv" #n))

static const char *hv_name(void) { return "WHP"; }

static int hv_open(uint8_t *ram, char *err, size_t en)
{
    H.lib = LoadLibraryExA("WinHvPlatform.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!H.lib) {
        snprintf(err, en, "WinHvPlatform.dll not found (error %lu): turn on the Windows feature \"Windows Hypervisor Platform\"",
                 GetLastError());
        return -1;
    }
    if (!HSYM(GetCapability) || !HSYM(CreatePartition) || !HSYM(SetupPartition) || !HSYM(DeletePartition) ||
        !HSYM(SetPartitionProperty) || !HSYM(MapGpaRange) || !HSYM(UnmapGpaRange) || !HSYM(CreateVirtualProcessor) ||
        !HSYM(DeleteVirtualProcessor) || !HSYM(RunVirtualProcessor) || !HSYM(CancelRunVirtualProcessor) ||
        !HSYM(SetVirtualProcessorRegisters)) {
        snprintf(err, en, "a WHv function is missing from WinHvPlatform.dll");
        return -1;
    }
    HSYM(MapGpaRange2);   /* optional */
    WHV_CAPABILITY cap;
    memset(&cap, 0, sizeof cap);
    HRESULT hr = H.GetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof cap, NULL);
    if (FAILED(hr) || !cap.HypervisorPresent) {
        snprintf(err, en, "the hypervisor is not running (WHvGetCapability 0x%08lX, present %d)", (unsigned long)hr,
                 (int)cap.HypervisorPresent);
        return -1;
    }
    hr = H.CreatePartition(&H.part);
    if (FAILED(hr)) { snprintf(err, en, "WHvCreatePartition 0x%08lX", (unsigned long)hr); H.part = NULL; return -1; }
    WHV_PARTITION_PROPERTY pp;
    memset(&pp, 0, sizeof pp);
    pp.ProcessorCount = 1;
    hr = H.SetPartitionProperty(H.part, WHvPartitionPropertyCodeProcessorCount, &pp, sizeof pp);
    if (FAILED(hr)) { snprintf(err, en, "WHvSetPartitionProperty(ProcessorCount) 0x%08lX", (unsigned long)hr); return -1; }
    hr = H.SetupPartition(H.part);
    if (FAILED(hr)) { snprintf(err, en, "WHvSetupPartition 0x%08lX", (unsigned long)hr); return -1; }
    hr = H.CreateVirtualProcessor(H.part, 0, 0);
    if (FAILED(hr)) { snprintf(err, en, "WHvCreateVirtualProcessor 0x%08lX", (unsigned long)hr); return -1; }
    H.vp = 1;
    hr = H.MapGpaRange(H.part, ram, 0, G_RAM_SIZE,
                       WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute);
    if (FAILED(hr)) { snprintf(err, en, "WHvMapGpaRange(guest RAM) 0x%08lX", (unsigned long)hr); return -1; }
    H.wd_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!H.wd_event) { snprintf(err, en, "CreateEvent: error %lu", GetLastError()); return -1; }
    return 0;
}

static int hv_has_map2(void) { return H.MapGpaRange2 != NULL; }

/* After the last checkpoint: WHP needs nothing (RIP was set at the exit). */
static void hv_finish(void) {}

/* 0 or the HRESULT; via2: WHvMapGpaRange2 with this process's handle */
static long hv_map(void *p, uint64_t gpa, uint64_t size, int via2)
{
    const WHV_MAP_GPA_RANGE_FLAGS rw = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite;
    HRESULT hr = via2 ? H.MapGpaRange2(H.part, GetCurrentProcess(), p, gpa, size, rw)
                      : H.MapGpaRange(H.part, p, gpa, size, rw);
    return (long)hr;
}

static long hv_unmap(uint64_t gpa, uint64_t size) { return (long)H.UnmapGpaRange(H.part, gpa, size); }

static void hv_close(void)
{
    if (H.part) {
        if (H.vp) H.DeleteVirtualProcessor(H.part, 0);
        H.DeletePartition(H.part);
    }
    if (H.wd_event) CloseHandle(H.wd_event);
}

static int hv_enter(uint32_t eip, uint32_t esi)
{
    static const WHV_REGISTER_NAME nm[11] = {
        WHvX64RegisterCs, WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterSs, WHvX64RegisterFs,
        WHvX64RegisterGs, WHvX64RegisterCr0, WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterRsi,
        WHvX64RegisterRax };
    WHV_REGISTER_VALUE v[11];
    memset(v, 0, sizeof v);
    for (int i = 0; i < 6; i++) {
        v[i].Segment.Base = 0;
        v[i].Segment.Limit = 0xFFFFFFFFu;
        v[i].Segment.Selector = i ? 0x10 : 0x08;
        v[i].Segment.Attributes = i ? 0xC093 : 0xC09B;   /* flat 32-bit data / code */
    }
    v[6].Reg64 = 0x11;   /* CR0: PE + ET, paging off */
    v[7].Reg64 = eip;
    v[8].Reg64 = 2;      /* RFLAGS: interrupts off */
    v[9].Reg64 = esi;
    HRESULT hr = H.SetVirtualProcessorRegisters(H.part, 0, nm, 11, v);
    if (FAILED(hr)) { out("WHvSetVirtualProcessorRegisters 0x%08lX\n", (unsigned long)hr); return -1; }
    return 0;
}

static DWORD WINAPI watchdog(LPVOID arg)
{
    (void)arg;
    if (WaitForSingleObject(H.wd_event, RUN_TIMEOUT_S * 1000) == WAIT_TIMEOUT)
        H.CancelRunVirtualProcessor(H.part, 0, 0);
    return 0;
}

static void hv_run(struct hv_exit *e)
{
    WHV_RUN_VP_EXIT_CONTEXT ex;
    memset(e, 0, sizeof *e);
    memset(&ex, 0, sizeof ex);
    ResetEvent(H.wd_event);
    HANDLE th = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    HRESULT hr = H.RunVirtualProcessor(H.part, 0, &ex, sizeof ex);
    SetEvent(H.wd_event);
    if (th) { WaitForSingleObject(th, INFINITE); CloseHandle(th); }
    if (FAILED(hr)) { e->kind = EX_OTHER; snprintf(e->text, sizeof e->text, "WHvRunVirtualProcessor 0x%08lX", (unsigned long)hr); return; }
    switch (ex.ExitReason) {
    case WHvRunVpExitReasonX64IoPortAccess:
        if (ex.IoPortAccess.PortNumber == G_PORT && ex.IoPortAccess.AccessInfo.IsWrite) {
            e->kind = EX_PORT;
            e->value = (uint32_t)(ex.IoPortAccess.Rax & 0xFF);
            WHV_REGISTER_NAME rn = WHvX64RegisterRip;
            WHV_REGISTER_VALUE rv;
            memset(&rv, 0, sizeof rv);
            rv.Reg64 = ex.VpContext.Rip + ex.VpContext.InstructionLength;
            hr = H.SetVirtualProcessorRegisters(H.part, 0, &rn, 1, &rv);
            if (FAILED(hr)) { e->kind = EX_OTHER; snprintf(e->text, sizeof e->text, "set RIP 0x%08lX", (unsigned long)hr); }
            return;
        }
        e->kind = EX_OTHER;
        snprintf(e->text, sizeof e->text, "I/O port 0x%X", ex.IoPortAccess.PortNumber);
        return;
    case WHvRunVpExitReasonMemoryAccess:
        e->kind = EX_MEM;
        e->gpa = ex.MemoryAccess.Gpa;
        snprintf(e->text, sizeof e->text, "memory access exit at GPA 0x%llX (%s)", (unsigned long long)e->gpa,
                 ex.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessWrite ? "write" : "read");
        return;
    case WHvRunVpExitReasonCanceled:
        e->kind = EX_TIMEOUT;
        snprintf(e->text, sizeof e->text, "no exit for %d s (stuck)", RUN_TIMEOUT_S);
        return;
    default:
        e->kind = EX_OTHER;
        snprintf(e->text, sizeof e->text, "exit reason 0x%X at RIP 0x%llX", (unsigned)ex.ExitReason,
                 (unsigned long long)ex.VpContext.Rip);
        return;
    }
}

#else /* Linux: KVM */
static struct { int kvm, vm, vcpu; struct kvm_run *run; size_t run_size; } H = { -1, -1, -1, NULL, 0 };

static const char *hv_name(void) { return "KVM"; }
static void on_alarm(int s) { (void)s; }

static int kvm_slot(uint64_t gpa, uint64_t size, void *p, int slot)
{
    struct kvm_userspace_memory_region m = { (uint32_t)slot, 0, gpa, size, (uint64_t)(uintptr_t)p };
    return ioctl(H.vm, KVM_SET_USER_MEMORY_REGION, &m) < 0 ? -errno : 0;
}

static int hv_open(uint8_t *ram, char *err, size_t en)
{
    if ((H.kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC)) < 0) { snprintf(err, en, "/dev/kvm: %s", strerror(errno)); return -1; }
    if ((H.vm = ioctl(H.kvm, KVM_CREATE_VM, 0)) < 0) { snprintf(err, en, "KVM_CREATE_VM: %s", strerror(errno)); return -1; }
    int rc = kvm_slot(0, G_RAM_SIZE, ram, 0);
    if (rc) { snprintf(err, en, "guest RAM memslot: %s", strerror(-rc)); return -1; }
    if ((H.vcpu = ioctl(H.vm, KVM_CREATE_VCPU, 0)) < 0) { snprintf(err, en, "KVM_CREATE_VCPU: %s", strerror(errno)); return -1; }
    int sz = ioctl(H.kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (sz <= 0) { snprintf(err, en, "KVM_GET_VCPU_MMAP_SIZE: %s", strerror(errno)); return -1; }
    H.run_size = (size_t)sz;
    H.run = mmap(NULL, H.run_size, PROT_READ | PROT_WRITE, MAP_SHARED, H.vcpu, 0);
    if (H.run == MAP_FAILED) { H.run = NULL; snprintf(err, en, "mmap kvm_run: %s", strerror(errno)); return -1; }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;   /* no SA_RESTART: KVM_RUN returns EINTR */
    sigaction(SIGALRM, &sa, NULL);
    return 0;
}

static int hv_has_map2(void) { return 0; }

/* After the last checkpoint: KVM completes an OUT only on the next
 * KVM_RUN, which has to come before KVM_SET_REGS; immediate_exit makes it
 * return at once. */
static void hv_finish(void)
{
    H.run->immediate_exit = 1;
    (void)ioctl(H.vcpu, KVM_RUN, 0);   /* EINTR expected */
    H.run->immediate_exit = 0;
}

/* One memslot per region: regions sit one per 4 MB step. */
static int slot_for(uint64_t gpa) { return 1 + (int)((gpa - REGION_GPA0) / REGION_STEP); }

static long hv_map(void *p, uint64_t gpa, uint64_t size, int via2)
{
    (void)via2;
    return kvm_slot(gpa, size, p, slot_for(gpa));
}

static long hv_unmap(uint64_t gpa, uint64_t size)
{
    (void)size;
    return kvm_slot(gpa, 0, NULL, slot_for(gpa));
}

static void hv_close(void)
{
    if (H.run) munmap(H.run, H.run_size);
    if (H.vcpu >= 0) close(H.vcpu);
    if (H.vm >= 0) close(H.vm);
    if (H.kvm >= 0) close(H.kvm);
}

static int hv_enter(uint32_t eip, uint32_t esi)
{
    struct kvm_sregs s;
    struct kvm_regs r;
    if (ioctl(H.vcpu, KVM_GET_SREGS, &s) < 0) { out("KVM_GET_SREGS: %s\n", strerror(errno)); return -1; }
    struct kvm_segment *sg[6] = { &s.cs, &s.ds, &s.es, &s.ss, &s.fs, &s.gs };
    for (int i = 0; i < 6; i++) {
        struct kvm_segment z;
        memset(&z, 0, sizeof z);
        z.base = 0; z.limit = 0xFFFFFFFFu; z.selector = (uint16_t)(i ? 0x10 : 0x08);
        z.type = (uint8_t)(i ? 3 : 11); z.present = 1; z.s = 1; z.db = 1; z.g = 1;
        *sg[i] = z;
    }
    s.cr0 = 0x11;
    if (ioctl(H.vcpu, KVM_SET_SREGS, &s) < 0) { out("KVM_SET_SREGS: %s\n", strerror(errno)); return -1; }
    memset(&r, 0, sizeof r);
    r.rip = eip; r.rsi = esi; r.rflags = 2;
    if (ioctl(H.vcpu, KVM_SET_REGS, &r) < 0) { out("KVM_SET_REGS: %s\n", strerror(errno)); return -1; }
    return 0;
}

static void hv_run(struct hv_exit *e)
{
    memset(e, 0, sizeof *e);
    alarm(RUN_TIMEOUT_S);
    int rc = ioctl(H.vcpu, KVM_RUN, 0);
    int en = errno;
    alarm(0);
    if (rc < 0) {
        e->kind = en == EINTR ? EX_TIMEOUT : EX_OTHER;
        if (en == EINTR) snprintf(e->text, sizeof e->text, "no exit for %d s (stuck)", RUN_TIMEOUT_S);
        else snprintf(e->text, sizeof e->text, "KVM_RUN: %s", strerror(en));
        return;
    }
    switch (H.run->exit_reason) {
    case KVM_EXIT_IO:
        if (H.run->io.port == G_PORT && H.run->io.direction == KVM_EXIT_IO_OUT) {
            e->kind = EX_PORT;
            e->value = *((uint8_t *)H.run + H.run->io.data_offset);
            return;
        }
        e->kind = EX_OTHER;
        snprintf(e->text, sizeof e->text, "I/O port 0x%X", H.run->io.port);
        return;
    case KVM_EXIT_MMIO:
        e->kind = EX_MEM;
        e->gpa = H.run->mmio.phys_addr;
        snprintf(e->text, sizeof e->text, "MMIO exit at GPA 0x%llX (%s)", (unsigned long long)e->gpa,
                 H.run->mmio.is_write ? "write" : "read");
        return;
    default:
        e->kind = EX_OTHER;
        snprintf(e->text, sizeof e->text, "exit reason %u", H.run->exit_reason);
        return;
    }
}
#endif

/* ------------------------------------------------------------ host memory */
static void *host_alloc(size_t n)
{
#ifdef _WIN32
    return VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

static void host_free(void *p, size_t n)
{
    if (!p) return;
#ifdef _WIN32
    (void)n;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, n);
#endif
}

/* ------------------------------------------------------------ rows */
enum { K_HOST, K_VK, K_VK_EXPORT };
enum { CK_NA = -1, CK_FAIL = 0, CK_PASS = 1 };
enum { C_GUEST_CPU, C_CPU_GUEST, C_GPU_GUEST, C_GUEST_GPU, C_GUEST_CPU2, C_BULK, C_N };
static const char *const CHECK_NAMES[C_N] = {
    "guest reads what the host CPU wrote", "host CPU reads what the guest wrote",
    "GPU (vkCmdCopyBuffer) reads what the guest wrote", "guest reads what the GPU wrote",
    "guest reads a second host CPU write", "1 MB of guest writes all arrived, reads summed right" };

struct pass_res {
    int ran;            /* the guest ran to its end */
    char err[128];      /* else why not */
    int ck[C_N];
    char detail[C_N][96];
    double t[4];        /* seconds: write cold, write warm, read cold, read warm */
};

struct row {
    char name[48];
    int kind, via2;
    int type;           /* Vulkan memory type, or -1 */
    uint32_t flags;
    PVk mem, buf;
    uint8_t *ptr;
    uint64_t gpa;
    int mapped;
    long map_rc;        /* HRESULT (WHP) or -errno (KVM) */
    char note[192];     /* allocation and export details */
    struct pass_res res[2];
};

#define MAX_ROWS 64
static struct row R[MAX_ROWS];
static int NR;

static uint32_t pat(uint32_t base, int pass, uint32_t i) { return base + ((uint32_t)pass << 16) + i; }

static int coherent(const struct row *r)
{
    return r->kind == K_HOST || (r->flags & PVK_MEM_HOST_COHERENT);
}

/* Compare n dwords with base+pass+i (or the constant base); the first
 * mismatch goes to d. */
static int check_dw(const volatile uint32_t *p, uint32_t n, uint32_t base, int pass, int constant, char *d, size_t dn)
{
    uint32_t bad = 0, first = 0, got = 0, want = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = constant ? base : pat(base, pass, i);
        uint32_t v = p[i];
        if (v != w) {
            if (!bad) { first = i; got = v; want = w; }
            bad++;
        }
    }
    if (bad) snprintf(d, dn, "%u of %u dwords wrong, first at dword %u: 0x%08X, expected 0x%08X", bad, n, first, got, want);
    return bad ? CK_FAIL : CK_PASS;
}

static void row_note(struct row *r, const char *fmt, ...) __attribute__((format(FMT_PRINTF, 2, 3)));
static void row_note(struct row *r, const char *fmt, ...)
{
    size_t l = strlen(r->note);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->note + l, sizeof r->note - l, fmt, ap);
    va_end(ap);
}

/* What the host does at checkpoint 1: check the first round, then lay out
 * the second (CPU pattern in [0,2K), GPU pattern in [2K,4K)). */
static void at_checkpoint1(struct row *r, struct pass_res *s, int pass, const uint8_t *ram)
{
    volatile uint32_t *reg = (volatile uint32_t *)r->ptr;
    const size_t dn = sizeof s->detail[0];
    s->ck[C_GUEST_CPU] = check_dw((const uint32_t *)(ram + G_COPY1), 1024, 0xA0000000u, pass, 0, s->detail[C_GUEST_CPU], dn);
    if (!coherent(r)) vk_range(r->mem, 0);
    s->ck[C_CPU_GUEST] = check_dw(reg + 1024, 1024, 0x5A000000u, 0, 0, s->detail[C_CPU_GUEST], dn);
    for (uint32_t i = 0; i < 512; i++) reg[i] = pat(0xB0000000u, pass, i);
    for (uint32_t i = 512; i < 1024; i++) reg[i] = 0;
    if (!coherent(r)) vk_range(r->mem, 1);
    if (!r->buf || !V.gpu_ok) return;
    PVkResult vr = vk_gpu_run(r->buf, 4096, V.st_buf, 0, 4096, 0);
    if (vr) { s->ck[C_GPU_GUEST] = CK_FAIL; snprintf(s->detail[C_GPU_GUEST], dn, "GPU copy: %s (%d)", vk_err(vr), vr); }
    else s->ck[C_GPU_GUEST] = check_dw(V.st_ptr, 1024, 0x5A000000u, 0, 0, s->detail[C_GPU_GUEST], dn);
    for (uint32_t i = 0; i < 512; i++) V.st_ptr[1024 + i] = pat(0xC0000000u, pass, i);
    vr = vk_gpu_run(V.st_buf, 4096, r->buf, 2048, 2048, 0);
    if (vr) { s->ck[C_GUEST_GPU] = CK_FAIL; snprintf(s->detail[C_GUEST_GPU], dn, "GPU copy: %s (%d)", vk_err(vr), vr); }
}

/* One guest run over row r: the checkpoints of whp_gpu_map_guest.S. */
static void run_row(struct row *r, int pass, uint8_t *ram)
{
    struct pass_res *s = &r->res[pass];
    volatile uint32_t *reg = (volatile uint32_t *)r->ptr;
    const size_t dn = sizeof s->detail[0];
    memset(s, 0, sizeof *s);
    for (int i = 0; i < C_N; i++) s->ck[i] = CK_NA;
    if (!r->mapped) { snprintf(s->err, sizeof s->err, "not mapped"); return; }

    memset(ram + G_COPY1, 0, G_SUMS + 8 - G_COPY1);
    memcpy(ram + G_CODE, GUEST_CODE, sizeof GUEST_CODE);
    for (uint32_t i = 0; i < 1024; i++) reg[i] = pat(0xA0000000u, pass, i);
    for (uint32_t i = 1024; i < 2048; i++) reg[i] = 0;
    if (!coherent(r)) vk_range(r->mem, 1);
    if (hv_enter(G_CODE, (uint32_t)r->gpa)) { snprintf(s->err, sizeof s->err, "cannot set the vCPU's registers"); return; }

    double t0 = 0;
    for (int step = 1; step <= 7; step++) {
        struct hv_exit e;
        hv_run(&e);
        double t1 = now_s();
        if (e.kind != EX_PORT || e.value != (uint32_t)step) {
            if (e.kind == EX_PORT) snprintf(s->err, sizeof s->err, "checkpoint %u, expected %d", e.value, step);
            else snprintf(s->err, sizeof s->err, "before checkpoint %d: %s", step, e.text);
            return;
        }
        if (step >= 3 && step <= 6) s->t[step - 3] = t1 - t0;
        if (step == 1) {
            at_checkpoint1(r, s, pass, ram);
        } else if (step == 2) {
            const uint32_t *c2 = (const uint32_t *)(ram + G_COPY2);
            s->ck[C_GUEST_CPU2] = check_dw(c2, 512, 0xB0000000u, pass, 0, s->detail[C_GUEST_CPU2], dn);
            if (r->buf && V.gpu_ok && s->ck[C_GUEST_GPU] == CK_NA)
                s->ck[C_GUEST_GPU] = check_dw(c2 + 512, 512, 0xC0000000u, pass, 0, s->detail[C_GUEST_GPU], dn);
        } else if (step == 7) {
            if (!coherent(r)) vk_range(r->mem, 0);
            const uint32_t sum = (uint32_t)(BULK_VALUE * 0x40000ull);
            const uint32_t *sums = (const uint32_t *)(ram + G_SUMS);
            s->ck[C_BULK] = check_dw(reg + BULK_OFF / 4, 0x40000, BULK_VALUE, 0, 1, s->detail[C_BULK], dn);
            if (s->ck[C_BULK] == CK_PASS && (sums[0] != sum || sums[1] != sum)) {
                s->ck[C_BULK] = CK_FAIL;
                snprintf(s->detail[C_BULK], dn, "guest read sums 0x%08X 0x%08X, expected 0x%08X", sums[0], sums[1], sum);
            }
            s->ran = 1;
            hv_finish();
            return;   /* the guest is never resumed after 7 */
        }
        t0 = now_s();
    }
}

static struct row *row_new(const char *name, int kind, int via2, int type)
{
    if (NR >= MAX_ROWS) return NULL;
    struct row *r = &R[NR];
    memset(r, 0, sizeof *r);
    snprintf(r->name, sizeof r->name, "%s", name);
    r->kind = kind; r->via2 = via2; r->type = type;
    r->gpa = REGION_GPA0 + (uint64_t)(unsigned)NR * REGION_STEP;
    NR++;
    return r;
}

static void row_map(struct row *r)
{
    if (!r->ptr) return;
    if ((uintptr_t)r->ptr & 0xFFF) {
        row_note(r, " pointer %p is not page-aligned, not mapped;", (void *)r->ptr);
        r->map_rc = -1;
        return;
    }
    r->map_rc = hv_map(r->ptr, r->gpa, REGION_SIZE, r->via2);
    r->mapped = r->map_rc == 0;
}

/* A Vulkan row: allocate (exportable for K_VK_EXPORT), map, buffer. */
static void row_vk(struct row *r)
{
    r->flags = V.mem.memoryTypes[r->type].propertyFlags;
    struct pvk_export_alloc ea = { PVK_STYPE_EXPORT_MEMORY_ALLOCATE_INFO, NULL, PVK_HANDLE_OPAQUE_WIN32 };
    struct pvk_mem_alloc ma = { PVK_STYPE_MEMORY_ALLOCATE_INFO, r->kind == K_VK_EXPORT ? &ea : NULL, REGION_SIZE,
                                (uint32_t)r->type };
    PVkResult vr = vk.AllocateMemory(V.dev, &ma, NULL, &r->mem);
    if (vr) { r->mem = NULL; row_note(r, "vkAllocateMemory: %s (%d);", vk_err(vr), vr); return; }
    void *p = NULL;
    vr = vk.MapMemory(V.dev, r->mem, 0, REGION_SIZE, 0, &p);
    if (vr || !p) { row_note(r, "vkMapMemory: %s (%d);", vk_err(vr), vr); return; }
    r->ptr = p;
    char why[128] = "";
    r->buf = vk_buffer_on(r->mem, (uint32_t)r->type, REGION_SIZE, r->kind == K_VK_EXPORT, why, sizeof why);
    if (!r->buf) row_note(r, " no GPU checks: %s;", why);
#ifdef _WIN32
    if (r->kind == K_VK_EXPORT) {
        struct pvk_get_win32 gi = { PVK_STYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, NULL, r->mem, PVK_HANDLE_OPAQUE_WIN32 };
        void *h = NULL;
        vr = vk.GetMemoryWin32HandleKHR(V.dev, &gi, &h);
        if (vr || !h) {
            row_note(r, " vkGetMemoryWin32HandleKHR: %s (%d);", vk_err(vr), vr);
        } else {
            void *v = MapViewOfFile((HANDLE)h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, REGION_SIZE);
            DWORD le = GetLastError();
            row_note(r, " exported handle: MapViewOfFile %s (error %lu);", v ? "worked" : "refused",
                     v ? 0ul : (unsigned long)le);
            if (v) UnmapViewOfFile(v);
            CloseHandle((HANDLE)h);
        }
    }
#endif
}

static void row_free(struct row *r)
{
    if (r->mapped) {   /* out of the guest before the memory goes */
        long rc = hv_unmap(r->gpa, REGION_SIZE);
        if (rc) out("unmap of %s failed: 0x%08lX\n", r->name, (unsigned long)rc);
        r->mapped = 0;
    }
    if (r->buf) vk.DestroyBuffer(V.dev, r->buf, NULL);
    if (r->kind == K_HOST) host_free(r->ptr, REGION_SIZE);
    else if (r->mem) {
        if (r->ptr) vk.UnmapMemory(V.dev, r->mem);
        vk.FreeMemory(V.dev, r->mem, NULL);
    }
    r->buf = r->mem = NULL;
    r->ptr = NULL;
}

/* ------------------------------------------------------------ pressure */
#define PRESS_CHUNK (256ull << 20)
#define PRESS_MAX_CHUNKS 128   /* 32 GB */
static PVk press_mem[PRESS_MAX_CHUNKS], press_buf[PRESS_MAX_CHUNKS];
static int press_n;

/* Device-local memory, filled by the GPU (vkCmdFillBuffer) so it is
 * resident, until mb is reached or the driver refuses. */
static void pressure_on(uint64_t mb)
{
    int t = vk_pick_type(PVK_MEM_DEVICE_LOCAL, PVK_MEM_HOST_VISIBLE);
    if (t < 0) t = vk_pick_type(PVK_MEM_DEVICE_LOCAL, 0);
    if (t < 0 || !V.gpu_ok) { out("pressure: no device-local memory type or no GPU queue; skipped\n"); return; }
    uint64_t want = ((mb << 20) + PRESS_CHUNK - 1) / PRESS_CHUNK;
    if (want > PRESS_MAX_CHUNKS) want = PRESS_MAX_CHUNKS;
    out("pressure: allocating %llu MB of memory type %d in 256 MB pieces, each filled by the GPU...\n",
        (unsigned long long)(want * (PRESS_CHUNK >> 20)), t);
    double t0 = now_s();
    for (; press_n < (int)want; press_n++) {
        struct pvk_mem_alloc ma = { PVK_STYPE_MEMORY_ALLOCATE_INFO, NULL, PRESS_CHUNK, (uint32_t)t };
        PVkResult vr = vk.AllocateMemory(V.dev, &ma, NULL, &press_mem[press_n]);
        if (vr) { press_mem[press_n] = NULL; out("pressure: the driver refused piece %d: %s (%d)\n", press_n + 1, vk_err(vr), vr); break; }
        char why[128];
        press_buf[press_n] = vk_buffer_on(press_mem[press_n], (uint32_t)t, PRESS_CHUNK, 0, why, sizeof why);
        if (!press_buf[press_n]) { out("pressure: %s\n", why); press_n++; break; }
        vr = vk_gpu_run(NULL, 0, press_buf[press_n], 0, PRESS_CHUNK, 0x5EED0000u + (uint32_t)press_n);
        if (vr) { out("pressure: fill of piece %d: %s (%d)\n", press_n + 1, vk_err(vr), vr); press_n++; break; }
    }
    out("pressure: %d MB allocated and filled in %.1f s\n", press_n * (int)(PRESS_CHUNK >> 20), now_s() - t0);
}

static void pressure_off(void)
{
    for (int i = 0; i < press_n; i++) {
        if (press_buf[i]) vk.DestroyBuffer(V.dev, press_buf[i], NULL);
        if (press_mem[i]) vk.FreeMemory(V.dev, press_mem[i], NULL);
    }
    press_n = 0;
}

/* ------------------------------------------------------------ report */
static const char *ck_str(int c) { return c == CK_PASS ? "PASS" : c == CK_FAIL ? "FAIL" : "n/a"; }

static void rate(char *b, size_t n, double sec)
{
    if (sec <= 0) snprintf(b, n, "-");
    else snprintf(b, n, "%.0f", 1.0 / sec);   /* 1 MB per run: MB/s */
}

static void print_table(int pass)
{
    out("\n%s\n", pass ? "Second run, with the GPU's memory under pressure (see above)" : "First run");
    out("%-3s %-30s %-12s %-6s %-6s %-6s %-6s %-6s %-6s %8s %8s\n", "#", "memory", "map", "g<cpu", "cpu<g",
        "gpu<g", "g<gpu", "g<cpu2", "1MB", "wr MB/s", "rd MB/s");
    for (int i = 0; i < NR; i++) {
        const struct row *r = &R[i];
        const struct pass_res *s = &r->res[pass];
        char map[24], wr[16], rd[16];
        if (!r->ptr) snprintf(map, sizeof map, "no memory");
        else if (r->map_rc) snprintf(map, sizeof map, "0x%08lX", (unsigned long)r->map_rc);
        else snprintf(map, sizeof map, "ok");
        rate(wr, sizeof wr, s->t[1]);
        rate(rd, sizeof rd, s->t[3]);
        out("%-3d %-30s %-12s %-6s %-6s %-6s %-6s %-6s %-6s %8s %8s\n", i, r->name, map, ck_str(s->ck[C_GUEST_CPU]),
            ck_str(s->ck[C_CPU_GUEST]), ck_str(s->ck[C_GPU_GUEST]), ck_str(s->ck[C_GUEST_GPU]),
            ck_str(s->ck[C_GUEST_CPU2]), ck_str(s->ck[C_BULK]), s->ran ? wr : "-", s->ran ? rd : "-");
    }
    for (int i = 0; i < NR; i++) {
        const struct row *r = &R[i];
        const struct pass_res *s = &r->res[pass];
        if (!r->mapped) continue;
        if (s->err[0]) out("  #%d %s: guest run stopped: %s\n", i, r->name, s->err);
        for (int c = 0; c < C_N; c++)
            if (s->ck[c] == CK_FAIL) out("  #%d %s: FAIL %s: %s\n", i, r->name, CHECK_NAMES[c], s->detail[c]);
        if (s->ran && pass == 0) {
            char a[16], b[16];
            rate(a, sizeof a, s->t[0]);
            rate(b, sizeof b, s->t[2]);
            out("  #%d %s: first touch: write %s MB/s, read %s MB/s\n", i, r->name, a, b);
        }
    }
}

static void print_system(void)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    uint32_t w[13] = { 0 };
    if (__get_cpuid(0x80000000u, &a, &b, &c, &d) && a >= 0x80000004u)
        for (unsigned i = 0; i < 3; i++)
            __get_cpuid(0x80000002u + i, &w[i * 4], &w[i * 4 + 1], &w[i * 4 + 2], &w[i * 4 + 3]);
    char brand[49], clean[49];
    memcpy(brand, w, 48);
    brand[48] = 0;
    ascii_copy(clean, sizeof clean, brand);
    out("CPU: %s\n", clean);
#ifdef _WIN32
    typedef LONG (WINAPI *RtlGetVersion_t)(OSVERSIONINFOW *);
    OSVERSIONINFOW vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
    RtlGetVersion_t gv = NULL;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    if (nt) set_fn(&gv, lib_sym(nt, "RtlGetVersion"));
    if (gv && gv(&vi) == 0) out("Windows: %lu.%lu build %lu\n", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms))
        out("RAM: %llu MB, %llu MB free\n", (unsigned long long)(ms.ullTotalPhys >> 20), (unsigned long long)(ms.ullAvailPhys >> 20));
#else
    struct utsname u;
    if (!uname(&u)) out("Linux: %s %s\n", u.release, u.machine);
#endif
}

static void print_summary(int pressure_ran)
{
    out("\nSummary (%s):\n", hv_name());
    for (int i = 0; i < NR; i++) {
        const struct row *r = &R[i];
        int all = 1;
        for (int p = 0; p <= pressure_ran; p++) {
            if (!r->res[p].ran) all = 0;
            for (int c = 0; c < C_N; c++)
                if (r->res[p].ck[c] == CK_FAIL) all = 0;
        }
        out("  #%-2d %-30s %s\n", i, r->name,
            !r->ptr ? "no memory (see the note)" : !r->mapped ? "mapping REFUSED" : all ? "PASS" : "FAIL (see above)");
    }
    out("Legend: g<cpu = guest reads host CPU writes; cpu<g = host CPU reads guest writes; gpu<g = GPU copy\n"
        "reads guest writes; g<gpu = guest reads a GPU copy's writes; g<cpu2 = guest reads a later CPU write;\n"
        "1MB = 1 MB of guest writes all arrived and guest reads summed right; MB/s = second (warm) pass.\n"
        "Memory: DL = DEVICE_LOCAL (the GPU's own memory, through the PCI BAR), HV = HOST_VISIBLE,\n"
        "HC = HOST_COHERENT, CA = HOST_CACHED (HV without CA is write-combined or uncached).\n");
}

static void usage(void)
{
    printf("whp_gpu_map - can %s map the host Vulkan driver's memory into a guest?\n"
           "usage: whp_gpu_map [-o FILE] [-gpu N] [-pressure MB]\n"
           "  -o FILE       also write everything to FILE (a new file; an existing one is refused)\n"
           "  -gpu N        the Vulkan device to use (default: the first discrete GPU)\n"
           "  -pressure MB  device-local memory to allocate before the second run (default:\n"
           "                1.25 x the GPU's own memory on a discrete GPU, else 0 = no second run)\n",
           hv_name());
}

static int open_out(const char *path)
{
#ifdef _WIN32
    int fd = _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_TEXT, _S_IREAD | _S_IWRITE);
    if (fd < 0) { printf("cannot create %s: %s (it must not exist yet)\n", path, strerror(errno)); return -1; }
    g_file = _fdopen(fd, "w");
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) { printf("cannot create %s: %s (it must not exist yet)\n", path, strerror(errno)); return -1; }
    g_file = fdopen(fd, "w");
#endif
    if (!g_file) { printf("cannot write %s\n", path); return -1; }
    return 0;
}

static int parse_num(const char *s, long long lo, long long hi, long long *v)
{
    char *end;
    errno = 0;
    long long x = strtoll(s, &end, 10);
    if (errno || end == s || *end || x < lo || x > hi) return -1;
    *v = x;
    return 0;
}

/* The rows: the controls first, then every HOST_VISIBLE type. */
static void make_rows(int vk_ok)
{
    struct row *r;
    if ((r = row_new("host RAM (control)", K_HOST, 0, -1))) r->ptr = host_alloc(REGION_SIZE);
    if (hv_has_map2() && (r = row_new("host RAM, Map2", K_HOST, 1, -1))) r->ptr = host_alloc(REGION_SIZE);
    for (uint32_t t = 0; vk_ok && t < V.mem.memoryTypeCount; t++) {
        uint32_t f = V.mem.memoryTypes[t].propertyFlags;
        if (!(f & PVK_MEM_HOST_VISIBLE) || (f & PVK_MEM_PROTECTED)) continue;
        char fs[24], nm[48];
        flags_short(fs, sizeof fs, f);
        snprintf(nm, sizeof nm, "vk type %u %s", t, fs);
        if ((r = row_new(nm, K_VK, 0, (int)t))) row_vk(r);
        if (hv_has_map2()) {
            snprintf(nm, sizeof nm, "vk type %u %s, Map2", t, fs);
            if ((r = row_new(nm, K_VK, 1, (int)t))) row_vk(r);
        }
        if (V.has_win32_ext) {
            snprintf(nm, sizeof nm, "vk type %u %s, export", t, fs);
            if ((r = row_new(nm, K_VK_EXPORT, 0, (int)t))) row_vk(r);
        }
    }
    for (int i = 0; i < NR; i++)
        if (R[i].kind == K_HOST && !R[i].ptr) row_note(&R[i], "host allocation failed;");
}

static void vk_done(void)
{
    if (V.dev) {
        vk.DeviceWaitIdle(V.dev);
        if (V.st_buf) vk.DestroyBuffer(V.dev, V.st_buf, NULL);
        if (V.st_mem) { if (V.st_ptr) vk.UnmapMemory(V.dev, V.st_mem); vk.FreeMemory(V.dev, V.st_mem, NULL); }
        if (V.fence) vk.DestroyFence(V.dev, V.fence, NULL);
        if (V.pool) vk.DestroyCommandPool(V.dev, V.pool, NULL);
        vk.DestroyDevice(V.dev, NULL);
    }
    if (V.inst && vk.DestroyInstance) vk.DestroyInstance(V.inst, NULL);
}

int main(int argc, char **argv)
{
    const char *outp = NULL;
    long long want_gpu = -1, press_mb = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) outp = argv[++i];
        else if (!strcmp(argv[i], "-gpu") && i + 1 < argc && !parse_num(argv[i + 1], 0, 7, &want_gpu)) i++;
        else if (!strcmp(argv[i], "-pressure") && i + 1 < argc && !parse_num(argv[i + 1], 0, 32768, &press_mb)) i++;
        else { usage(); return 2; }
    }
    if (outp && open_out(outp)) return 1;

    out("whp_gpu_map (vslop tools/probe), %s\n", hv_name());
    print_system();

    uint8_t *ram = host_alloc(G_RAM_SIZE);
    char err[256] = "";
    int hv_ok = ram && hv_open(ram, err, sizeof err) == 0;
    if (!hv_ok) out("%s: %s\nNothing can be mapped; the Vulkan part still runs to show the memory types.\n",
                    hv_name(), ram ? err : "no memory for the guest");
    else out("%s: partition ready (WHvMapGpaRange2: %s)\n", hv_name(),
             hv_has_map2() ? "available" : "not offered here");

    int vk_ok = vk_init((int)want_gpu) == 0;
    if (vk_ok) vk_gpu_init();
    make_rows(vk_ok);
    if (hv_ok)
        for (int i = 0; i < NR; i++) row_map(&R[i]);
    for (int i = 0; i < NR; i++)
        if (R[i].note[0]) out("  #%d %s: %s\n", i, R[i].name, R[i].note);

    if (hv_ok) {
        for (int i = 0; i < NR; i++) run_row(&R[i], 0, ram);
        print_table(0);
    }

    int pressure_ran = 0;
    if (hv_ok && vk_ok) {
        uint64_t heap = 0;
        for (uint32_t i = 0; i < V.mem.memoryHeapCount; i++)
            if ((V.mem.memoryHeaps[i].flags & PVK_HEAP_DEVICE_LOCAL) && V.mem.memoryHeaps[i].size > heap)
                heap = V.mem.memoryHeaps[i].size;
        uint64_t mb = press_mb >= 0 ? (uint64_t)press_mb
                      : V.props.deviceType == PVK_DEV_DISCRETE ? (heap >> 20) * 5 / 4 : 0;
        if (press_mb < 0 && !mb)
            out("\npressure: not a discrete GPU, so no second run by default (give -pressure MB for one)\n");
        if (mb) {
            out("\n");
            pressure_on(mb);
            for (int i = 0; i < NR; i++) run_row(&R[i], 1, ram);
            pressure_ran = 1;
            print_table(1);
            pressure_off();
        }
    }
    if (hv_ok) print_summary(pressure_ran);

    for (int i = 0; i < NR; i++) row_free(&R[i]);
    vk_done();
    hv_close();
    host_free(ram, G_RAM_SIZE);
    out("done\n");
    if (g_file) { fclose(g_file); printf("written to %s\n", outp); }
#ifdef _WIN32
    /* started from Explorer (a console of its own): keep the window open */
    DWORD pl[2];
    if (GetConsoleProcessList(pl, 2) == 1) { printf("Press Enter to close.\n"); (void)getchar(); }
#endif
    return 0;
}
