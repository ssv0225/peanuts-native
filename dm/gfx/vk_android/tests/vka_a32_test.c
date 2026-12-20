// Host-runnable synthetic self-test for the AArch32 guest-Vulkan ABI adapter.
// It does not open Vulkan or touch a device: mock host entry points verify converted LP64
// arguments, guest memory verifies ILP32 output layouts, and fake guest callbacks exercise
// the AAPCS32 re-entry path.
// Build/run from the repository root:
//   clang -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-function -Wno-missing-field-initializers \
//     -I dm/third_party/vulkan-headers/include -I dm/host \
//     dm/gfx/vk_android/vka_a32.c dm/gfx/vk_android/tests/vka_a32_test.c \
//     -o /tmp/opencode/vka_a32_test && /tmp/opencode/vka_a32_test
#define DM_ARM32_IMPL 1
#include "../vka_a32.h"
#include "../vka_a32_layout.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

int g_is_arm32 = 1;
uint8_t *g_guest32_base;
arm32_mod_desc_t *g_arm32_mod_dir[65536];

// ---------- synthetic HLE token allocator / guest callback runner ----------
typedef struct { char name[96]; uint32_t token; } hle_slot_t;
static hle_slot_t hle_slots[256];
static unsigned hle_n;

uint32_t arm32_hle_register(const char *name) {
    for (unsigned i = 1; i < hle_n; i++)
        if (!strcmp(hle_slots[i].name, name)) return hle_slots[i].token;
    assert(hle_n < 256);
    unsigned id = hle_n ? hle_n : 1;
    /* slot 0 unused, like dm/host/hle_arm32.c */
    if (hle_n == 0) hle_n = 1;
    snprintf(hle_slots[id].name, sizeof hle_slots[id].name, "%s", name);
    hle_slots[id].token = ARM32_HLE_BASE + id * 4u;
    hle_n++;
    return hle_slots[id].token;
}

typedef struct {
    int alloc_calls, realloc_calls, free_calls, int_alloc_calls, int_free_calls;
    uint32_t alloc_user, alloc_size, alloc_align, alloc_scope;
    uint32_t realloc_user, realloc_old, realloc_size, realloc_align, realloc_scope;
    uint32_t free_user, free_mem;
    uint32_t int_alloc_size, int_alloc_type, int_alloc_scope;
    uint32_t int_free_size, int_free_type, int_free_scope;
} cb_log_t;
static cb_log_t cb;

enum {
    FN_ALLOC = 0x00400010u,
    FN_REALLOC = 0x00400020u,
    FN_FREE = 0x00400030u,
    FN_INT_ALLOC = 0x00400040u,
    FN_INT_FREE = 0x00400050u,
    CB_USER = 0x0000A5A5u,
    CB_ALLOC_RET = 0x0B0A0000u,
    CB_REALLOC_RET = 0x0B0A0100u,
};

uint32_t arm32_call6(uint32_t fn, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3,
                     uint32_t s0, uint32_t s1) {
    (void)s1;
    switch (fn) {
    case FN_ALLOC:
        cb.alloc_calls++; cb.alloc_user = r0; cb.alloc_size = r1; cb.alloc_align = r2; cb.alloc_scope = r3;
        return CB_ALLOC_RET;
    case FN_REALLOC:
        cb.realloc_calls++; cb.realloc_user = r0; cb.realloc_old = r1; cb.realloc_size = r2;
        cb.realloc_align = r3; cb.realloc_scope = s0;
        return CB_REALLOC_RET;
    case FN_FREE:
        cb.free_calls++; cb.free_user = r0; cb.free_mem = r1;
        return 0;
    case FN_INT_ALLOC:
        cb.int_alloc_calls++; cb.int_alloc_scope = r3; cb.int_alloc_type = r2; cb.int_alloc_size = r1;
        return 0;
    case FN_INT_FREE:
        cb.int_free_calls++; cb.int_free_scope = r3; cb.int_free_type = r2; cb.int_free_size = r1;
        return 0;
    default:
        fprintf(stderr, "unexpected guest callback fn 0x%x\n", fn);
        abort();
    }
}
uint32_t arm32_call(uint32_t fn, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    return arm32_call6(fn, r0, r1, r2, r3, 0, 0);
}
uint32_t arm32_call_ctx(arm32_ctx_t *ctx, uint32_t fn) { (void)ctx; (void)fn; return 0; }

// ---------- guest memory fixture ----------
#define AUX_START 0x0B000000u
#define AUX_SIZE  0x01000000u
#define STACK_ADDR 0x0B00F000u
static uint32_t g_aux_next = AUX_START;

static uint32_t galloc(size_t n) {
    n = (n + 15u) & ~15u;
    uint32_t a = g_aux_next;
    assert(a + n <= AUX_START + AUX_SIZE);
    g_aux_next += (uint32_t)n;
    memset(g_guest32_base + a, 0, n);
    return a;
}
static void *ghost(uint32_t a) { return g_guest32_base + a; }
static uint32_t gstr(const char *s) {
    size_t n = strlen(s) + 1;
    uint32_t a = galloc(n);
    memcpy(ghost(a), s, n);
    return a;
}

// ---------- AAPCS32 call builder ----------
typedef struct { uint32_t w[32]; unsigned n; } ab_t;
static void ab_u32(ab_t *b, uint32_t v) { assert(b->n < 32); b->w[b->n++] = v; }
static void ab_u64(ab_t *b, uint64_t v) {
    if (b->n & 1u) b->w[b->n++] = 0;   // AAPCS32 8-byte alignment gap
    b->w[b->n++] = (uint32_t)v;
    b->w[b->n++] = (uint32_t)(v >> 32);
}
static uint32_t call_tok(uint32_t token, const ab_t *b) {
    arm32_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.r[13] = STACK_ADDR;
    ctx.r[14] = ARM32_RETURN_SENTINEL;
    memset(ghost(STACK_ADDR), 0, 256);
    for (unsigned i = 0; i < b->n; i++) {
        if (i < 4) ctx.r[i] = b->w[i];
        else *(uint32_t *)(ghost(STACK_ADDR) + (i - 4) * 4u) = b->w[i];
    }
    int handled = vka_a32_dispatch_token(token, &ctx);
    assert(handled == 1);
    return ctx.r[0];
}

// ---------- log capture ----------
static int red_logs, normal_logs;
static char last_red[512];
static char red_hist[4][512];
static int red_hist_at;
static void mock_log(void *user, int red, const char *msg) {
    (void)user;
    if (red) {
        red_logs++;
        snprintf(last_red, sizeof last_red, "%s", msg);
        snprintf(red_hist[red_hist_at++ & 3], sizeof red_hist[0], "%s", msg);
    } else normal_logs++;
}
static int red_saw(const char *needle) {
    for (int i = 0; i < 4; i++) if (strstr(red_hist[i], needle)) return 1;
    return 0;
}

// ---------- mock host objects / entry points ----------
static int fake_instance_obj, fake_pd_obj, fake_device_obj, fake_queue_obj, fake_buffer_obj;
static int fake_instance_obj2, fake_pd_obj2, fake_device_obj2;
static int fake_pool_obj, fake_cb_obj;
static int mock_multi_instance, mock_next_instance_slot;
static int mock_create_instance_calls, mock_create_device_calls, mock_create_buffer_calls;
static int mock_create_pool_calls, mock_destroy_pool_calls, mock_alloc_cb_calls;
static int mock_reset_cb_calls;
static int mock_alias_only;
static int fake_memory_obj, fake_image_obj, fake_surface_obj;
static int fake_memory_objs[256];
static int fake_renderpass_obj, fake_pipeline_obj1, fake_pipeline_obj2;
static int map_outside;
static void *mock_map_ptr_override;
static VkResult mock_map_ret = VK_SUCCESS;
static int mock_alloc_calls;
static uint64_t mock_alloc_expect_size = 0x0000000200001000ULL;
static uint32_t mock_alloc_expect_type = 2;
static int mock_offer_placed_ext;
static int mock_unmap_calls;
static uint64_t mock_last_unmapped_mem;
static int mock_map_calls;
static uint64_t mock_last_map_mem, mock_last_map_off, mock_last_map_size;
static uint32_t mock_last_map_flags;
static int mock_rp_calls, mock_gp_calls;
static const unsigned char g_spec_data[12] = {
    0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xA0, 0xB0, 0xC0
};

static VkResult mock_create_instance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *al,
                                     VkInstance *out) {
    mock_create_instance_calls++;
    assert(ci->sType == VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    assert(ci->flags == 0x1234u);
    assert(ci->pApplicationInfo);
    assert(ci->pApplicationInfo->sType == VK_STRUCTURE_TYPE_APPLICATION_INFO);
    assert(!strcmp(ci->pApplicationInfo->pApplicationName, "galaxy-a32"));
    assert(!strcmp(ci->pApplicationInfo->pEngineName, "hagi"));
    assert(ci->pApplicationInfo->apiVersion == VK_API_VERSION_1_1);
    assert(ci->enabledLayerCount == 1 && !strcmp(ci->ppEnabledLayerNames[0], "VK_LAYER_NN_vi_swapchain"));
    assert(ci->enabledExtensionCount == 2);
    assert(!strcmp(ci->ppEnabledExtensionNames[0], "VK_KHR_surface"));
    assert(!strcmp(ci->ppEnabledExtensionNames[1], "VK_NN_vi_surface"));
    if (al) {
        assert(al->pUserData != NULL);
        void *p = al->pfnAllocation(al->pUserData, 1024, 16, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
        assert(p == g_guest32_base + CB_ALLOC_RET);
        void *p2 = al->pfnReallocation(al->pUserData, p, 2048, 32, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
        assert(p2 == g_guest32_base + CB_REALLOC_RET);
        al->pfnFree(al->pUserData, g_guest32_base + 0x0B0A0200u);
        al->pfnInternalAllocation(al->pUserData, 4096, VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE,
                                  VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
        al->pfnInternalFree(al->pUserData, 8192, VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE,
                            VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    }
    *out = (mock_multi_instance && mock_next_instance_slot == 1)
               ? (VkInstance)&fake_instance_obj2 : (VkInstance)&fake_instance_obj;
    return VK_SUCCESS;
}

static VkResult mock_enumerate_physical_devices(VkInstance inst, uint32_t *count, VkPhysicalDevice *out) {
    int second = mock_multi_instance && inst == (VkInstance)&fake_instance_obj2;
    if (!second) assert(inst == (VkInstance)&fake_instance_obj);
    if (!out) { *count = 1; return VK_SUCCESS; }
    assert(*count >= 1);
    out[0] = second ? (VkPhysicalDevice)&fake_pd_obj2 : (VkPhysicalDevice)&fake_pd_obj;
    *count = 1;
    return VK_SUCCESS;
}

static VkResult mock_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                                   const VkAllocationCallbacks *al, VkDevice *out) {
    (void)al;
    mock_create_device_calls++;
    int second = mock_multi_instance && pd == (VkPhysicalDevice)&fake_pd_obj2;
    if (!second) assert(pd == (VkPhysicalDevice)&fake_pd_obj);
    assert(ci->sType == VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    assert(ci->queueCreateInfoCount == 1);
    assert(ci->pQueueCreateInfos[0].queueFamilyIndex == 3);
    assert(ci->pQueueCreateInfos[0].queueCount == 2);
    assert(ci->pQueueCreateInfos[0].pQueuePriorities[0] == 0.75f);
    assert(ci->pEnabledFeatures && ci->pEnabledFeatures->robustBufferAccess == VK_TRUE);
    if (mock_offer_placed_ext) {
        assert(ci->enabledExtensionCount == 3);
        int has_swap = 0, has_map2 = 0, has_placed = 0;
        for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
            const char *e = ci->ppEnabledExtensionNames[i];
            if (!strcmp(e, "VK_KHR_swapchain")) has_swap = 1;
            if (!strcmp(e, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME)) has_map2 = 1;
            if (!strcmp(e, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME)) has_placed = 1;
        }
        assert(has_swap && has_map2 && has_placed);
        int saw_feat = 0;
        for (const VkBaseInStructure *pn = (const VkBaseInStructure *)ci->pNext; pn; pn = pn->pNext)
            if (pn->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT) {
                const VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *mf =
                    (const VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *)pn;
                assert(mf->memoryMapPlaced == VK_TRUE);
                saw_feat = 1;
            }
        assert(saw_feat);
    } else {
        assert(ci->enabledExtensionCount == 1 && !strcmp(ci->ppEnabledExtensionNames[0], "VK_KHR_swapchain"));
    }
    *out = second ? (VkDevice)&fake_device_obj2 : (VkDevice)&fake_device_obj;
    return VK_SUCCESS;
}

static void mock_destroy_instance_v(VkInstance inst, const VkAllocationCallbacks *al) {
    (void)al;
    assert(inst == (VkInstance)&fake_instance_obj ||
           (mock_multi_instance && inst == (VkInstance)&fake_instance_obj2));
}
static void mock_destroy_device_impl(VkDevice dev, const VkAllocationCallbacks *al) {
    (void)al;
    assert(dev == (VkDevice)&fake_device_obj ||
           (mock_multi_instance && dev == (VkDevice)&fake_device_obj2));
}

static VkResult mock_create_buffer(VkDevice dev, const VkBufferCreateInfo *ci,
                                   const VkAllocationCallbacks *al, VkBuffer *out) {
    (void)al;
    mock_create_buffer_calls++;
    assert(dev == (VkDevice)&fake_device_obj);
    assert(ci->sType == VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    assert(ci->flags == 0x55u);
    assert(ci->size == 0x1122334455667788ULL);
    assert(ci->usage == 0x123u);
    assert(ci->sharingMode == VK_SHARING_MODE_CONCURRENT);
    assert(ci->queueFamilyIndexCount == 2);
    assert(ci->pQueueFamilyIndices[0] == 1 && ci->pQueueFamilyIndices[1] == 4);
    *out = (VkBuffer)&fake_buffer_obj;
    return VK_SUCCESS;
}

static int saw_dedicated_alloc_pnext;
static VkResult mock_allocate_memory(VkDevice dev, const VkMemoryAllocateInfo *info,
                                     const VkAllocationCallbacks *al, VkDeviceMemory *out) {
    (void)al;
    assert(dev == (VkDevice)&fake_device_obj);
    assert(info->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    assert(info->allocationSize == mock_alloc_expect_size);
    assert(info->memoryTypeIndex == mock_alloc_expect_type);
    if (info->pNext) {
        const VkBaseInStructure *pn = (const VkBaseInStructure *)info->pNext;
        assert(pn->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
        const VkMemoryDedicatedAllocateInfo *d = (const VkMemoryDedicatedAllocateInfo *)info->pNext;
        assert((uint64_t)(uintptr_t)d->image == (uint64_t)(uintptr_t)&fake_image_obj);
        assert((uint64_t)(uintptr_t)d->buffer == (uint64_t)(uintptr_t)&fake_buffer_obj);
        assert(d->pNext == NULL);
        saw_dedicated_alloc_pnext = 1;
    }
    int idx = mock_alloc_calls++;
    assert(idx >= 0 && idx < 256);
    *out = idx == 0 ? (VkDeviceMemory)(uintptr_t)&fake_memory_obj
                    : (VkDeviceMemory)(uintptr_t)&fake_memory_objs[idx];
    return VK_SUCCESS;
}

static void mock_get_image_memory_requirements2(VkDevice dev, const VkImageMemoryRequirementsInfo2 *info,
                                                 VkMemoryRequirements2 *out) {
    assert(dev == (VkDevice)&fake_device_obj);
    assert(info->sType == VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2);
    assert((uint64_t)(uintptr_t)info->image == (uint64_t)(uintptr_t)&fake_image_obj);
    assert(out->sType == VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
    const VkBaseInStructure *pn = (const VkBaseInStructure *)out->pNext;
    assert(pn && pn->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    out->memoryRequirements.size = 0x20000;
    out->memoryRequirements.alignment = 0x1000;
    out->memoryRequirements.memoryTypeBits = 0xA5;
    VkMemoryDedicatedRequirements *d = (VkMemoryDedicatedRequirements *)out->pNext;
    d->prefersDedicatedAllocation = VK_TRUE;
    d->requiresDedicatedAllocation = VK_TRUE;
}

static VkResult mock_map_memory(VkDevice dev, VkDeviceMemory mem, VkDeviceSize off, VkDeviceSize size,
                                VkMemoryMapFlags flags, void **pp) {
    assert(dev == (VkDevice)&fake_device_obj);
    mock_map_calls++;
    mock_last_map_mem = (uint64_t)(uintptr_t)mem;
    mock_last_map_off = off;
    mock_last_map_size = size;
    mock_last_map_flags = flags;
    *pp = NULL;
    if (mock_map_ret != VK_SUCCESS) return mock_map_ret;
    if (map_outside) {
        static char outside[64];
        *pp = outside;
    } else if (mock_map_ptr_override) {
        *pp = mock_map_ptr_override;
    } else {
        *pp = g_guest32_base + 0x0B0B0000u;   // inside the 4 GiB guest window
    }
    return VK_SUCCESS;
}

static void mock_unmap_memory(VkDevice dev, VkDeviceMemory mem) {
    assert(dev == (VkDevice)&fake_device_obj);
    mock_unmap_calls++;
    mock_last_unmapped_mem = (uint64_t)(uintptr_t)mem;
}

static int saw_flush, flush_calls;
static VkDeviceSize last_flush_off, last_flush_size;
static VkResult mock_flush_mapped_memory_ranges(VkDevice dev, uint32_t count, const VkMappedMemoryRange *r) {
    assert(dev == (VkDevice)&fake_device_obj);
    assert(count == 1);
    assert(r[0].sType == VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
    assert(r[0].pNext == NULL);
    saw_flush = 1;
    flush_calls++;
    last_flush_off = r[0].offset;
    last_flush_size = r[0].size;
    return VK_SUCCESS;
}

static int saw_invalidate;
static VkDeviceSize last_invalidate_off, last_invalidate_size;
static uint64_t last_invalidate_mem;
static VkResult mock_invalidate_mapped_memory_ranges(VkDevice dev, uint32_t count,
                                                     const VkMappedMemoryRange *r) {
    assert(dev == (VkDevice)&fake_device_obj);
    assert(count == 1);
    assert(r[0].sType == VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
    assert(r[0].pNext == NULL);
    saw_invalidate = 1;
    last_invalidate_off = r[0].offset;
    last_invalidate_size = r[0].size;
    last_invalidate_mem = (uint64_t)(uintptr_t)r[0].memory;
    return VK_SUCCESS;
}

static VkResult mock_enumerate_device_ext(VkPhysicalDevice pd, const char *layer, uint32_t *count,
                                          VkExtensionProperties *props) {
    (void)layer;
    assert(pd == (VkPhysicalDevice)&fake_pd_obj);
    if (!props) { *count = 2; return VK_SUCCESS; }
    uint32_t n = *count;
    if (n > 2) n = 2;
    if (n >= 1) {
        memset(&props[0], 0, sizeof props[0]);
        snprintf(props[0].extensionName, sizeof props[0].extensionName, "%s",
                 VK_KHR_MAP_MEMORY_2_EXTENSION_NAME);
        props[0].specVersion = 1;
    }
    if (n >= 2) {
        memset(&props[1], 0, sizeof props[1]);
        snprintf(props[1].extensionName, sizeof props[1].extensionName, "%s",
                 VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME);
        props[1].specVersion = 1;
    }
    *count = n;
    return n < 2 ? VK_INCOMPLETE : VK_SUCCESS;
}

static void mock_get_physical_device_features2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *f2) {
    assert(pd == (VkPhysicalDevice)&fake_pd_obj);
    for (VkBaseInStructure *s = (VkBaseInStructure *)f2->pNext; s; s = (VkBaseInStructure *)s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT) {
            VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *mf =
                (VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *)s;
            mf->memoryMapPlaced = VK_TRUE;
        }
}

static void mock_get_device_queue(VkDevice dev, uint32_t family, uint32_t index, VkQueue *q) {
    assert(dev == (VkDevice)&fake_device_obj);
    assert(family == 2 && index == 0);
    *q = (VkQueue)&fake_queue_obj;
}

static VkResult mock_create_command_pool(VkDevice dev, const VkCommandPoolCreateInfo *ci,
                                         const VkAllocationCallbacks *al, VkCommandPool *out) {
    (void)al;
    mock_create_pool_calls++;
    assert(dev == (VkDevice)&fake_device_obj);
    assert(ci->sType == VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    assert(ci->queueFamilyIndex == 4);
    *out = (VkCommandPool)(uintptr_t)&fake_pool_obj;
    return VK_SUCCESS;
}
static void mock_destroy_command_pool(VkDevice dev, VkCommandPool pool,
                                      const VkAllocationCallbacks *al) {
    (void)al;
    mock_destroy_pool_calls++;
    assert(dev == (VkDevice)&fake_device_obj);
    assert((uint64_t)(uintptr_t)pool == (uint64_t)(uintptr_t)&fake_pool_obj);
}
static VkResult mock_allocate_command_buffers(VkDevice dev, const VkCommandBufferAllocateInfo *info,
                                              VkCommandBuffer *out) {
    mock_alloc_cb_calls++;
    assert(dev == (VkDevice)&fake_device_obj);
    assert(info->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    assert((uint64_t)(uintptr_t)info->commandPool == (uint64_t)(uintptr_t)&fake_pool_obj);
    assert(info->commandBufferCount == 1);
    out[0] = (VkCommandBuffer)(uintptr_t)&fake_cb_obj;
    return VK_SUCCESS;
}
static VkResult mock_reset_command_buffer(VkCommandBuffer cb, VkCommandBufferResetFlags flags) {
    mock_reset_cb_calls++;
    assert((uint64_t)(uintptr_t)cb == (uint64_t)(uintptr_t)&fake_cb_obj);
    assert(flags == 0);
    return VK_SUCCESS;
}
static void mock_free_command_buffers(VkDevice dev, VkCommandPool pool, uint32_t count,
                                      const VkCommandBuffer *cbs) {
    (void)dev; (void)pool; (void)count; (void)cbs;
}

static void *mock_w5_expect_inst;
static void *mock_w5_seen_inst;
static int mock_w5_seen_scope;

static int saw_fence_status;
static VkResult mock_get_fence_status(VkDevice dev, VkFence fence) {
    assert(dev == (VkDevice)&fake_device_obj);
    assert((uint64_t)(uintptr_t)fence == 0x1122334455667788ULL);
    saw_fence_status = 1;
    return VK_SUCCESS;
}

static int saw_props;
static void mock_get_physical_device_properties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *out) {
    assert(pd == (VkPhysicalDevice)&fake_pd_obj);
    memset(out, 0, sizeof *out);
    out->apiVersion = VK_API_VERSION_1_1;
    out->deviceName[0] = 'X'; out->deviceName[1] = 'Y';
    out->limits.minMemoryMapAlignment = 0x12345678u;
    out->limits.minTexelBufferOffsetAlignment = 0x1122334455667788ULL;
    out->limits.nonCoherentAtomSize = 0x99ULL;
    out->sparseProperties.residencyStandard2DBlockShape = 1;
    saw_props = 1;
}

static VkResult mock_create_render_pass(VkDevice dev, const VkRenderPassCreateInfo *ci,
                                        const VkAllocationCallbacks *al, VkRenderPass *out) {
    (void)al;
    mock_rp_calls++;
    assert(dev == (VkDevice)&fake_device_obj);
    assert(ci->sType == VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    assert(ci->flags == 0x40u);
    assert(ci->pNext && ((const VkBaseInStructure *)ci->pNext)->sType ==
           VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    const VkMemoryAllocateFlagsInfo *mf = (const VkMemoryAllocateFlagsInfo *)ci->pNext;
    assert(mf->flags == 0x2u && mf->deviceMask == 3u && mf->pNext == NULL);
    assert(ci->attachmentCount == 2);
    const VkAttachmentDescription *a = ci->pAttachments;
    assert(a[0].flags == 0x1Au && a[0].format == VK_FORMAT_B8G8R8A8_UNORM &&
           a[0].samples == VK_SAMPLE_COUNT_1_BIT);
    assert(a[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && a[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(a[0].stencilLoadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
           a[0].stencilStoreOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(a[0].initialLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
           a[0].finalLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    assert(a[1].flags == 0x2Bu && a[1].format == VK_FORMAT_D32_SFLOAT &&
           a[1].samples == VK_SAMPLE_COUNT_4_BIT);
    assert(a[1].loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE && a[1].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(a[1].stencilLoadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && a[1].stencilStoreOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(a[1].initialLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
           a[1].finalLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    assert(ci->subpassCount == 2);
    const VkSubpassDescription *s0 = &ci->pSubpasses[0];
    assert(s0->flags == 0x51u && s0->pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS);
    assert(s0->inputAttachmentCount == 1);
    assert(s0->pInputAttachments[0].attachment == 1 &&
           s0->pInputAttachments[0].layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(s0->colorAttachmentCount == 2);
    assert(s0->pColorAttachments[0].attachment == 0 &&
           s0->pColorAttachments[0].layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    assert(s0->pColorAttachments[1].attachment == 1 &&
           s0->pColorAttachments[1].layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    assert(s0->pResolveAttachments != NULL);
    assert(s0->pResolveAttachments[0].attachment == 1 &&
           s0->pResolveAttachments[0].layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    assert(s0->pResolveAttachments[1].attachment == 0 &&
           s0->pResolveAttachments[1].layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    assert(s0->pDepthStencilAttachment &&
           s0->pDepthStencilAttachment->attachment == 1 &&
           s0->pDepthStencilAttachment->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    assert(s0->preserveAttachmentCount == 2);
    assert(s0->pPreserveAttachments[0] == 1 && s0->pPreserveAttachments[1] == 0);
    const VkSubpassDescription *s1 = &ci->pSubpasses[1];
    assert(s1->flags == 0x62u && s1->pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS);
    assert(s1->inputAttachmentCount == 0 && s1->pInputAttachments == NULL);
    assert(s1->colorAttachmentCount == 1 && s1->pColorAttachments[0].attachment == 0 &&
           s1->pColorAttachments[0].layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(s1->pResolveAttachments == NULL && s1->pDepthStencilAttachment == NULL);
    assert(s1->preserveAttachmentCount == 1 && s1->pPreserveAttachments[0] == 0);
    assert(ci->dependencyCount == 1);
    const VkSubpassDependency *d = &ci->pDependencies[0];
    assert(d->srcSubpass == 0 && d->dstSubpass == 1);
    assert(d->srcStageMask == (VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT));
    assert(d->dstStageMask == (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT));
    assert(d->srcAccessMask == (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT));
    assert(d->dstAccessMask == (VK_ACCESS_SHADER_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT));
    assert(d->dependencyFlags == VK_DEPENDENCY_BY_REGION_BIT);
    *out = (VkRenderPass)(uintptr_t)&fake_renderpass_obj;
    return VK_SUCCESS;
}

static VkResult mock_create_graphics_pipelines(VkDevice dev, VkPipelineCache cache,
                                               uint32_t count,
                                               const VkGraphicsPipelineCreateInfo *cis,
                                               const VkAllocationCallbacks *al,
                                               VkPipeline *out) {
    (void)al;
    mock_gp_calls++;
    assert(dev == (VkDevice)&fake_device_obj);
    assert((uint64_t)(uintptr_t)cache == 0x123456789ABCDEF0ULL);
    assert(count == 2);

    const VkGraphicsPipelineCreateInfo *c = &cis[0];
    assert(c->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    assert(c->pNext == NULL && c->flags == 0x123u);
    assert(c->stageCount == 2 && c->pStages != NULL);
    const VkPipelineShaderStageCreateInfo *st = c->pStages;
    assert(st[0].sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    assert(st[0].pNext == NULL && st[0].flags == 0x1u);
    assert(st[0].stage == VK_SHADER_STAGE_VERTEX_BIT);
    assert((uint64_t)(uintptr_t)st[0].module == 0x1111222233334444ULL);
    assert(st[0].pName && !strcmp(st[0].pName, "vs_main"));
    assert(st[0].pSpecializationInfo != NULL);
    const VkSpecializationInfo *si = st[0].pSpecializationInfo;
    assert(si->mapEntryCount == 2 && si->pMapEntries != NULL);
    assert(si->pMapEntries[0].constantID == 11 && si->pMapEntries[0].offset == 0 &&
           si->pMapEntries[0].size == 4);
    assert(si->pMapEntries[1].constantID == 22 && si->pMapEntries[1].offset == 4 &&
           si->pMapEntries[1].size == 8);
    assert(si->dataSize == sizeof g_spec_data && si->pData != NULL);
    assert(!memcmp(si->pData, g_spec_data, sizeof g_spec_data));
    assert(st[1].sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    assert(st[1].pNext == NULL && st[1].flags == 0);
    assert(st[1].stage == VK_SHADER_STAGE_FRAGMENT_BIT);
    assert((uint64_t)(uintptr_t)st[1].module == 0x5555666677778888ULL);
    assert(st[1].pName && !strcmp(st[1].pName, "fs_main"));
    assert(st[1].pSpecializationInfo == NULL);

    const VkPipelineVertexInputStateCreateInfo *vi = c->pVertexInputState;
    assert(vi && vi->sType == VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    assert(vi->pNext == NULL && vi->flags == 0x9u);
    assert(vi->vertexBindingDescriptionCount == 2 && vi->pVertexBindingDescriptions != NULL);
    assert(vi->pVertexBindingDescriptions[0].binding == 0 &&
           vi->pVertexBindingDescriptions[0].stride == 16 &&
           vi->pVertexBindingDescriptions[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX);
    assert(vi->pVertexBindingDescriptions[1].binding == 1 &&
           vi->pVertexBindingDescriptions[1].stride == 4 &&
           vi->pVertexBindingDescriptions[1].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE);
    assert(vi->vertexAttributeDescriptionCount == 2 && vi->pVertexAttributeDescriptions != NULL);
    assert(vi->pVertexAttributeDescriptions[0].location == 0 &&
           vi->pVertexAttributeDescriptions[0].binding == 0 &&
           vi->pVertexAttributeDescriptions[0].format == VK_FORMAT_R32G32B32A32_SFLOAT &&
           vi->pVertexAttributeDescriptions[0].offset == 0);
    assert(vi->pVertexAttributeDescriptions[1].location == 3 &&
           vi->pVertexAttributeDescriptions[1].binding == 1 &&
           vi->pVertexAttributeDescriptions[1].format == VK_FORMAT_R32_SINT &&
           vi->pVertexAttributeDescriptions[1].offset == 8);

    const VkPipelineInputAssemblyStateCreateInfo *ia = c->pInputAssemblyState;
    assert(ia && ia->sType == VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assert(ia->pNext == NULL && ia->flags == 0x3u);
    assert(ia->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP && ia->primitiveRestartEnable == VK_TRUE);
    const VkPipelineTessellationStateCreateInfo *ts = c->pTessellationState;
    assert(ts && ts->sType == VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO);
    assert(ts->pNext == NULL && ts->flags == 0x4u && ts->patchControlPoints == 3);

    const VkPipelineViewportStateCreateInfo *vp = c->pViewportState;
    assert(vp && vp->sType == VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    assert(vp->pNext == NULL && vp->flags == 0x5u);
    assert(vp->viewportCount == 1 && vp->pViewports != NULL);
    assert(vp->pViewports[0].x == 1.5f && vp->pViewports[0].y == 2.5f &&
           vp->pViewports[0].width == 640.0f && vp->pViewports[0].height == 480.0f &&
           vp->pViewports[0].minDepth == 0.25f && vp->pViewports[0].maxDepth == 0.75f);
    assert(vp->scissorCount == 1 && vp->pScissors != NULL);
    assert(vp->pScissors[0].offset.x == 1 && vp->pScissors[0].offset.y == 2 &&
           vp->pScissors[0].extent.width == 640 && vp->pScissors[0].extent.height == 480);

    const VkPipelineRasterizationStateCreateInfo *rs = c->pRasterizationState;
    assert(rs && rs->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    assert(rs->pNext == NULL && rs->flags == 0x6u);
    assert(rs->depthClampEnable == VK_FALSE && rs->rasterizerDiscardEnable == VK_FALSE);
    assert(rs->polygonMode == VK_POLYGON_MODE_FILL && rs->cullMode == VK_CULL_MODE_BACK_BIT &&
           rs->frontFace == VK_FRONT_FACE_CLOCKWISE && rs->depthBiasEnable == VK_TRUE);
    assert(rs->depthBiasConstantFactor == 1.25f && rs->depthBiasClamp == 2.5f &&
           rs->depthBiasSlopeFactor == 0.5f && rs->lineWidth == 1.5f);

    const VkPipelineMultisampleStateCreateInfo *ms = c->pMultisampleState;
    assert(ms && ms->sType == VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    assert(ms->pNext == NULL && ms->flags == 0x7u);
    assert(ms->rasterizationSamples == VK_SAMPLE_COUNT_4_BIT && ms->sampleShadingEnable == VK_TRUE);
    assert(ms->minSampleShading == 0.75f && ms->pSampleMask != NULL && ms->pSampleMask[0] == 0xFu);
    assert(ms->alphaToCoverageEnable == VK_TRUE && ms->alphaToOneEnable == VK_FALSE);

    const VkPipelineDepthStencilStateCreateInfo *ds = c->pDepthStencilState;
    assert(ds && ds->sType == VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    assert(ds->pNext == NULL && ds->flags == 0x8u);
    assert(ds->depthTestEnable == VK_TRUE && ds->depthWriteEnable == VK_TRUE);
    assert(ds->depthCompareOp == VK_COMPARE_OP_LESS_OR_EQUAL);
    assert(ds->depthBoundsTestEnable == VK_FALSE && ds->stencilTestEnable == VK_TRUE);
    assert(ds->front.failOp == VK_STENCIL_OP_KEEP && ds->front.passOp == VK_STENCIL_OP_REPLACE &&
           ds->front.depthFailOp == VK_STENCIL_OP_ZERO && ds->front.compareOp == VK_COMPARE_OP_EQUAL &&
           ds->front.compareMask == 0x0Fu && ds->front.writeMask == 0xFFu &&
           ds->front.reference == 0x3Cu);
    assert(ds->back.failOp == VK_STENCIL_OP_INCREMENT_AND_CLAMP &&
           ds->back.passOp == VK_STENCIL_OP_DECREMENT_AND_CLAMP &&
           ds->back.depthFailOp == VK_STENCIL_OP_INVERT && ds->back.compareOp == VK_COMPARE_OP_ALWAYS &&
           ds->back.compareMask == 0x55u && ds->back.writeMask == 0xAAu &&
           ds->back.reference == 0xC3u);
    assert(ds->minDepthBounds == 0.25f && ds->maxDepthBounds == 0.75f);

    const VkPipelineColorBlendStateCreateInfo *cb = c->pColorBlendState;
    assert(cb && cb->sType == VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    assert(cb->pNext == NULL && cb->flags == 0x9u);
    assert(cb->logicOpEnable == VK_FALSE && cb->logicOp == VK_LOGIC_OP_COPY);
    assert(cb->attachmentCount == 2 && cb->pAttachments != NULL);
    assert(cb->pAttachments[0].blendEnable == VK_TRUE &&
           cb->pAttachments[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA &&
           cb->pAttachments[0].dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA &&
           cb->pAttachments[0].colorBlendOp == VK_BLEND_OP_ADD &&
           cb->pAttachments[0].srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE &&
           cb->pAttachments[0].dstAlphaBlendFactor == VK_BLEND_FACTOR_ZERO &&
           cb->pAttachments[0].alphaBlendOp == VK_BLEND_OP_SUBTRACT &&
           cb->pAttachments[0].colorWriteMask == 0xFu);
    assert(cb->pAttachments[1].blendEnable == VK_FALSE &&
           cb->pAttachments[1].colorWriteMask == 0x3u);
    assert(cb->blendConstants[0] == 0.25f && cb->blendConstants[1] == 0.5f &&
           cb->blendConstants[2] == 0.75f && cb->blendConstants[3] == 1.0f);

    const VkPipelineDynamicStateCreateInfo *dy = c->pDynamicState;
    assert(dy && dy->sType == VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    assert(dy->pNext == NULL && dy->flags == 0xAu);
    assert(dy->dynamicStateCount == 3 && dy->pDynamicStates != NULL);
    assert(dy->pDynamicStates[0] == VK_DYNAMIC_STATE_VIEWPORT &&
           dy->pDynamicStates[1] == VK_DYNAMIC_STATE_SCISSOR &&
           dy->pDynamicStates[2] == VK_DYNAMIC_STATE_LINE_WIDTH);
    assert((uint64_t)(uintptr_t)c->layout == 0x0102030405060708ULL);
    assert((uint64_t)(uintptr_t)c->renderPass == 0x1112131415161718ULL);
    assert(c->subpass == 2);
    assert((uint64_t)(uintptr_t)c->basePipelineHandle == 0x2122232425262728ULL);
    assert(c->basePipelineIndex == -7);

    const VkGraphicsPipelineCreateInfo *c1 = &cis[1];
    assert(c1->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    assert(c1->pNext == NULL && c1->flags == 0x200u);
    assert(c1->stageCount == 1 && c1->pStages != NULL);
    assert(c1->pStages[0].sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    assert(c1->pStages[0].pNext == NULL && c1->pStages[0].flags == 0);
    assert(c1->pStages[0].stage == VK_SHADER_STAGE_VERTEX_BIT);
    assert((uint64_t)(uintptr_t)c1->pStages[0].module == 0x3132333435363738ULL);
    assert(c1->pStages[0].pName && !strcmp(c1->pStages[0].pName, "vs_derived"));
    assert(c1->pStages[0].pSpecializationInfo == NULL);
    assert(c1->pVertexInputState == NULL && c1->pInputAssemblyState == NULL &&
           c1->pTessellationState == NULL && c1->pViewportState == NULL &&
           c1->pRasterizationState == NULL && c1->pMultisampleState == NULL &&
           c1->pDepthStencilState == NULL && c1->pColorBlendState == NULL &&
           c1->pDynamicState == NULL);
    assert((uint64_t)(uintptr_t)c1->layout == 0x4142434445464748ULL);
    assert((uint64_t)(uintptr_t)c1->renderPass == 0x5152535455565758ULL);
    assert(c1->subpass == 5);
    assert((uint64_t)(uintptr_t)c1->basePipelineHandle == 0);
    assert(c1->basePipelineIndex == 0);

    out[0] = (VkPipeline)(uintptr_t)&fake_pipeline_obj1;
    out[1] = (VkPipeline)(uintptr_t)&fake_pipeline_obj2;
    return VK_SUCCESS;
}

static VkResult mock_enumerate_instance_version(uint32_t *v) { if (v) *v = VK_API_VERSION_1_1; return VK_SUCCESS; }
static void *mock_get_proc(void *user, vka_a32_scope scope, void *handle, const char *name) {
    (void)user;
    if (mock_alias_only) {
        if (!strcmp(name, "vkGetFenceStatus")) return NULL;
        if (!strcmp(name, "vkGetFenceStatusKHR")) return (void *)mock_get_fence_status;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) {
        if (mock_w5_expect_inst) {
            mock_w5_seen_inst = handle;
            mock_w5_seen_scope = (int)scope;
            return scope == VKA_A32_SCOPE_INSTANCE && handle == mock_w5_expect_inst
                       ? (void *)mock_get_physical_device_properties : NULL;
        }
        return NULL;
    }
    if (!strcmp(name, "vkEnumerateInstanceVersion")) return (void *)mock_enumerate_instance_version;   // the loader's trampoline reads it at global scope
    if (!strcmp(name, "vkCreateInstance")) return (void *)mock_create_instance;
    if (!strcmp(name, "vkEnumeratePhysicalDevices")) return (void *)mock_enumerate_physical_devices;
    if (!strcmp(name, "vkCreateDevice")) return (void *)mock_create_device;
    if (!strcmp(name, "vkDestroyDevice")) return (void *)mock_destroy_device_impl;
    if (!strcmp(name, "vkDestroyInstance")) return (void *)mock_destroy_instance_v;
    if (!strcmp(name, "vkCreateBuffer")) return (void *)mock_create_buffer;
    if (!strcmp(name, "vkCreateRenderPass")) return (void *)mock_create_render_pass;
    if (!strcmp(name, "vkCreateGraphicsPipelines")) return (void *)mock_create_graphics_pipelines;
    if (!strcmp(name, "vkAllocateMemory")) return (void *)mock_allocate_memory;
    if (!strcmp(name, "vkGetImageMemoryRequirements2")) return (void *)mock_get_image_memory_requirements2;
    if (!strcmp(name, "vkMapMemory")) return (void *)mock_map_memory;
    if (!strcmp(name, "vkUnmapMemory")) return (void *)mock_unmap_memory;
    if (!strcmp(name, "vkFlushMappedMemoryRanges")) return (void *)mock_flush_mapped_memory_ranges;
    if (!strcmp(name, "vkInvalidateMappedMemoryRanges")) return (void *)mock_invalidate_mapped_memory_ranges;
    if (mock_offer_placed_ext && !strcmp(name, "vkEnumerateDeviceExtensionProperties"))
        return (void *)mock_enumerate_device_ext;
    if (mock_offer_placed_ext && !strcmp(name, "vkGetPhysicalDeviceFeatures2"))
        return (void *)mock_get_physical_device_features2;
    if (!strcmp(name, "vkGetPhysicalDeviceProperties")) return (void *)mock_get_physical_device_properties;
    if (!strcmp(name, "vkGetDeviceQueue")) return (void *)mock_get_device_queue;
    if (!strcmp(name, "vkCreateCommandPool")) return (void *)mock_create_command_pool;
    if (!strcmp(name, "vkDestroyCommandPool")) return (void *)mock_destroy_command_pool;
    if (!strcmp(name, "vkAllocateCommandBuffers")) return (void *)mock_allocate_command_buffers;
    if (!strcmp(name, "vkResetCommandBuffer")) return (void *)mock_reset_command_buffer;
    if (!strcmp(name, "vkFreeCommandBuffers")) return (void *)mock_free_command_buffers;
    if (!strcmp(name, "vkGetFenceStatus")) return (void *)mock_get_fence_status;
    return NULL;
}

// WSI hook side
static VkResult mock_wsi_create_vi(void *user, void *instance_host, const VkViSurfaceCreateInfoNN *info,
                                   const VkAllocationCallbacks *al, VkSurfaceKHR *out) {
    (void)user;
    assert(instance_host == &fake_instance_obj);
    assert(info->sType == VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN);
    assert(info->flags == 0x7u);
    assert(info->pNext == NULL);
    assert(info->window == (void *)(uintptr_t)0x0B000100u);
    assert(al == NULL);
    *out = (VkSurfaceKHR)(uintptr_t)&fake_surface_obj;
    return VK_SUCCESS;
}
static int saw_present;
static VkResult mock_wsi_present(void *user, void *queue_host, const VkPresentInfoKHR *pi) {
    (void)user;
    assert(queue_host == &fake_queue_obj);
    assert(pi->sType == VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
    assert(pi->waitSemaphoreCount == 1 && (uint64_t)(uintptr_t)pi->pWaitSemaphores[0] == 0x1111222233334444ULL);
    assert(pi->swapchainCount == 1 && (uint64_t)(uintptr_t)pi->pSwapchains[0] == 0x5555666677778888ULL);
    assert(pi->pImageIndices[0] == 2);
    assert(pi->pResults != NULL);
    pi->pResults[0] = VK_SUCCESS;
    saw_present = 1;
    return VK_SUCCESS;
}
static int saw_unmap_hook, unmap_hook_calls;
static uint32_t last_unmap_hook_guest32;
static void mock_unmap_hook(void *user, uint32_t guest32) {
    (void)user;
    saw_unmap_hook = 1;
    unmap_hook_calls++;
    last_unmap_hook_guest32 = guest32;
}

// Mapped-memory broker hook for the second adapter session.
static vka_a32_map_request broker_last_req;
static uint32_t broker_guest32 = 0x09000000u;
static VkResult broker_ret = VK_SUCCESS;
static int broker_staged;
static int broker_map_calls, broker_unmap_calls, broker_sync_calls;
static uint32_t broker_last_unmap_guest;
static int broker_last_sync_to_device;
static uint64_t broker_last_sync_off, broker_last_sync_size;
static VkResult mock_map_hook(void *user, const vka_a32_map_request *req, vka_a32_map_result *out) {
    (void)user;
    broker_map_calls++;
    broker_last_req = *req;
    out->guest32 = 0;
    out->staged = 0;
    if (broker_ret != VK_SUCCESS) return broker_ret;
    out->guest32 = broker_guest32;
    out->staged = broker_staged;
    return VK_SUCCESS;
}
static void mock_broker_unmap(void *user, uint32_t guest32) {
    (void)user;
    broker_unmap_calls++;
    broker_last_unmap_guest = guest32;
}
static void mock_broker_sync(void *user, uint32_t guest32, uint64_t offset, uint64_t size,
                             int to_device) {
    (void)user;
    (void)guest32;
    broker_sync_calls++;
    broker_last_sync_off = offset;
    broker_last_sync_size = size;
    broker_last_sync_to_device = to_device;
}

// ---------- helpers ----------
static uint32_t lookup_gipa(uint32_t inst_tok, const char *name) {
    uint32_t tok = vka_a32_import_token("vkGetInstanceProcAddr");
    assert(tok);
    uint32_t n = gstr(name);
    ab_t b = {0};
    ab_u32(&b, inst_tok);
    ab_u32(&b, n);
    return call_tok(tok, &b);
}
static uint32_t lookup_global(const char *name) {
    uint32_t tok = vka_a32_import_token("vkGetInstanceProcAddr");
    assert(tok);
    uint32_t n = gstr(name);
    ab_t b = {0};
    ab_u32(&b, 0);
    ab_u32(&b, n);
    return call_tok(tok, &b);
}
static uint32_t lookup_gdpa(uint32_t dev_tok, const char *name) {
    uint32_t tok = vka_a32_import_token("vkGetDeviceProcAddr");
    assert(tok);
    uint32_t n = gstr(name);
    ab_t b = {0};
    ab_u32(&b, dev_tok);
    ab_u32(&b, n);
    return call_tok(tok, &b);
}

static void setup_min_instance_device(uint32_t *inst_tok_out, uint32_t *dev_tok_out) {
    vka32_ApplicationInfo *gapp = ghost(galloc(sizeof *gapp));
    gapp->sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    gapp->pApplicationName = gstr("galaxy-a32");
    gapp->applicationVersion = 7;
    gapp->pEngineName = gstr("hagi");
    gapp->engineVersion = 8;
    gapp->apiVersion = VK_API_VERSION_1_1;
    uint32_t layers_arr = galloc(4);
    *(uint32_t *)ghost(layers_arr) = gstr("VK_LAYER_NN_vi_swapchain");
    uint32_t exts_arr = galloc(8);
    ((uint32_t *)ghost(exts_arr))[0] = gstr("VK_KHR_surface");
    ((uint32_t *)ghost(exts_arr))[1] = gstr("VK_NN_vi_surface");
    vka32_InstanceCreateInfo *gici = ghost(galloc(sizeof *gici));
    gici->sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    gici->flags = 0x1234u;
    gici->pApplicationInfo = (uint32_t)((uint8_t *)gapp - g_guest32_base);
    gici->enabledLayerCount = 1;
    gici->ppEnabledLayerNames = layers_arr;
    gici->enabledExtensionCount = 2;
    gici->ppEnabledExtensionNames = exts_arr;
    uint32_t inst_out = galloc(8);
    ab_t b = {0};
    uint32_t t_create = vka_a32_import_token("vkCreateInstance");
    assert(t_create);
    ab_u32(&b, (uint32_t)((uint8_t *)gici - g_guest32_base));
    ab_u32(&b, 0);
    ab_u32(&b, inst_out);
    assert(call_tok(t_create, &b) == VK_SUCCESS);
    uint32_t inst_tok = *(uint32_t *)ghost(inst_out);
    assert(inst_tok != 0);
    uint32_t t_enumerate = lookup_gipa(inst_tok, "vkEnumeratePhysicalDevices");
    assert(t_enumerate);
    uint32_t count_addr = galloc(4), pd_addr = galloc(8);
    *(uint32_t *)ghost(count_addr) = 1;
    b = (ab_t){0};
    ab_u32(&b, inst_tok); ab_u32(&b, count_addr); ab_u32(&b, pd_addr);
    assert(call_tok(t_enumerate, &b) == VK_SUCCESS);
    uint32_t pd_tok = *(uint32_t *)ghost(pd_addr);
    assert(pd_tok != 0);
    vka32_DeviceQueueCreateInfo *gqci = ghost(galloc(sizeof *gqci));
    gqci->sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    gqci->queueFamilyIndex = 3;
    gqci->queueCount = 2;
    uint32_t prio = galloc(8);
    ((float *)ghost(prio))[0] = 0.75f;
    ((float *)ghost(prio))[1] = 0.25f;
    gqci->pQueuePriorities = prio;
    uint32_t dev_ext_arr = galloc(4);
    *(uint32_t *)ghost(dev_ext_arr) = gstr("VK_KHR_swapchain");
    vka32_DeviceCreateInfo *gdci = ghost(galloc(sizeof *gdci));
    gdci->sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    gdci->queueCreateInfoCount = 1;
    gdci->pQueueCreateInfos = (uint32_t)((uint8_t *)gqci - g_guest32_base);
    gdci->enabledExtensionCount = 1;
    gdci->ppEnabledExtensionNames = dev_ext_arr;
    VkPhysicalDeviceFeatures *gfeat = ghost(galloc(sizeof *gfeat));
    gfeat->robustBufferAccess = VK_TRUE;
    gdci->pEnabledFeatures = (uint32_t)((uint8_t *)gfeat - g_guest32_base);
    uint32_t dev_out = galloc(8);
    uint32_t t_create_dev = lookup_gipa(inst_tok, "vkCreateDevice");
    assert(t_create_dev);
    b = (ab_t){0};
    ab_u32(&b, pd_tok); ab_u32(&b, (uint32_t)((uint8_t *)gdci - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, dev_out);
    assert(call_tok(t_create_dev, &b) == VK_SUCCESS);
    uint32_t dev_tok = *(uint32_t *)ghost(dev_out);
    assert(dev_tok != 0);
    *inst_tok_out = inst_tok;
    *dev_tok_out = dev_tok;
}

static uint32_t map_tok_call(uint32_t dev_tok, uint32_t map_tok, uint64_t mem, uint64_t off,
                             uint64_t size, uint32_t pp, uint32_t flags, int expect) {
    ab_t b = {0};
    ab_u32(&b, dev_tok);
    ab_u64(&b, mem);
    ab_u64(&b, off);
    ab_u64(&b, size);
    ab_u32(&b, flags);
    ab_u32(&b, pp);
    uint32_t r = call_tok(map_tok, &b);
    if (expect >= 0) assert(r == (uint32_t)expect);
    return r;
}
static void unmap_tok_call(uint32_t dev_tok, uint32_t unmap_tok, uint64_t mem) {
    ab_t b = {0};
    ab_u32(&b, dev_tok);
    ab_u64(&b, mem);
    assert(call_tok(unmap_tok, &b) == VK_SUCCESS);
}
static void alloc_tok_call(uint32_t dev_tok, uint32_t alloc_tok, uint64_t size, uint32_t type,
                           uint64_t *handle_out) {
    vka32_MemoryAllocateInfo *g = ghost(galloc(sizeof *g));
    g->sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    g->pNext = 0;
    g->allocationSize = size;
    g->memoryTypeIndex = type;
    uint32_t out = galloc(8);
    ab_t b = {0};
    ab_u32(&b, dev_tok);
    ab_u32(&b, (uint32_t)((uint8_t *)g - g_guest32_base));
    ab_u32(&b, 0);
    ab_u32(&b, out);
    assert(call_tok(alloc_tok, &b) == VK_SUCCESS);
    *handle_out = *(uint64_t *)ghost(out);
}

int main(void) {
    // Reserve a real 4 GiB guest window like dm/host/hle_arm32.c and commit the aux region.
    g_guest32_base = mmap(NULL, 0x100010000ULL, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(g_guest32_base != MAP_FAILED);
    assert(mprotect(g_guest32_base + AUX_START, AUX_SIZE, PROT_READ | PROT_WRITE) == 0);

    vka_a32_host host;
    memset(&host, 0, sizeof host);
    host.log = mock_log;
    host.get_proc = mock_get_proc;
    host.wsi_create_vi_surface = mock_wsi_create_vi;
    host.wsi_queue_present = mock_wsi_present;
    host.unmap_memory = mock_unmap_hook;
    assert(vka_a32_init(&host) == 0);

    // 1. Direct import token + dynamic lookup, scopes, aliases, unsupported/unknown reporting.
    uint32_t t_gipa = vka_a32_import_token("vkGetInstanceProcAddr");
    assert(t_gipa >= ARM32_HLE_BASE && t_gipa < ARM32_HLE_END && (t_gipa & 3) == 0);
    assert(vka_a32_is_token(t_gipa));
    assert(vka_a32_proc_supported("vkCreateInstance"));
    assert(vka_a32_proc_supported("vkCreateRenderPass"));
    assert(vka_a32_proc_supported("vkCreateGraphicsPipelines"));
    assert(vka_a32_proc_scope("vkCreateBuffer") == VKA_A32_SCOPE_DEVICE);
    assert(vka_a32_proc_scope("vkCreateRenderPass") == VKA_A32_SCOPE_DEVICE);
    assert(vka_a32_proc_scope("vkCreateGraphicsPipelines") == VKA_A32_SCOPE_DEVICE);
    assert(lookup_gipa(0, "vkGetInstanceProcAddr") == t_gipa);
    uint32_t t_create = lookup_gipa(0, "vkCreateInstance");
    assert(t_create && t_create != t_gipa && vka_a32_is_token(t_create));
    assert(vka_a32_import_token("vkCreateInstance") == t_create);
    uint32_t t_create_rp = lookup_gipa(0, "vkCreateRenderPass");
    assert(t_create_rp && vka_a32_is_token(t_create_rp));
    assert(vka_a32_import_token("vkCreateRenderPass") == t_create_rp);
    uint32_t t_create_gp = lookup_gipa(0, "vkCreateGraphicsPipelines");
    assert(t_create_gp && t_create_gp != t_create_rp && vka_a32_is_token(t_create_gp));
    assert(vka_a32_import_token("vkCreateGraphicsPipelines") == t_create_gp);
    assert(red_logs == 0);
    int before_red = red_logs;
    assert(lookup_gipa(0, "vkNotARealProcedure") == 0);
    assert(red_logs == before_red); // unknown lookup is honest NULL + VLOG, not [RED]
    assert(vka_a32_import_token("vkNotARealProcedure") == 0);
    assert(red_logs == before_red + 1); // direct import unknown is [RED]
    // w3: the loader's strict import path returns a failing token for any unsupported vk* name.
    before_red = red_logs;
    uint32_t t_bad = vka_a32_import_token_strict("vkNotARealProcedure");
    assert(t_bad && vka_a32_is_token(t_bad));
    assert(red_logs == before_red + 1);
    arm32_ctx_t badctx;
    memset(&badctx, 0, sizeof badctx);
    assert(vka_a32_dispatch_token(t_bad, &badctx) == 1);
    assert(badctx.r[0] == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(red_logs == before_red + 2 && red_saw("unsupported Vulkan import"));
    assert(vka_a32_import_token_strict("notvk") == 0);
    assert(vka_a32_import_token_strict("vkCreateInstance") == t_create);

    // 2. Structure-bearing call + callbacks: vkCreateInstance with app info, arrays, allocator.
    vka32_ApplicationInfo *gapp = ghost(galloc(sizeof *gapp));
    gapp->sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    gapp->pApplicationName = gstr("galaxy-a32");
    gapp->applicationVersion = 7;
    gapp->pEngineName = gstr("hagi");
    gapp->engineVersion = 8;
    gapp->apiVersion = VK_API_VERSION_1_1;
    uint32_t layers_arr = galloc(4);
    *(uint32_t *)ghost(layers_arr) = gstr("VK_LAYER_NN_vi_swapchain");
    uint32_t exts_arr = galloc(8);
    ((uint32_t *)ghost(exts_arr))[0] = gstr("VK_KHR_surface");
    ((uint32_t *)ghost(exts_arr))[1] = gstr("VK_NN_vi_surface");
    vka32_InstanceCreateInfo *gici = ghost(galloc(sizeof *gici));
    gici->sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    gici->flags = 0x1234u;
    gici->pApplicationInfo = (uint32_t)((uint8_t *)gapp - g_guest32_base);
    gici->enabledLayerCount = 1;
    gici->ppEnabledLayerNames = layers_arr;
    gici->enabledExtensionCount = 2;
    gici->ppEnabledExtensionNames = exts_arr;
    vka32_AllocationCallbacks *galloc_cb = ghost(galloc(sizeof *galloc_cb));
    galloc_cb->pUserData = CB_USER;
    galloc_cb->pfnAllocation = FN_ALLOC;
    galloc_cb->pfnReallocation = FN_REALLOC;
    galloc_cb->pfnFree = FN_FREE;
    galloc_cb->pfnInternalAllocation = FN_INT_ALLOC;
    galloc_cb->pfnInternalFree = FN_INT_FREE;
    // s1: an invalid output pointer must fail before the host creates the instance.
    int create_inst_before = mock_create_instance_calls;
    before_red = red_logs;
    ab_t b = {0};
    ab_u32(&b, (uint32_t)((uint8_t *)gici - g_guest32_base));
    ab_u32(&b, (uint32_t)((uint8_t *)galloc_cb - g_guest32_base));
    ab_u32(&b, 0);
    assert(call_tok(t_create, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(mock_create_instance_calls == create_inst_before);
    assert(red_logs == before_red + 1);

    uint32_t inst_out = galloc(8);
    b = (ab_t){0};
    ab_u32(&b, (uint32_t)((uint8_t *)gici - g_guest32_base));
    ab_u32(&b, (uint32_t)((uint8_t *)galloc_cb - g_guest32_base));
    ab_u32(&b, inst_out);
    assert(call_tok(t_create, &b) == VK_SUCCESS);
    uint32_t inst_tok = *(uint32_t *)ghost(inst_out);
    assert(inst_tok != 0);
    assert(cb.alloc_calls == 1 && cb.alloc_user == CB_USER && cb.alloc_size == 1024 &&
           cb.alloc_align == 16 && cb.alloc_scope == VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    assert(cb.realloc_calls == 1 && cb.realloc_user == CB_USER && cb.realloc_old == CB_ALLOC_RET &&
           cb.realloc_size == 2048 && cb.realloc_align == 32 &&
           cb.realloc_scope == VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    assert(cb.free_calls == 1 && cb.free_user == CB_USER && cb.free_mem == 0x0B0A0200u);
    assert(cb.int_alloc_calls == 1 && cb.int_alloc_size == 4096 &&
           cb.int_alloc_type == VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE &&
           cb.int_alloc_scope == VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
    assert(cb.int_free_calls == 1 && cb.int_free_size == 8192 &&
           cb.int_free_type == VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE &&
           cb.int_free_scope == VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);

    // 3. Physical device array conversion + device creation + structure-bearing vkCreateBuffer.
    uint32_t t_enumerate = lookup_gipa(inst_tok, "vkEnumeratePhysicalDevices");
    assert(t_enumerate);
    uint32_t count_addr = galloc(4), pd_addr = galloc(8);
    *(uint32_t *)ghost(count_addr) = 4;
    b = (ab_t){0};
    ab_u32(&b, inst_tok); ab_u32(&b, count_addr); ab_u32(&b, pd_addr);
    assert(call_tok(t_enumerate, &b) == VK_SUCCESS);
    assert(*(uint32_t *)ghost(count_addr) == 1);
    uint32_t pd_tok = *(uint32_t *)ghost(pd_addr);
    assert(pd_tok != 0);
    assert(pd_tok != inst_tok);
    // vkGetPhysicalDeviceProperties has an ILP32/LP64 layout difference (size_t in limits).
    uint32_t t_props = lookup_gipa(inst_tok, "vkGetPhysicalDeviceProperties");
    assert(t_props);
    uint32_t props_addr = galloc(816);
    b = (ab_t){0};
    ab_u32(&b, pd_tok); ab_u32(&b, props_addr);
    assert(call_tok(t_props, &b) == VK_SUCCESS);
    assert(saw_props == 1);
    assert(*(uint32_t *)ghost(props_addr + 0) == VK_API_VERSION_1_1);
    assert(!memcmp(ghost(props_addr + 20), "XY", 2));
    assert(*(uint32_t *)ghost(props_addr + 296 + 300) == 0x12345678u);
    assert(*(uint64_t *)ghost(props_addr + 296 + 304) == 0x1122334455667788ULL);
    assert(*(uint64_t *)ghost(props_addr + 296 + 488) == 0x99ULL);
    assert(*(uint32_t *)ghost(props_addr + 792) == 1);
    vka32_DeviceQueueCreateInfo *gqci = ghost(galloc(sizeof *gqci));
    gqci->sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    gqci->queueFamilyIndex = 3;
    gqci->queueCount = 2;
    uint32_t prio = galloc(8);
    ((float *)ghost(prio))[0] = 0.75f;
    ((float *)ghost(prio))[1] = 0.25f;
    gqci->pQueuePriorities = prio;
    uint32_t dev_ext_arr = galloc(4);
    *(uint32_t *)ghost(dev_ext_arr) = gstr("VK_KHR_swapchain");
    vka32_DeviceCreateInfo *gdci = ghost(galloc(sizeof *gdci));
    uint32_t gqci_addr = (uint32_t)((uint8_t *)gqci - g_guest32_base);
    gdci->sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    gdci->queueCreateInfoCount = 1;
    gdci->pQueueCreateInfos = gqci_addr;
    gdci->enabledExtensionCount = 1;
    gdci->ppEnabledExtensionNames = dev_ext_arr;
    VkPhysicalDeviceFeatures *gfeat = ghost(galloc(sizeof *gfeat));
    gfeat->robustBufferAccess = VK_TRUE;
    gdci->pEnabledFeatures = (uint32_t)((uint8_t *)gfeat - g_guest32_base);
    uint32_t dev_out = galloc(8);
    uint32_t t_create_dev = lookup_gipa(inst_tok, "vkCreateDevice");
    assert(t_create_dev);
    int create_dev_before = mock_create_device_calls;
    b = (ab_t){0};
    ab_u32(&b, pd_tok); ab_u32(&b, (uint32_t)((uint8_t *)gdci - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, 0);
    assert(call_tok(t_create_dev, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(mock_create_device_calls == create_dev_before);
    b = (ab_t){0};
    ab_u32(&b, pd_tok); ab_u32(&b, (uint32_t)((uint8_t *)gdci - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, dev_out);
    assert(call_tok(t_create_dev, &b) == VK_SUCCESS);
    uint32_t dev_tok = *(uint32_t *)ghost(dev_out);
    assert(dev_tok != 0);

    uint32_t t_create_buffer = lookup_gdpa(dev_tok, "vkCreateBuffer");
    assert(t_create_buffer);
    int create_buf_before = mock_create_buffer_calls;
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, 0); ab_u32(&b, 0); ab_u32(&b, 0);
    assert(call_tok(t_create_buffer, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(mock_create_buffer_calls == create_buf_before);
    vka32_BufferCreateInfo *gbci = ghost(galloc(sizeof *gbci));
    gbci->sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    gbci->flags = 0x55u;
    gbci->size = 0x1122334455667788ULL;
    gbci->usage = 0x123u;
    gbci->sharingMode = VK_SHARING_MODE_CONCURRENT;
    gbci->queueFamilyIndexCount = 2;
    uint32_t qfi = galloc(8);
    ((uint32_t *)ghost(qfi))[0] = 1; ((uint32_t *)ghost(qfi))[1] = 4;
    gbci->pQueueFamilyIndices = qfi;
    uint32_t buf_out = galloc(8);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, (uint32_t)((uint8_t *)gbci - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, buf_out);
    assert(call_tok(t_create_buffer, &b) == VK_SUCCESS);
    assert(*(uint64_t *)ghost(buf_out) == (uint64_t)(uintptr_t)&fake_buffer_obj);

    // 3b. vkCreateRenderPass: full ILP32 conversion (attachments, subpasses incl. preserve,
    // dependencies, covered pNext) + honest failure on unknown pNext.
    uint32_t t_create_rp_dev = lookup_gdpa(dev_tok, "vkCreateRenderPass");
    assert(t_create_rp_dev == t_create_rp);
    uint32_t rp_att_addr = galloc(2 * sizeof(vka32_AttachmentDescription));
    vka32_AttachmentDescription *gatt = ghost(rp_att_addr);
    gatt[0].flags = 0x1Au; gatt[0].format = VK_FORMAT_B8G8R8A8_UNORM;
    gatt[0].samples = VK_SAMPLE_COUNT_1_BIT;
    gatt[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; gatt[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    gatt[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    gatt[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    gatt[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    gatt[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    gatt[1].flags = 0x2Bu; gatt[1].format = VK_FORMAT_D32_SFLOAT;
    gatt[1].samples = VK_SAMPLE_COUNT_4_BIT;
    gatt[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    gatt[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    gatt[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    gatt[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    gatt[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    gatt[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    uint32_t rp_in0_addr = galloc(sizeof(vka32_AttachmentReference));
    vka32_AttachmentReference *gref_in0 = ghost(rp_in0_addr);
    gref_in0->attachment = 1; gref_in0->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    uint32_t rp_col_addr = galloc(2 * sizeof(vka32_AttachmentReference));
    vka32_AttachmentReference *gref_col = ghost(rp_col_addr);
    gref_col[0].attachment = 0; gref_col[0].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    gref_col[1].attachment = 1; gref_col[1].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t rp_res_addr = galloc(2 * sizeof(vka32_AttachmentReference));
    vka32_AttachmentReference *gref_res = ghost(rp_res_addr);
    gref_res[0].attachment = 1; gref_res[0].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    gref_res[1].attachment = 0; gref_res[1].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t rp_ds_ref_addr = galloc(sizeof(vka32_AttachmentReference));
    vka32_AttachmentReference *gref_ds = ghost(rp_ds_ref_addr);
    gref_ds->attachment = 1; gref_ds->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    uint32_t rp_preserve_addr = galloc(8);
    uint32_t *gpres = ghost(rp_preserve_addr);
    gpres[0] = 1; gpres[1] = 0;
    uint32_t rp_col1_addr = galloc(2 * sizeof(vka32_AttachmentReference));
    vka32_AttachmentReference *gref_col1 = ghost(rp_col1_addr);
    gref_col1[0].attachment = 0; gref_col1[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    uint32_t rp_preserve1_addr = galloc(4);
    *(uint32_t *)ghost(rp_preserve1_addr) = 0;

    uint32_t rp_sub_addr = galloc(2 * sizeof(vka32_SubpassDescription));
    vka32_SubpassDescription *gsub = ghost(rp_sub_addr);
    gsub[0].flags = 0x51u; gsub[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    gsub[0].inputAttachmentCount = 1; gsub[0].pInputAttachments = rp_in0_addr;
    gsub[0].colorAttachmentCount = 2; gsub[0].pColorAttachments = rp_col_addr;
    gsub[0].pResolveAttachments = rp_res_addr;
    gsub[0].pDepthStencilAttachment = rp_ds_ref_addr;
    gsub[0].preserveAttachmentCount = 2; gsub[0].pPreserveAttachments = rp_preserve_addr;
    gsub[1].flags = 0x62u; gsub[1].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    gsub[1].colorAttachmentCount = 1; gsub[1].pColorAttachments = rp_col1_addr;
    gsub[1].preserveAttachmentCount = 1; gsub[1].pPreserveAttachments = rp_preserve1_addr;

    uint32_t rp_dep_addr = galloc(sizeof(vka32_SubpassDependency));
    vka32_SubpassDependency *gdep = ghost(rp_dep_addr);
    gdep->srcSubpass = 0; gdep->dstSubpass = 1;
    gdep->srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    gdep->dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    gdep->srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    gdep->dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    gdep->dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

    uint32_t rp_pn_addr = galloc(16);
    vka32_BaseInStructure *rppn = ghost(rp_pn_addr);
    rppn->sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO; rppn->pNext = 0;
    *(uint32_t *)ghost(rp_pn_addr + 8) = 0x2u;
    *(uint32_t *)ghost(rp_pn_addr + 12) = 3u;

    uint32_t rp_ci_addr = galloc(sizeof(vka32_RenderPassCreateInfo));
    vka32_RenderPassCreateInfo *grp = ghost(rp_ci_addr);
    grp->sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    grp->pNext = rp_pn_addr;
    grp->flags = 0x40u;
    grp->attachmentCount = 2; grp->pAttachments = rp_att_addr;
    grp->subpassCount = 2; grp->pSubpasses = rp_sub_addr;
    grp->dependencyCount = 1; grp->pDependencies = rp_dep_addr;
    uint32_t rp_out = galloc(8);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, rp_ci_addr); ab_u32(&b, 0); ab_u32(&b, rp_out);
    assert(call_tok(t_create_rp_dev, &b) == VK_SUCCESS);
    assert(mock_rp_calls == 1);
    assert(*(uint64_t *)ghost(rp_out) == (uint64_t)(uintptr_t)&fake_renderpass_obj);

    uint32_t bad_pnext = galloc(16);
    vka32_BaseInStructure *gbadpn = ghost(bad_pnext);
    gbadpn->sType = 0x7FFFFFFEu; gbadpn->pNext = 0;
    grp->pNext = bad_pnext;
    before_red = red_logs;
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, rp_ci_addr); ab_u32(&b, 0); ab_u32(&b, rp_out);
    assert(call_tok(t_create_rp_dev, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(mock_rp_calls == 1);
    assert(red_logs == before_red + 2 && red_saw("unsupported pNext"));

    // 3c. vkCreateGraphicsPipelines: multiple create infos, full ILP32 state/stage/specialization
    // conversion, then honest failures for unknown pNext and invalid specialization mapping.
    uint32_t t_create_gp_dev = lookup_gdpa(dev_tok, "vkCreateGraphicsPipelines");
    assert(t_create_gp_dev == t_create_gp);
    uint32_t spec_data_addr = galloc(sizeof g_spec_data);
    memcpy(ghost(spec_data_addr), g_spec_data, sizeof g_spec_data);
    uint32_t spec_entries_addr = galloc(2 * sizeof(vka32_SpecializationMapEntry));
    vka32_SpecializationMapEntry *gse = ghost(spec_entries_addr);
    gse[0].constantID = 11; gse[0].offset = 0; gse[0].size = 4;
    gse[1].constantID = 22; gse[1].offset = 4; gse[1].size = 8;
    uint32_t spec_info_addr = galloc(sizeof(vka32_SpecializationInfo));
    vka32_SpecializationInfo *gspec = ghost(spec_info_addr);
    gspec->mapEntryCount = 2; gspec->pMapEntries = spec_entries_addr;
    gspec->dataSize = sizeof g_spec_data; gspec->pData = spec_data_addr;

    uint32_t stages_addr = galloc(2 * sizeof(vka32_PipelineShaderStageCreateInfo));
    vka32_PipelineShaderStageCreateInfo *gstg = ghost(stages_addr);
    gstg[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    gstg[0].flags = 0x1u; gstg[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    gstg[0].module = 0x1111222233334444ULL;
    gstg[0].pName = gstr("vs_main"); gstg[0].pSpecializationInfo = spec_info_addr;
    gstg[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    gstg[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    gstg[1].module = 0x5555666677778888ULL;
    gstg[1].pName = gstr("fs_main");

    uint32_t vbind_addr = galloc(2 * sizeof(vka32_VertexInputBindingDescription));
    vka32_VertexInputBindingDescription *gvb = ghost(vbind_addr);
    gvb[0].binding = 0; gvb[0].stride = 16; gvb[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    gvb[1].binding = 1; gvb[1].stride = 4; gvb[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
    uint32_t vattr_addr = galloc(2 * sizeof(vka32_VertexInputAttributeDescription));
    vka32_VertexInputAttributeDescription *gva = ghost(vattr_addr);
    gva[0].location = 0; gva[0].binding = 0; gva[0].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    gva[0].offset = 0;
    gva[1].location = 3; gva[1].binding = 1; gva[1].format = VK_FORMAT_R32_SINT;
    gva[1].offset = 8;
    uint32_t vstate_addr = galloc(sizeof(vka32_PipelineVertexInputStateCreateInfo));
    vka32_PipelineVertexInputStateCreateInfo *gvi = ghost(vstate_addr);
    gvi->sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    gvi->flags = 0x9u;
    gvi->vertexBindingDescriptionCount = 2; gvi->pVertexBindingDescriptions = vbind_addr;
    gvi->vertexAttributeDescriptionCount = 2; gvi->pVertexAttributeDescriptions = vattr_addr;

    uint32_t ia_addr = galloc(sizeof(vka32_PipelineInputAssemblyStateCreateInfo));
    vka32_PipelineInputAssemblyStateCreateInfo *gia = ghost(ia_addr);
    gia->sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    gia->flags = 0x3u; gia->topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    gia->primitiveRestartEnable = VK_TRUE;

    uint32_t tess_addr = galloc(sizeof(vka32_PipelineTessellationStateCreateInfo));
    vka32_PipelineTessellationStateCreateInfo *gtes = ghost(tess_addr);
    gtes->sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
    gtes->flags = 0x4u; gtes->patchControlPoints = 3;

    uint32_t vp_addr = galloc(sizeof(VkViewport));
    VkViewport *gvp = ghost(vp_addr);
    gvp->x = 1.5f; gvp->y = 2.5f; gvp->width = 640.0f; gvp->height = 480.0f;
    gvp->minDepth = 0.25f; gvp->maxDepth = 0.75f;
    uint32_t sc_addr = galloc(sizeof(VkRect2D));
    VkRect2D *gsc = ghost(sc_addr);
    gsc->offset.x = 1; gsc->offset.y = 2; gsc->extent.width = 640; gsc->extent.height = 480;
    uint32_t viewport_state_addr = galloc(sizeof(vka32_PipelineViewportStateCreateInfo));
    vka32_PipelineViewportStateCreateInfo *gview = ghost(viewport_state_addr);
    gview->sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    gview->flags = 0x5u;
    gview->viewportCount = 1; gview->pViewports = vp_addr;
    gview->scissorCount = 1; gview->pScissors = sc_addr;

    uint32_t rast_addr = galloc(sizeof(vka32_PipelineRasterizationStateCreateInfo));
    vka32_PipelineRasterizationStateCreateInfo *grast = ghost(rast_addr);
    grast->sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    grast->flags = 0x6u;
    grast->depthClampEnable = VK_FALSE; grast->rasterizerDiscardEnable = VK_FALSE;
    grast->polygonMode = VK_POLYGON_MODE_FILL; grast->cullMode = VK_CULL_MODE_BACK_BIT;
    grast->frontFace = VK_FRONT_FACE_CLOCKWISE; grast->depthBiasEnable = VK_TRUE;
    grast->depthBiasConstantFactor = 1.25f; grast->depthBiasClamp = 2.5f;
    grast->depthBiasSlopeFactor = 0.5f; grast->lineWidth = 1.5f;

    uint32_t sample_mask_addr = galloc(4);
    *(uint32_t *)ghost(sample_mask_addr) = 0xFu;
    uint32_t ms_addr = galloc(sizeof(vka32_PipelineMultisampleStateCreateInfo));
    vka32_PipelineMultisampleStateCreateInfo *gms = ghost(ms_addr);
    gms->sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    gms->flags = 0x7u;
    gms->rasterizationSamples = VK_SAMPLE_COUNT_4_BIT; gms->sampleShadingEnable = VK_TRUE;
    gms->minSampleShading = 0.75f; gms->pSampleMask = sample_mask_addr;
    gms->alphaToCoverageEnable = VK_TRUE; gms->alphaToOneEnable = VK_FALSE;

    uint32_t ds_addr = galloc(sizeof(vka32_PipelineDepthStencilStateCreateInfo));
    vka32_PipelineDepthStencilStateCreateInfo *gds = ghost(ds_addr);
    gds->sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    gds->flags = 0x8u;
    gds->depthTestEnable = VK_TRUE; gds->depthWriteEnable = VK_TRUE;
    gds->depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    gds->depthBoundsTestEnable = VK_FALSE; gds->stencilTestEnable = VK_TRUE;
    gds->front.failOp = VK_STENCIL_OP_KEEP; gds->front.passOp = VK_STENCIL_OP_REPLACE;
    gds->front.depthFailOp = VK_STENCIL_OP_ZERO; gds->front.compareOp = VK_COMPARE_OP_EQUAL;
    gds->front.compareMask = 0x0Fu; gds->front.writeMask = 0xFFu; gds->front.reference = 0x3Cu;
    gds->back.failOp = VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    gds->back.passOp = VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    gds->back.depthFailOp = VK_STENCIL_OP_INVERT;
    gds->back.compareOp = VK_COMPARE_OP_ALWAYS;
    gds->back.compareMask = 0x55u; gds->back.writeMask = 0xAAu;
    gds->back.reference = 0xC3u;
    gds->minDepthBounds = 0.25f; gds->maxDepthBounds = 0.75f;

    uint32_t cba_addr = galloc(2 * sizeof(vka32_PipelineColorBlendAttachmentState));
    vka32_PipelineColorBlendAttachmentState *gcba = ghost(cba_addr);
    gcba[0].blendEnable = VK_TRUE;
    gcba[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    gcba[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    gcba[0].colorBlendOp = VK_BLEND_OP_ADD;
    gcba[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    gcba[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    gcba[0].alphaBlendOp = VK_BLEND_OP_SUBTRACT;
    gcba[0].colorWriteMask = 0xFu;
    gcba[1].blendEnable = VK_FALSE; gcba[1].colorWriteMask = 0x3u;
    uint32_t cb_addr = galloc(sizeof(vka32_PipelineColorBlendStateCreateInfo));
    vka32_PipelineColorBlendStateCreateInfo *gcb = ghost(cb_addr);
    gcb->sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    gcb->flags = 0x9u; gcb->logicOpEnable = VK_FALSE; gcb->logicOp = VK_LOGIC_OP_COPY;
    gcb->attachmentCount = 2; gcb->pAttachments = cba_addr;
    gcb->blendConstants[0] = 0.25f; gcb->blendConstants[1] = 0.5f;
    gcb->blendConstants[2] = 0.75f; gcb->blendConstants[3] = 1.0f;

    uint32_t dyn_arr = galloc(12);
    uint32_t *gdyn = ghost(dyn_arr);
    gdyn[0] = VK_DYNAMIC_STATE_VIEWPORT; gdyn[1] = VK_DYNAMIC_STATE_SCISSOR;
    gdyn[2] = VK_DYNAMIC_STATE_LINE_WIDTH;
    uint32_t dyn_addr = galloc(sizeof(vka32_PipelineDynamicStateCreateInfo));
    vka32_PipelineDynamicStateCreateInfo *gdsn = ghost(dyn_addr);
    gdsn->sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    gdsn->flags = 0xAu; gdsn->dynamicStateCount = 3; gdsn->pDynamicStates = dyn_arr;

    uint32_t gp_ci_addr = galloc(2 * sizeof(vka32_GraphicsPipelineCreateInfo));
    vka32_GraphicsPipelineCreateInfo *gpc = ghost(gp_ci_addr);
    gpc[0].sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpc[0].flags = 0x123u; gpc[0].stageCount = 2; gpc[0].pStages = stages_addr;
    gpc[0].pVertexInputState = vstate_addr;
    gpc[0].pInputAssemblyState = ia_addr;
    gpc[0].pTessellationState = tess_addr;
    gpc[0].pViewportState = viewport_state_addr;
    gpc[0].pRasterizationState = rast_addr;
    gpc[0].pMultisampleState = ms_addr;
    gpc[0].pDepthStencilState = ds_addr;
    gpc[0].pColorBlendState = cb_addr;
    gpc[0].pDynamicState = dyn_addr;
    gpc[0].layout = 0x0102030405060708ULL;
    gpc[0].renderPass = 0x1112131415161718ULL;
    gpc[0].subpass = 2;
    gpc[0].basePipelineHandle = 0x2122232425262728ULL;
    gpc[0].basePipelineIndex = -7;

    uint32_t stage1_addr = galloc(sizeof(vka32_PipelineShaderStageCreateInfo));
    vka32_PipelineShaderStageCreateInfo *gstg1 = ghost(stage1_addr);
    gstg1->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    gstg1->stage = VK_SHADER_STAGE_VERTEX_BIT;
    gstg1->module = 0x3132333435363738ULL;
    gstg1->pName = gstr("vs_derived");
    gpc[1].sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpc[1].flags = 0x200u; gpc[1].stageCount = 1; gpc[1].pStages = stage1_addr;
    gpc[1].layout = 0x4142434445464748ULL;
    gpc[1].renderPass = 0x5152535455565758ULL;
    gpc[1].subpass = 5;
    gpc[1].basePipelineHandle = 0;
    gpc[1].basePipelineIndex = 0;

    uint32_t pipes_out = galloc(16);
    b = (ab_t){0};
    ab_u32(&b, dev_tok);
    ab_u64(&b, 0x123456789ABCDEF0ULL);   // VkPipelineCache, opaque 64-bit handle
    ab_u32(&b, 2); ab_u32(&b, gp_ci_addr); ab_u32(&b, 0); ab_u32(&b, pipes_out);
    assert(call_tok(t_create_gp_dev, &b) == VK_SUCCESS);
    assert(mock_gp_calls == 1);
    assert(*(uint64_t *)ghost(pipes_out) == (uint64_t)(uintptr_t)&fake_pipeline_obj1);
    assert(*(uint64_t *)ghost(pipes_out + 8) == (uint64_t)(uintptr_t)&fake_pipeline_obj2);

    uint32_t bad_pnext2 = galloc(16);
    vka32_BaseInStructure *gbadpn2 = ghost(bad_pnext2);
    gbadpn2->sType = 0x7FFFFFFDu; gbadpn2->pNext = 0;
    gpc[0].pNext = bad_pnext2;
    before_red = red_logs;
    b = (ab_t){0};
    ab_u32(&b, dev_tok);
    ab_u64(&b, 0x123456789ABCDEF0ULL);
    ab_u32(&b, 2); ab_u32(&b, gp_ci_addr); ab_u32(&b, 0); ab_u32(&b, pipes_out);
    assert(call_tok(t_create_gp_dev, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(mock_gp_calls == 1);
    assert(red_logs == before_red + 2 && red_saw("unsupported pNext"));
    gpc[0].pNext = 0;

    gspec->mapEntryCount = 1; gspec->pMapEntries = 0;
    before_red = red_logs;
    b = (ab_t){0};
    ab_u32(&b, dev_tok);
    ab_u64(&b, 0x123456789ABCDEF0ULL);
    ab_u32(&b, 2); ab_u32(&b, gp_ci_addr); ab_u32(&b, 0); ab_u32(&b, pipes_out);
    assert(call_tok(t_create_gp_dev, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(mock_gp_calls == 1);
    assert(red_logs == before_red + 1);
    gspec->mapEntryCount = 2; gspec->pMapEntries = spec_entries_addr;

    // 4. pNext conversion: input VkMemoryDedicatedAllocateInfo + output VkMemoryDedicatedRequirements.
    uint32_t t_alloc_mem = lookup_gdpa(dev_tok, "vkAllocateMemory");
    assert(t_alloc_mem);
    vka32_ImageMemoryRequirementsInfo2 *gimri = ghost(galloc(sizeof *gimri));
    // Use a pNext input node on VkMemoryAllocateInfo first.
    uint32_t ded32 = galloc(64);
    memset(ghost(ded32), 0, 64);
    // Build via explicit guest layout: sType, pNext32, image64, buffer64 at offsets 8,16. Use a temp vka32-like struct.
    struct { uint32_t sType, pNext; uint64_t image, buffer; } *gded = ghost(ded32);
    gded->sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    gded->pNext = 0;
    gded->image = (uint64_t)(uintptr_t)&fake_image_obj;
    gded->buffer = (uint64_t)(uintptr_t)&fake_buffer_obj;
    vka32_MemoryAllocateInfo *gmai = ghost(galloc(sizeof *gmai));
    gmai->sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    gmai->pNext = ded32;
    gmai->allocationSize = 0x0000000200001000ULL;
    gmai->memoryTypeIndex = 2;
    uint32_t mem_out = galloc(8);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, (uint32_t)((uint8_t *)gmai - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, mem_out);
    assert(call_tok(t_alloc_mem, &b) == VK_SUCCESS);
    assert(saw_dedicated_alloc_pnext == 1);
    assert(*(uint64_t *)ghost(mem_out) == (uint64_t)(uintptr_t)&fake_memory_obj);

    // Unknown input pNext must fail honestly with [RED], not read a guessed layout.
    uint32_t bad_pn = galloc(16);
    struct { uint32_t sType, pNext; uint64_t pad; } *gbad = ghost(bad_pn);
    gbad->sType = 0x7FFFFFFFu; gbad->pNext = 0;
    gmai->pNext = bad_pn;
    before_red = red_logs;
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, (uint32_t)((uint8_t *)gmai - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, mem_out);
    assert(call_tok(t_alloc_mem, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(red_logs == before_red + 2 && red_saw("unsupported pNext"));

    // Output pNext chain: vkGetImageMemoryRequirements2 with VkMemoryDedicatedRequirements.
    (void)gimri;
    uint32_t g_info_addr = galloc(sizeof(vka32_ImageMemoryRequirementsInfo2));
    vka32_ImageMemoryRequirementsInfo2 *gimri2 = ghost(g_info_addr);
    gimri2->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
    gimri2->image = (uint64_t)(uintptr_t)&fake_image_obj;
    uint32_t out_mr = galloc(sizeof(vka32_MemoryRequirements2));
    uint32_t out_node = galloc(sizeof(vka32_MemoryDedicatedRequirements));
    vka32_MemoryRequirements2 *gmr2 = ghost(out_mr);
    vka32_MemoryDedicatedRequirements *gnode = ghost(out_node);
    gmr2->sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    gmr2->pNext = out_node;
    gnode->sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    gnode->pNext = 0;
    uint32_t t_imr2 = lookup_gdpa(dev_tok, "vkGetImageMemoryRequirements2");
    assert(t_imr2);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, g_info_addr); ab_u32(&b, out_mr);
    assert(call_tok(t_imr2, &b) == VK_SUCCESS);
    assert(gmr2->memoryRequirements.size == 0x20000);
    assert(gmr2->memoryRequirements.alignment == 0x1000);
    assert(gmr2->memoryRequirements.memoryTypeBits == 0xA5);
    assert(gnode->prefersDedicatedAllocation == VK_TRUE);
    assert(gnode->requiresDedicatedAllocation == VK_TRUE);
    assert(gnode->pNext == 0);

    // 5. WSI hook dispatch: VI surface + queue present through the hook table.
    uint32_t t_surface = lookup_gipa(inst_tok, "vkCreateViSurfaceNN");
    assert(t_surface);
    vka32_ViSurfaceCreateInfoNN *gvis = ghost(galloc(sizeof *gvis));
    gvis->sType = VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN;
    gvis->flags = 7;
    uint32_t win_addr = 0x0B000100u;
    gvis->window = win_addr;
    uint32_t surf_out = galloc(8);
    b = (ab_t){0};
    ab_u32(&b, inst_tok); ab_u32(&b, (uint32_t)((uint8_t *)gvis - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, surf_out);
    assert(call_tok(t_surface, &b) == VK_SUCCESS);
    assert(*(uint64_t *)ghost(surf_out) == (uint64_t)(uintptr_t)&fake_surface_obj);

    uint32_t t_getq = lookup_gdpa(dev_tok, "vkGetDeviceQueue");
    assert(t_getq);
    uint32_t q_out = galloc(4);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, 2); ab_u32(&b, 0); ab_u32(&b, q_out);
    assert(call_tok(t_getq, &b) == VK_SUCCESS);
    uint32_t q_tok = *(uint32_t *)ghost(q_out);
    assert(q_tok != 0);
    uint32_t t_present = lookup_gdpa(dev_tok, "vkQueuePresentKHR");
    assert(t_present);
    uint32_t gpi_addr = galloc(sizeof(vka32_PresentInfoKHR));
    vka32_PresentInfoKHR *gpi = ghost(gpi_addr);
    uint32_t sem_arr = galloc(8), sc_arr = galloc(8), img_arr = galloc(4), res_arr = galloc(4);
    *(uint64_t *)ghost(sem_arr) = 0x1111222233334444ULL;
    *(uint64_t *)ghost(sc_arr) = 0x5555666677778888ULL;
    *(uint32_t *)ghost(img_arr) = 2;
    *(int32_t *)ghost(res_arr) = -1;
    gpi->sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    gpi->waitSemaphoreCount = 1; gpi->pWaitSemaphores = sem_arr;
    gpi->swapchainCount = 1; gpi->pSwapchains = sc_arr;
    gpi->pImageIndices = img_arr; gpi->pResults = res_arr;
    b = (ab_t){0};
    ab_u32(&b, q_tok); ab_u32(&b, gpi_addr);
    assert(call_tok(t_present, &b) == VK_SUCCESS);
    assert(saw_present == 1 && *(int32_t *)ghost(res_arr) == VK_SUCCESS);

    // 6. Mapped-memory conversion (AAPCS32 u64 alignment), inside window, outside failure, unmap hook.
    uint32_t t_map = lookup_gdpa(dev_tok, "vkMapMemory");
    assert(t_map);
    uint32_t pp = galloc(4);
    *(uint32_t *)ghost(pp) = 0xFFFFFFFFu;
    map_outside = 0;
    b = (ab_t){0};
    ab_u32(&b, dev_tok);        // r0: VkDevice
    ab_u64(&b, (uint64_t)(uintptr_t)&fake_memory_obj); // 8-byte aligned: r2:r3 (r1 gap)
    ab_u64(&b, 0x2000);         // stack timeout/offset
    ab_u64(&b, 0x1000);
    ab_u32(&b, 0);              // flags
    ab_u32(&b, pp);             // void** -> guest32 address
    assert(call_tok(t_map, &b) == VK_SUCCESS);
    assert(*(uint32_t *)ghost(pp) == 0x0B0B0000u);
    assert(mock_last_map_mem == (uint64_t)(uintptr_t)&fake_memory_obj);
    assert(mock_last_map_off == 0x2000 && mock_last_map_size == 0x1000 && mock_last_map_flags == 0);

    // flush range with 64-bit memory/offset/size in ILP32 struct layout
    uint32_t t_flush = lookup_gdpa(dev_tok, "vkFlushMappedMemoryRanges");
    assert(t_flush);
    uint32_t range_addr = galloc(sizeof(vka32_MappedMemoryRange));
    vka32_MappedMemoryRange *gr = ghost(range_addr);
    gr->sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    gr->memory = (uint64_t)(uintptr_t)&fake_memory_obj;
    gr->offset = 0x2000; gr->size = 0x1000;
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, 1); ab_u32(&b, range_addr);
    assert(call_tok(t_flush, &b) == VK_SUCCESS && saw_flush == 1);
    assert(last_flush_off == 0x2000 && last_flush_size == 0x1000);

    uint32_t t_unmap = lookup_gdpa(dev_tok, "vkUnmapMemory");
    assert(t_unmap);
    b = (ab_t){0};
    ab_u32(&b, dev_tok);
    ab_u64(&b, (uint64_t)(uintptr_t)&fake_memory_obj);
    assert(call_tok(t_unmap, &b) == VK_SUCCESS);
    assert(saw_unmap_hook == 1);
    assert(last_unmap_hook_guest32 == 0x0B0B0000u);
    assert(mock_unmap_calls == 1 && mock_last_unmapped_mem == (uint64_t)(uintptr_t)&fake_memory_obj);

    // 6b. VK_WHOLE_SIZE resolves against the allocation size for bounds checking and host handoff.
    mock_alloc_expect_size = 0x8000;
    mock_alloc_expect_type = 1;
    uint64_t whole_mem = 0;
    alloc_tok_call(dev_tok, t_alloc_mem, 0x8000, 1, &whole_mem);
    assert(whole_mem != 0 && whole_mem != (uint64_t)(uintptr_t)&fake_memory_obj);
    mock_map_ptr_override = g_guest32_base + (0x100000000ULL - 0x6000);
    *(uint32_t *)ghost(pp) = 0;
    map_tok_call(dev_tok, t_map, whole_mem, 0x2000, VK_WHOLE_SIZE, pp, 0, VK_SUCCESS);
    assert(mock_last_map_off == 0x2000 && mock_last_map_size == VK_WHOLE_SIZE);
    assert(*(uint32_t *)ghost(pp) == 0xFFFFA000u);
    unmap_tok_call(dev_tok, t_unmap, whole_mem);
    mock_map_ptr_override = NULL;

    // 6c. Post-map failure outside the guest window unmaps the host mapping and stores no record.
    map_outside = 1;
    before_red = red_logs;
    int unmaps_before = mock_unmap_calls;
    int hook_calls_before = unmap_hook_calls;
    map_tok_call(dev_tok, t_map, (uint64_t)(uintptr_t)&fake_memory_obj, 0x2000, 0x1000, pp, 0,
                 VK_ERROR_MEMORY_MAP_FAILED);
    assert(red_logs == before_red + 1 && red_saw("not addressable"));
    assert(mock_unmap_calls == unmaps_before + 1);
    assert(mock_last_unmapped_mem == (uint64_t)(uintptr_t)&fake_memory_obj);
    assert(unmap_hook_calls == hook_calls_before);
    map_outside = 0;

    // 6d. A full 128-entry map table fails the map, logs [RED], and unmaps the host mapping.
    mock_alloc_expect_size = 0x1000;
    mock_alloc_expect_type = 0;
    uint64_t handles[128u + 1];
    for (unsigned i = 0; i <= 128u; i++)
        alloc_tok_call(dev_tok, t_alloc_mem, 0x1000, 0, &handles[i]);
    for (unsigned i = 0; i < 128u; i++) {
        *(uint32_t *)ghost(pp) = 0;
        map_tok_call(dev_tok, t_map, handles[i], 0, 0x1000, pp, 0, VK_SUCCESS);
        assert(*(uint32_t *)ghost(pp) == 0x0B0B0000u);
    }
    before_red = red_logs;
    unmaps_before = mock_unmap_calls;
    map_tok_call(dev_tok, t_map, handles[128u], 0, 0x1000, pp, 0,
                 VK_ERROR_MEMORY_MAP_FAILED);
    assert(red_logs == before_red + 1 && red_saw("record table full"));
    assert(mock_unmap_calls == unmaps_before + 1);
    assert(mock_last_unmapped_mem == handles[128u]);
    for (unsigned i = 0; i < 128u; i++)
        unmap_tok_call(dev_tok, t_unmap, handles[i]);
    assert(mock_unmap_calls == unmaps_before + 1 + (int)128u);

    // 7. Loader fallback: host HLE slot name bound lazily via dispatch_name_at_token.
    uint32_t fallback_tok = ARM32_HLE_BASE + 200u * 4u;
    b = (ab_t){0};
    ab_u32(&b, dev_tok);
    ab_u64(&b, 0x1122334455667788ULL);
    arm32_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.r[13] = STACK_ADDR; ctx.r[14] = ARM32_RETURN_SENTINEL;
    memset(ghost(STACK_ADDR), 0, 256);
    for (unsigned i = 0; i < b.n; i++) {
        if (i < 4) ctx.r[i] = b.w[i];
        else *(uint32_t *)(ghost(STACK_ADDR) + (i - 4) * 4u) = b.w[i];
    }
    assert(vka_a32_dispatch_name_at_token("vkGetFenceStatus", fallback_tok, &ctx) == 1);
    assert(ctx.r[0] == VK_SUCCESS && saw_fence_status == 1);
    assert(vka_a32_is_token(fallback_tok));

    // 7b. w1: command-buffer tokens are owned by their pool and released on pool destroy; slot reuse
    // gets a new generation token so stale guest tokens do not resolve to a new command buffer.
    uint32_t t_create_pool = lookup_gdpa(dev_tok, "vkCreateCommandPool");
    uint32_t t_destroy_pool = lookup_gdpa(dev_tok, "vkDestroyCommandPool");
    uint32_t t_alloc_cbs = lookup_gdpa(dev_tok, "vkAllocateCommandBuffers");
    uint32_t t_reset_cb = lookup_gdpa(dev_tok, "vkResetCommandBuffer");
    assert(t_create_pool && t_destroy_pool && t_alloc_cbs && t_reset_cb);
    vka32_CommandPoolCreateInfo *gpci = ghost(galloc(sizeof *gpci));
    gpci->sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    gpci->flags = 0;
    gpci->queueFamilyIndex = 4;
    uint32_t pool_out = galloc(8);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, (uint32_t)((uint8_t *)gpci - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, pool_out);
    assert(call_tok(t_create_pool, &b) == VK_SUCCESS);
    uint64_t pool64 = *(uint64_t *)ghost(pool_out);
    assert(pool64 == (uint64_t)(uintptr_t)&fake_pool_obj);
    uint32_t cb_out = galloc(4);
    vka32_CommandBufferAllocateInfo *gcbi = ghost(galloc(sizeof *gcbi));
    gcbi->sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    gcbi->commandPool = pool64;
    gcbi->level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    gcbi->commandBufferCount = 1;
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, (uint32_t)((uint8_t *)gcbi - g_guest32_base));
    ab_u32(&b, cb_out);
    assert(call_tok(t_alloc_cbs, &b) == VK_SUCCESS);
    uint32_t cb_tok1 = *(uint32_t *)ghost(cb_out);
    assert(cb_tok1 != 0);
    b = (ab_t){0};
    ab_u32(&b, cb_tok1); ab_u32(&b, 0);
    assert(call_tok(t_reset_cb, &b) == VK_SUCCESS && mock_reset_cb_calls == 1);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u64(&b, pool64); ab_u32(&b, 0);
    assert(call_tok(t_destroy_pool, &b) == VK_SUCCESS);
    assert(mock_destroy_pool_calls == 1);
    before_red = red_logs;
    b = (ab_t){0};
    ab_u32(&b, cb_tok1); ab_u32(&b, 0);
    assert(call_tok(t_reset_cb, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    assert(red_saw("invalid dispatchable handle token"));
    // Recreate the same host pool and command buffer pointer; the token must differ and the old one stay dead.
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, (uint32_t)((uint8_t *)gpci - g_guest32_base));
    ab_u32(&b, 0); ab_u32(&b, pool_out);
    assert(call_tok(t_create_pool, &b) == VK_SUCCESS);
    pool64 = *(uint64_t *)ghost(pool_out);
    gcbi->commandPool = pool64;
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, (uint32_t)((uint8_t *)gcbi - g_guest32_base));
    ab_u32(&b, cb_out);
    assert(call_tok(t_alloc_cbs, &b) == VK_SUCCESS);
    uint32_t cb_tok2 = *(uint32_t *)ghost(cb_out);
    assert(cb_tok2 != 0 && cb_tok2 != cb_tok1);
    b = (ab_t){0};
    ab_u32(&b, cb_tok2); ab_u32(&b, 0);
    assert(call_tok(t_reset_cb, &b) == VK_SUCCESS && mock_reset_cb_calls == 2);
    b = (ab_t){0};
    ab_u32(&b, cb_tok1); ab_u32(&b, 0);
    assert(call_tok(t_reset_cb, &b) == (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u64(&b, pool64); ab_u32(&b, 0);
    assert(call_tok(t_destroy_pool, &b) == VK_SUCCESS && mock_destroy_pool_calls == 2);

    // 7c. w1: destroy device unmaps and drops active legacy mapped-memory records first.
    mock_alloc_expect_size = 0x1000;
    mock_alloc_expect_type = 0;
    uint64_t destroy_map_mem = 0;
    alloc_tok_call(dev_tok, t_alloc_mem, 0x1000, 0, &destroy_map_mem);
    *(uint32_t *)ghost(pp) = 0;
    map_tok_call(dev_tok, t_map, destroy_map_mem, 0, 0x1000, pp, 0, VK_SUCCESS);
    int unmap_calls_before_destroy = mock_unmap_calls;
    int hook_calls_before_destroy = unmap_hook_calls;
    before_red = red_logs;

    // 8. Destroy device/instance through tokens, then shutdown frees cached allocator boxes.
    uint32_t t_destroy_dev = lookup_gdpa(dev_tok, "vkDestroyDevice");
    assert(t_destroy_dev);
    b = (ab_t){0};
    ab_u32(&b, dev_tok); ab_u32(&b, 0);
    assert(call_tok(t_destroy_dev, &b) == VK_SUCCESS);
    assert(mock_unmap_calls == unmap_calls_before_destroy + 1);
    assert(unmap_hook_calls == hook_calls_before_destroy + 1);
    assert(last_unmap_hook_guest32 == 0x0B0B0000u);

    // The Android loader asks at global scope for vkEnumerateInstanceVersion and calls the result with a 32-bit
    // `uint32_t *pApiVersion`. That name must answer a token the A32 dispatcher handles, never the host's address (which the
    // guest would store in a 32-bit register and blx): the call writes the guest word and returns VK_SUCCESS.
    uint32_t t_ver = lookup_global("vkEnumerateInstanceVersion");
    assert(t_ver);
    assert(t_ver != (uint32_t)(uintptr_t)mock_enumerate_instance_version);
    uint32_t api_addr = galloc(4);
    b = (ab_t){0};
    ab_u32(&b, api_addr);
    assert(call_tok(t_ver, &b) == VK_SUCCESS);
    assert(*(uint32_t *)ghost(api_addr) == VK_API_VERSION_1_1);

    // A promoted KHR spelling of a core instance function goes to the core token (vka_a32.c h_vkGetInstanceProcAddr), and an
    // unknown name stays NULL.
    uint32_t t_alias = lookup_gipa(inst_tok, "vkGetPhysicalDeviceMemoryPropertiesKHR");
    assert(t_alias == lookup_gipa(inst_tok, "vkGetPhysicalDeviceMemoryProperties"));
    assert(lookup_gipa(inst_tok, "vkNotAProcedure") == 0);

    uint32_t t_destroy_inst = lookup_gipa(inst_tok, "vkDestroyInstance");
    assert(t_destroy_inst);
    b = (ab_t){0};
    ab_u32(&b, inst_tok); ab_u32(&b, 0);
    assert(call_tok(t_destroy_inst, &b) == VK_SUCCESS);

    vka_a32_shutdown();

    // 9. Mapped-memory broker (map_memory/unmap_memory/sync_memory hooks) + placed extension
    // enablement on a second adapter session.
    mock_offer_placed_ext = 1;
    mock_alloc_expect_size = 0x8000;
    mock_alloc_expect_type = 4;
    vka_a32_host host2;
    memset(&host2, 0, sizeof host2);
    host2.log = mock_log;
    host2.get_proc = mock_get_proc;
    host2.map_memory = mock_map_hook;
    host2.unmap_memory = mock_broker_unmap;
    host2.sync_memory = mock_broker_sync;
    assert(vka_a32_init(&host2) == 0);
    uint32_t inst_tok2 = 0, dev_tok2 = 0;
    setup_min_instance_device(&inst_tok2, &dev_tok2);
    uint32_t t_alloc2 = lookup_gdpa(dev_tok2, "vkAllocateMemory");
    uint32_t t_map2 = lookup_gdpa(dev_tok2, "vkMapMemory");
    uint32_t t_unmap2 = lookup_gdpa(dev_tok2, "vkUnmapMemory");
    uint32_t t_flush2 = lookup_gdpa(dev_tok2, "vkFlushMappedMemoryRanges");
    uint32_t t_inv2 = lookup_gdpa(dev_tok2, "vkInvalidateMappedMemoryRanges");
    assert(t_alloc2 && t_map2 && t_unmap2 && t_flush2 && t_inv2);
    uint64_t broker_mem = 0;
    alloc_tok_call(dev_tok2, t_alloc2, 0x8000, 4, &broker_mem);
    assert(broker_mem != 0);

    // 9a. Placed-style hook mapping: whole-size resolved, no host vkMapMemory call, hook owns unmap.
    broker_ret = VK_SUCCESS;
    broker_staged = 0;
    broker_guest32 = 0x09000000u;
    broker_map_calls = broker_unmap_calls = broker_sync_calls = 0;
    int host_unmaps_before = mock_unmap_calls;
    int host_maps_before = mock_map_calls;
    *(uint32_t *)ghost(pp) = 0;
    map_tok_call(dev_tok2, t_map2, broker_mem, 0x1000, VK_WHOLE_SIZE, pp, 5, VK_SUCCESS);
    assert(*(uint32_t *)ghost(pp) == 0x09000000u);
    assert(broker_map_calls == 1);
    assert(broker_last_req.device == &fake_device_obj);
    assert(broker_last_req.instance == &fake_instance_obj);
    assert(broker_last_req.physical_device == &fake_pd_obj);
    assert(broker_last_req.memory == broker_mem);
    assert(broker_last_req.offset == 0x1000 && broker_last_req.size == 0x7000);
    assert(broker_last_req.allocation_size == 0x8000);
    assert(broker_last_req.flags == 5 && broker_last_req.memory_type_index == 4);
    assert(broker_last_req.whole_size == 1);
    assert(mock_map_calls == host_maps_before && mock_unmap_calls == host_unmaps_before);

    // Flush/invalidate call the host functions but no sync for a non-staged mapping.
    gr->memory = broker_mem;
    gr->offset = 0x1000; gr->size = VK_WHOLE_SIZE;
    b = (ab_t){0};
    ab_u32(&b, dev_tok2); ab_u32(&b, 1); ab_u32(&b, range_addr);
    int flushes_before = flush_calls;
    assert(call_tok(t_flush2, &b) == VK_SUCCESS);
    assert(flush_calls == flushes_before + 1 && broker_sync_calls == 0);
    assert(last_flush_off == 0x1000 && last_flush_size == VK_WHOLE_SIZE);
    b = (ab_t){0};
    ab_u32(&b, dev_tok2); ab_u32(&b, 1); ab_u32(&b, range_addr);
    assert(call_tok(t_inv2, &b) == VK_SUCCESS);
    assert(saw_invalidate == 1 && last_invalidate_mem == broker_mem);
    assert(last_invalidate_off == 0x1000 && last_invalidate_size == VK_WHOLE_SIZE);
    assert(broker_sync_calls == 0);

    unmap_tok_call(dev_tok2, t_unmap2, broker_mem);
    assert(broker_unmap_calls == 1 && broker_last_unmap_guest == 0x09000000u);
    assert(mock_unmap_calls == host_unmaps_before && mock_map_calls == host_maps_before);

    // 9b. Shadow-style (staged) hook mapping: flush syncs to_device, invalidate syncs to_host.
    broker_staged = 1;
    broker_guest32 = 0x09010000u;
    map_tok_call(dev_tok2, t_map2, broker_mem, 0x1000, VK_WHOLE_SIZE, pp, 0, VK_SUCCESS);
    assert(*(uint32_t *)ghost(pp) == 0x09010000u);
    gr->memory = broker_mem;
    gr->offset = 0x1000; gr->size = VK_WHOLE_SIZE;
    b = (ab_t){0};
    ab_u32(&b, dev_tok2); ab_u32(&b, 1); ab_u32(&b, range_addr);
    assert(call_tok(t_flush2, &b) == VK_SUCCESS);
    assert(broker_sync_calls == 1 && broker_last_sync_to_device == 1);
    assert(broker_last_sync_off == 0x1000 && broker_last_sync_size == 0x7000);
    b = (ab_t){0};
    ab_u32(&b, dev_tok2); ab_u32(&b, 1); ab_u32(&b, range_addr);
    assert(call_tok(t_inv2, &b) == VK_SUCCESS);
    assert(broker_sync_calls == 2 && broker_last_sync_to_device == 0);
    assert(broker_last_sync_off == 0x1000 && broker_last_sync_size == 0x7000);
    gr->size = 0x1000;
    b = (ab_t){0};
    ab_u32(&b, dev_tok2); ab_u32(&b, 1); ab_u32(&b, range_addr);
    assert(call_tok(t_flush2, &b) == VK_SUCCESS);
    assert(broker_sync_calls == 3 && broker_last_sync_to_device == 1);
    assert(broker_last_sync_off == 0x1000 && broker_last_sync_size == 0x1000);
    unmap_tok_call(dev_tok2, t_unmap2, broker_mem);
    assert(broker_unmap_calls == 2 && broker_last_unmap_guest == 0x09010000u);

    // 9c. Broker failure path: Vulkan error is returned, [RED] logged, no record/unmap.
    broker_ret = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    before_red = red_logs;
    int broker_unmaps_before = broker_unmap_calls;
    uint32_t fr = map_tok_call(dev_tok2, t_map2, broker_mem, 0, 0x8000, pp, 0, -1);
    assert(fr == (uint32_t)VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(red_logs == before_red + 1 && red_saw("host map hook failed"));
    assert(broker_unmap_calls == broker_unmaps_before);
    broker_ret = VK_SUCCESS;

    // 9d. w1: device destroy unmaps active broker mappings before destroying the device.
    broker_staged = 1;
    broker_guest32 = 0x09020000u;
    *(uint32_t *)ghost(pp) = 0;
    map_tok_call(dev_tok2, t_map2, broker_mem, 0, 0x8000, pp, 0, VK_SUCCESS);
    assert(*(uint32_t *)ghost(pp) == 0x09020000u);
    int broker_unmaps_before_dev_destroy = broker_unmap_calls;
    uint32_t t_destroy_dev2 = lookup_gdpa(dev_tok2, "vkDestroyDevice");
    assert(t_destroy_dev2);
    b = (ab_t){0};
    ab_u32(&b, dev_tok2); ab_u32(&b, 0);
    assert(call_tok(t_destroy_dev2, &b) == VK_SUCCESS);
    assert(broker_unmap_calls == broker_unmaps_before_dev_destroy + 1);
    assert(broker_last_unmap_guest == 0x09020000u);
    uint32_t t_destroy_inst2 = lookup_gipa(inst_tok2, "vkDestroyInstance");
    assert(t_destroy_inst2);
    b = (ab_t){0};
    ab_u32(&b, inst_tok2); ab_u32(&b, 0);
    assert(call_tok(t_destroy_inst2, &b) == VK_SUCCESS);
    vka_a32_shutdown();

    // 9e. w1: shutdown unmaps active hook-owned mappings too.
    mock_alloc_expect_size = 0x8000;
    mock_alloc_expect_type = 4;
    assert(vka_a32_init(&host2) == 0);
    uint32_t inst_tok3 = 0, dev_tok3 = 0;
    setup_min_instance_device(&inst_tok3, &dev_tok3);
    t_alloc2 = lookup_gdpa(dev_tok3, "vkAllocateMemory");
    t_map2 = lookup_gdpa(dev_tok3, "vkMapMemory");
    assert(t_alloc2 && t_map2);
    uint64_t shutdown_mem = 0;
    alloc_tok_call(dev_tok3, t_alloc2, 0x8000, 4, &shutdown_mem);
    broker_staged = 1;
    broker_guest32 = 0x09030000u;
    *(uint32_t *)ghost(pp) = 0;
    map_tok_call(dev_tok3, t_map2, shutdown_mem, 0, 0x8000, pp, 0, VK_SUCCESS);
    assert(*(uint32_t *)ghost(pp) == 0x09030000u);
    int broker_unmaps_before_shutdown = broker_unmap_calls;
    vka_a32_shutdown();
    assert(broker_unmap_calls == broker_unmaps_before_shutdown + 1);
    assert(broker_last_unmap_guest == 0x09030000u);

    // 10. w5 + s2: per-device owning instance is used for ProcAddr fallback and requested KHR
    // alias names survive token dispatch, even after another instance is destroyed.
    mock_offer_placed_ext = 0;
    vka_a32_host host3;
    memset(&host3, 0, sizeof host3);
    host3.log = mock_log;
    host3.get_proc = mock_get_proc;
    mock_multi_instance = 1;
    mock_alias_only = 1;
    mock_next_instance_slot = 0;
    assert(vka_a32_init(&host3) == 0);
    uint32_t inst_tok_a = 0, dev_tok_a = 0;
    setup_min_instance_device(&inst_tok_a, &dev_tok_a);
    uint32_t alias_tok = vka_a32_import_token("vkGetFenceStatusKHR");
    assert(alias_tok && alias_tok == vka_a32_import_token("vkGetFenceStatus"));
    saw_fence_status = 0;
    b = (ab_t){0};
    ab_u32(&b, dev_tok_a);
    ab_u64(&b, 0x1122334455667788ULL);
    assert(call_tok(alias_tok, &b) == VK_SUCCESS && saw_fence_status == 1);

    mock_alias_only = 0;
    mock_next_instance_slot = 1;
    uint32_t inst_tok_b = 0, dev_tok_b = 0;
    setup_min_instance_device(&inst_tok_b, &dev_tok_b);
    assert(inst_tok_b != inst_tok_a && dev_tok_b != dev_tok_a);
    // Make instance A the most recent global instance, then destroy it and its device.
    assert(lookup_gipa(inst_tok_a, "vkCreateInstance") != 0);
    uint32_t t_destroy_dev_a = lookup_gdpa(dev_tok_a, "vkDestroyDevice");
    assert(t_destroy_dev_a != 0);
    b = (ab_t){0};
    ab_u32(&b, dev_tok_a); ab_u32(&b, 0);
    assert(call_tok(t_destroy_dev_a, &b) == VK_SUCCESS);
    uint32_t t_destroy_inst_a = lookup_gipa(inst_tok_a, "vkDestroyInstance");
    b = (ab_t){0};
    ab_u32(&b, inst_tok_a); ab_u32(&b, 0);
    assert(call_tok(t_destroy_inst_a, &b) == VK_SUCCESS);
    mock_w5_expect_inst = &fake_instance_obj2;
    mock_w5_seen_inst = NULL;
    mock_w5_seen_scope = -1;
    uint32_t t_mem_props = lookup_gdpa(dev_tok_b, "vkGetPhysicalDeviceMemoryProperties");
    assert(t_mem_props != 0);
    assert(mock_w5_seen_inst == &fake_instance_obj2);
    assert(mock_w5_seen_scope == (int)VKA_A32_SCOPE_INSTANCE);
    mock_w5_expect_inst = NULL;
    uint32_t t_destroy_dev_b = lookup_gdpa(dev_tok_b, "vkDestroyDevice");
    b = (ab_t){0};
    ab_u32(&b, dev_tok_b); ab_u32(&b, 0);
    assert(call_tok(t_destroy_dev_b, &b) == VK_SUCCESS);
    uint32_t t_destroy_inst_b = lookup_gipa(inst_tok_b, "vkDestroyInstance");
    b = (ab_t){0};
    ab_u32(&b, inst_tok_b); ab_u32(&b, 0);
    assert(call_tok(t_destroy_inst_b, &b) == VK_SUCCESS);
    mock_multi_instance = 0;
    mock_next_instance_slot = 0;
    vka_a32_shutdown();

    munmap(g_guest32_base, 0x100010000ULL);
    printf("vka_a32_test: PASS (red_logs=%d normal_logs=%d)\n", red_logs, normal_logs);
    return 0;
}
