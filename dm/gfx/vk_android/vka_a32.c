// AArch32 guest-Vulkan ABI adapter. See vka_a32.h for the integration contract.
//
// Covered in this pass (all names are from Galaxy main's 99 vk* imports unless noted):
//   Dynamic lookup: vkGetInstanceProcAddr, vkGetDeviceProcAddr (global/instance/device scopes,
//     KHR->core aliases, synthetic ARM32_HLE_BASE tokens).
//   Instance/physical device: vkCreateInstance, vkDestroyInstance, vkEnumeratePhysicalDevices,
//     vkGetPhysicalDeviceProperties, vkGetPhysicalDeviceFeatures,
//     vkGetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceQueueFamilyProperties,
//     vkCreateDevice, vkDestroyDevice.
//   Surface/WSI: vkCreateViSurfaceNN, vkDestroySurfaceKHR,
//     vkGetPhysicalDeviceSurfaceSupportKHR, vkGetPhysicalDeviceSurfaceCapabilitiesKHR,
//     vkGetPhysicalDeviceSurfaceFormatsKHR, vkGetPhysicalDeviceSurfacePresentModesKHR,
//     vkCreateSwapchainKHR, vkDestroySwapchainKHR, vkAcquireNextImageKHR,
//     vkGetSwapchainImagesKHR, vkQueuePresentKHR.
//   Objects/memory: create/destroy for buffer, image, image view, sampler, fence, semaphore,
//     query pool, command pool, descriptor set layout, descriptor pool, pipeline layout,
//     pipeline cache, shader module, framebuffer, render pass, graphics pipelines;
//     vkAllocate/FreeMemory, vkBindBuffer/ImageMemory,
//     vkMap/UnmapMemory, vkFlush/InvalidateMappedMemoryRanges, memory requirements queries,
//     vkGetImageSubresourceLayout, vkGetPipelineCacheData, vkMergePipelineCaches.
//   Commands/sync: vkAllocate/Free/Reset/Begin/EndCommandBuffer, vkCmdDraw, vkCmdDrawIndexed,
//     vkCmdBindPipeline, vkCmdBindDescriptorSets, vkCmdBindIndexBuffer,
//     vkCmdBindVertexBuffers, vkCmdCopyImage, vkCmdCopyImageToBuffer, vkCmdPipelineBarrier,
//     vkCmdBeginRenderPass, vkCmdEndRenderPass, vkCmdPushConstants, vkCmdSetViewport,
//     vkCmdSetScissor, vkCmdResetQueryPool, vkCmdBeginQuery, vkCmdEndQuery,
//     vkCmdWriteTimestamp, vkGetDeviceQueue, vkQueueSubmit, vkQueueWaitIdle (not imported but
//     dynamic), vkWaitForFences, vkResetFences, vkGetFenceStatus, vkGetQueryPoolResults,
//     vkAllocateDescriptorSets, vkFreeDescriptorSets, vkUpdateDescriptorSets.
//   Structures: VkAllocationCallbacks, VkApplicationInfo, VkInstanceCreateInfo,
//     VkDeviceQueueCreateInfo, VkDeviceCreateInfo, VkPhysicalDevice{Features,Properties,
//     MemoryProperties}, VkQueueFamilyProperties, VkSurfaceCapabilitiesKHR,
//     VkSurfaceFormatKHR, VkBufferCreateInfo, VkImageCreateInfo, VkImageViewCreateInfo,
//     VkSamplerCreateInfo, VkFence/Semaphore/QueryPool/CommandPoolCreateInfo,
//     VkDescriptorSetLayoutCreateInfo/Binding, VkDescriptorPoolCreateInfo/Size,
//     VkPipelineLayoutCreateInfo, VkPipelineCacheCreateInfo, VkShaderModuleCreateInfo,
//     VkFramebufferCreateInfo, VkRenderPassCreateInfo (attachments, subpasses including
//     input/color/resolve/depth-stencil references and preserve lists, dependencies),
//     VkGraphicsPipelineCreateInfo (shader stages, specialization info/map entries, vertex
//     input bindings/attributes, input assembly, tessellation, viewport/scissor, rasterization,
//     multisampling, depth/stencil, color blend attachments/constants, dynamic state, layout/
//     renderPass/subpass/base pipeline fields), VkMemoryAllocateInfo, VkMemoryRequirements,
//     VkImageMemoryRequirementsInfo2/VkMemoryRequirements2/VkMemoryDedicatedRequirements,
//     VkImageSubresource/SubresourceLayout, VkMappedMemoryRange,
//     VkCommandBufferAllocateInfo/BeginInfo/InheritanceInfo, VkRenderPassBeginInfo,
//     VkSubmitInfo, VkSwapchainCreateInfoKHR, VkPresentInfoKHR, VkViSurfaceCreateInfoNN,
//     VkMemoryBarrier, VkBufferMemoryBarrier, VkImageMemoryBarrier, VkImageCopy,
//     VkBufferImageCopy, VkDescriptorImageInfo/BufferInfo, VkWriteDescriptorSet,
//     VkCopyDescriptorSet, VkViewport, VkRect2D, VkClearValue.
//   pNext input whitelist: VkPhysicalDeviceFeatures2, VkPhysicalDeviceDescriptorIndexingFeatures,
//     VkPhysicalDeviceVulkan12Features, VkMemoryDedicatedAllocateInfo,
//     VkExportMemoryAllocateInfo, VkExternalMemoryBufferCreateInfo,
//     VkExternalMemoryImageCreateInfo, VkMemoryAllocateFlagsInfo. Output pNext:
//     VkMemoryDedicatedRequirements (for vkGetImageMemoryRequirements2). Unknown pNext nodes
//     fail honestly with [RED] and the API returns an error instead of guessing a layout.
//   Mapped memory: allocation sizes are tracked from vkAllocateMemory and VK_WHOLE_SIZE is
//     resolved before bounds checks and host handoff. With host.map_memory installed the broker
//     owns the driver map/unmap (placed map into the guest window or non-coherent shadow with
//     flush/invalidate sync); without it, a host mapping inside the 4 GiB guest window is
//     translated and any failure after a successful map unmaps the host mapping.
//   Callbacks: VkAllocationCallbacks are converted to host trampolines that re-enter the
//     AArch32 guest with arm32_call/arm32_call6.
//
// NOT covered yet (lookup returns NULL with a [RED] log for known-but-unimplemented names):
//   any extension procedure not otherwise listed, and pNext nodes outside the input whitelist
//   (including pipeline-specific chains such as VkPipelineCreationFeedbackCreateInfo).
#include "vka_a32.h"
#include "vka_a32_layout.h"
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VKA_A32_HANDLE_BASE 0xF0000000u
#define VKA_A32_HANDLE_STRIDE 256u   // low byte of the token is a reuse-generation tag
#define VKA_A32_HANDLE_MAX  4096u
#define VKA_A32_TOKEN_MAX   4096u
#define VKA_A32_ALIAS_MAX   160u
#define VKA_A32_ALLOC_CACHE 64u
#define VKA_A32_MAP_MAX     128u

typedef struct vka_a32_proc vka_a32_proc;
typedef struct vka_a32_call vka_a32_call;

typedef int (*vka_a32_handler)(vka_a32_call *C, vka_a32_proc *P);

struct vka_a32_proc {
    const char *name;
    vka_a32_scope scope;
    vka_a32_handler fn;
    void *cached_host;
    int missing_logged;
};

typedef struct vka_a32_token_ent {
    uint32_t token;
    vka_a32_proc *proc;
    char requested[VKA_A32_ALIAS_MAX];
    int used;
} vka_a32_token_ent;

typedef enum {
    VKA_A32_HANDLE_NONE = 0,
    VKA_A32_HANDLE_INSTANCE,
    VKA_A32_HANDLE_PHYSICAL_DEVICE,
    VKA_A32_HANDLE_DEVICE,
    VKA_A32_HANDLE_QUEUE,
    VKA_A32_HANDLE_COMMAND_BUFFER
} vka_a32_handle_kind;

typedef struct vka_a32_handle_info {
    uint32_t token;
    void *host;
    int kind;
    void *owner_device;
    void *owner_pool;
    void *owner_instance;
    void *owner_physical_device;
} vka_a32_handle_info;

typedef struct vka_a32_handle_ent {
    uint32_t token;
    void *host;
    int kind;
    void *owner_device;
    void *owner_pool;
    void *owner_instance;
    void *owner_physical_device;
    int used;
} vka_a32_handle_ent;

typedef struct vka_a32_map_ent {
    uint64_t memory;
    uint64_t offset;
    uint64_t size;
    uint64_t alloc_size;
    uint32_t guest32;
    void *device;
    void *host;
    int hook_owned;
    int staged;
    int used;
} vka_a32_map_ent;

typedef struct vka_a32_mem_ent {
    uint64_t memory;
    uint64_t size;
    uint32_t memory_type_index;
    void *device;
    int used;
} vka_a32_mem_ent;

typedef struct vka_a32_alloc_ent {
    uint32_t guest_key[6];
    VkAllocationCallbacks host;
    struct vka_a32_alloc_box *box;
    int used;
} vka_a32_alloc_ent;

typedef struct vka_a32_alloc_box {
    uint32_t user32, fn_alloc, fn_realloc, fn_free, fn_int_alloc, fn_int_free;
} vka_a32_alloc_box;

typedef struct vka_a32_state {
    vka_a32_host host;
    int initialized;
    pthread_mutex_t mu;
    vka_a32_token_ent tokens[VKA_A32_TOKEN_MAX];
    vka_a32_handle_ent handles[VKA_A32_HANDLE_MAX];
    uint8_t handle_gen[VKA_A32_HANDLE_MAX];
    vka_a32_map_ent maps[VKA_A32_MAP_MAX];
    vka_a32_mem_ent *mems;
    size_t nmems, capmems;
    vka_a32_alloc_ent allocs[VKA_A32_ALLOC_CACHE];
    void *last_instance;
    void *last_device;
    void *last_physical_device;
} vka_a32_state;

static vka_a32_state g_a32 = { .mu = PTHREAD_MUTEX_INITIALIZER };

// ---------- logging ----------
static void a32_log(vka_a32_state *S, int red, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (S->host.log) S->host.log(S->host.user, red, buf);
    else fprintf(stderr, "%s%s\n", red ? "[RED] " : "", buf);
}

// ---------- scratch arena ----------
typedef struct vka_a32_chunk {
    struct vka_a32_chunk *next;
    size_t cap, used;
    unsigned char data[];
} vka_a32_chunk;

typedef struct vka_a32_arena { vka_a32_chunk *head; } vka_a32_arena;

static void *arena_alloc(vka_a32_arena *A, size_t n) {
    if (!n) n = 1;
    n = (n + 15u) & ~(size_t)15u;
    vka_a32_chunk *c = A->head;
    if (!c || c->used + n > c->cap) {
        size_t cap = n > 65536u ? n : 65536u;
        c = malloc(sizeof *c + cap);
        if (!c) return NULL;
        c->next = A->head; c->cap = cap; c->used = 0; A->head = c;
    }
    void *p = c->data + c->used;
    c->used += n;
    memset(p, 0, n);
    return p;
}

static void arena_free(vka_a32_arena *A) {
    for (vka_a32_chunk *c = A->head; c;) { vka_a32_chunk *n = c->next; free(c); c = n; }
    A->head = NULL;
}

// ---------- guest memory ----------
static inline void *gptr(uint32_t a) { return arm32_ptr(a); }

static inline int gread_u32(uint32_t addr, uint32_t *out) {
    const void *p = gptr(addr);
    if (!p) return -1;
    memcpy(out, p, 4);
    return 0;
}
static inline int gwrite_u32(uint32_t addr, uint32_t v) {
    void *p = gptr(addr);
    if (!p) return -1;
    memcpy(p, &v, 4);
    return 0;
}
static inline int gwrite_u64(uint32_t addr, uint64_t v) {
    void *p = gptr(addr);
    if (!p) return -1;
    memcpy(p, &v, 8);
    return 0;
}
static inline int gwrite_bytes(uint32_t addr, const void *src, size_t n) {
    void *p = gptr(addr);
    if (!p) return -1;
    memcpy(p, src, n);
    return 0;
}

// Guest address of an array/bytes pointer: 0 -> NULL.
static inline void *guest_ptr(uint32_t a) {
    if (!a) return NULL;
    return gptr(a);
}

// ---------- AAPCS32 argument cursor ----------
typedef struct vka_a32_args {
    arm32_ctx_t *g;
    uint32_t idx;   // word index: 0..3 = r0..r3, >=4 = [guest sp + (idx-4)*4]
} vka_a32_args;

static uint32_t args_u32(vka_a32_args *a) {
    uint32_t i = a->idx++;
    if (i < 4) return a->g->r[i];
    const void *p = gptr(a->g->r[13] + (i - 4) * 4u);
    uint32_t v = 0;
    if (p) memcpy(&v, p, 4);
    return v;
}

static uint64_t args_u64(vka_a32_args *a) {
    if (a->idx & 1u) a->idx++;   // AAPCS32: 8-byte alignment of fundamental u64
    uint32_t lo = args_u32(a);
    uint32_t hi = args_u32(a);
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

// ---------- call context ----------
struct vka_a32_call {
    vka_a32_state *S;
    arm32_ctx_t *g;
    vka_a32_args a;
    vka_a32_arena arena;
    vka_a32_proc *P;
    uint32_t token;
    const char *requested_name;
    int fail;
};

// ---------- handle broker (dispatchable guest token <-> host pointer) ----------
static uint32_t handle_token_for(unsigned idx, uint8_t gen) {
    return VKA_A32_HANDLE_BASE + (idx + 1u) * VKA_A32_HANDLE_STRIDE + (uint32_t)gen;
}
static int handle_index_of(uint32_t token, unsigned *idx) {
    if (token < VKA_A32_HANDLE_BASE + VKA_A32_HANDLE_STRIDE) return -1;
    uint32_t d = token - VKA_A32_HANDLE_BASE;
    uint32_t i = (d >> 8) - 1u;
    if (i >= VKA_A32_HANDLE_MAX) return -1;
    *idx = i;
    return 0;
}

typedef struct vka_a32_handle_owner {
    int kind;
    void *owner_device;
    void *owner_pool;
    void *owner_instance;
    void *owner_physical_device;
} vka_a32_handle_owner;

static uint32_t handle_intern_ex(vka_a32_state *S, void *host,
                                 const vka_a32_handle_owner *o, int *created) {
    if (created) *created = 0;
    if (!host) return 0;
    int kind = o ? o->kind : VKA_A32_HANDLE_NONE;
    void *od = o ? o->owner_device : NULL;
    void *op = o ? o->owner_pool : NULL;
    void *oi = o ? o->owner_instance : NULL;
    void *opd = o ? o->owner_physical_device : NULL;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_HANDLE_MAX; i++) {
        vka_a32_handle_ent *e = &S->handles[i];
        if (e->used && e->host == host && e->kind == kind &&
            e->owner_device == od && e->owner_pool == op &&
            e->owner_instance == oi && e->owner_physical_device == opd) {
            uint32_t t = e->token;
            pthread_mutex_unlock(&S->mu);
            return t;
        }
    }
    for (unsigned i = 0; i < VKA_A32_HANDLE_MAX; i++)
        if (!S->handles[i].used) {
            uint8_t g = (uint8_t)(S->handle_gen[i] + 1u);
            if (!g) g = 1;
            S->handle_gen[i] = g;
            uint32_t t = handle_token_for(i, g);
            S->handles[i] = (vka_a32_handle_ent){ t, host, kind, od, op, oi, opd, 1 };
            if (created) *created = 1;
            pthread_mutex_unlock(&S->mu);
            return t;
        }
    pthread_mutex_unlock(&S->mu);
    a32_log(S, 1, "vka_a32: dispatchable handle table full");
    return 0;
}

static uint32_t handle_intern(vka_a32_state *S, void *host,
                              const vka_a32_handle_owner *o) {
    return handle_intern_ex(S, host, o, NULL);
}

static void *handle_resolve_info(vka_a32_state *S, uint32_t token,
                                 vka_a32_handle_info *out) {
    if (!token) return NULL;
    unsigned i;
    if (handle_index_of(token, &i)) return NULL;
    pthread_mutex_lock(&S->mu);
    vka_a32_handle_ent *e = &S->handles[i];
    void *h = NULL;
    if (e->used && e->token == token) {
        h = e->host;
        if (out) {
            out->token = e->token;
            out->host = e->host;
            out->kind = e->kind;
            out->owner_device = e->owner_device;
            out->owner_pool = e->owner_pool;
            out->owner_instance = e->owner_instance;
            out->owner_physical_device = e->owner_physical_device;
        }
    }
    pthread_mutex_unlock(&S->mu);
    return h;
}

static void *handle_resolve(vka_a32_state *S, uint32_t token) {
    return handle_resolve_info(S, token, NULL);
}

static void handle_release(vka_a32_state *S, uint32_t token) {
    unsigned i;
    if (handle_index_of(token, &i)) return;
    pthread_mutex_lock(&S->mu);
    if (S->handles[i].used && S->handles[i].token == token) S->handles[i].used = 0;
    pthread_mutex_unlock(&S->mu);
}

static void handle_release_device(vka_a32_state *S, void *dev) {
    if (!dev) return;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_HANDLE_MAX; i++) {
        vka_a32_handle_ent *e = &S->handles[i];
        if (!e->used) continue;
        if ((e->kind == VKA_A32_HANDLE_DEVICE && e->host == dev) || e->owner_device == dev)
            e->used = 0;
    }
    pthread_mutex_unlock(&S->mu);
}

static void handle_release_pool(vka_a32_state *S, void *pool) {
    if (!pool) return;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_HANDLE_MAX; i++) {
        vka_a32_handle_ent *e = &S->handles[i];
        if (e->used && e->kind == VKA_A32_HANDLE_COMMAND_BUFFER && e->owner_pool == pool)
            e->used = 0;
    }
    pthread_mutex_unlock(&S->mu);
}

static void handle_release_instance(vka_a32_state *S, void *inst) {
    if (!inst) return;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_HANDLE_MAX; i++) {
        vka_a32_handle_ent *e = &S->handles[i];
        if (!e->used) continue;
        if ((e->kind == VKA_A32_HANDLE_INSTANCE && e->host == inst) || e->owner_instance == inst)
            e->used = 0;
    }
    pthread_mutex_unlock(&S->mu);
}

static void *arg_handle_info(vka_a32_call *C, vka_a32_args *a,
                             vka_a32_handle_info *info) {
    uint32_t tok = args_u32(a);
    if (info) memset(info, 0, sizeof *info);
    if (!tok) return NULL;
    void *h = handle_resolve_info(C->S, tok, info);
    if (!h) a32_log(C->S, 1, "vka_a32: %s: invalid dispatchable handle token 0x%08x", C->P->name, tok);
    return h;
}

static void *arg_handle(vka_a32_call *C, vka_a32_args *a) {
    return arg_handle_info(C, a, NULL);
}

// ---------- host procedure cache / resolution ----------
static void *proc_cache_get(vka_a32_state *S, vka_a32_proc *P) {
    pthread_mutex_lock(&S->mu);
    void *v = P->cached_host;
    pthread_mutex_unlock(&S->mu);
    return v;
}
static void proc_cache_set(vka_a32_state *S, vka_a32_proc *P, void *fn) {
    if (!fn) return;
    pthread_mutex_lock(&S->mu);
    if (!P->cached_host) P->cached_host = fn;
    pthread_mutex_unlock(&S->mu);
}
static void *proc_host(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_state *S = C->S;
    void *cached = proc_cache_get(S, P);
    if (cached) return cached;
    if (!S->host.get_proc) return NULL;
    pthread_mutex_lock(&S->mu);
    void *handle = P->scope == VKA_A32_SCOPE_INSTANCE ? S->last_instance :
                   P->scope == VKA_A32_SCOPE_DEVICE ? S->last_device : NULL;
    pthread_mutex_unlock(&S->mu);
    void *fn = S->host.get_proc(S->host.user, P->scope, handle, P->name);
    if (!fn && P->scope != VKA_A32_SCOPE_GLOBAL) {
        // An extension alias was requested and normalized to a core name the host lacks: try
        // the requested alias name once (e.g. loader exposing only the KHR spelling).
        if (C->requested_name && strcmp(C->requested_name, P->name))
            fn = S->host.get_proc(S->host.user, P->scope, handle, C->requested_name);
    }
    if (fn) { proc_cache_set(S, P, fn); return fn; }
    int log_missing = 0;
    pthread_mutex_lock(&S->mu);
    if (!P->missing_logged) { P->missing_logged = 1; log_missing = 1; }
    pthread_mutex_unlock(&S->mu);
    if (log_missing) a32_log(S, 1, "vka_a32: host does not provide %s", P->name);
    return NULL;
}

static int proc_fail_missing(vka_a32_call *C) {
    C->fail = 1;
    return 0;
}

// ---------- pNext conversion (input whitelist, pointer-free payloads) ----------
typedef struct vka_a32_pnext_desc {
    VkStructureType sType;
    const char *name;
    size_t host_size;
    size_t payload_size; // bytes after the 8-byte ILP32 header / 16-byte LP64 header
} vka_a32_pnext_desc;

static const vka_a32_pnext_desc g_pnext_in[] = {
    { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, "VkPhysicalDeviceFeatures2", sizeof(VkPhysicalDeviceFeatures2),
      sizeof(VkPhysicalDeviceFeatures) },
    { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES, "VkPhysicalDeviceDescriptorIndexingFeatures",
      sizeof(VkPhysicalDeviceDescriptorIndexingFeatures),
      offsetof(VkPhysicalDeviceDescriptorIndexingFeatures, runtimeDescriptorArray) + sizeof(VkBool32) - 16 },
    { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, "VkPhysicalDeviceVulkan12Features",
      sizeof(VkPhysicalDeviceVulkan12Features),
      offsetof(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId) + sizeof(VkBool32) - 16 },
    { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, "VkMemoryDedicatedAllocateInfo",
      sizeof(VkMemoryDedicatedAllocateInfo),
      offsetof(VkMemoryDedicatedAllocateInfo, buffer) + sizeof(((VkMemoryDedicatedAllocateInfo *)0)->buffer) - 16 },
    { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, "VkExportMemoryAllocateInfo",
      sizeof(VkExportMemoryAllocateInfo),
      offsetof(VkExportMemoryAllocateInfo, handleTypes) + sizeof(VkExternalMemoryHandleTypeFlags) - 16 },
    { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, "VkExternalMemoryBufferCreateInfo",
      sizeof(VkExternalMemoryBufferCreateInfo),
      offsetof(VkExternalMemoryBufferCreateInfo, handleTypes) + sizeof(VkExternalMemoryHandleTypeFlags) - 16 },
    { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, "VkExternalMemoryImageCreateInfo",
      sizeof(VkExternalMemoryImageCreateInfo),
      offsetof(VkExternalMemoryImageCreateInfo, handleTypes) + sizeof(VkExternalMemoryHandleTypeFlags) - 16 },
    { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, "VkMemoryAllocateFlagsInfo",
      sizeof(VkMemoryAllocateFlagsInfo),
      offsetof(VkMemoryAllocateFlagsInfo, deviceMask) + sizeof(uint32_t) - 16 },
    { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT,
      "VkPhysicalDeviceMapMemoryPlacedFeaturesEXT",
      sizeof(VkPhysicalDeviceMapMemoryPlacedFeaturesEXT),
      offsetof(VkPhysicalDeviceMapMemoryPlacedFeaturesEXT, memoryUnmapReserve) +
          sizeof(VkBool32) - 16 },
};

static const vka_a32_pnext_desc *pnext_desc_in(VkStructureType sType) {
    for (size_t i = 0; i < sizeof g_pnext_in / sizeof g_pnext_in[0]; i++)
        if (g_pnext_in[i].sType == sType) return &g_pnext_in[i];
    return NULL;
}

static void *pnext_in(vka_a32_call *C, uint32_t guest_node, unsigned depth) {
    if (!guest_node) return NULL;
    if (depth >= 32) { a32_log(C->S, 1, "vka_a32: %s: pNext chain too long", C->P->name); C->fail = 1; return NULL; }
    const vka32_BaseInStructure *gn = gptr(guest_node);
    if (!gn) { a32_log(C->S, 1, "vka_a32: %s: bad pNext guest pointer 0x%08x", C->P->name, guest_node); C->fail = 1; return NULL; }
    const vka_a32_pnext_desc *d = pnext_desc_in((VkStructureType)gn->sType);
    if (!d) {
        a32_log(C->S, 1, "vka_a32: %s: unsupported pNext sType %u (0x%x)", C->P->name,
                (unsigned)gn->sType, (unsigned)gn->sType);
        C->fail = 1;
        return NULL;
    }
    if (d->host_size < 16 || d->payload_size > d->host_size - 16) {
        a32_log(C->S, 1, "vka_a32: %s: bad pNext descriptor for %s", C->P->name, d->name);
        C->fail = 1; return NULL;
    }
    unsigned char *host = arena_alloc(&C->arena, d->host_size);
    if (!host) { C->fail = 1; return NULL; }
    VkBaseInStructure *bh = (VkBaseInStructure *)host;
    bh->sType = gn->sType;
    // guest pNext at +4, payload from +8; host pNext at +8, payload from +16
    void *next = pnext_in(C, gn->pNext, depth + 1);
    if (C->fail) return NULL;
    bh->pNext = (const struct VkBaseInStructure *)next;
    const unsigned char *gsrc = (const unsigned char *)gn;
    if (d->payload_size && gsrc) memcpy(host + 16, gsrc + 8, d->payload_size);
    return host;
}

// Output pNext chain: only nodes whose payload is plain scalars can be written back.
typedef struct vka_a32_pnext_out {
    uint32_t guest_node;
    void *host_node;
    const vka_a32_pnext_desc *desc;
} vka_a32_pnext_out;

typedef struct vka_a32_pnext_out_chain {
    vka_a32_pnext_out nodes[16];
    unsigned n;
    void *head;
} vka_a32_pnext_out_chain;

static const vka_a32_pnext_desc g_pnext_out[] = {
    { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS, "VkMemoryDedicatedRequirements",
      sizeof(VkMemoryDedicatedRequirements),
      offsetof(VkMemoryDedicatedRequirements, requiresDedicatedAllocation) +
          sizeof(VkBool32) - 16 },
};

static const vka_a32_pnext_desc *pnext_desc_out(VkStructureType sType) {
    for (size_t i = 0; i < sizeof g_pnext_out / sizeof g_pnext_out[0]; i++)
        if (g_pnext_out[i].sType == sType) return &g_pnext_out[i];
    return NULL;
}

static int pnext_out_prepare(vka_a32_call *C, uint32_t guest_node, vka_a32_pnext_out_chain *chain) {
    memset(chain, 0, sizeof *chain);
    VkBaseInStructure *prev = NULL;
    unsigned depth = 0;
    while (guest_node) {
        if (depth >= 16) { a32_log(C->S, 1, "vka_a32: %s: output pNext chain too long", C->P->name); return -1; }
        const vka32_BaseInStructure *gn = gptr(guest_node);
        if (!gn) { a32_log(C->S, 1, "vka_a32: %s: bad output pNext pointer 0x%08x", C->P->name, guest_node); return -1; }
        const vka_a32_pnext_desc *d = pnext_desc_out((VkStructureType)gn->sType);
        if (!d) {
            a32_log(C->S, 1, "vka_a32: %s: unsupported output pNext sType %u", C->P->name, (unsigned)gn->sType);
            return -1;
        }
        unsigned char *host = arena_alloc(&C->arena, d->host_size);
        if (!host) return -1;
        VkBaseInStructure *bh = (VkBaseInStructure *)host;
        bh->sType = gn->sType;
        const unsigned char *gsrc = (const unsigned char *)gn;
        if (d->payload_size) memcpy(host + 16, gsrc + 8, d->payload_size);
        if (prev) prev->pNext = (const struct VkBaseInStructure *)host;
        else chain->head = host;
        prev = bh;
        chain->nodes[chain->n++] = (vka_a32_pnext_out){ guest_node, host, d };
        guest_node = gn->pNext;
        depth++;
    }
    return 0;
}

static void pnext_out_writeback(vka_a32_call *C, vka_a32_pnext_out_chain *chain) {
    (void)C;
    for (unsigned i = 0; i < chain->n; i++) {
        vka_a32_pnext_out *n = &chain->nodes[i];
        if (n->desc->payload_size) {
            void *gp = gptr(n->guest_node);
            if (gp) memcpy((unsigned char *)gp + 8, (const unsigned char *)n->host_node + 16, n->desc->payload_size);
        }
    }
}

// ---------- allocation callbacks (guest <-> host) ----------
static void *host_alloc_cb(void *pUserData, size_t size, size_t alignment, VkSystemAllocationScope scope) {
    vka_a32_alloc_box *b = pUserData;
    if (!b || !b->fn_alloc) return NULL;
    if (size > UINT32_MAX || alignment > UINT32_MAX) return NULL;
    uint32_t r = arm32_call(b->fn_alloc, b->user32, (uint32_t)size, (uint32_t)alignment, (uint32_t)scope);
    return r ? arm32_ptr(r) : NULL;
}

static void *host_realloc_cb(void *pUserData, void *pOriginal, size_t size, size_t alignment, VkSystemAllocationScope scope) {
    vka_a32_alloc_box *b = pUserData;
    if (!b || !b->fn_realloc) return NULL;
    if (size > UINT32_MAX || alignment > UINT32_MAX) return NULL;
    uint32_t old32 = arm32_addr(pOriginal);
    uint32_t r = arm32_call6(b->fn_realloc, b->user32, old32, (uint32_t)size, (uint32_t)alignment,
                             (uint32_t)scope, 0);
    return r ? arm32_ptr(r) : NULL;
}

static void host_free_cb(void *pUserData, void *pMemory) {
    vka_a32_alloc_box *b = pUserData;
    if (!b || !b->fn_free || !pMemory) return;
    arm32_call(b->fn_free, b->user32, arm32_addr(pMemory), 0, 0);
}

static void host_internal_alloc_cb(void *pUserData, size_t size, VkInternalAllocationType type,
                                   VkSystemAllocationScope scope) {
    vka_a32_alloc_box *b = pUserData;
    if (!b || !b->fn_int_alloc) return;
    if (size > UINT32_MAX) size = UINT32_MAX;
    arm32_call(b->fn_int_alloc, b->user32, (uint32_t)size, (uint32_t)type, (uint32_t)scope);
}

static void host_internal_free_cb(void *pUserData, size_t size, VkInternalAllocationType type,
                                  VkSystemAllocationScope scope) {
    vka_a32_alloc_box *b = pUserData;
    if (!b || !b->fn_int_free) return;
    if (size > UINT32_MAX) size = UINT32_MAX;
    arm32_call(b->fn_int_free, b->user32, (uint32_t)size, (uint32_t)type, (uint32_t)scope);
}

static const VkAllocationCallbacks *conv_alloc_callbacks(vka_a32_call *C, uint32_t guest_addr) {
    if (!guest_addr) return NULL;
    const vka32_AllocationCallbacks *g = gptr(guest_addr);
    if (!g) { C->fail = 1; return NULL; }
    uint32_t key[6] = { g->pUserData, g->pfnAllocation, g->pfnReallocation, g->pfnFree,
                        g->pfnInternalAllocation, g->pfnInternalFree };
    vka_a32_state *S = C->S;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_ALLOC_CACHE; i++) {
        if (S->allocs[i].used && !memcmp(S->allocs[i].guest_key, key, sizeof key)) {
            const VkAllocationCallbacks *r = &S->allocs[i].host;
            pthread_mutex_unlock(&S->mu);
            return r;
        }
    }
    for (unsigned i = 0; i < VKA_A32_ALLOC_CACHE; i++) {
        if (!S->allocs[i].used) {
            vka_a32_alloc_box *box = malloc(sizeof *box);
            if (!box) break;
            *box = (vka_a32_alloc_box){ key[0], key[1], key[2], key[3], key[4], key[5] };
            vka_a32_alloc_ent *e = &S->allocs[i];
            memcpy(e->guest_key, key, sizeof key);
            e->box = box;
            e->host = (VkAllocationCallbacks){
                .pUserData = box,
                .pfnAllocation = key[1] ? host_alloc_cb : NULL,
                .pfnReallocation = key[2] ? host_realloc_cb : NULL,
                .pfnFree = key[3] ? host_free_cb : NULL,
                .pfnInternalAllocation = key[4] ? host_internal_alloc_cb : NULL,
                .pfnInternalFree = key[5] ? host_internal_free_cb : NULL,
            };
            e->used = 1;
            const VkAllocationCallbacks *r = &e->host;
            pthread_mutex_unlock(&S->mu);
            return r;
        }
    }
    pthread_mutex_unlock(&S->mu);
    a32_log(S, 1, "vka_a32: VkAllocationCallbacks cache full");
    C->fail = 1;
    return NULL;
}

// ---------- structure converters ----------
#define GSTRUCT(T, C, addr) ((const vka32_##T *)gptr(addr))

static const char *conv_str(vka_a32_call *C, uint32_t a) {
    if (!a) return NULL;
    const char *s = gptr(a);
    if (!s) C->fail = 1;
    return s;
}

static const char *const *conv_str_array(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!arr32) return NULL;
    if (count > 4096u) { a32_log(C->S, 1, "vka_a32: %s: string array too large (%u)", C->P->name, count); C->fail = 1; return NULL; }
    const uint32_t *ga = gptr(arr32);
    if (!ga) { C->fail = 1; return NULL; }
    if (!count) return NULL;
    const char **ha = arena_alloc(&C->arena, (size_t)count * sizeof *ha);
    if (!ha) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        ha[i] = ga[i] ? (const char *)gptr(ga[i]) : NULL;
        if (ga[i] && !ha[i]) { C->fail = 1; return NULL; }
    }
    return ha;
}

static const VkApplicationInfo *conv_app_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_ApplicationInfo *g = GSTRUCT(ApplicationInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkApplicationInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->pApplicationName = conv_str(C, g->pApplicationName);
    h->applicationVersion = g->applicationVersion;
    h->pEngineName = conv_str(C, g->pEngineName);
    h->engineVersion = g->engineVersion;
    h->apiVersion = g->apiVersion;
    return C->fail ? NULL : h;
}

static const VkInstanceCreateInfo *conv_instance_create_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_InstanceCreateInfo *g = GSTRUCT(InstanceCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkInstanceCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->pApplicationInfo = conv_app_info(C, g->pApplicationInfo);
    h->enabledLayerCount = g->enabledLayerCount;
    h->ppEnabledLayerNames = conv_str_array(C, g->ppEnabledLayerNames, g->enabledLayerCount);
    h->enabledExtensionCount = g->enabledExtensionCount;
    h->ppEnabledExtensionNames = conv_str_array(C, g->ppEnabledExtensionNames, g->enabledExtensionCount);
    return C->fail ? NULL : h;
}

static const VkDeviceQueueCreateInfo *conv_device_queue_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_DeviceQueueCreateInfo *g = GSTRUCT(DeviceQueueCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkDeviceQueueCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->queueFamilyIndex = g->queueFamilyIndex;
    h->queueCount = g->queueCount;
    h->pQueuePriorities = g->pQueuePriorities ? (const float *)gptr(g->pQueuePriorities) : NULL;
    if (g->pQueuePriorities && !h->pQueuePriorities) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkDeviceCreateInfo *conv_device_create_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_DeviceCreateInfo *g = GSTRUCT(DeviceCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkDeviceCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->queueCreateInfoCount = g->queueCreateInfoCount;
    if (g->queueCreateInfoCount) {
        if (g->queueCreateInfoCount > 1024u) { C->fail = 1; return NULL; }
        VkDeviceQueueCreateInfo *arr = arena_alloc(&C->arena, (size_t)g->queueCreateInfoCount * sizeof *arr);
        if (!arr) { C->fail = 1; return NULL; }
        if (!gptr(g->pQueueCreateInfos)) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->queueCreateInfoCount; i++) {
            const VkDeviceQueueCreateInfo *src = conv_device_queue_ci(C, g->pQueueCreateInfos + i * (uint32_t)sizeof(vka32_DeviceQueueCreateInfo));
            if (!src || C->fail) return NULL;
            arr[i] = *src;
        }
        h->pQueueCreateInfos = arr;
    }
    h->enabledLayerCount = g->enabledLayerCount;
    h->ppEnabledLayerNames = conv_str_array(C, g->ppEnabledLayerNames, g->enabledLayerCount);
    h->enabledExtensionCount = g->enabledExtensionCount;
    h->ppEnabledExtensionNames = conv_str_array(C, g->ppEnabledExtensionNames, g->enabledExtensionCount);
    h->pEnabledFeatures = g->pEnabledFeatures ? (const VkPhysicalDeviceFeatures *)gptr(g->pEnabledFeatures) : NULL;
    if (g->pEnabledFeatures && !h->pEnabledFeatures) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkBufferCreateInfo *conv_buffer_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_BufferCreateInfo *g = GSTRUCT(BufferCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkBufferCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->size = g->size;
    h->usage = g->usage;
    h->sharingMode = (VkSharingMode)g->sharingMode;
    h->queueFamilyIndexCount = g->queueFamilyIndexCount;
    h->pQueueFamilyIndices = g->pQueueFamilyIndices ? (const uint32_t *)gptr(g->pQueueFamilyIndices) : NULL;
    if (g->pQueueFamilyIndices && !h->pQueueFamilyIndices) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkImageCreateInfo *conv_image_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_ImageCreateInfo *g = GSTRUCT(ImageCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkImageCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->imageType = (VkImageType)g->imageType;
    h->format = (VkFormat)g->format;
    h->extent = g->extent;
    h->mipLevels = g->mipLevels;
    h->arrayLayers = g->arrayLayers;
    h->samples = (VkSampleCountFlagBits)g->samples;
    h->tiling = (VkImageTiling)g->tiling;
    h->usage = g->usage;
    h->sharingMode = (VkSharingMode)g->sharingMode;
    h->queueFamilyIndexCount = g->queueFamilyIndexCount;
    h->pQueueFamilyIndices = g->pQueueFamilyIndices ? (const uint32_t *)gptr(g->pQueueFamilyIndices) : NULL;
    h->initialLayout = (VkImageLayout)g->initialLayout;
    if (g->pQueueFamilyIndices && !h->pQueueFamilyIndices) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkImageViewCreateInfo *conv_image_view_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_ImageViewCreateInfo *g = GSTRUCT(ImageViewCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkImageViewCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->image = (VkImage)(uintptr_t)g->image;
    h->viewType = (VkImageViewType)g->viewType;
    h->format = (VkFormat)g->format;
    h->components = g->components;
    h->subresourceRange = g->subresourceRange;
    return C->fail ? NULL : h;
}

static const VkSamplerCreateInfo *conv_sampler_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_SamplerCreateInfo *g = GSTRUCT(SamplerCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkSamplerCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->magFilter = (VkFilter)g->magFilter;
    h->minFilter = (VkFilter)g->minFilter;
    h->mipmapMode = (VkSamplerMipmapMode)g->mipmapMode;
    h->addressModeU = (VkSamplerAddressMode)g->addressModeU;
    h->addressModeV = (VkSamplerAddressMode)g->addressModeV;
    h->addressModeW = (VkSamplerAddressMode)g->addressModeW;
    h->mipLodBias = g->mipLodBias;
    h->anisotropyEnable = g->anisotropyEnable;
    h->maxAnisotropy = g->maxAnisotropy;
    h->compareEnable = g->compareEnable;
    h->compareOp = (VkCompareOp)g->compareOp;
    h->minLod = g->minLod;
    h->maxLod = g->maxLod;
    h->borderColor = (VkBorderColor)g->borderColor;
    h->unnormalizedCoordinates = g->unnormalizedCoordinates;
    return C->fail ? NULL : h;
}

static const VkAllocationCallbacks *conv_alloc(vka_a32_call *C, uint32_t addr) {
    const VkAllocationCallbacks *a = conv_alloc_callbacks(C, addr);
    return C->fail ? NULL : a;
}

static int conv_fence_ci(vka_a32_call *C, uint32_t addr, VkFenceCreateInfo *h) {
    if (!addr) { C->fail = 1; return -1; }
    const vka32_FenceCreateInfo *g = GSTRUCT(FenceCreateInfo, C, addr);
    if (!g) { C->fail = 1; return -1; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    return C->fail ? -1 : 0;
}
static int conv_semaphore_ci(vka_a32_call *C, uint32_t addr, VkSemaphoreCreateInfo *h) {
    if (!addr) { C->fail = 1; return -1; }
    const vka32_SemaphoreCreateInfo *g = GSTRUCT(SemaphoreCreateInfo, C, addr);
    if (!g) { C->fail = 1; return -1; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    return C->fail ? -1 : 0;
}
static int conv_query_pool_ci(vka_a32_call *C, uint32_t addr, VkQueryPoolCreateInfo *h) {
    if (!addr) { C->fail = 1; return -1; }
    const vka32_QueryPoolCreateInfo *g = GSTRUCT(QueryPoolCreateInfo, C, addr);
    if (!g) { C->fail = 1; return -1; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->queryType = (VkQueryType)g->queryType;
    h->queryCount = g->queryCount;
    h->pipelineStatistics = g->pipelineStatistics;
    return C->fail ? -1 : 0;
}
static int conv_command_pool_ci(vka_a32_call *C, uint32_t addr, VkCommandPoolCreateInfo *h) {
    if (!addr) { C->fail = 1; return -1; }
    const vka32_CommandPoolCreateInfo *g = GSTRUCT(CommandPoolCreateInfo, C, addr);
    if (!g) { C->fail = 1; return -1; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->queueFamilyIndex = g->queueFamilyIndex;
    return C->fail ? -1 : 0;
}

static const VkDescriptorSetLayoutCreateInfo *conv_dsl_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_DescriptorSetLayoutCreateInfo *g = GSTRUCT(DescriptorSetLayoutCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkDescriptorSetLayoutCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->bindingCount = g->bindingCount;
    if (g->bindingCount) {
        if (g->bindingCount > 4096u || !g->pBindings) { C->fail = 1; return NULL; }
        const vka32_DescriptorSetLayoutBinding *gb = gptr(g->pBindings);
        if (!gb) { C->fail = 1; return NULL; }
        VkDescriptorSetLayoutBinding *hb = arena_alloc(&C->arena, (size_t)g->bindingCount * sizeof *hb);
        if (!hb) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->bindingCount; i++) {
            hb[i].binding = gb[i].binding;
            hb[i].descriptorType = (VkDescriptorType)gb[i].descriptorType;
            hb[i].descriptorCount = gb[i].descriptorCount;
            hb[i].stageFlags = gb[i].stageFlags;
            // VkSampler is a 64-bit non-dispatchable handle in both ABIs.
            hb[i].pImmutableSamplers = gb[i].pImmutableSamplers
                ? (const VkSampler *)gptr(gb[i].pImmutableSamplers) : NULL;
            if (gb[i].pImmutableSamplers && !hb[i].pImmutableSamplers) C->fail = 1;
        }
        h->pBindings = hb;
    }
    return C->fail ? NULL : h;
}

static const VkDescriptorPoolCreateInfo *conv_dp_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_DescriptorPoolCreateInfo *g = GSTRUCT(DescriptorPoolCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkDescriptorPoolCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->maxSets = g->maxSets;
    h->poolSizeCount = g->poolSizeCount;
    h->pPoolSizes = g->pPoolSizes ? (const VkDescriptorPoolSize *)gptr(g->pPoolSizes) : NULL;
    if (g->pPoolSizes && !h->pPoolSizes) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkPipelineLayoutCreateInfo *conv_pl_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_PipelineLayoutCreateInfo *g = GSTRUCT(PipelineLayoutCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineLayoutCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->setLayoutCount = g->setLayoutCount;
    // VkDescriptorSetLayout is a 64-bit non-dispatchable handle; guest u64 array == host pointer array width.
    h->pSetLayouts = g->pSetLayouts ? (const VkDescriptorSetLayout *)gptr(g->pSetLayouts) : NULL;
    h->pushConstantRangeCount = g->pushConstantRangeCount;
    h->pPushConstantRanges = g->pPushConstantRanges
        ? (const VkPushConstantRange *)gptr(g->pPushConstantRanges) : NULL;
    if ((g->pSetLayouts && !h->pSetLayouts) || (g->pPushConstantRanges && !h->pPushConstantRanges)) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkPipelineCacheCreateInfo *conv_pc_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_PipelineCacheCreateInfo *g = GSTRUCT(PipelineCacheCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineCacheCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->initialDataSize = g->initialDataSize; // guest size_t is 32-bit
    h->pInitialData = g->pInitialData ? gptr(g->pInitialData) : NULL;
    if (g->pInitialData && !h->pInitialData) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkShaderModuleCreateInfo *conv_sm_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_ShaderModuleCreateInfo *g = GSTRUCT(ShaderModuleCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkShaderModuleCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->codeSize = g->codeSize;
    h->pCode = g->pCode ? (const uint32_t *)gptr(g->pCode) : NULL;
    if (g->pCode && !h->pCode) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkFramebufferCreateInfo *conv_fb_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_FramebufferCreateInfo *g = GSTRUCT(FramebufferCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkFramebufferCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->renderPass = (VkRenderPass)(uintptr_t)g->renderPass;
    h->attachmentCount = g->attachmentCount;
    h->pAttachments = g->pAttachments ? (const VkImageView *)gptr(g->pAttachments) : NULL;
    h->width = g->width; h->height = g->height; h->layers = g->layers;
    if (g->pAttachments && !h->pAttachments) C->fail = 1;
    return C->fail ? NULL : h;
}

// ---------- render pass / graphics pipeline ----------
static const VkAttachmentReference *conv_attachment_refs(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    const vka32_AttachmentReference *g = gptr(arr32);
    if (!g) { C->fail = 1; return NULL; }
    VkAttachmentReference *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        h[i].attachment = g[i].attachment;
        h[i].layout = (VkImageLayout)g[i].layout;
    }
    return h;
}

static const VkAttachmentReference *conv_attachment_ref(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_AttachmentReference *g = GSTRUCT(AttachmentReference, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkAttachmentReference *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->attachment = g->attachment;
    h->layout = (VkImageLayout)g->layout;
    return h;
}

static const VkSubpassDescription *conv_subpasses(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    const vka32_SubpassDescription *g = gptr(arr32);
    if (!g) { C->fail = 1; return NULL; }
    VkSubpassDescription *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const vka32_SubpassDescription *gs = &g[i];
        h[i].flags = gs->flags;
        h[i].pipelineBindPoint = (VkPipelineBindPoint)gs->pipelineBindPoint;
        h[i].inputAttachmentCount = gs->inputAttachmentCount;
        h[i].pInputAttachments = conv_attachment_refs(C, gs->pInputAttachments, gs->inputAttachmentCount);
        h[i].colorAttachmentCount = gs->colorAttachmentCount;
        h[i].pColorAttachments = conv_attachment_refs(C, gs->pColorAttachments, gs->colorAttachmentCount);
        // pResolveAttachments is optional: NULL means no resolve attachments for this subpass.
        h[i].pResolveAttachments = gs->pResolveAttachments
            ? conv_attachment_refs(C, gs->pResolveAttachments, gs->colorAttachmentCount) : NULL;
        h[i].pDepthStencilAttachment = conv_attachment_ref(C, gs->pDepthStencilAttachment);
        h[i].preserveAttachmentCount = gs->preserveAttachmentCount;
        if (gs->preserveAttachmentCount) {
            if (!gs->pPreserveAttachments || gs->preserveAttachmentCount > 4096u) {
                C->fail = 1; return NULL;
            }
            const uint32_t *gp = gptr(gs->pPreserveAttachments);
            if (!gp) { C->fail = 1; return NULL; }
            h[i].pPreserveAttachments = gp;
        }
        if (C->fail) return NULL;
    }
    return h;
}

static const VkSubpassDependency *conv_subpass_dependencies(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    const vka32_SubpassDependency *g = gptr(arr32);
    if (!g) { C->fail = 1; return NULL; }
    VkSubpassDependency *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        h[i].srcSubpass = g[i].srcSubpass;
        h[i].dstSubpass = g[i].dstSubpass;
        h[i].srcStageMask = g[i].srcStageMask;
        h[i].dstStageMask = g[i].dstStageMask;
        h[i].srcAccessMask = g[i].srcAccessMask;
        h[i].dstAccessMask = g[i].dstAccessMask;
        h[i].dependencyFlags = g[i].dependencyFlags;
    }
    return h;
}

static const VkRenderPassCreateInfo *conv_render_pass_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_RenderPassCreateInfo *g = GSTRUCT(RenderPassCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkRenderPassCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    if (C->fail) return NULL;
    h->flags = g->flags;
    h->attachmentCount = g->attachmentCount;
    if (g->attachmentCount) {
        if (!g->pAttachments || g->attachmentCount > 4096u) { C->fail = 1; return NULL; }
        const vka32_AttachmentDescription *ga = gptr(g->pAttachments);
        if (!ga) { C->fail = 1; return NULL; }
        VkAttachmentDescription *ha = arena_alloc(&C->arena, (size_t)g->attachmentCount * sizeof *ha);
        if (!ha) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->attachmentCount; i++) {
            ha[i].flags = ga[i].flags;
            ha[i].format = (VkFormat)ga[i].format;
            ha[i].samples = (VkSampleCountFlagBits)ga[i].samples;
            ha[i].loadOp = (VkAttachmentLoadOp)ga[i].loadOp;
            ha[i].storeOp = (VkAttachmentStoreOp)ga[i].storeOp;
            ha[i].stencilLoadOp = (VkAttachmentLoadOp)ga[i].stencilLoadOp;
            ha[i].stencilStoreOp = (VkAttachmentStoreOp)ga[i].stencilStoreOp;
            ha[i].initialLayout = (VkImageLayout)ga[i].initialLayout;
            ha[i].finalLayout = (VkImageLayout)ga[i].finalLayout;
        }
        h->pAttachments = ha;
    }
    h->subpassCount = g->subpassCount;
    if (g->subpassCount) {
        if (!g->pSubpasses || g->subpassCount > 4096u) { C->fail = 1; return NULL; }
        h->pSubpasses = conv_subpasses(C, g->pSubpasses, g->subpassCount);
    }
    h->dependencyCount = g->dependencyCount;
    if (g->dependencyCount) {
        if (!g->pDependencies || g->dependencyCount > 4096u) { C->fail = 1; return NULL; }
        h->pDependencies = conv_subpass_dependencies(C, g->pDependencies, g->dependencyCount);
    }
    return C->fail ? NULL : h;
}

static const VkSpecializationInfo *conv_specialization_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_SpecializationInfo *g = GSTRUCT(SpecializationInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkSpecializationInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->mapEntryCount = g->mapEntryCount;
    if (g->mapEntryCount) {
        if (!g->pMapEntries || g->mapEntryCount > 4096u) { C->fail = 1; return NULL; }
        const vka32_SpecializationMapEntry *ge = gptr(g->pMapEntries);
        if (!ge) { C->fail = 1; return NULL; }
        VkSpecializationMapEntry *he = arena_alloc(&C->arena, (size_t)g->mapEntryCount * sizeof *he);
        if (!he) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->mapEntryCount; i++) {
            he[i].constantID = ge[i].constantID;
            he[i].offset = ge[i].offset;
            he[i].size = (size_t)ge[i].size;   // guest size_t is 32-bit
        }
        h->pMapEntries = he;
    }
    h->dataSize = (size_t)g->dataSize;
    if (g->pData) {
        h->pData = gptr(g->pData);
        if (!h->pData) { C->fail = 1; return NULL; }
    } else if (g->dataSize) {
        C->fail = 1; return NULL;
    }
    return h;
}

static const VkPipelineShaderStageCreateInfo *conv_pipeline_shader_stages(vka_a32_call *C,
                                                                          uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    const vka32_PipelineShaderStageCreateInfo *g = gptr(arr32);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineShaderStageCreateInfo *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        h[i].sType = (VkStructureType)g[i].sType;
        h[i].pNext = pnext_in(C, g[i].pNext, 0);
        if (C->fail) return NULL;
        h[i].flags = g[i].flags;
        h[i].stage = (VkShaderStageFlagBits)g[i].stage;
        h[i].module = (VkShaderModule)(uintptr_t)g[i].module;
        h[i].pName = conv_str(C, g[i].pName);
        if (!h[i].pName) { C->fail = 1; return NULL; }
        h[i].pSpecializationInfo = conv_specialization_info(C, g[i].pSpecializationInfo);
        if (C->fail) return NULL;
    }
    return h;
}

static const VkPipelineVertexInputStateCreateInfo *conv_vertex_input_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineVertexInputStateCreateInfo *g = GSTRUCT(PipelineVertexInputStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineVertexInputStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    if (C->fail) return NULL;
    h->flags = g->flags;
    h->vertexBindingDescriptionCount = g->vertexBindingDescriptionCount;
    if (g->vertexBindingDescriptionCount) {
        if (!g->pVertexBindingDescriptions || g->vertexBindingDescriptionCount > 4096u) {
            C->fail = 1; return NULL;
        }
        const vka32_VertexInputBindingDescription *gb = gptr(g->pVertexBindingDescriptions);
        if (!gb) { C->fail = 1; return NULL; }
        VkVertexInputBindingDescription *hb = arena_alloc(&C->arena,
                                                          (size_t)g->vertexBindingDescriptionCount * sizeof *hb);
        if (!hb) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->vertexBindingDescriptionCount; i++) {
            hb[i].binding = gb[i].binding;
            hb[i].stride = gb[i].stride;
            hb[i].inputRate = (VkVertexInputRate)gb[i].inputRate;
        }
        h->pVertexBindingDescriptions = hb;
    }
    h->vertexAttributeDescriptionCount = g->vertexAttributeDescriptionCount;
    if (g->vertexAttributeDescriptionCount) {
        if (!g->pVertexAttributeDescriptions || g->vertexAttributeDescriptionCount > 4096u) {
            C->fail = 1; return NULL;
        }
        const vka32_VertexInputAttributeDescription *ga = gptr(g->pVertexAttributeDescriptions);
        if (!ga) { C->fail = 1; return NULL; }
        VkVertexInputAttributeDescription *ha = arena_alloc(&C->arena,
                                                            (size_t)g->vertexAttributeDescriptionCount * sizeof *ha);
        if (!ha) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->vertexAttributeDescriptionCount; i++) {
            ha[i].location = ga[i].location;
            ha[i].binding = ga[i].binding;
            ha[i].format = (VkFormat)ga[i].format;
            ha[i].offset = ga[i].offset;
        }
        h->pVertexAttributeDescriptions = ha;
    }
    return h;
}

static const VkPipelineInputAssemblyStateCreateInfo *conv_input_assembly_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineInputAssemblyStateCreateInfo *g = GSTRUCT(PipelineInputAssemblyStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineInputAssemblyStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->topology = (VkPrimitiveTopology)g->topology;
    h->primitiveRestartEnable = g->primitiveRestartEnable;
    return C->fail ? NULL : h;
}

static const VkPipelineTessellationStateCreateInfo *conv_tessellation_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineTessellationStateCreateInfo *g = GSTRUCT(PipelineTessellationStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineTessellationStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->patchControlPoints = g->patchControlPoints;
    return C->fail ? NULL : h;
}

static const VkPipelineViewportStateCreateInfo *conv_viewport_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineViewportStateCreateInfo *g = GSTRUCT(PipelineViewportStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineViewportStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->viewportCount = g->viewportCount;
    h->pViewports = g->pViewports ? (const VkViewport *)gptr(g->pViewports) : NULL;
    if (g->pViewports && !h->pViewports) C->fail = 1;
    h->scissorCount = g->scissorCount;
    h->pScissors = g->pScissors ? (const VkRect2D *)gptr(g->pScissors) : NULL;
    if (g->pScissors && !h->pScissors) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkPipelineRasterizationStateCreateInfo *conv_rasterization_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineRasterizationStateCreateInfo *g = GSTRUCT(PipelineRasterizationStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineRasterizationStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->depthClampEnable = g->depthClampEnable;
    h->rasterizerDiscardEnable = g->rasterizerDiscardEnable;
    h->polygonMode = (VkPolygonMode)g->polygonMode;
    h->cullMode = g->cullMode;
    h->frontFace = (VkFrontFace)g->frontFace;
    h->depthBiasEnable = g->depthBiasEnable;
    h->depthBiasConstantFactor = g->depthBiasConstantFactor;
    h->depthBiasClamp = g->depthBiasClamp;
    h->depthBiasSlopeFactor = g->depthBiasSlopeFactor;
    h->lineWidth = g->lineWidth;
    return C->fail ? NULL : h;
}

static const VkPipelineMultisampleStateCreateInfo *conv_multisample_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineMultisampleStateCreateInfo *g = GSTRUCT(PipelineMultisampleStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineMultisampleStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->rasterizationSamples = (VkSampleCountFlagBits)g->rasterizationSamples;
    h->sampleShadingEnable = g->sampleShadingEnable;
    h->minSampleShading = g->minSampleShading;
    h->pSampleMask = g->pSampleMask ? (const VkSampleMask *)gptr(g->pSampleMask) : NULL;
    if (g->pSampleMask && !h->pSampleMask) C->fail = 1;
    h->alphaToCoverageEnable = g->alphaToCoverageEnable;
    h->alphaToOneEnable = g->alphaToOneEnable;
    return C->fail ? NULL : h;
}

static VkStencilOpState conv_stencil_op_state(const vka32_StencilOpState *g) {
    VkStencilOpState h;
    h.failOp = (VkStencilOp)g->failOp;
    h.passOp = (VkStencilOp)g->passOp;
    h.depthFailOp = (VkStencilOp)g->depthFailOp;
    h.compareOp = (VkCompareOp)g->compareOp;
    h.compareMask = g->compareMask;
    h.writeMask = g->writeMask;
    h.reference = g->reference;
    return h;
}

static const VkPipelineDepthStencilStateCreateInfo *conv_depth_stencil_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineDepthStencilStateCreateInfo *g = GSTRUCT(PipelineDepthStencilStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineDepthStencilStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->depthTestEnable = g->depthTestEnable;
    h->depthWriteEnable = g->depthWriteEnable;
    h->depthCompareOp = (VkCompareOp)g->depthCompareOp;
    h->depthBoundsTestEnable = g->depthBoundsTestEnable;
    h->stencilTestEnable = g->stencilTestEnable;
    h->front = conv_stencil_op_state(&g->front);
    h->back = conv_stencil_op_state(&g->back);
    h->minDepthBounds = g->minDepthBounds;
    h->maxDepthBounds = g->maxDepthBounds;
    return C->fail ? NULL : h;
}

static const VkPipelineColorBlendStateCreateInfo *conv_color_blend_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineColorBlendStateCreateInfo *g = GSTRUCT(PipelineColorBlendStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineColorBlendStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->logicOpEnable = g->logicOpEnable;
    h->logicOp = (VkLogicOp)g->logicOp;
    h->attachmentCount = g->attachmentCount;
    if (g->attachmentCount) {
        if (!g->pAttachments || g->attachmentCount > 4096u) { C->fail = 1; return NULL; }
        const vka32_PipelineColorBlendAttachmentState *ga = gptr(g->pAttachments);
        if (!ga) { C->fail = 1; return NULL; }
        VkPipelineColorBlendAttachmentState *ha = arena_alloc(&C->arena,
                                                              (size_t)g->attachmentCount * sizeof *ha);
        if (!ha) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->attachmentCount; i++) {
            ha[i].blendEnable = ga[i].blendEnable;
            ha[i].srcColorBlendFactor = (VkBlendFactor)ga[i].srcColorBlendFactor;
            ha[i].dstColorBlendFactor = (VkBlendFactor)ga[i].dstColorBlendFactor;
            ha[i].colorBlendOp = (VkBlendOp)ga[i].colorBlendOp;
            ha[i].srcAlphaBlendFactor = (VkBlendFactor)ga[i].srcAlphaBlendFactor;
            ha[i].dstAlphaBlendFactor = (VkBlendFactor)ga[i].dstAlphaBlendFactor;
            ha[i].alphaBlendOp = (VkBlendOp)ga[i].alphaBlendOp;
            ha[i].colorWriteMask = ga[i].colorWriteMask;
        }
        h->pAttachments = ha;
    }
    for (unsigned i = 0; i < 4; i++) h->blendConstants[i] = g->blendConstants[i];
    return C->fail ? NULL : h;
}

static const VkPipelineDynamicStateCreateInfo *conv_dynamic_state(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_PipelineDynamicStateCreateInfo *g = GSTRUCT(PipelineDynamicStateCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkPipelineDynamicStateCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->dynamicStateCount = g->dynamicStateCount;
    if (g->dynamicStateCount) {
        if (!g->pDynamicStates || g->dynamicStateCount > 4096u) { C->fail = 1; return NULL; }
        const uint32_t *gd = gptr(g->pDynamicStates);
        if (!gd) { C->fail = 1; return NULL; }
        VkDynamicState *hd = arena_alloc(&C->arena, (size_t)g->dynamicStateCount * sizeof *hd);
        if (!hd) { C->fail = 1; return NULL; }
        for (uint32_t i = 0; i < g->dynamicStateCount; i++)
            hd[i] = (VkDynamicState)gd[i];
        h->pDynamicStates = hd;
    }
    return C->fail ? NULL : h;
}

static const VkGraphicsPipelineCreateInfo *conv_graphics_pipeline_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_GraphicsPipelineCreateInfo *g = GSTRUCT(GraphicsPipelineCreateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkGraphicsPipelineCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    if (C->fail) return NULL;
    h->flags = g->flags;
    h->stageCount = g->stageCount;
    if (g->stageCount) {
        if (!g->pStages || g->stageCount > 4096u) { C->fail = 1; return NULL; }
        h->pStages = conv_pipeline_shader_stages(C, g->pStages, g->stageCount);
        if (!h->pStages) { C->fail = 1; return NULL; }
    }
    h->pVertexInputState = conv_vertex_input_state(C, g->pVertexInputState);
    h->pInputAssemblyState = conv_input_assembly_state(C, g->pInputAssemblyState);
    h->pTessellationState = conv_tessellation_state(C, g->pTessellationState);
    h->pViewportState = conv_viewport_state(C, g->pViewportState);
    h->pRasterizationState = conv_rasterization_state(C, g->pRasterizationState);
    h->pMultisampleState = conv_multisample_state(C, g->pMultisampleState);
    h->pDepthStencilState = conv_depth_stencil_state(C, g->pDepthStencilState);
    h->pColorBlendState = conv_color_blend_state(C, g->pColorBlendState);
    h->pDynamicState = conv_dynamic_state(C, g->pDynamicState);
    if (C->fail) return NULL;
    h->layout = (VkPipelineLayout)(uintptr_t)g->layout;
    h->renderPass = (VkRenderPass)(uintptr_t)g->renderPass;
    h->subpass = g->subpass;
    h->basePipelineHandle = (VkPipeline)(uintptr_t)g->basePipelineHandle;
    h->basePipelineIndex = (int32_t)g->basePipelineIndex;
    return C->fail ? NULL : h;
}

static const VkMemoryAllocateInfo *conv_memory_allocate_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_MemoryAllocateInfo *g = GSTRUCT(MemoryAllocateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkMemoryAllocateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->allocationSize = g->allocationSize;
    h->memoryTypeIndex = g->memoryTypeIndex;
    return C->fail ? NULL : h;
}

static const VkImageMemoryRequirementsInfo2 *conv_image_memreq_info2(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_ImageMemoryRequirementsInfo2 *g = GSTRUCT(ImageMemoryRequirementsInfo2, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkImageMemoryRequirementsInfo2 *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->image = (VkImage)(uintptr_t)g->image;
    return C->fail ? NULL : h;
}

static const VkMappedMemoryRange *conv_mapped_ranges(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    if (!gptr(arr32)) { C->fail = 1; return NULL; }
    VkMappedMemoryRange *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const vka32_MappedMemoryRange *g = GSTRUCT(MappedMemoryRange, C, arr32 + i * (uint32_t)sizeof(vka32_MappedMemoryRange));
        if (!g) { C->fail = 1; return NULL; }
        h[i].sType = (VkStructureType)g->sType;
        h[i].pNext = pnext_in(C, g->pNext, 0);
        h[i].memory = (VkDeviceMemory)(uintptr_t)g->memory;
        h[i].offset = g->offset;
        h[i].size = g->size;
        if (C->fail) return NULL;
    }
    return h;
}

static const VkCommandBufferAllocateInfo *conv_cmdbuf_alloc_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_CommandBufferAllocateInfo *g = GSTRUCT(CommandBufferAllocateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkCommandBufferAllocateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->commandPool = (VkCommandPool)(uintptr_t)g->commandPool;
    h->level = (VkCommandBufferLevel)g->level;
    h->commandBufferCount = g->commandBufferCount;
    return C->fail ? NULL : h;
}

static const VkCommandBufferInheritanceInfo *conv_cmdbuf_inherit(vka_a32_call *C, uint32_t addr) {
    if (!addr) return NULL;
    const vka32_CommandBufferInheritanceInfo *g = GSTRUCT(CommandBufferInheritanceInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkCommandBufferInheritanceInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->renderPass = (VkRenderPass)(uintptr_t)g->renderPass;
    h->subpass = g->subpass;
    h->framebuffer = (VkFramebuffer)(uintptr_t)g->framebuffer;
    h->occlusionQueryEnable = g->occlusionQueryEnable;
    h->queryFlags = g->queryFlags;
    h->pipelineStatistics = g->pipelineStatistics;
    return C->fail ? NULL : h;
}

static const VkCommandBufferBeginInfo *conv_cmdbuf_begin_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_CommandBufferBeginInfo *g = GSTRUCT(CommandBufferBeginInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkCommandBufferBeginInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->pInheritanceInfo = conv_cmdbuf_inherit(C, g->pInheritanceInfo);
    return C->fail ? NULL : h;
}

static const VkRenderPassBeginInfo *conv_render_pass_begin_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_RenderPassBeginInfo *g = GSTRUCT(RenderPassBeginInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkRenderPassBeginInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->renderPass = (VkRenderPass)(uintptr_t)g->renderPass;
    h->framebuffer = (VkFramebuffer)(uintptr_t)g->framebuffer;
    h->renderArea = g->renderArea;
    h->clearValueCount = g->clearValueCount;
    h->pClearValues = g->pClearValues ? (const VkClearValue *)gptr(g->pClearValues) : NULL;
    if (g->pClearValues && !h->pClearValues) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkSubmitInfo *conv_submit_infos(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 1024u) { C->fail = 1; return NULL; }
    if (!gptr(arr32)) { C->fail = 1; return NULL; }
    VkSubmitInfo *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const vka32_SubmitInfo *g = GSTRUCT(SubmitInfo, C, arr32 + i * (uint32_t)sizeof(vka32_SubmitInfo));
        if (!g) { C->fail = 1; return NULL; }
        h[i].sType = (VkStructureType)g->sType;
        h[i].pNext = pnext_in(C, g->pNext, 0);
        h[i].waitSemaphoreCount = g->waitSemaphoreCount;
        h[i].pWaitSemaphores = g->pWaitSemaphores ? (const VkSemaphore *)gptr(g->pWaitSemaphores) : NULL;
        h[i].pWaitDstStageMask = g->pWaitDstStageMask ? (const VkPipelineStageFlags *)gptr(g->pWaitDstStageMask) : NULL;
        h[i].commandBufferCount = g->commandBufferCount;
        if (g->commandBufferCount) {
            if (g->commandBufferCount > 4096u || !g->pCommandBuffers) { C->fail = 1; return NULL; }
            const uint32_t *gcb = gptr(g->pCommandBuffers);
            if (!gcb) { C->fail = 1; return NULL; }
            VkCommandBuffer *hcb = arena_alloc(&C->arena, (size_t)g->commandBufferCount * sizeof *hcb);
            if (!hcb) { C->fail = 1; return NULL; }
            for (uint32_t k = 0; k < g->commandBufferCount; k++) {
                hcb[k] = (VkCommandBuffer)handle_resolve(C->S, gcb[k]);
                if (gcb[k] && !hcb[k]) { C->fail = 1; return NULL; }
            }
            h[i].pCommandBuffers = hcb;
        }
        h[i].signalSemaphoreCount = g->signalSemaphoreCount;
        h[i].pSignalSemaphores = g->pSignalSemaphores
            ? (const VkSemaphore *)gptr(g->pSignalSemaphores) : NULL;
        if ((g->pWaitSemaphores && !h[i].pWaitSemaphores) ||
            (g->pWaitDstStageMask && !h[i].pWaitDstStageMask) ||
            (g->pSignalSemaphores && !h[i].pSignalSemaphores)) C->fail = 1;
        if (C->fail) return NULL;
    }
    return h;
}

static const VkSwapchainCreateInfoKHR *conv_swapchain_ci(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_SwapchainCreateInfoKHR *g = GSTRUCT(SwapchainCreateInfoKHR, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkSwapchainCreateInfoKHR *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    h->surface = (VkSurfaceKHR)(uintptr_t)g->surface;
    h->minImageCount = g->minImageCount;
    h->imageFormat = (VkFormat)g->imageFormat;
    h->imageColorSpace = (VkColorSpaceKHR)g->imageColorSpace;
    h->imageExtent = g->imageExtent;
    h->imageArrayLayers = g->imageArrayLayers;
    h->imageUsage = g->imageUsage;
    h->imageSharingMode = (VkSharingMode)g->imageSharingMode;
    h->queueFamilyIndexCount = g->queueFamilyIndexCount;
    h->pQueueFamilyIndices = g->pQueueFamilyIndices ? (const uint32_t *)gptr(g->pQueueFamilyIndices) : NULL;
    h->preTransform = (VkSurfaceTransformFlagBitsKHR)g->preTransform;
    h->compositeAlpha = (VkCompositeAlphaFlagBitsKHR)g->compositeAlpha;
    h->presentMode = (VkPresentModeKHR)g->presentMode;
    h->clipped = g->clipped;
    h->oldSwapchain = (VkSwapchainKHR)(uintptr_t)g->oldSwapchain;
    if (g->pQueueFamilyIndices && !h->pQueueFamilyIndices) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkPresentInfoKHR *conv_present_info(vka_a32_call *C, uint32_t addr, VkPresentInfoKHR *h) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_PresentInfoKHR *g = GSTRUCT(PresentInfoKHR, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    memset(h, 0, sizeof *h);
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->waitSemaphoreCount = g->waitSemaphoreCount;
    h->pWaitSemaphores = g->pWaitSemaphores ? (const VkSemaphore *)gptr(g->pWaitSemaphores) : NULL;
    h->swapchainCount = g->swapchainCount;
    h->pSwapchains = g->pSwapchains ? (const VkSwapchainKHR *)gptr(g->pSwapchains) : NULL;
    h->pImageIndices = g->pImageIndices ? (const uint32_t *)gptr(g->pImageIndices) : NULL;
    h->pResults = g->pResults ? (VkResult *)gptr(g->pResults) : NULL;
    // pResults is an output array of 4-byte VkResult: pass-through direct guest mapping.
    if ((g->pWaitSemaphores && !h->pWaitSemaphores) || (g->pSwapchains && !h->pSwapchains) ||
        (g->pImageIndices && !h->pImageIndices) || (g->pResults && !h->pResults)) C->fail = 1;
    return C->fail ? NULL : h;
}

static const VkViSurfaceCreateInfoNN *conv_vi_surface_ci(vka_a32_call *C, uint32_t addr, VkViSurfaceCreateInfoNN *h) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_ViSurfaceCreateInfoNN *g = GSTRUCT(ViSurfaceCreateInfoNN, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    memset(h, 0, sizeof *h);
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->flags = g->flags;
    // The VI window field is an opaque nn::vi::NativeWindowHandle token (not dereferenced by
    // vka_guest.c's surface hook); preserve its 32-bit value in the host pointer-sized slot.
    h->window = (void *)(uintptr_t)g->window;
    return C->fail ? NULL : h;
}

static const VkMemoryBarrier *conv_memory_barriers(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    if (!gptr(arr32)) { C->fail = 1; return NULL; }
    VkMemoryBarrier *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t *w = gptr(arr32 + i * 16u);
        if (!w) { C->fail = 1; return NULL; }
        h[i].sType = (VkStructureType)w[0];
        h[i].pNext = pnext_in(C, w[1], 0);
        h[i].srcAccessMask = w[2];
        h[i].dstAccessMask = w[3];
        if (C->fail) return NULL;
    }
    return h;
}

static const VkBufferMemoryBarrier *conv_buffer_barriers(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    if (!gptr(arr32)) { C->fail = 1; return NULL; }
    VkBufferMemoryBarrier *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const vka32_BufferMemoryBarrier *g = GSTRUCT(BufferMemoryBarrier, C, arr32 + i * (uint32_t)sizeof(vka32_BufferMemoryBarrier));
        if (!g) { C->fail = 1; return NULL; }
        h[i].sType = (VkStructureType)g->sType;
        h[i].pNext = pnext_in(C, g->pNext, 0);
        h[i].srcAccessMask = g->srcAccessMask;
        h[i].dstAccessMask = g->dstAccessMask;
        h[i].srcQueueFamilyIndex = g->srcQueueFamilyIndex;
        h[i].dstQueueFamilyIndex = g->dstQueueFamilyIndex;
        h[i].buffer = (VkBuffer)(uintptr_t)g->buffer;
        h[i].offset = g->offset;
        h[i].size = g->size;
        if (C->fail) return NULL;
    }
    return h;
}

static const VkImageMemoryBarrier *conv_image_barriers(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    if (!gptr(arr32)) { C->fail = 1; return NULL; }
    VkImageMemoryBarrier *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const vka32_ImageMemoryBarrier *g = GSTRUCT(ImageMemoryBarrier, C, arr32 + i * (uint32_t)sizeof(vka32_ImageMemoryBarrier));
        if (!g) { C->fail = 1; return NULL; }
        h[i].sType = (VkStructureType)g->sType;
        h[i].pNext = pnext_in(C, g->pNext, 0);
        h[i].srcAccessMask = g->srcAccessMask;
        h[i].dstAccessMask = g->dstAccessMask;
        h[i].oldLayout = (VkImageLayout)g->oldLayout;
        h[i].newLayout = (VkImageLayout)g->newLayout;
        h[i].srcQueueFamilyIndex = g->srcQueueFamilyIndex;
        h[i].dstQueueFamilyIndex = g->dstQueueFamilyIndex;
        h[i].image = (VkImage)(uintptr_t)g->image;
        h[i].subresourceRange = g->subresourceRange;
        if (C->fail) return NULL;
    }
    return h;
}

static const VkWriteDescriptorSet *conv_descriptor_writes(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    if (!gptr(arr32)) { C->fail = 1; return NULL; }
    VkWriteDescriptorSet *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const vka32_WriteDescriptorSet *g = GSTRUCT(WriteDescriptorSet, C, arr32 + i * (uint32_t)sizeof(vka32_WriteDescriptorSet));
        if (!g) { C->fail = 1; return NULL; }
        h[i].sType = (VkStructureType)g->sType;
        h[i].pNext = pnext_in(C, g->pNext, 0);
        h[i].dstSet = (VkDescriptorSet)(uintptr_t)g->dstSet;
        h[i].dstBinding = g->dstBinding;
        h[i].dstArrayElement = g->dstArrayElement;
        h[i].descriptorCount = g->descriptorCount;
        h[i].descriptorType = (VkDescriptorType)g->descriptorType;
        // VkDescriptorImageInfo and VkDescriptorBufferInfo have no ILP32/LP64 layout change:
        // their non-dispatchable handles are 64-bit in both ABIs.
        h[i].pImageInfo = g->pImageInfo ? (const VkDescriptorImageInfo *)gptr(g->pImageInfo) : NULL;
        h[i].pBufferInfo = g->pBufferInfo ? (const VkDescriptorBufferInfo *)gptr(g->pBufferInfo) : NULL;
        h[i].pTexelBufferView = g->pTexelBufferView
            ? (const VkBufferView *)gptr(g->pTexelBufferView) : NULL;
        if ((g->pImageInfo && !h[i].pImageInfo) || (g->pBufferInfo && !h[i].pBufferInfo) ||
            (g->pTexelBufferView && !h[i].pTexelBufferView)) C->fail = 1;
        if (C->fail) return NULL;
    }
    return h;
}

static const VkCopyDescriptorSet *conv_descriptor_copies(vka_a32_call *C, uint32_t arr32, uint32_t count) {
    if (!count) return NULL;
    if (!arr32 || count > 4096u) { C->fail = 1; return NULL; }
    if (!gptr(arr32)) { C->fail = 1; return NULL; }
    VkCopyDescriptorSet *h = arena_alloc(&C->arena, (size_t)count * sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    for (uint32_t i = 0; i < count; i++) {
        const vka32_CopyDescriptorSet *g = GSTRUCT(CopyDescriptorSet, C, arr32 + i * (uint32_t)sizeof(vka32_CopyDescriptorSet));
        if (!g) { C->fail = 1; return NULL; }
        h[i].sType = (VkStructureType)g->sType;
        h[i].pNext = pnext_in(C, g->pNext, 0);
        h[i].srcSet = (VkDescriptorSet)(uintptr_t)g->srcSet;
        h[i].srcBinding = g->srcBinding;
        h[i].srcArrayElement = g->srcArrayElement;
        h[i].dstSet = (VkDescriptorSet)(uintptr_t)g->dstSet;
        h[i].dstBinding = g->dstBinding;
        h[i].dstArrayElement = g->dstArrayElement;
        h[i].descriptorCount = g->descriptorCount;
        if (C->fail) return NULL;
    }
    return h;
}

// ---------- procedure table forward declarations ----------
static vka_a32_proc *proc_find(const char *name, const char **canonical_out);
static uint32_t token_ensure(vka_a32_state *S, vka_a32_proc *P, const char *requested_name);
static int vkGetInstanceProcAddr_alias(vka_a32_state *S, void *inst_host, const char *name);
static int token_bind(vka_a32_state *S, uint32_t token, vka_a32_proc *P);
static void token_note_name(vka_a32_state *S, uint32_t token, const char *requested_name);

// ---------- small handler helpers ----------
static inline void ret_result(vka_a32_call *C, VkResult r) { C->g->r[0] = (uint32_t)r; }
static inline void ret_u32(vka_a32_call *C, uint32_t v) { C->g->r[0] = v; }
static int fail_result(vka_a32_call *C, VkResult r) {
    a32_log(C->S, 1, "vka_a32: %s: invalid ILP32/LP64 conversion or missing host entry", C->P->name);
    ret_result(C, r);
    return 1;
}
static int write_token_out_info(vka_a32_call *C, uint32_t out32, void *host,
                                const vka_a32_handle_owner *o) {
    if (!out32 || !gptr(out32)) return -1;
    int created = 0;
    uint32_t t = handle_intern_ex(C->S, host, o, &created);
    if (host && !t) return -1;
    if (gwrite_u32(out32, t)) {
        if (created && t) handle_release(C->S, t);
        return -1;
    }
    return 0;
}
static int write_nd_out(vka_a32_call *C, uint32_t out32, uint64_t v) {
    (void)C;
    if (!out32 || !gptr(out32)) return -1;
    return gwrite_u64(out32, v);
}

#define HOST_CALL_OR_FAIL(C, P, FN, RETTYPE, RETVAL) \
    RETTYPE FN = (RETTYPE)proc_host(C, P); \
    if (!FN) { ret_result(C, (VkResult)(RETVAL)); return 1; }

static int proc_is_adapter_owned(vka_a32_state *S, const vka_a32_proc *proc) {
    if (!strcmp(proc->name, "vkGetInstanceProcAddr") || !strcmp(proc->name, "vkGetDeviceProcAddr")) return 1;
    if (!strcmp(proc->name, "vkCreateViSurfaceNN") && S->host.wsi_create_vi_surface) return 1;
    if (!strcmp(proc->name, "vkQueuePresentKHR") && S->host.wsi_queue_present) return 1;
    return 0;
}

static void map_cleanup_device(vka_a32_state *S, void *dev, int all);
static void mem_track_remove_device(vka_a32_state *S, void *dev);

// ---------- global / instance ----------
static int h_vkGetInstanceProcAddr(vka_a32_call *C, vka_a32_proc *P) {
    (void)P;
    vka_a32_args a = { C->g, 0 };
    uint32_t inst_tok = args_u32(&a);
    uint32_t name32 = args_u32(&a);
    if (!name32) { ret_u32(C, 0); return 1; }
    const char *name = (const char *)gptr(name32);
    if (!name) { a32_log(C->S, 1, "vka_a32: vkGetInstanceProcAddr: bad name pointer 0x%08x", name32); ret_u32(C, 0); return 1; }
    void *inst_host = handle_resolve(C->S, inst_tok);
    if (inst_tok && !inst_host) { a32_log(C->S, 1, "vka_a32: vkGetInstanceProcAddr: bad instance token 0x%08x", inst_tok); ret_u32(C, 0); return 1; }
    if (inst_host) { pthread_mutex_lock(&C->S->mu); C->S->last_instance = inst_host; pthread_mutex_unlock(&C->S->mu); }
    const char *canon = NULL;
    vka_a32_proc *proc = proc_find(name, &canon);
    if (!proc) {
        int alias = inst_host ? vkGetInstanceProcAddr_alias(C->S, inst_host, name) : 0;
        if (alias) { ret_u32(C, (uint32_t)alias); return 1; }
        // Unknown name: honest NULL without [RED] (games probe optional extensions).
        a32_log(C->S, 0, "vka_a32: vkGetInstanceProcAddr(%s) -> NULL (unknown)", name);
        ret_u32(C, 0); return 1;
    }
    if (!proc->fn) {
        a32_log(C->S, 1, "vka_a32: vkGetInstanceProcAddr(%s): procedure known but not covered by the A32 adapter", name);
        ret_u32(C, 0); return 1;
    }
    // Verify the host can provide it (or the adapter owns/hooks it), using the instance passed.
    int self = proc_is_adapter_owned(C->S, proc);
    if (!self) {
        void *fn = proc_cache_get(C->S, proc);
        if (!fn && C->S->host.get_proc) {
            vka_a32_scope ls = inst_host ? VKA_A32_SCOPE_INSTANCE : VKA_A32_SCOPE_GLOBAL;
            fn = C->S->host.get_proc(C->S->host.user, ls, inst_host, proc->name);
            if (!fn && strcmp(name, proc->name)) fn = C->S->host.get_proc(C->S->host.user, ls, inst_host, name);
            if (fn) proc_cache_set(C->S, proc, fn);
        }
        if (!fn) {
            a32_log(C->S, 1, "vka_a32: vkGetInstanceProcAddr(%s): host has no such entry point", name);
            ret_u32(C, 0); return 1;
        }
    }
    uint32_t tok = token_ensure(C->S, proc, name);
    if (!tok) a32_log(C->S, 1, "vka_a32: vkGetInstanceProcAddr(%s): token allocation failed", name);
    ret_u32(C, tok);
    return 1;
}

// A promoted VK_KHR spelling of an adapter-known core name goes to the core entry's token (the guest calls it with the core
// signature). Only for instance scope: the host returns the core function itself, whose parameters are the core ones.
static int vkGetInstanceProcAddr_alias(vka_a32_state *S, void *inst_host, const char *name) {
    size_t n = strlen(name);
    if (n < 4 || n >= 128 || strcmp(name + n - 3, "KHR")) return 0;
    char core[128]; memcpy(core, name, n - 3); core[n - 3] = 0;
    const char *canon = NULL;
    vka_a32_proc *proc = proc_find(core, &canon);
    if (!proc || !proc->fn || proc->scope != VKA_A32_SCOPE_INSTANCE) return 0;
    if (!proc_is_adapter_owned(S, proc) && S->host.get_proc && !proc_cache_get(S, proc)) {
        void *fn = S->host.get_proc(S->host.user, VKA_A32_SCOPE_INSTANCE, inst_host, proc->name);
        if (!fn) return 0;
        proc_cache_set(S, proc, fn);
    }
    uint32_t tok = token_ensure(S, proc, core);
    if (!tok) return 0;
    return (int)tok;
}

static int h_vkGetDeviceProcAddr(vka_a32_call *C, vka_a32_proc *P) {
    (void)P;
    vka_a32_args a = { C->g, 0 };
    uint32_t dev_tok = args_u32(&a);
    uint32_t name32 = args_u32(&a);
    if (!name32) { ret_u32(C, 0); return 1; }
    const char *name = (const char *)gptr(name32);
    if (!name) { a32_log(C->S, 1, "vka_a32: vkGetDeviceProcAddr: bad name pointer 0x%08x", name32); ret_u32(C, 0); return 1; }
    vka_a32_handle_info dev_info;
    void *dev_host = handle_resolve_info(C->S, dev_tok, &dev_info);
    if (!dev_host) { a32_log(C->S, 1, "vka_a32: vkGetDeviceProcAddr: bad device token 0x%08x", dev_tok); ret_u32(C, 0); return 1; }
    void *owner_instance = dev_info.kind == VKA_A32_HANDLE_DEVICE ? dev_info.owner_instance : NULL;
    pthread_mutex_lock(&C->S->mu);
    C->S->last_device = dev_host;
    pthread_mutex_unlock(&C->S->mu);
    const char *canon = NULL;
    vka_a32_proc *proc = proc_find(name, &canon);
    if (!proc) { a32_log(C->S, 0, "vka_a32: vkGetDeviceProcAddr(%s) -> NULL (unknown)", name); ret_u32(C, 0); return 1; }
    if (!proc->fn) { a32_log(C->S, 1, "vka_a32: vkGetDeviceProcAddr(%s): known but not covered", name); ret_u32(C, 0); return 1; }
    int self = proc_is_adapter_owned(C->S, proc);
    if (!self) {
        void *fn = proc_cache_get(C->S, proc);
        if (!fn && C->S->host.get_proc) {
            fn = C->S->host.get_proc(C->S->host.user, VKA_A32_SCOPE_DEVICE, dev_host, proc->name);
            if (!fn && strcmp(name, proc->name)) fn = C->S->host.get_proc(C->S->host.user, VKA_A32_SCOPE_DEVICE, dev_host, name);
            if (!fn && proc->scope != VKA_A32_SCOPE_DEVICE && owner_instance)
                fn = C->S->host.get_proc(C->S->host.user, VKA_A32_SCOPE_INSTANCE, owner_instance, proc->name);
            if (!fn && proc->scope != VKA_A32_SCOPE_DEVICE && owner_instance && strcmp(name, proc->name))
                fn = C->S->host.get_proc(C->S->host.user, VKA_A32_SCOPE_INSTANCE, owner_instance, name);
            if (fn) proc_cache_set(C->S, proc, fn);
        }
        if (!fn) { a32_log(C->S, 1, "vka_a32: vkGetDeviceProcAddr(%s): host has no such entry point", name); ret_u32(C, 0); return 1; }
    }
    uint32_t tok = token_ensure(C->S, proc, name);
    if (!tok) a32_log(C->S, 1, "vka_a32: vkGetDeviceProcAddr(%s): token allocation failed", name);
    ret_u32(C, tok);
    return 1;
}

// vkEnumerateInstanceVersion is asked for through vkGetInstanceProcAddr at global scope and called with a 32-bit
// `uint32_t *pApiVersion`. The host's entry writes that word, so it needs a handler of its own; handing the guest the
// host's address would put a 64-bit pointer in a 32-bit register, which is what the guest stores and calls.
static int h_vkEnumerateInstanceVersion(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    uint32_t out32 = args_u32(&a);
    PFN_vkEnumerateInstanceVersion fn = (PFN_vkEnumerateInstanceVersion)proc_host(C, P);
    if (!out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t api = 0;
    if (fn) {
        VkResult r = fn(&api);
        if (r != VK_SUCCESS) return fail_result(C, r);
    }
    gwrite_u32(out32, api ? api : VK_MAKE_VERSION(1, 0, 0));
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCreateInstance(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    uint32_t ci32 = args_u32(&a), alloc32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkCreateInstance fn = (PFN_vkCreateInstance)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkInstanceCreateInfo *ci = conv_instance_create_info(C, ci32);
    if (!ci || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = fn(ci, al, &inst);
    if (r == VK_SUCCESS && inst) {
        pthread_mutex_lock(&C->S->mu);
        C->S->last_instance = inst;
        pthread_mutex_unlock(&C->S->mu);
        vka_a32_handle_owner o = { VKA_A32_HANDLE_INSTANCE, NULL, NULL, inst, NULL };
        if (write_token_out_info(C, out32, inst, &o)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    }
    ret_result(C, r);
    return 1;
}

static int h_vkDestroyInstance(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    uint32_t inst_tok = args_u32(&a), alloc32 = args_u32(&a);
    void *inst = handle_resolve(C->S, inst_tok);
    PFN_vkDestroyInstance fn = (PFN_vkDestroyInstance)proc_host(C, P);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (fn && inst) fn((VkInstance)inst, al);
    pthread_mutex_lock(&C->S->mu);
    if (C->S->last_instance == inst) C->S->last_instance = NULL;
    pthread_mutex_unlock(&C->S->mu);
    handle_release_instance(C->S, inst);
    handle_release(C->S, inst_tok);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkEnumeratePhysicalDevices(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *inst = arg_handle(C, &a);
    uint32_t count32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkEnumeratePhysicalDevices fn = (PFN_vkEnumeratePhysicalDevices)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!inst) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t cap = 0;
    if (!count32 || gread_u32(count32, &cap)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t n = cap > 1024u ? 1024u : cap;
    VkPhysicalDevice *host_out = NULL;
    if (out32) {
        host_out = arena_alloc(&C->arena, (n ? n : 1u) * sizeof *host_out);
        if (!host_out) return fail_result(C, VK_ERROR_OUT_OF_HOST_MEMORY);
    }
    VkResult r = fn((VkInstance)inst, &n, host_out);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
        gwrite_u32(count32, n);
        if (out32) {
            const uint32_t *gout = gptr(out32);
            if (!gout) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
            for (uint32_t i = 0; i < n; i++) {
                vka_a32_handle_owner o = { VKA_A32_HANDLE_PHYSICAL_DEVICE, NULL, NULL, inst, NULL };
                uint32_t tok = handle_intern(C->S, host_out[i], &o);
                if (host_out[i] && !tok) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
                gwrite_u32(out32 + i * 4u, tok);
            }
        }
    }
    ret_result(C, r);
    return 1;
}

// VkPhysicalDeviceProperties is not layout-identical between ILP32 and LP64: VkPhysicalDeviceLimits
// has size_t minMemoryMapAlignment (4 bytes on AArch32, 8 on LP64), shifting the suffix by 8 bytes.
// The vka32 layout structs and their ILP32 static asserts live in vka_a32_layout.h.
static void conv_physical_device_properties_to_guest(void *dst, const VkPhysicalDeviceProperties *h) {
    const size_t h_lim = offsetof(VkPhysicalDeviceProperties, limits);
    const size_t g_lim = offsetof(vka32_PhysicalDeviceProperties, limits);
    const size_t g_minmap = offsetof(vka32_PhysicalDeviceLimits, minMemoryMapAlignment);
    const size_t g_suffix = offsetof(vka32_PhysicalDeviceLimits, minTexelBufferOffsetAlignment);
    const size_t g_sparse = offsetof(vka32_PhysicalDeviceProperties, sparseProperties);
    const size_t h_suffix = offsetof(VkPhysicalDeviceLimits, minTexelBufferOffsetAlignment);
    const size_t h_sparse = offsetof(VkPhysicalDeviceProperties, sparseProperties);
    const size_t suffix_len = sizeof(VkPhysicalDeviceLimits) - h_suffix;
    _Static_assert(offsetof(VkPhysicalDeviceLimits, bufferImageGranularity) ==
                   offsetof(vka32_PhysicalDeviceLimits, bufferImageGranularity) &&
                   offsetof(VkPhysicalDeviceLimits, maxViewports) ==
                   offsetof(vka32_PhysicalDeviceLimits, maxViewports) &&
                   offsetof(VkPhysicalDeviceLimits, viewportSubPixelBits) ==
                   offsetof(vka32_PhysicalDeviceLimits, viewportSubPixelBits),
                   "limits prefix layout mismatch");
    _Static_assert(offsetof(VkPhysicalDeviceLimits, minMemoryMapAlignment) >= g_minmap,
                   "host minMemoryMapAlignment should not precede guest minMemoryMapAlignment");
    _Static_assert(sizeof(VkPhysicalDeviceLimits) - h_suffix ==
                   sizeof(vka32_PhysicalDeviceLimits) - g_suffix,
                   "limits suffix size mismatch");
    _Static_assert(sizeof(VkPhysicalDeviceSparseProperties) ==
                   sizeof(vka32_PhysicalDeviceSparseProperties),
                   "sparseProperties size mismatch");
    memset(dst, 0, sizeof(vka32_PhysicalDeviceProperties));
    memcpy(dst, h, h_lim + g_minmap);                      // through viewportSubPixelBits
    uint32_t minmap = (uint32_t)h->limits.minMemoryMapAlignment;
    memcpy((unsigned char *)dst + g_lim + g_minmap, &minmap, sizeof minmap);
    memcpy((unsigned char *)dst + g_lim + g_suffix,
           (const unsigned char *)h + h_lim + h_suffix, suffix_len);
    memcpy((unsigned char *)dst + g_sparse,
           (const unsigned char *)h + h_sparse, sizeof(vka32_PhysicalDeviceSparseProperties));
}

static int h_vkGetPhysicalDeviceProperties(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint32_t out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceProperties fn = (PFN_vkGetPhysicalDeviceProperties)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    void *out = out32 ? gptr(out32) : NULL;
    if (!pd || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkPhysicalDeviceProperties host;
    memset(&host, 0, sizeof host);
    fn((VkPhysicalDevice)pd, &host);
    conv_physical_device_properties_to_guest(out, &host);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetPhysicalDeviceFeatures(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint32_t out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceFeatures fn = (PFN_vkGetPhysicalDeviceFeatures)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkPhysicalDeviceFeatures *out = out32 ? (VkPhysicalDeviceFeatures *)gptr(out32) : NULL;
    if (!pd || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkPhysicalDevice)pd, out);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetPhysicalDeviceMemoryProperties(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint32_t out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceMemoryProperties fn = (PFN_vkGetPhysicalDeviceMemoryProperties)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkPhysicalDeviceMemoryProperties *out = out32 ? (VkPhysicalDeviceMemoryProperties *)gptr(out32) : NULL;
    if (!pd || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkPhysicalDevice)pd, out);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetPhysicalDeviceQueueFamilyProperties(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint32_t count32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceQueueFamilyProperties fn = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t *count = count32 ? (uint32_t *)gptr(count32) : NULL;
    VkQueueFamilyProperties *out = out32 ? (VkQueueFamilyProperties *)gptr(out32) : NULL;
    if (!pd || !count) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkPhysicalDevice)pd, count, out);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int ext_props_has(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

// Enable VK_KHR_map_memory_2 + VK_EXT_map_memory_placed on the host device when the physical
// device advertises them, so the mapped-memory broker can place guest Vulkan memory inside the
// reserved 32-bit guest window. Falls back to a shadow mapping (or honest failure) when absent.
static const VkDeviceCreateInfo *enable_placed_maps(vka_a32_call *C, void *inst, void *pd,
                                                    const VkDeviceCreateInfo *ci,
                                                    VkDeviceCreateInfo *hci, int *enabled) {
    *enabled = 0;
    vka_a32_state *S = C->S;
    if (!inst || !S->host.get_proc || !pd) return ci;
    PFN_vkEnumerateDeviceExtensionProperties ef =
        (PFN_vkEnumerateDeviceExtensionProperties)S->host.get_proc(
            S->host.user, VKA_A32_SCOPE_INSTANCE, inst, "vkEnumerateDeviceExtensionProperties");
    if (!ef) return ci;
    uint32_t n = 0;
    VkResult er = ef((VkPhysicalDevice)pd, NULL, &n, NULL);
    if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || !n || n > 4096u) return ci;
    VkExtensionProperties *exts = calloc(n, sizeof *exts);
    if (!exts) return ci;
    er = ef((VkPhysicalDevice)pd, NULL, &n, exts);
    if (er != VK_SUCCESS && er != VK_INCOMPLETE) { free(exts); return ci; }
    int has_map2 = ext_props_has(exts, n, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME);
    int has_placed = ext_props_has(exts, n, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME);
    free(exts);
    if (!has_map2 || !has_placed) return ci;
    PFN_vkGetPhysicalDeviceFeatures2 f2fn =
        (PFN_vkGetPhysicalDeviceFeatures2)S->host.get_proc(
            S->host.user, VKA_A32_SCOPE_INSTANCE, inst, "vkGetPhysicalDeviceFeatures2");
    if (!f2fn)
        f2fn = (PFN_vkGetPhysicalDeviceFeatures2)S->host.get_proc(
            S->host.user, VKA_A32_SCOPE_INSTANCE, inst, "vkGetPhysicalDeviceFeatures2KHR");
    if (!f2fn) return ci;
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT qmpf;
    memset(&qmpf, 0, sizeof qmpf);
    qmpf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT;
    VkPhysicalDeviceFeatures2 f2;
    memset(&f2, 0, sizeof f2);
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &qmpf;
    f2fn((VkPhysicalDevice)pd, &f2);
    if (!qmpf.memoryMapPlaced) return ci;

    uint32_t base_n = ci->enabledExtensionCount;
    if (base_n > 4096u) return ci;
    int guest_has_map2 = 0, guest_has_placed = 0;
    for (uint32_t i = 0; i < base_n; i++) {
        const char *nm = ci->ppEnabledExtensionNames[i];
        if (nm && !strcmp(nm, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME)) guest_has_map2 = 1;
        if (nm && !strcmp(nm, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME)) guest_has_placed = 1;
    }
    uint32_t add = (!guest_has_map2 ? 1u : 0u) + (!guest_has_placed ? 1u : 0u);
    const char **names = arena_alloc(&C->arena, (size_t)(base_n + add) * sizeof *names);
    if (!names) { C->fail = 1; return ci; }
    uint32_t nn = 0;
    for (uint32_t i = 0; i < base_n; i++) names[nn++] = ci->ppEnabledExtensionNames[i];
    if (!guest_has_map2) names[nn++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;
    if (!guest_has_placed) names[nn++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;
    *hci = *ci;
    hci->enabledExtensionCount = nn;
    hci->ppEnabledExtensionNames = names;
    int have_feature = 0;
    for (const VkBaseInStructure *s = (const VkBaseInStructure *)ci->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT) {
            VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *hn =
                (VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *)(uintptr_t)s;
            hn->memoryMapPlaced = VK_TRUE;
            have_feature = 1;
            break;
        }
    if (!have_feature) {
        VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *added =
            arena_alloc(&C->arena, sizeof *added);
        if (!added) { C->fail = 1; return ci; }
        added->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT;
        added->pNext = (void *)(uintptr_t)ci->pNext;
        added->memoryMapPlaced = VK_TRUE;
        hci->pNext = added;
    }
    *enabled = 1;
    return hci;
}

static int h_vkCreateDevice(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    vka_a32_handle_info pdi;
    void *pd = arg_handle_info(C, &a, &pdi);
    uint32_t ci32 = args_u32(&a), alloc32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkCreateDevice fn = (PFN_vkCreateDevice)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!pd || !out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkDeviceCreateInfo *ci = conv_device_create_info(C, ci32);
    if (!ci || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    void *owner_instance = pdi.kind == VKA_A32_HANDLE_PHYSICAL_DEVICE ? pdi.owner_instance : NULL;
    VkDeviceCreateInfo hci;
    int placed_enabled = 0;
    const VkDeviceCreateInfo *use_ci = enable_placed_maps(C, owner_instance, pd, ci, &hci, &placed_enabled);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkDevice dev = VK_NULL_HANDLE;
    VkResult r = fn((VkPhysicalDevice)pd, use_ci, al, &dev);
    if (r == VK_SUCCESS && dev) {
        if (placed_enabled)
            a32_log(C->S, 0, "vka_a32: enabled VK_EXT_map_memory_placed + VK_KHR_map_memory_2 for guest mapped memory");
        pthread_mutex_lock(&C->S->mu);
        C->S->last_device = dev;
        C->S->last_physical_device = pd;
        pthread_mutex_unlock(&C->S->mu);
        vka_a32_handle_owner o = { VKA_A32_HANDLE_DEVICE, NULL, NULL, owner_instance, pd };
        if (write_token_out_info(C, out32, dev, &o)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    }
    ret_result(C, r);
    return 1;
}

static int h_vkDestroyDevice(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    uint32_t dev_tok = args_u32(&a), alloc32 = args_u32(&a);
    void *dev = handle_resolve(C->S, dev_tok);
    PFN_vkDestroyDevice fn = (PFN_vkDestroyDevice)proc_host(C, P);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (dev) {
        map_cleanup_device(C->S, dev, 0);
        mem_track_remove_device(C->S, dev);
    }
    if (fn && dev) fn((VkDevice)dev, al);
    if (dev && C->S->host.device_destroy)
        C->S->host.device_destroy(C->S->host.user, dev);
    pthread_mutex_lock(&C->S->mu);
    if (C->S->last_device == dev) {
        C->S->last_device = NULL;
        C->S->last_physical_device = NULL;
    }
    pthread_mutex_unlock(&C->S->mu);
    handle_release_device(C->S, dev);
    handle_release(C->S, dev_tok);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetDeviceQueue(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    vka_a32_handle_info devi;
    void *dev = arg_handle_info(C, &a, &devi);
    uint32_t family = args_u32(&a), index = args_u32(&a), out32 = args_u32(&a);
    PFN_vkGetDeviceQueue fn = (PFN_vkGetDeviceQueue)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkQueue q = VK_NULL_HANDLE;
    fn((VkDevice)dev, family, index, &q);
    vka_a32_handle_owner o = { VKA_A32_HANDLE_QUEUE, dev, NULL,
                               devi.kind == VKA_A32_HANDLE_DEVICE ? devi.owner_instance : NULL, NULL };
    if (write_token_out_info(C, out32, q, &o)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    ret_result(C, VK_SUCCESS);
    return 1;
}

// ---------- WSI ----------
static int h_vkCreateViSurfaceNN(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *inst = arg_handle(C, &a);
    uint32_t ci32 = args_u32(&a), alloc32 = args_u32(&a), out32 = args_u32(&a);
    if (!inst || !out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkViSurfaceCreateInfoNN ci;
    if (!conv_vi_surface_ci(C, ci32, &ci) || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    VkResult r;
    if (C->S->host.wsi_create_vi_surface) {
        r = C->S->host.wsi_create_vi_surface(C->S->host.user, inst, &ci, al, &surf);
    } else {
        PFN_vkCreateViSurfaceNN fn = (PFN_vkCreateViSurfaceNN)proc_host(C, P);
        if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        r = fn((VkInstance)inst, &ci, al, &surf);
    }
    if (r == VK_SUCCESS && write_nd_out(C, out32, (uint64_t)(uintptr_t)surf))
        return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    ret_result(C, r);
    return 1;
}

static int h_vkDestroySurfaceKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *inst = arg_handle(C, &a);
    uint64_t surf = args_u64(&a);
    uint32_t alloc32 = args_u32(&a);
    PFN_vkDestroySurfaceKHR fn = (PFN_vkDestroySurfaceKHR)proc_host(C, P);
    if (!fn) { ret_result(C, VK_SUCCESS); return 1; }
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (inst) fn((VkInstance)inst, (VkSurfaceKHR)(uintptr_t)surf, al);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetPhysicalDeviceSurfaceSupportKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint32_t qf = args_u32(&a);
    uint64_t surf = args_u64(&a);
    uint32_t out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR fn = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkBool32 *out = out32 ? (VkBool32 *)gptr(out32) : NULL;
    if (!pd || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkPhysicalDevice)pd, qf, (VkSurfaceKHR)(uintptr_t)surf, out);
    ret_result(C, r);
    return 1;
}

static int h_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint64_t surf = args_u64(&a);
    uint32_t out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR fn = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkSurfaceCapabilitiesKHR *out = out32 ? (VkSurfaceCapabilitiesKHR *)gptr(out32) : NULL;
    if (!pd || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkPhysicalDevice)pd, (VkSurfaceKHR)(uintptr_t)surf, out);
    ret_result(C, r);
    return 1;
}

static int h_vkGetPhysicalDeviceSurfaceFormatsKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint64_t surf = args_u64(&a);
    uint32_t count32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR fn = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t *count = count32 ? (uint32_t *)gptr(count32) : NULL;
    VkSurfaceFormatKHR *out = out32 ? (VkSurfaceFormatKHR *)gptr(out32) : NULL;
    if (!pd || !count) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkPhysicalDevice)pd, (VkSurfaceKHR)(uintptr_t)surf, count, out);
    ret_result(C, r);
    return 1;
}

static int h_vkGetPhysicalDeviceSurfacePresentModesKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *pd = arg_handle(C, &a);
    uint64_t surf = args_u64(&a);
    uint32_t count32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR fn = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t *count = count32 ? (uint32_t *)gptr(count32) : NULL;
    VkPresentModeKHR *out = out32 ? (VkPresentModeKHR *)gptr(out32) : NULL;
    if (!pd || !count) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkPhysicalDevice)pd, (VkSurfaceKHR)(uintptr_t)surf, count, out);
    ret_result(C, r);
    return 1;
}

static int h_vkCreateSwapchainKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t ci32 = args_u32(&a), alloc32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkCreateSwapchainKHR fn = (PFN_vkCreateSwapchainKHR)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkSwapchainCreateInfoKHR *ci = conv_swapchain_ci(C, ci32);
    if (!ci || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = fn((VkDevice)dev, ci, al, &sc);
    if (r == VK_SUCCESS && write_nd_out(C, out32, (uint64_t)(uintptr_t)sc))
        return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    ret_result(C, r);
    return 1;
}

static int h_vkDestroySwapchainKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t sc = args_u64(&a);
    uint32_t alloc32 = args_u32(&a);
    PFN_vkDestroySwapchainKHR fn = (PFN_vkDestroySwapchainKHR)proc_host(C, P);
    if (!fn) { ret_result(C, VK_SUCCESS); return 1; }
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (dev) fn((VkDevice)dev, (VkSwapchainKHR)(uintptr_t)sc, al);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkAcquireNextImageKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t sc = args_u64(&a);
    uint64_t timeout = args_u64(&a);
    uint64_t sem = args_u64(&a);
    uint64_t fence = args_u64(&a);
    uint32_t out32 = args_u32(&a);
    PFN_vkAcquireNextImageKHR fn = (PFN_vkAcquireNextImageKHR)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t *out = out32 ? (uint32_t *)gptr(out32) : NULL;
    if (!dev || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkSwapchainKHR)(uintptr_t)sc, timeout,
                    (VkSemaphore)(uintptr_t)sem, (VkFence)(uintptr_t)fence, out);
    ret_result(C, r);
    return 1;
}

static int h_vkGetSwapchainImagesKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t sc = args_u64(&a);
    uint32_t count32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkGetSwapchainImagesKHR fn = (PFN_vkGetSwapchainImagesKHR)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t *count = count32 ? (uint32_t *)gptr(count32) : NULL;
    // VkImage is a 64-bit non-dispatchable handle in both ABIs.
    VkImage *out = out32 ? (VkImage *)gptr(out32) : NULL;
    if (!dev || !count) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkSwapchainKHR)(uintptr_t)sc, count, out);
    ret_result(C, r);
    return 1;
}

static int h_vkQueuePresentKHR(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *q = arg_handle(C, &a);
    uint32_t info32 = args_u32(&a);
    if (!q) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkPresentInfoKHR info;
    if (!conv_present_info(C, info32, &info) || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r;
    if (C->S->host.wsi_queue_present) {
        r = C->S->host.wsi_queue_present(C->S->host.user, q, &info);
    } else {
        PFN_vkQueuePresentKHR fn = (PFN_vkQueuePresentKHR)proc_host(C, P);
        if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        r = fn((VkQueue)q, &info);
    }
    ret_result(C, r);
    return 1;
}

static int conv_image_subresource(vka_a32_call *C, uint32_t addr, VkImageSubresource *out) {
    if (!addr) { C->fail = 1; return 0; }
    const vka32_ImageSubresource *g = GSTRUCT(ImageSubresource, C, addr);
    if (!g) { C->fail = 1; return 0; }
    out->aspectMask = g->aspectMask;
    out->mipLevel = g->mipLevel;
    out->arrayLayer = g->arrayLayer;
    return 1;
}

// ---------- object create/destroy helpers ----------
static const VkFenceCreateInfo *conv_fence_ci_p(vka_a32_call *C, uint32_t addr) {
    VkFenceCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    return conv_fence_ci(C, addr, h) ? NULL : h;
}
static const VkSemaphoreCreateInfo *conv_semaphore_ci_p(vka_a32_call *C, uint32_t addr) {
    VkSemaphoreCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    return conv_semaphore_ci(C, addr, h) ? NULL : h;
}
static const VkQueryPoolCreateInfo *conv_query_pool_ci_p(vka_a32_call *C, uint32_t addr) {
    VkQueryPoolCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    return conv_query_pool_ci(C, addr, h) ? NULL : h;
}
static const VkCommandPoolCreateInfo *conv_command_pool_ci_p(vka_a32_call *C, uint32_t addr) {
    VkCommandPoolCreateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    return conv_command_pool_ci(C, addr, h) ? NULL : h;
}

#define DEF_CREATE_ND(NAME, CIT, CONVFN, OUTT) \
static int h_##NAME(vka_a32_call *C, vka_a32_proc *P) { \
    vka_a32_args a = { C->g, 0 }; \
    void *dev = arg_handle(C, &a); \
    uint32_t ci32 = args_u32(&a), alloc32 = args_u32(&a), out32 = args_u32(&a); \
    PFN_##NAME fn = (PFN_##NAME)proc_host(C, P); \
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    if (!dev || !out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    const CIT *ci = CONVFN(C, ci32); \
    if (!ci || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32); \
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    OUTT out = VK_NULL_HANDLE; \
    VkResult r = fn((VkDevice)dev, ci, al, &out); \
    if (r == VK_SUCCESS && write_nd_out(C, out32, (uint64_t)(uintptr_t)out)) \
        return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    ret_result(C, r); \
    return 1; \
}

DEF_CREATE_ND(vkCreateBuffer, VkBufferCreateInfo, conv_buffer_ci, VkBuffer)
DEF_CREATE_ND(vkCreateImage, VkImageCreateInfo, conv_image_ci, VkImage)
DEF_CREATE_ND(vkCreateImageView, VkImageViewCreateInfo, conv_image_view_ci, VkImageView)
DEF_CREATE_ND(vkCreateSampler, VkSamplerCreateInfo, conv_sampler_ci, VkSampler)
DEF_CREATE_ND(vkCreateFence, VkFenceCreateInfo, conv_fence_ci_p, VkFence)
DEF_CREATE_ND(vkCreateSemaphore, VkSemaphoreCreateInfo, conv_semaphore_ci_p, VkSemaphore)
DEF_CREATE_ND(vkCreateQueryPool, VkQueryPoolCreateInfo, conv_query_pool_ci_p, VkQueryPool)
DEF_CREATE_ND(vkCreateCommandPool, VkCommandPoolCreateInfo, conv_command_pool_ci_p, VkCommandPool)
DEF_CREATE_ND(vkCreateDescriptorSetLayout, VkDescriptorSetLayoutCreateInfo, conv_dsl_ci, VkDescriptorSetLayout)
DEF_CREATE_ND(vkCreateDescriptorPool, VkDescriptorPoolCreateInfo, conv_dp_ci, VkDescriptorPool)
DEF_CREATE_ND(vkCreatePipelineLayout, VkPipelineLayoutCreateInfo, conv_pl_ci, VkPipelineLayout)
DEF_CREATE_ND(vkCreatePipelineCache, VkPipelineCacheCreateInfo, conv_pc_ci, VkPipelineCache)
DEF_CREATE_ND(vkCreateShaderModule, VkShaderModuleCreateInfo, conv_sm_ci, VkShaderModule)
DEF_CREATE_ND(vkCreateFramebuffer, VkFramebufferCreateInfo, conv_fb_ci, VkFramebuffer)

static int h_vkCreateRenderPass(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t ci32 = args_u32(&a), alloc32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkCreateRenderPass fn = (PFN_vkCreateRenderPass)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkRenderPassCreateInfo *ci = conv_render_pass_ci(C, ci32);
    if (!ci || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkRenderPass out = VK_NULL_HANDLE;
    VkResult r = fn((VkDevice)dev, ci, al, &out);
    if (r == VK_SUCCESS && write_nd_out(C, out32, (uint64_t)(uintptr_t)out))
        return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    ret_result(C, r);
    return 1;
}

static int h_vkCreateGraphicsPipelines(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t cache64 = args_u64(&a);
    uint32_t count = args_u32(&a), infos32 = args_u32(&a);
    uint32_t alloc32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkCreateGraphicsPipelines fn = (PFN_vkCreateGraphicsPipelines)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !count || count > 4096u || !infos32 || !out32)
        return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!gptr(infos32) || !gptr(out32) || !gptr(out32 + (count - 1u) * 8u + 7u))
        return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkGraphicsPipelineCreateInfo *host_infos =
        arena_alloc(&C->arena, (size_t)count * sizeof *host_infos);
    if (!host_infos) return fail_result(C, VK_ERROR_OUT_OF_HOST_MEMORY);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t addr = infos32 + i * (uint32_t)sizeof(vka32_GraphicsPipelineCreateInfo);
        const VkGraphicsPipelineCreateInfo *ci = conv_graphics_pipeline_ci(C, addr);
        if (!ci || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        host_infos[i] = *ci;
    }
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkPipeline *host_out = arena_alloc(&C->arena, (size_t)count * sizeof *host_out);
    if (!host_out) return fail_result(C, VK_ERROR_OUT_OF_HOST_MEMORY);
    VkResult r = fn((VkDevice)dev, (VkPipelineCache)(uintptr_t)cache64, count,
                    host_infos, al, host_out);
    if (r == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; i++)
            if (write_nd_out(C, out32 + i * 8u, (uint64_t)(uintptr_t)host_out[i]))
                return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    }
    ret_result(C, r);
    return 1;
}

#define DEF_DESTROY_ND(NAME, OUTT) \
static int h_##NAME(vka_a32_call *C, vka_a32_proc *P) { \
    vka_a32_args a = { C->g, 0 }; \
    void *dev = arg_handle(C, &a); \
    uint64_t h64 = args_u64(&a); \
    uint32_t alloc32 = args_u32(&a); \
    PFN_##NAME fn = (PFN_##NAME)proc_host(C, P); \
    if (!fn) { ret_result(C, VK_SUCCESS); return 1; } \
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32); \
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    fn((VkDevice)dev, (OUTT)(uintptr_t)h64, al); \
    ret_result(C, VK_SUCCESS); \
    return 1; \
}

DEF_DESTROY_ND(vkDestroyBuffer, VkBuffer)
DEF_DESTROY_ND(vkDestroyImage, VkImage)
DEF_DESTROY_ND(vkDestroyImageView, VkImageView)
DEF_DESTROY_ND(vkDestroySampler, VkSampler)
DEF_DESTROY_ND(vkDestroyFence, VkFence)
DEF_DESTROY_ND(vkDestroySemaphore, VkSemaphore)
DEF_DESTROY_ND(vkDestroyQueryPool, VkQueryPool)
DEF_DESTROY_ND(vkDestroyDescriptorSetLayout, VkDescriptorSetLayout)
DEF_DESTROY_ND(vkDestroyDescriptorPool, VkDescriptorPool)
DEF_DESTROY_ND(vkDestroyPipelineLayout, VkPipelineLayout)
DEF_DESTROY_ND(vkDestroyPipelineCache, VkPipelineCache)
DEF_DESTROY_ND(vkDestroyShaderModule, VkShaderModule)
DEF_DESTROY_ND(vkDestroyFramebuffer, VkFramebuffer)
DEF_DESTROY_ND(vkDestroyPipeline, VkPipeline)
DEF_DESTROY_ND(vkDestroyRenderPass, VkRenderPass)

static int h_vkDestroyCommandPool(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t pool64 = args_u64(&a);
    uint32_t alloc32 = args_u32(&a);
    PFN_vkDestroyCommandPool fn = (PFN_vkDestroyCommandPool)proc_host(C, P);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    void *pool = (void *)(uintptr_t)pool64;
    if (fn) fn((VkDevice)dev, (VkCommandPool)pool, al);
    handle_release_pool(C->S, pool);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int map_record_take(vka_a32_state *S, uint64_t memory, vka_a32_map_ent *out);
static void host_unmap_memory_cleanup(vka_a32_state *S, void *dev, uint64_t mem);

static int mem_track_add(vka_a32_state *S, void *dev, uint64_t memory, uint64_t size,
                         uint32_t memory_type_index) {
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < S->nmems; i++)
        if (S->mems[i].used && S->mems[i].memory == memory) {
            S->mems[i].size = size;
            S->mems[i].memory_type_index = memory_type_index;
            S->mems[i].device = dev;
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    size_t slot = S->nmems;
    for (size_t i = 0; i < S->nmems; i++)
        if (!S->mems[i].used) { slot = i; break; }
    if (slot == S->nmems) {
        if (S->nmems == S->capmems) {
            size_t cap = S->capmems ? S->capmems * 2 : 64;
            vka_a32_mem_ent *p = realloc(S->mems, cap * sizeof *p);
            if (!p) { pthread_mutex_unlock(&S->mu); return 0; }
            memset(p + S->capmems, 0, (cap - S->capmems) * sizeof *p);
            S->mems = p;
            S->capmems = cap;
        }
        S->nmems++;
    }
    S->mems[slot] = (vka_a32_mem_ent){ memory, size, memory_type_index, dev, 1 };
    pthread_mutex_unlock(&S->mu);
    return 1;
}

static int mem_track_lookup(vka_a32_state *S, uint64_t memory, uint64_t *size,
                            uint32_t *memory_type_index) {
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < S->nmems; i++)
        if (S->mems[i].used && S->mems[i].memory == memory) {
            if (size) *size = S->mems[i].size;
            if (memory_type_index) *memory_type_index = S->mems[i].memory_type_index;
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    pthread_mutex_unlock(&S->mu);
    return 0;
}

static void mem_track_remove(vka_a32_state *S, uint64_t memory) {
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < S->nmems; i++)
        if (S->mems[i].used && S->mems[i].memory == memory) {
            S->mems[i].used = 0;
            break;
        }
    pthread_mutex_unlock(&S->mu);
}

static void mem_track_remove_device(vka_a32_state *S, void *dev) {
    if (!dev) return;
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < S->nmems; i++)
        if (S->mems[i].used && S->mems[i].device == dev) S->mems[i].used = 0;
    pthread_mutex_unlock(&S->mu);
}

static void host_free_memory_cleanup(vka_a32_state *S, void *dev, uint64_t mem) {
    if (!S->host.get_proc) return;
    PFN_vkFreeMemory fn = (PFN_vkFreeMemory)S->host.get_proc(
        S->host.user, VKA_A32_SCOPE_DEVICE, dev, "vkFreeMemory");
    if (fn) fn((VkDevice)dev, (VkDeviceMemory)(uintptr_t)mem, NULL);
}

static int h_vkAllocateMemory(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t info32 = args_u32(&a), alloc32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkAllocateMemory fn = (PFN_vkAllocateMemory)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkMemoryAllocateInfo *info = conv_memory_allocate_info(C, info32);
    if (!info || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = fn((VkDevice)dev, info, al, &mem);
    if (r == VK_SUCCESS) {
        uint64_t mem64 = (uint64_t)(uintptr_t)mem;
        if (!mem_track_add(C->S, dev, mem64, info->allocationSize, info->memoryTypeIndex)) {
            a32_log(C->S, 1, "vka_a32: vkAllocateMemory: allocation-size table out of memory");
            host_free_memory_cleanup(C->S, dev, mem64);
            ret_result(C, VK_ERROR_OUT_OF_HOST_MEMORY);
            return 1;
        }
        if (write_nd_out(C, out32, mem64)) {
            mem_track_remove(C->S, mem64);
            host_free_memory_cleanup(C->S, dev, mem64);
            return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    ret_result(C, r);
    return 1;
}

static int h_vkFreeMemory(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t mem = args_u64(&a);
    uint32_t alloc32 = args_u32(&a);
    PFN_vkFreeMemory fn = (PFN_vkFreeMemory)proc_host(C, P);
    if (!fn) { ret_result(C, VK_SUCCESS); return 1; }
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkAllocationCallbacks *al = conv_alloc(C, alloc32);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    vka_a32_map_ent rec;
    if (map_record_take(C->S, mem, &rec)) {
        if (rec.hook_owned) {
            if (C->S->host.unmap_memory) C->S->host.unmap_memory(C->S->host.user, rec.guest32);
        } else {
            host_unmap_memory_cleanup(C->S, dev, mem);
            if (C->S->host.unmap_memory) C->S->host.unmap_memory(C->S->host.user, rec.guest32);
        }
    }
    fn((VkDevice)dev, (VkDeviceMemory)(uintptr_t)mem, al);
    mem_track_remove(C->S, mem);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkBindBufferMemory(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t buf = args_u64(&a), mem = args_u64(&a), off = args_u64(&a);
    PFN_vkBindBufferMemory fn = (PFN_vkBindBufferMemory)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkBuffer)(uintptr_t)buf, (VkDeviceMemory)(uintptr_t)mem, off);
    ret_result(C, r);
    return 1;
}

static int h_vkBindImageMemory(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t img = args_u64(&a), mem = args_u64(&a), off = args_u64(&a);
    PFN_vkBindImageMemory fn = (PFN_vkBindImageMemory)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkImage)(uintptr_t)img, (VkDeviceMemory)(uintptr_t)mem, off);
    ret_result(C, r);
    return 1;
}

static int h_vkGetBufferMemoryRequirements(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t buf = args_u64(&a);
    uint32_t out32 = args_u32(&a);
    PFN_vkGetBufferMemoryRequirements fn = (PFN_vkGetBufferMemoryRequirements)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkMemoryRequirements *out = out32 ? (VkMemoryRequirements *)gptr(out32) : NULL;
    if (!dev || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkDevice)dev, (VkBuffer)(uintptr_t)buf, out);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetImageMemoryRequirements(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t img = args_u64(&a);
    uint32_t out32 = args_u32(&a);
    PFN_vkGetImageMemoryRequirements fn = (PFN_vkGetImageMemoryRequirements)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkMemoryRequirements *out = out32 ? (VkMemoryRequirements *)gptr(out32) : NULL;
    if (!dev || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkDevice)dev, (VkImage)(uintptr_t)img, out);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetImageMemoryRequirements2(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t info32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkGetImageMemoryRequirements2 fn = (PFN_vkGetImageMemoryRequirements2)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !out32) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const vka32_MemoryRequirements2 *gout = GSTRUCT(MemoryRequirements2, C, out32);
    if (!gout) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkImageMemoryRequirementsInfo2 *info = conv_image_memreq_info2(C, info32);
    if (!info || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    vka_a32_pnext_out_chain chain;
    if (pnext_out_prepare(C, gout->pNext, &chain)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkMemoryRequirements2 host_out;
    memset(&host_out, 0, sizeof host_out);
    host_out.sType = (VkStructureType)gout->sType;
    host_out.pNext = chain.head;
    fn((VkDevice)dev, info, &host_out);
    // guest VkMemoryRequirements2: memoryRequirements at +8 (host at +16).
    if (gwrite_bytes(out32 + 8u, &host_out.memoryRequirements, sizeof host_out.memoryRequirements))
        return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    pnext_out_writeback(C, &chain);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkGetImageSubresourceLayout(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t img = args_u64(&a);
    uint32_t sub32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkGetImageSubresourceLayout fn = (PFN_vkGetImageSubresourceLayout)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkImageSubresource sub;
    if (!conv_image_subresource(C, sub32, &sub)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkSubresourceLayout *out = out32 ? (VkSubresourceLayout *)gptr(out32) : NULL;
    if (!dev || !out) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkDevice)dev, (VkImage)(uintptr_t)img, &sub, out);
    ret_result(C, VK_SUCCESS);
    return 1;
}

// ---------- mapped memory ----------
static int map_host_to_guest(vka_a32_call *C, void *host, uint64_t size, uint32_t *out32) {
    (void)C;
    if (!host) return 0;
    uintptr_t base = (uintptr_t)g_guest32_base;
    uintptr_t hp = (uintptr_t)host;
    if (!base || hp < base || hp - base >= 0x100000000ULL ||
        size > 0x100000000ULL - (hp - base)) return 0;
    uint32_t g = (uint32_t)(hp - base);
    if (!g) return 0;
    *out32 = g;
    return 1;
}

static int map_record_add(vka_a32_state *S, void *dev, uint64_t memory, uint32_t guest32,
                          void *host, uint64_t offset, uint64_t size, uint64_t alloc_size,
                          int hook_owned, int staged) {
    int result = 1;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_MAP_MAX; i++)
        if (S->maps[i].used && S->maps[i].memory == memory) {
            S->maps[i].guest32 = guest32;
            S->maps[i].device = dev;
            S->maps[i].host = host;
            S->maps[i].offset = offset;
            S->maps[i].size = size;
            S->maps[i].alloc_size = alloc_size;
            S->maps[i].hook_owned = hook_owned;
            S->maps[i].staged = staged;
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    for (unsigned i = 0; i < VKA_A32_MAP_MAX; i++)
        if (!S->maps[i].used) {
            S->maps[i] = (vka_a32_map_ent){ memory, offset, size, alloc_size, guest32, dev, host,
                                           hook_owned, staged, 1 };
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    result = 0;
    pthread_mutex_unlock(&S->mu);
    a32_log(S, 1, "vka_a32: mapped-memory record table full (%u entries)", (unsigned)VKA_A32_MAP_MAX);
    return result;
}

static int map_record_take(vka_a32_state *S, uint64_t memory, vka_a32_map_ent *out) {
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_MAP_MAX; i++)
        if (S->maps[i].used && S->maps[i].memory == memory) {
            if (out) *out = S->maps[i];
            S->maps[i].used = 0;
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    pthread_mutex_unlock(&S->mu);
    return 0;
}

static int map_record_peek(vka_a32_state *S, uint64_t memory, vka_a32_map_ent *out) {
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_MAP_MAX; i++)
        if (S->maps[i].used && S->maps[i].memory == memory) {
            if (out) *out = S->maps[i];
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    pthread_mutex_unlock(&S->mu);
    return 0;
}

static void host_unmap_memory_cleanup(vka_a32_state *S, void *dev, uint64_t mem) {
    if (!S->host.get_proc) return;
    PFN_vkUnmapMemory fn = (PFN_vkUnmapMemory)S->host.get_proc(
        S->host.user, VKA_A32_SCOPE_DEVICE, dev, "vkUnmapMemory");
    if (fn) fn((VkDevice)dev, (VkDeviceMemory)(uintptr_t)mem);
    else a32_log(S, 1, "vka_a32: cannot resolve host vkUnmapMemory to clean up memory %#llx", mem);
}

// Release every active mapped-memory record owned by dev (or all records when all != 0),
// unmapping the driver mapping/broker mapping before the device is destroyed.
static void map_cleanup_device(vka_a32_state *S, void *dev, int all) {
    vka_a32_map_ent recs[VKA_A32_MAP_MAX];
    unsigned n = 0;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_MAP_MAX; i++) {
        if (!S->maps[i].used) continue;
        if (!all && S->maps[i].device != dev) continue;
        recs[n++] = S->maps[i];
        S->maps[i].used = 0;
    }
    pthread_mutex_unlock(&S->mu);
    for (unsigned i = 0; i < n; i++) {
        if (recs[i].hook_owned) {
            if (S->host.unmap_memory)
                S->host.unmap_memory(S->host.user, recs[i].guest32);
            else
                a32_log(S, 1, "vka_a32: active hook-owned mapping 0x%08x cannot be unmapped (no unmap_memory hook)",
                        recs[i].guest32);
        } else {
            host_unmap_memory_cleanup(S, recs[i].device, recs[i].memory);
            if (S->host.unmap_memory)
                S->host.unmap_memory(S->host.user, recs[i].guest32);
        }
    }
}

static void map_sync_ranges(vka_a32_call *C, const VkMappedMemoryRange *ranges,
                            uint32_t count, int to_device) {
    if (!ranges || !C->S->host.sync_memory) return;
    for (uint32_t i = 0; i < count; i++) {
        vka_a32_map_ent rec;
        if (!map_record_peek(C->S, (uint64_t)(uintptr_t)ranges[i].memory, &rec) || !rec.staged)
            continue;
        uint64_t start = ranges[i].offset;
        uint64_t len = ranges[i].size;
        if (len == VK_WHOLE_SIZE) {
            if (rec.alloc_size <= start) continue;
            len = rec.alloc_size - start;
        }
        if (!len) continue;
        C->S->host.sync_memory(C->S->host.user, rec.guest32, start, len, to_device);
    }
}

static int h_vkMapMemory(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    vka_a32_handle_info devi;
    void *dev = arg_handle_info(C, &a, &devi);
    uint64_t mem = args_u64(&a), off = args_u64(&a), size = args_u64(&a);
    uint32_t flags = args_u32(&a), pp32 = args_u32(&a);
    if (!dev || !pp32 || !gptr(pp32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    vka_a32_state *S = C->S;
    uint64_t alloc_size = 0;
    uint32_t mtype = 0;
    if (!mem_track_lookup(S, mem, &alloc_size, &mtype)) {
        a32_log(S, 1, "vka_a32: vkMapMemory: memory handle %#llx was not allocated through the adapter",
                mem);
        ret_result(C, VK_ERROR_MEMORY_MAP_FAILED);
        return 1;
    }
    int whole = (size == VK_WHOLE_SIZE);
    uint64_t eff_size = size;
    if (whole) {
        if (off > alloc_size) {
            a32_log(S, 1, "vka_a32: vkMapMemory: offset %llu past allocation size %llu",
                    (unsigned long long)off, (unsigned long long)alloc_size);
            ret_result(C, VK_ERROR_MEMORY_MAP_FAILED);
            return 1;
        }
        eff_size = alloc_size - off;
    } else if (off > alloc_size || eff_size > alloc_size - off) {
        a32_log(S, 1, "vka_a32: vkMapMemory: range %llu+%llu past allocation size %llu",
                (unsigned long long)off, (unsigned long long)eff_size,
                (unsigned long long)alloc_size);
        ret_result(C, VK_ERROR_MEMORY_MAP_FAILED);
        return 1;
    }
    if (!eff_size) {
        a32_log(S, 1, "vka_a32: vkMapMemory: empty mapping range (offset %llu, allocation size %llu)",
                (unsigned long long)off, (unsigned long long)alloc_size);
        ret_result(C, VK_ERROR_MEMORY_MAP_FAILED);
        return 1;
    }

    if (S->host.map_memory) {
        if (!S->host.unmap_memory) {
            a32_log(S, 1, "vka_a32: vkMapMemory: map_memory hook installed without unmap_memory");
            ret_result(C, VK_ERROR_INITIALIZATION_FAILED);
            return 1;
        }
        vka_a32_map_request req;
        memset(&req, 0, sizeof req);
        req.device = dev;
        if (devi.kind == VKA_A32_HANDLE_DEVICE) {
            req.instance = devi.owner_instance;
            req.physical_device = devi.owner_physical_device;
        } else {
            pthread_mutex_lock(&S->mu);
            req.instance = S->last_instance;
            req.physical_device = S->last_physical_device;
            pthread_mutex_unlock(&S->mu);
        }
        req.memory = mem;
        req.offset = off;
        req.size = eff_size;
        req.allocation_size = alloc_size;
        req.flags = flags;
        req.memory_type_index = mtype;
        req.whole_size = whole;
        vka_a32_map_result res;
        memset(&res, 0, sizeof res);
        VkResult r = S->host.map_memory(S->host.user, &req, &res);
        if (r != VK_SUCCESS || !res.guest32) {
            a32_log(S, 1, "vka_a32: vkMapMemory: host map hook failed (%d) for memory %#llx offset %llu size %llu",
                    (int)r, (unsigned long long)mem, (unsigned long long)off,
                    (unsigned long long)eff_size);
            ret_result(C, r != VK_SUCCESS ? r : VK_ERROR_MEMORY_MAP_FAILED);
            return 1;
        }
        if (res.staged && !S->host.sync_memory) {
            a32_log(S, 1, "vka_a32: vkMapMemory: host map hook returned a staged mapping without sync_memory");
            S->host.unmap_memory(S->host.user, res.guest32);
            ret_result(C, VK_ERROR_INITIALIZATION_FAILED);
            return 1;
        }
        if (gwrite_u32(pp32, res.guest32)) {
            S->host.unmap_memory(S->host.user, res.guest32);
            return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        }
        if (!map_record_add(S, dev, mem, res.guest32, NULL, off, eff_size, alloc_size, 1,
                            res.staged != 0)) {
            S->host.unmap_memory(S->host.user, res.guest32);
            ret_result(C, VK_ERROR_MEMORY_MAP_FAILED);
            return 1;
        }
        ret_result(C, VK_SUCCESS);
        return 1;
    }

    PFN_vkMapMemory fn = (PFN_vkMapMemory)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    void *host = NULL;
    VkResult r = fn((VkDevice)dev, (VkDeviceMemory)(uintptr_t)mem, off, size, flags, &host);
    if (r == VK_SUCCESS) {
        uint32_t guest32 = 0;
        if (!map_host_to_guest(C, host, eff_size, &guest32)) {
            a32_log(C->S, 1,
                    "vka_a32: vkMapMemory: host mapping %p is not addressable in the A32 guest window",
                    host);
            host_unmap_memory_cleanup(C->S, dev, mem);
            ret_result(C, VK_ERROR_MEMORY_MAP_FAILED);
            return 1;
        }
        if (gwrite_u32(pp32, guest32)) {
            host_unmap_memory_cleanup(C->S, dev, mem);
            return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        }
        if (!map_record_add(C->S, dev, mem, guest32, host, off, eff_size, alloc_size, 0, 0)) {
            host_unmap_memory_cleanup(C->S, dev, mem);
            ret_result(C, VK_ERROR_MEMORY_MAP_FAILED);
            return 1;
        }
    }
    ret_result(C, r);
    return 1;
}

static int h_vkUnmapMemory(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t mem = args_u64(&a);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    vka_a32_map_ent rec;
    int found = map_record_take(C->S, mem, &rec);
    if (found && rec.hook_owned) {
        if (!C->S->host.unmap_memory) {
            a32_log(C->S, 1, "vka_a32: vkUnmapMemory: mapped memory is hook-owned but no unmap_memory hook is installed");
            ret_result(C, VK_ERROR_INITIALIZATION_FAILED);
            return 1;
        }
        C->S->host.unmap_memory(C->S->host.user, rec.guest32);
        ret_result(C, VK_SUCCESS);
        return 1;
    }
    PFN_vkUnmapMemory fn = (PFN_vkUnmapMemory)proc_host(C, P);
    if (!fn && !C->S->host.unmap_memory) { ret_result(C, VK_SUCCESS); return 1; }
    if (fn) fn((VkDevice)dev, (VkDeviceMemory)(uintptr_t)mem);
    if (found && C->S->host.unmap_memory)
        C->S->host.unmap_memory(C->S->host.user, rec.guest32);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkFlushMappedMemoryRanges(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a);
    PFN_vkFlushMappedMemoryRanges fn = (PFN_vkFlushMappedMemoryRanges)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkMappedMemoryRange *ranges = conv_mapped_ranges(C, arr32, count);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    map_sync_ranges(C, ranges, count, 1);
    VkResult r = fn((VkDevice)dev, count, ranges);
    ret_result(C, r);
    return 1;
}

static int h_vkInvalidateMappedMemoryRanges(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a);
    PFN_vkInvalidateMappedMemoryRanges fn = (PFN_vkInvalidateMappedMemoryRanges)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkMappedMemoryRange *ranges = conv_mapped_ranges(C, arr32, count);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, count, ranges);
    if (r == VK_SUCCESS) map_sync_ranges(C, ranges, count, 0);
    ret_result(C, r);
    return 1;
}

static int h_vkGetPipelineCacheData(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t cache = args_u64(&a);
    uint32_t size32 = args_u32(&a), data32 = args_u32(&a);
    PFN_vkGetPipelineCacheData fn = (PFN_vkGetPipelineCacheData)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !size32) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t gsize = 0;
    if (gread_u32(size32, &gsize)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    size_t hsize = gsize;
    void *data = data32 ? gptr(data32) : NULL;
    VkResult r = fn((VkDevice)dev, (VkPipelineCache)(uintptr_t)cache, &hsize, data);
    if (hsize > UINT32_MAX) hsize = UINT32_MAX;
    gwrite_u32(size32, (uint32_t)hsize);
    ret_result(C, r);
    return 1;
}

static int h_vkMergePipelineCaches(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t dst = args_u64(&a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a);
    PFN_vkMergePipelineCaches fn = (PFN_vkMergePipelineCaches)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    // VkPipelineCache is a 64-bit non-dispatchable handle.
    const VkPipelineCache *src = arr32 ? (const VkPipelineCache *)gptr(arr32) : NULL;
    if (arr32 && !src) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkPipelineCache)(uintptr_t)dst, count, src);
    ret_result(C, r);
    return 1;
}

// ---------- command buffers / commands ----------
static int h_vkAllocateCommandBuffers(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    vka_a32_handle_info devi;
    void *dev = arg_handle_info(C, &a, &devi);
    uint32_t info32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkAllocateCommandBuffers fn = (PFN_vkAllocateCommandBuffers)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !out32 || !gptr(out32)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkCommandBufferAllocateInfo *info = conv_cmdbuf_alloc_info(C, info32);
    if (!info || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t n = info->commandBufferCount;
    if (n > 4096u) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (n && !gptr(out32 + (n - 1u) * 4u + 3u)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkCommandBuffer *host = arena_alloc(&C->arena, (n ? n : 1u) * sizeof *host);
    if (!host) return fail_result(C, VK_ERROR_OUT_OF_HOST_MEMORY);
    VkResult r = fn((VkDevice)dev, info, host);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
        vka_a32_handle_owner o = {
            VKA_A32_HANDLE_COMMAND_BUFFER, dev, (void *)(uintptr_t)info->commandPool,
            devi.kind == VKA_A32_HANDLE_DEVICE ? devi.owner_instance : NULL, NULL
        };
        for (uint32_t i = 0; i < n; i++) {
            uint32_t tok = handle_intern(C->S, host[i], &o);
            if (host[i] && !tok) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
            if (gwrite_u32(out32 + i * 4u, tok)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    ret_result(C, r);
    return 1;
}

static int h_vkFreeCommandBuffers(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t pool = args_u64(&a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a);
    PFN_vkFreeCommandBuffers fn = (PFN_vkFreeCommandBuffers)proc_host(C, P);
    if (!fn) { ret_result(C, VK_SUCCESS); return 1; }
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkCommandBuffer *host = NULL;
    if (count) {
        if (!arr32 || count > 4096u) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        const uint32_t *gtok = gptr(arr32);
        if (!gtok) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        host = arena_alloc(&C->arena, (size_t)count * sizeof *host);
        if (!host) return fail_result(C, VK_ERROR_OUT_OF_HOST_MEMORY);
        for (uint32_t i = 0; i < count; i++) {
            host[i] = (VkCommandBuffer)handle_resolve(C->S, gtok[i]);
            if (gtok[i] && !host[i]) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
        }
    }
    fn((VkDevice)dev, (VkCommandPool)(uintptr_t)pool, count, host);
    if (count) {
        const uint32_t *gtok = gptr(arr32);
        for (uint32_t i = 0; i < count; i++) handle_release(C->S, gtok ? gtok[i] : 0);
    }
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkResetCommandBuffer(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *cb = arg_handle(C, &a);
    uint32_t flags = args_u32(&a);
    PFN_vkResetCommandBuffer fn = (PFN_vkResetCommandBuffer)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!cb) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkCommandBuffer)cb, flags);
    ret_result(C, r);
    return 1;
}

static int h_vkBeginCommandBuffer(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *cb = arg_handle(C, &a);
    uint32_t info32 = args_u32(&a);
    PFN_vkBeginCommandBuffer fn = (PFN_vkBeginCommandBuffer)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!cb) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkCommandBufferBeginInfo *info = conv_cmdbuf_begin_info(C, info32);
    if (!info || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkCommandBuffer)cb, info);
    ret_result(C, r);
    return 1;
}

static int h_vkEndCommandBuffer(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *cb = arg_handle(C, &a);
    PFN_vkEndCommandBuffer fn = (PFN_vkEndCommandBuffer)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!cb) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkCommandBuffer)cb);
    ret_result(C, r);
    return 1;
}

#define CB_PREFIX(C, a, name) \
    void *cb = arg_handle(C, &a); \
    PFN_##name fn = (PFN_##name)proc_host(C, P); \
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED); \
    if (!cb) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);

static int h_vkCmdBindPipeline(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdBindPipeline);
    uint32_t bindPoint = args_u32(&a);
    uint64_t pipe = args_u64(&a);
    fn((VkCommandBuffer)cb, (VkPipelineBindPoint)bindPoint, (VkPipeline)(uintptr_t)pipe);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdBindDescriptorSets(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdBindDescriptorSets);
    uint32_t bindPoint = args_u32(&a);
    uint64_t layout = args_u64(&a);
    uint32_t firstSet = args_u32(&a), setCount = args_u32(&a), sets32 = args_u32(&a);
    uint32_t dynCount = args_u32(&a), dyn32 = args_u32(&a);
    const VkDescriptorSet *sets = sets32 ? (const VkDescriptorSet *)gptr(sets32) : NULL;
    const uint32_t *dyn = dyn32 ? (const uint32_t *)gptr(dyn32) : NULL;
    if ((sets32 && !sets) || (dyn32 && !dyn)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, (VkPipelineBindPoint)bindPoint, (VkPipelineLayout)(uintptr_t)layout,
       firstSet, setCount, sets, dynCount, dyn);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdBindIndexBuffer(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdBindIndexBuffer);
    uint64_t buf = args_u64(&a);
    uint64_t off = args_u64(&a);
    uint32_t type = args_u32(&a);
    fn((VkCommandBuffer)cb, (VkBuffer)(uintptr_t)buf, off, (VkIndexType)type);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdBindVertexBuffers(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdBindVertexBuffers);
    uint32_t first = args_u32(&a), count = args_u32(&a), bufs32 = args_u32(&a), offs32 = args_u32(&a);
    const VkBuffer *bufs = bufs32 ? (const VkBuffer *)gptr(bufs32) : NULL;
    const VkDeviceSize *offs = offs32 ? (const VkDeviceSize *)gptr(offs32) : NULL;
    if ((bufs32 && !bufs) || (offs32 && !offs)) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, first, count, bufs, offs);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdDraw(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdDraw);
    uint32_t vc = args_u32(&a), ic = args_u32(&a), fv = args_u32(&a), fi = args_u32(&a);
    fn((VkCommandBuffer)cb, vc, ic, fv, fi);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdDrawIndexed(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdDrawIndexed);
    uint32_t ic = args_u32(&a), inst = args_u32(&a), first = args_u32(&a);
    int32_t vtx = (int32_t)args_u32(&a);
    uint32_t firstInst = args_u32(&a);
    fn((VkCommandBuffer)cb, ic, inst, first, vtx, firstInst);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdCopyImage(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdCopyImage);
    uint64_t src = args_u64(&a);
    uint32_t srcLayout = args_u32(&a);
    uint64_t dst = args_u64(&a);
    uint32_t dstLayout = args_u32(&a);
    uint32_t count = args_u32(&a), regions32 = args_u32(&a);
    const VkImageCopy *regions = regions32 ? (const VkImageCopy *)gptr(regions32) : NULL;
    if (regions32 && !regions) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, (VkImage)(uintptr_t)src, (VkImageLayout)srcLayout,
       (VkImage)(uintptr_t)dst, (VkImageLayout)dstLayout, count, regions);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdCopyImageToBuffer(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdCopyImageToBuffer);
    uint64_t src = args_u64(&a);
    uint32_t srcLayout = args_u32(&a);
    uint64_t dst = args_u64(&a);
    uint32_t count = args_u32(&a), regions32 = args_u32(&a);
    const VkBufferImageCopy *regions = regions32 ? (const VkBufferImageCopy *)gptr(regions32) : NULL;
    if (regions32 && !regions) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, (VkImage)(uintptr_t)src, (VkImageLayout)srcLayout,
       (VkBuffer)(uintptr_t)dst, count, regions);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdPipelineBarrier(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdPipelineBarrier);
    uint32_t srcStage = args_u32(&a), dstStage = args_u32(&a), dep = args_u32(&a);
    uint32_t memCount = args_u32(&a), mem32 = args_u32(&a);
    uint32_t bufCount = args_u32(&a), buf32 = args_u32(&a);
    uint32_t imgCount = args_u32(&a), img32 = args_u32(&a);
    const VkMemoryBarrier *mem = conv_memory_barriers(C, mem32, memCount);
    const VkBufferMemoryBarrier *buf = conv_buffer_barriers(C, buf32, bufCount);
    const VkImageMemoryBarrier *img = conv_image_barriers(C, img32, imgCount);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, srcStage, dstStage, dep, memCount, mem, bufCount, buf, imgCount, img);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdPushConstants(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdPushConstants);
    uint64_t layout = args_u64(&a);
    uint32_t stages = args_u32(&a), off = args_u32(&a), size = args_u32(&a), vals32 = args_u32(&a);
    const void *vals = vals32 ? gptr(vals32) : NULL;
    if (vals32 && !vals) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, (VkPipelineLayout)(uintptr_t)layout, stages, off, size, vals);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdSetViewport(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdSetViewport);
    uint32_t first = args_u32(&a), count = args_u32(&a), arr32 = args_u32(&a);
    const VkViewport *arr = arr32 ? (const VkViewport *)gptr(arr32) : NULL;
    if (arr32 && !arr) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, first, count, arr);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdSetScissor(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdSetScissor);
    uint32_t first = args_u32(&a), count = args_u32(&a), arr32 = args_u32(&a);
    const VkRect2D *arr = arr32 ? (const VkRect2D *)gptr(arr32) : NULL;
    if (arr32 && !arr) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, first, count, arr);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdResetQueryPool(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdResetQueryPool);
    uint64_t pool = args_u64(&a);
    uint32_t first = args_u32(&a), count = args_u32(&a);
    fn((VkCommandBuffer)cb, (VkQueryPool)(uintptr_t)pool, first, count);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdBeginQuery(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdBeginQuery);
    uint64_t pool = args_u64(&a);
    uint32_t query = args_u32(&a), flags = args_u32(&a);
    fn((VkCommandBuffer)cb, (VkQueryPool)(uintptr_t)pool, query, flags);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdEndQuery(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdEndQuery);
    uint64_t pool = args_u64(&a);
    uint32_t query = args_u32(&a);
    fn((VkCommandBuffer)cb, (VkQueryPool)(uintptr_t)pool, query);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdWriteTimestamp(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdWriteTimestamp);
    uint32_t stage = args_u32(&a);
    uint64_t pool = args_u64(&a);
    uint32_t query = args_u32(&a);
    fn((VkCommandBuffer)cb, (VkPipelineStageFlagBits)stage, (VkQueryPool)(uintptr_t)pool, query);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdBeginRenderPass(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdBeginRenderPass);
    uint32_t info32 = args_u32(&a), contents = args_u32(&a);
    const VkRenderPassBeginInfo *info = conv_render_pass_begin_info(C, info32);
    if (!info || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkCommandBuffer)cb, info, (VkSubpassContents)contents);
    ret_result(C, VK_SUCCESS);
    return 1;
}

static int h_vkCmdEndRenderPass(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    CB_PREFIX(C, a, vkCmdEndRenderPass);
    fn((VkCommandBuffer)cb);
    ret_result(C, VK_SUCCESS);
    return 1;
}

// ---------- queues / fences / queries ----------
static int h_vkQueueSubmit(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *q = arg_handle(C, &a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a);
    uint64_t fence = args_u64(&a);
    PFN_vkQueueSubmit fn = (PFN_vkQueueSubmit)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!q) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkSubmitInfo *subs = conv_submit_infos(C, arr32, count);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkQueue)q, count, subs, (VkFence)(uintptr_t)fence);
    ret_result(C, r);
    return 1;
}

static int h_vkQueueWaitIdle(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *q = arg_handle(C, &a);
    PFN_vkQueueWaitIdle fn = (PFN_vkQueueWaitIdle)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!q) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkQueue)q);
    ret_result(C, r);
    return 1;
}

static int h_vkResetFences(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a);
    PFN_vkResetFences fn = (PFN_vkResetFences)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkFence *arr = arr32 ? (const VkFence *)gptr(arr32) : NULL;
    if (arr32 && !arr) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, count, arr);
    ret_result(C, r);
    return 1;
}

static int h_vkWaitForFences(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a), waitAll = args_u32(&a);
    uint64_t timeout = args_u64(&a);
    PFN_vkWaitForFences fn = (PFN_vkWaitForFences)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkFence *arr = arr32 ? (const VkFence *)gptr(arr32) : NULL;
    if (arr32 && !arr) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, count, arr, waitAll, timeout);
    ret_result(C, r);
    return 1;
}

static int h_vkGetFenceStatus(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t fence = args_u64(&a);
    PFN_vkGetFenceStatus fn = (PFN_vkGetFenceStatus)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkFence)(uintptr_t)fence);
    ret_result(C, r);
    return 1;
}

static int h_vkGetQueryPoolResults(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t pool = args_u64(&a);
    uint32_t first = args_u32(&a), count = args_u32(&a);
    uint32_t dataSize = args_u32(&a), data32 = args_u32(&a); // guest size_t is 32-bit
    uint64_t stride = args_u64(&a);
    uint32_t flags = args_u32(&a);
    PFN_vkGetQueryPoolResults fn = (PFN_vkGetQueryPoolResults)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    void *data = data32 ? gptr(data32) : NULL;
    if (data32 && !data) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkQueryPool)(uintptr_t)pool, first, count,
                    (size_t)dataSize, data, stride, flags);
    ret_result(C, r);
    return 1;
}

// ---------- descriptor sets ----------
static const VkDescriptorSetAllocateInfo *conv_descriptor_set_alloc_info(vka_a32_call *C, uint32_t addr) {
    if (!addr) { C->fail = 1; return NULL; }
    const vka32_DescriptorSetAllocateInfo *g = GSTRUCT(DescriptorSetAllocateInfo, C, addr);
    if (!g) { C->fail = 1; return NULL; }
    VkDescriptorSetAllocateInfo *h = arena_alloc(&C->arena, sizeof *h);
    if (!h) { C->fail = 1; return NULL; }
    h->sType = (VkStructureType)g->sType;
    h->pNext = pnext_in(C, g->pNext, 0);
    h->descriptorPool = (VkDescriptorPool)(uintptr_t)g->descriptorPool;
    h->descriptorSetCount = g->descriptorSetCount;
    h->pSetLayouts = g->pSetLayouts ? (const VkDescriptorSetLayout *)gptr(g->pSetLayouts) : NULL;
    if (g->pSetLayouts && !h->pSetLayouts) C->fail = 1;
    return C->fail ? NULL : h;
}

static int h_vkAllocateDescriptorSets(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t info32 = args_u32(&a), out32 = args_u32(&a);
    PFN_vkAllocateDescriptorSets fn = (PFN_vkAllocateDescriptorSets)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev || !out32) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkDescriptorSetAllocateInfo *info = conv_descriptor_set_alloc_info(C, info32);
    if (!info || C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    uint32_t n = info->descriptorSetCount;
    if (n > 4096u) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkDescriptorSet *host = arena_alloc(&C->arena, (n ? n : 1u) * sizeof *host);
    if (!host) return fail_result(C, VK_ERROR_OUT_OF_HOST_MEMORY);
    VkResult r = fn((VkDevice)dev, info, host);
    if (r == VK_SUCCESS) {
        for (uint32_t i = 0; i < n; i++)
            if (gwrite_u64(out32 + i * 8u, (uint64_t)(uintptr_t)host[i]))
                return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    }
    ret_result(C, r);
    return 1;
}

static int h_vkFreeDescriptorSets(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint64_t pool = args_u64(&a);
    uint32_t count = args_u32(&a), arr32 = args_u32(&a);
    PFN_vkFreeDescriptorSets fn = (PFN_vkFreeDescriptorSets)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkDescriptorSet *sets = arr32 ? (const VkDescriptorSet *)gptr(arr32) : NULL;
    if (arr32 && !sets) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    VkResult r = fn((VkDevice)dev, (VkDescriptorPool)(uintptr_t)pool, count, sets);
    ret_result(C, r);
    return 1;
}

static int h_vkUpdateDescriptorSets(vka_a32_call *C, vka_a32_proc *P) {
    vka_a32_args a = { C->g, 0 };
    void *dev = arg_handle(C, &a);
    uint32_t writeCount = args_u32(&a), writes32 = args_u32(&a);
    uint32_t copyCount = args_u32(&a), copies32 = args_u32(&a);
    PFN_vkUpdateDescriptorSets fn = (PFN_vkUpdateDescriptorSets)proc_host(C, P);
    if (!fn) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    if (!dev) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    const VkWriteDescriptorSet *writes = conv_descriptor_writes(C, writes32, writeCount);
    const VkCopyDescriptorSet *copies = conv_descriptor_copies(C, copies32, copyCount);
    if (C->fail) return fail_result(C, VK_ERROR_INITIALIZATION_FAILED);
    fn((VkDevice)dev, writeCount, writes, copyCount, copies);
    ret_result(C, VK_SUCCESS);
    return 1;
}

// ---------- procedure table ----------
#define G VKA_A32_SCOPE_GLOBAL
#define I VKA_A32_SCOPE_INSTANCE
#define D VKA_A32_SCOPE_DEVICE
static vka_a32_proc g_procs[] = {
    // dynamic lookup / adapter-owned
    { "vkGetInstanceProcAddr", G, h_vkGetInstanceProcAddr },
    { "vkGetDeviceProcAddr", G, h_vkGetDeviceProcAddr },
    { "vkEnumerateInstanceVersion", G, h_vkEnumerateInstanceVersion },
    // instance / physical device
    { "vkCreateInstance", G, h_vkCreateInstance },
    { "vkDestroyInstance", I, h_vkDestroyInstance },
    { "vkEnumeratePhysicalDevices", I, h_vkEnumeratePhysicalDevices },
    { "vkGetPhysicalDeviceProperties", I, h_vkGetPhysicalDeviceProperties },
    { "vkGetPhysicalDeviceFeatures", I, h_vkGetPhysicalDeviceFeatures },
    { "vkGetPhysicalDeviceMemoryProperties", I, h_vkGetPhysicalDeviceMemoryProperties },
    { "vkGetPhysicalDeviceQueueFamilyProperties", I, h_vkGetPhysicalDeviceQueueFamilyProperties },
    { "vkCreateDevice", I, h_vkCreateDevice },
    { "vkDestroyDevice", D, h_vkDestroyDevice },
    // surface / WSI
    { "vkCreateViSurfaceNN", I, h_vkCreateViSurfaceNN },
    { "vkDestroySurfaceKHR", I, h_vkDestroySurfaceKHR },
    { "vkGetPhysicalDeviceSurfaceSupportKHR", I, h_vkGetPhysicalDeviceSurfaceSupportKHR },
    { "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", I, h_vkGetPhysicalDeviceSurfaceCapabilitiesKHR },
    { "vkGetPhysicalDeviceSurfaceFormatsKHR", I, h_vkGetPhysicalDeviceSurfaceFormatsKHR },
    { "vkGetPhysicalDeviceSurfacePresentModesKHR", I, h_vkGetPhysicalDeviceSurfacePresentModesKHR },
    { "vkCreateSwapchainKHR", D, h_vkCreateSwapchainKHR },
    { "vkDestroySwapchainKHR", D, h_vkDestroySwapchainKHR },
    { "vkAcquireNextImageKHR", D, h_vkAcquireNextImageKHR },
    { "vkGetSwapchainImagesKHR", D, h_vkGetSwapchainImagesKHR },
    { "vkQueuePresentKHR", D, h_vkQueuePresentKHR },
    // objects
    { "vkCreateBuffer", D, h_vkCreateBuffer },
    { "vkDestroyBuffer", D, h_vkDestroyBuffer },
    { "vkCreateImage", D, h_vkCreateImage },
    { "vkDestroyImage", D, h_vkDestroyImage },
    { "vkCreateImageView", D, h_vkCreateImageView },
    { "vkDestroyImageView", D, h_vkDestroyImageView },
    { "vkCreateSampler", D, h_vkCreateSampler },
    { "vkDestroySampler", D, h_vkDestroySampler },
    { "vkCreateFence", D, h_vkCreateFence },
    { "vkDestroyFence", D, h_vkDestroyFence },
    { "vkCreateSemaphore", D, h_vkCreateSemaphore },
    { "vkDestroySemaphore", D, h_vkDestroySemaphore },
    { "vkCreateQueryPool", D, h_vkCreateQueryPool },
    { "vkDestroyQueryPool", D, h_vkDestroyQueryPool },
    { "vkCreateCommandPool", D, h_vkCreateCommandPool },
    { "vkDestroyCommandPool", D, h_vkDestroyCommandPool },
    { "vkCreateDescriptorSetLayout", D, h_vkCreateDescriptorSetLayout },
    { "vkDestroyDescriptorSetLayout", D, h_vkDestroyDescriptorSetLayout },
    { "vkCreateDescriptorPool", D, h_vkCreateDescriptorPool },
    { "vkDestroyDescriptorPool", D, h_vkDestroyDescriptorPool },
    { "vkCreatePipelineLayout", D, h_vkCreatePipelineLayout },
    { "vkDestroyPipelineLayout", D, h_vkDestroyPipelineLayout },
    { "vkCreatePipelineCache", D, h_vkCreatePipelineCache },
    { "vkDestroyPipelineCache", D, h_vkDestroyPipelineCache },
    { "vkGetPipelineCacheData", D, h_vkGetPipelineCacheData },
    { "vkMergePipelineCaches", D, h_vkMergePipelineCaches },
    { "vkCreateShaderModule", D, h_vkCreateShaderModule },
    { "vkDestroyShaderModule", D, h_vkDestroyShaderModule },
    { "vkCreateFramebuffer", D, h_vkCreateFramebuffer },
    { "vkDestroyFramebuffer", D, h_vkDestroyFramebuffer },
    { "vkDestroyPipeline", D, h_vkDestroyPipeline },
    { "vkDestroyRenderPass", D, h_vkDestroyRenderPass },
    // memory
    { "vkAllocateMemory", D, h_vkAllocateMemory },
    { "vkFreeMemory", D, h_vkFreeMemory },
    { "vkBindBufferMemory", D, h_vkBindBufferMemory },
    { "vkBindImageMemory", D, h_vkBindImageMemory },
    { "vkGetBufferMemoryRequirements", D, h_vkGetBufferMemoryRequirements },
    { "vkGetImageMemoryRequirements", D, h_vkGetImageMemoryRequirements },
    { "vkGetImageMemoryRequirements2", D, h_vkGetImageMemoryRequirements2 },
    { "vkGetImageSubresourceLayout", D, h_vkGetImageSubresourceLayout },
    { "vkMapMemory", D, h_vkMapMemory },
    { "vkUnmapMemory", D, h_vkUnmapMemory },
    { "vkFlushMappedMemoryRanges", D, h_vkFlushMappedMemoryRanges },
    { "vkInvalidateMappedMemoryRanges", D, h_vkInvalidateMappedMemoryRanges },
    // command buffers / commands
    { "vkAllocateCommandBuffers", D, h_vkAllocateCommandBuffers },
    { "vkFreeCommandBuffers", D, h_vkFreeCommandBuffers },
    { "vkResetCommandBuffer", D, h_vkResetCommandBuffer },
    { "vkBeginCommandBuffer", D, h_vkBeginCommandBuffer },
    { "vkEndCommandBuffer", D, h_vkEndCommandBuffer },
    { "vkCmdBeginRenderPass", D, h_vkCmdBeginRenderPass },
    { "vkCmdEndRenderPass", D, h_vkCmdEndRenderPass },
    { "vkCmdBindPipeline", D, h_vkCmdBindPipeline },
    { "vkCmdBindDescriptorSets", D, h_vkCmdBindDescriptorSets },
    { "vkCmdBindIndexBuffer", D, h_vkCmdBindIndexBuffer },
    { "vkCmdBindVertexBuffers", D, h_vkCmdBindVertexBuffers },
    { "vkCmdDraw", D, h_vkCmdDraw },
    { "vkCmdDrawIndexed", D, h_vkCmdDrawIndexed },
    { "vkCmdCopyImage", D, h_vkCmdCopyImage },
    { "vkCmdCopyImageToBuffer", D, h_vkCmdCopyImageToBuffer },
    { "vkCmdPipelineBarrier", D, h_vkCmdPipelineBarrier },
    { "vkCmdPushConstants", D, h_vkCmdPushConstants },
    { "vkCmdSetViewport", D, h_vkCmdSetViewport },
    { "vkCmdSetScissor", D, h_vkCmdSetScissor },
    { "vkCmdResetQueryPool", D, h_vkCmdResetQueryPool },
    { "vkCmdBeginQuery", D, h_vkCmdBeginQuery },
    { "vkCmdEndQuery", D, h_vkCmdEndQuery },
    { "vkCmdWriteTimestamp", D, h_vkCmdWriteTimestamp },
    // queues / sync / queries / descriptors
    { "vkGetDeviceQueue", D, h_vkGetDeviceQueue },
    { "vkQueueSubmit", D, h_vkQueueSubmit },
    { "vkQueueWaitIdle", D, h_vkQueueWaitIdle },
    { "vkResetFences", D, h_vkResetFences },
    { "vkWaitForFences", D, h_vkWaitForFences },
    { "vkGetFenceStatus", D, h_vkGetFenceStatus },
    { "vkGetQueryPoolResults", D, h_vkGetQueryPoolResults },
    { "vkAllocateDescriptorSets", D, h_vkAllocateDescriptorSets },
    { "vkFreeDescriptorSets", D, h_vkFreeDescriptorSets },
    { "vkUpdateDescriptorSets", D, h_vkUpdateDescriptorSets },
    { "vkCreateRenderPass", D, h_vkCreateRenderPass },
    { "vkCreateGraphicsPipelines", D, h_vkCreateGraphicsPipelines },
};
#undef G
#undef I
#undef D
static const size_t g_nprocs = sizeof g_procs / sizeof g_procs[0];

static vka_a32_proc *proc_find_exact(const char *name) {
    for (size_t i = 0; i < g_nprocs; i++)
        if (!strcmp(g_procs[i].name, name)) return &g_procs[i];
    return NULL;
}

static int has_khr_suffix(const char *name) {
    size_t n = strlen(name);
    return n > 3 && !strcmp(name + n - 3, "KHR");
}

static vka_a32_proc *proc_find(const char *name, const char **canonical_out) {
    if (!name) return NULL;
    vka_a32_proc *p = proc_find_exact(name);
    if (p) {
        if (canonical_out) *canonical_out = p->name;
        return p;
    }
    if (has_khr_suffix(name)) {
        char core[160];
        size_t n = strlen(name) - 3;
        if (n < sizeof core && n > 0) {
            memcpy(core, name, n);
            core[n] = 0;
            p = proc_find_exact(core);
            if (p) {
                if (canonical_out) *canonical_out = p->name;
                return p;
            }
        }
    }
    return NULL;
}

// ---------- tokens ----------
static int token_is_adapter_range(uint32_t token) {
    return token >= ARM32_HLE_BASE && token < ARM32_HLE_END && ((token & 3u) == 0);
}

static void token_note_name(vka_a32_state *S, uint32_t token, const char *requested_name) {
    if (!token || !requested_name) return;
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < VKA_A32_TOKEN_MAX; i++)
        if (S->tokens[i].used && S->tokens[i].token == token) {
            if (!S->tokens[i].requested[0] &&
                strcmp(requested_name, S->tokens[i].proc->name) != 0)
                snprintf(S->tokens[i].requested, sizeof S->tokens[i].requested, "%s",
                         requested_name);
            break;
        }
    pthread_mutex_unlock(&S->mu);
}

static int token_bind(vka_a32_state *S, uint32_t token, vka_a32_proc *P) {
    if (!token_is_adapter_range(token) || !P) return 0;
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < VKA_A32_TOKEN_MAX; i++) {
        if (S->tokens[i].used && S->tokens[i].token == token) {
            if (S->tokens[i].proc != P) {
                pthread_mutex_unlock(&S->mu);
                a32_log(S, 1, "vka_a32: token 0x%08x rebound from %s to %s", token,
                        S->tokens[i].proc->name, P->name);
                return 0;
            }
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    }
    for (size_t i = 0; i < VKA_A32_TOKEN_MAX; i++) {
        if (!S->tokens[i].used) {
            memset(&S->tokens[i], 0, sizeof S->tokens[i]);
            S->tokens[i].token = token;
            S->tokens[i].proc = P;
            S->tokens[i].used = 1;
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    }
    pthread_mutex_unlock(&S->mu);
    a32_log(S, 1, "vka_a32: procedure token table full (token 0x%08x, %s)", token, P->name);
    return 0;
}

static int token_find_info(vka_a32_state *S, uint32_t token, vka_a32_proc **out,
                           char *requested, size_t requested_sz) {
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < VKA_A32_TOKEN_MAX; i++)
        if (S->tokens[i].used && S->tokens[i].token == token) {
            if (out) *out = S->tokens[i].proc;
            if (requested && requested_sz)
                snprintf(requested, requested_sz, "%s", S->tokens[i].requested);
            pthread_mutex_unlock(&S->mu);
            return 1;
        }
    pthread_mutex_unlock(&S->mu);
    if (requested && requested_sz) requested[0] = 0;
    return 0;
}

static int token_find_proc(vka_a32_state *S, uint32_t token, vka_a32_proc **out) {
    return token_find_info(S, token, out, NULL, 0);
}

static int token_is_used(vka_a32_state *S, uint32_t token) {
    vka_a32_proc *p = NULL;
    return token_find_proc(S, token, &p);
}

static int h_vkUnsupportedImport(vka_a32_call *C, vka_a32_proc *P) {
    (void)P;
    a32_log(C->S, 1, "vka_a32: unsupported Vulkan import called; returning VK_ERROR_INITIALIZATION_FAILED");
    ret_result(C, VK_ERROR_INITIALIZATION_FAILED);
    return 1;
}

static vka_a32_proc g_unsupported_proc = {
    .name = "vkUnsupportedImport",
    .scope = VKA_A32_SCOPE_GLOBAL,
    .fn = h_vkUnsupportedImport,
};

static uint32_t token_ensure(vka_a32_state *S, vka_a32_proc *P, const char *requested_name) {
    if (!P || !P->fn) return 0;
    if (!S->initialized) {
        a32_log(S, 1, "vka_a32: %s: adapter not initialized (vka_a32_init)", P->name);
        return 0;
    }
    // Existing token for the same procedure?
    uint32_t existing = 0;
    pthread_mutex_lock(&S->mu);
    for (size_t i = 0; i < VKA_A32_TOKEN_MAX; i++)
        if (S->tokens[i].used && S->tokens[i].proc == P) { existing = S->tokens[i].token; break; }
    pthread_mutex_unlock(&S->mu);
    if (existing) {
        token_note_name(S, existing, requested_name);
        return existing;
    }
    uint32_t tok = arm32_hle_register(P->name);
    if (!token_is_adapter_range(tok)) {
        a32_log(S, 1, "vka_a32: %s: arm32_hle_register gave %s token (0x%08x)", P->name,
                tok ? "out-of-range" : "null", tok);
        return 0;
    }
    // Another thread may have registered the same name concurrently; token_bind accepts the same proc.
    if (!token_bind(S, tok, P)) return 0;
    token_note_name(S, tok, requested_name);
    return tok;
}

// ---------- dispatch ----------
static int dispatch_proc(vka_a32_state *S, vka_a32_proc *P, const char *requested,
                         uint32_t token, arm32_ctx_t *ctx) {
    if (!P || !P->fn) {
        a32_log(S, 1, "vka_a32: %s: procedure known but not covered by the A32 adapter (returns failure)",
                P ? P->name : "?");
        if (ctx) ctx->r[0] = (uint32_t)VK_ERROR_INITIALIZATION_FAILED;
        return 1;
    }
    if (!S->initialized) {
        a32_log(S, 1, "vka_a32: %s called before vka_a32_init", P->name);
        ctx->r[0] = (uint32_t)VK_ERROR_INITIALIZATION_FAILED;
        return 1;
    }
    if (!ctx) return 0;
    vka_a32_call C;
    memset(&C, 0, sizeof C);
    C.S = S;
    C.g = ctx;
    C.a.g = ctx;
    C.a.idx = 0;
    C.P = P;
    C.token = token;
    C.requested_name = requested ? requested : P->name;
    int handled = P->fn(&C, P);
    arena_free(&C.arena);
    return handled;
}

// ---------- public API ----------
int vka_a32_init(const vka_a32_host *host) {
    if (!host) return -1;
    vka_a32_state *S = &g_a32;
    pthread_mutex_lock(&S->mu);
    if (S->initialized) {
        pthread_mutex_unlock(&S->mu);
        a32_log(S, 1, "vka_a32_init called twice");
        return -1;
    }
    S->host = *host;
    memset(S->tokens, 0, sizeof S->tokens);
    memset(S->handles, 0, sizeof S->handles);
    memset(S->handle_gen, 0, sizeof S->handle_gen);
    memset(S->maps, 0, sizeof S->maps);
    free(S->mems);
    S->mems = NULL;
    S->nmems = 0;
    S->capmems = 0;
    memset(S->allocs, 0, sizeof S->allocs);
    S->last_instance = NULL;
    S->last_device = NULL;
    S->last_physical_device = NULL;
    for (size_t i = 0; i < g_nprocs; i++) {
        g_procs[i].cached_host = NULL;
        g_procs[i].missing_logged = 0;
    }
    S->initialized = 1;
    pthread_mutex_unlock(&S->mu);
    return 0;
}

void vka_a32_shutdown(void) {
    vka_a32_state *S = &g_a32;
    if (!S->initialized) return;
    // Unmap any mappings still active (hook-owned or legacy) before dropping their records.
    map_cleanup_device(S, NULL, 1);
    void *devs[VKA_A32_HANDLE_MAX];
    size_t ndevs = 0;
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_HANDLE_MAX; i++)
        if (S->handles[i].used && S->handles[i].kind == VKA_A32_HANDLE_DEVICE &&
            S->handles[i].host && ndevs < VKA_A32_HANDLE_MAX)
            devs[ndevs++] = S->handles[i].host;
    pthread_mutex_unlock(&S->mu);
    if (S->host.device_destroy)
        for (size_t i = 0; i < ndevs; i++)
            S->host.device_destroy(S->host.user, devs[i]);
    pthread_mutex_lock(&S->mu);
    for (unsigned i = 0; i < VKA_A32_ALLOC_CACHE; i++) {
        if (S->allocs[i].used) {
            free(S->allocs[i].box);
            S->allocs[i] = (vka_a32_alloc_ent){0};
        }
    }
    memset(S->tokens, 0, sizeof S->tokens);
    memset(S->handles, 0, sizeof S->handles);
    memset(S->handle_gen, 0, sizeof S->handle_gen);
    memset(S->maps, 0, sizeof S->maps);
    free(S->mems);
    S->mems = NULL;
    S->nmems = 0;
    S->capmems = 0;
    S->last_instance = NULL;
    S->last_device = NULL;
    S->last_physical_device = NULL;
    for (size_t i = 0; i < g_nprocs; i++) {
        g_procs[i].cached_host = NULL;
        g_procs[i].missing_logged = 0;
    }
    S->initialized = 0;
    pthread_mutex_unlock(&S->mu);
}

uint32_t vka_a32_import_token(const char *name) {
    vka_a32_state *S = &g_a32;
    if (!name) return 0;
    const char *canon = NULL;
    vka_a32_proc *P = proc_find(name, &canon);
    if (!P) {
        a32_log(S, 1, "vka_a32: direct import %s: unknown Vulkan procedure (not supported)", name);
        return 0;
    }
    if (!P->fn) {
        a32_log(S, 1, "vka_a32: direct import %s: procedure known but not covered by the A32 adapter", name);
        return 0;
    }
    return token_ensure(S, P, name);
}

uint32_t vka_a32_import_token_strict(const char *name) {
    vka_a32_state *S = &g_a32;
    if (!name) return 0;
    const char *canon = NULL;
    vka_a32_proc *P = proc_find(name, &canon);
    if (P && P->fn) return token_ensure(S, P, name);
    if (name[0] != 'v' || name[1] != 'k') return 0;
    a32_log(S, 1, "vka_a32: direct import %s: unsupported Vulkan procedure (installed failing stub)", name);
    return token_ensure(S, &g_unsupported_proc, name);
}

int vka_a32_dispatch_token(uint32_t token, arm32_ctx_t *ctx) {
    vka_a32_state *S = &g_a32;
    if (!ctx) return 0;
    vka_a32_proc *P = NULL;
    char requested[VKA_A32_ALIAS_MAX];
    if (!token_find_info(S, token, &P, requested, sizeof requested)) return 0;
    return dispatch_proc(S, P, requested[0] ? requested : P->name, token, ctx);
}

int vka_a32_dispatch_name_at_token(const char *name, uint32_t token, arm32_ctx_t *ctx) {
    vka_a32_state *S = &g_a32;
    if (!name || !ctx) return 0;
    const char *canon = NULL;
    vka_a32_proc *P = proc_find(name, &canon);
    if (!P) return 0;
    if (token && token_is_adapter_range(token)) {
        vka_a32_proc *bound = NULL;
        if (token_find_proc(S, token, &bound) && bound != P) {
            a32_log(S, 1, "vka_a32: token 0x%08x already bound to %s, cannot rebind to %s",
                    token, bound->name, P->name);
            ctx->r[0] = (uint32_t)VK_ERROR_INITIALIZATION_FAILED;
            return 1;
        }
        if (!bound) token_bind(S, token, P);
        token_note_name(S, token, name);
    }
    return dispatch_proc(S, P, name, token, ctx);
}

int vka_a32_is_token(uint32_t token) {
    vka_a32_state *S = &g_a32;
    return token_is_used(S, token);
}

int vka_a32_proc_supported(const char *name) {
    const char *canon = NULL;
    vka_a32_proc *P = proc_find(name, &canon);
    return P && P->fn != NULL;
}

int vka_a32_proc_scope(const char *name) {
    const char *canon = NULL;
    vka_a32_proc *P = proc_find(name, &canon);
    return P ? (int)P->scope : -1;
}

const char *vka_a32_proc_known_alias(const char *name) {
    if (!name) return NULL;
    vka_a32_proc *exact = proc_find_exact(name);
    if (exact) return NULL;
    if (!has_khr_suffix(name)) return NULL;
    char core[160];
    size_t n = strlen(name) - 3;
    if (!n || n >= sizeof core) return NULL;
    memcpy(core, name, n); core[n] = 0;
    vka_a32_proc *p = proc_find_exact(core);
    return p ? p->name : NULL;
}
