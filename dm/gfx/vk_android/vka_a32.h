// AArch32 guest-Vulkan ABI adapter (ILP32 guest <-> LP64 host).
//
// The AArch32 guest cannot call raw AArch64 host pointers. Procedure lookups return synthetic
// 32-bit callable tokens in the existing ARM32_HLE_BASE slot range (dm/host/arm32.h), and
// dispatchable Vulkan handles are opaque 32-bit tokens owned by this adapter. Non-dispatchable
// handles (uint64_t in ILP32 Vulkan) are passed through as opaque 64-bit values.
//
// Host integration points (dm/host loader / hle_arm32.c):
//   1. Before relocating an undefined vk* import in an AArch32 module, call
//      vka_a32_import_token(name); a non-zero result is the 32-bit procedure token to bind.
//      If the loader keeps using arm32_hle_register() directly, use (3) below as a fallback.
//   2. In arm32_hle_dispatch(slot, ctx), before the generic bridge path:
//          if (vka_a32_dispatch_token(ARM32_HLE_BASE + slot * 4, ctx)) return;
//   3. Optional fallback for tokens allocated by arm32_hle_register() directly:
//          if (slot_name[0] == 'v' && slot_name[1] == 'k' &&
//              vka_a32_dispatch_name_at_token(slot_name, ARM32_HLE_BASE + slot * 4, ctx)) return;
//   4. Call vka_a32_init(&host_hooks) once before guest Vulkan calls. host_hooks.get_proc must
//      resolve real AArch64 Vulkan entry points (typically vka_guest.c's loader gipa/gdpa).
//
// Scope: this file implements the AArch32 token/handle/pointer/conversion layer only. It does
// not open the Android Vulkan loader itself. Covered procedures and structures are listed in
// vka_a32.c; unsupported lookups return 0/NULL and log through the host logger as [RED].
#pragma once

#include <stdint.h>
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_vi.h>
#include "../../host/arm32.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VKA_A32_SCOPE_GLOBAL = 0,
    VKA_A32_SCOPE_INSTANCE = 1,
    VKA_A32_SCOPE_DEVICE = 2
} vka_a32_scope;

// Request passed to vka_a32_host.map_memory. size is already resolved from VK_WHOLE_SIZE
// against allocation_size. whole_size is nonzero when the guest passed VK_WHOLE_SIZE.
typedef struct vka_a32_map_request {
    void *device;              // host VkDevice
    void *instance;            // host VkInstance that owns device (may be NULL)
    void *physical_device;     // host VkPhysicalDevice that created device (may be NULL)
    uint64_t memory;           // host VkDeviceMemory as an integer
    uint64_t offset;           // mapping offset in memory
    uint64_t size;             // resolved mapping size, never VK_WHOLE_SIZE
    uint64_t allocation_size;  // size passed to vkAllocateMemory
    uint32_t flags;            // VkMemoryMapFlags
    uint32_t memory_type_index; // memoryTypeIndex used by vkAllocateMemory
    int whole_size;
} vka_a32_map_request;

typedef struct vka_a32_map_result {
    uint32_t guest32;  // 32-bit guest pointer returned to the guest
    int staged;        // nonzero if this is a shadow mapping that needs sync_memory
} vka_a32_map_result;

typedef struct vka_a32_host {
    void *user;
    // red != 0 marks an unimplemented/unsupported/failed ABI case; the caller prints [RED].
    void (*log)(void *user, int red, const char *msg);
    // Resolve a host (LP64) Vulkan procedure. scope selects gipa/gdpa style lookup; handle is
    // the last created host VkInstance (INSTANCE) or VkDevice (DEVICE), NULL for GLOBAL.
    void *(*get_proc)(void *user, vka_a32_scope scope, void *handle, const char *name);
    // Optional mapped-memory broker. When map_memory is non-NULL the broker owns the complete
    // host mapping operation: it performs the driver map (placed map or shadow) and returns a
    // 32-bit guest pointer, and unmap_memory performs the matching driver unmap plus any guest
    // window cleanup. If map_memory is NULL the adapter calls host vkMapMemory directly and
    // uses the 4 GiB guest window check; unmap_memory is then only an optional cleanup hook
    // called after host vkUnmapMemory. On failure map_memory returns a Vulkan error and logs a
    // [RED] line; the adapter does not store a record.
    VkResult (*map_memory)(void *user, const vka_a32_map_request *req, vka_a32_map_result *out);
    void (*unmap_memory)(void *user, uint32_t guest32);
    // Called for staged (shadow) mappings: sync the guest shadow for allocation range
    // [offset, offset + size) before flush (to_device != 0) or after invalidate
    // (to_device == 0). Optional; map_memory must not set staged without it.
    void (*sync_memory)(void *user, uint32_t guest32, uint64_t offset, uint64_t size, int to_device);
    // Optional notification that a host device handle was destroyed (or the adapter is shutting
    // down). Called after the adapter has unmapped every active mapping of that device.
    void (*device_destroy)(void *user, void *device);
    // Optional WSI hooks. When NULL, the adapter resolves the regular host entry point.
    VkResult (*wsi_create_vi_surface)(void *user, void *instance_host,
                                      const VkViSurfaceCreateInfoNN *info,
                                      const VkAllocationCallbacks *alloc,
                                      VkSurfaceKHR *out);
    VkResult (*wsi_queue_present)(void *user, void *queue_host, const VkPresentInfoKHR *info);
} vka_a32_host;

// Install host hooks. Call once before vka_a32_import_token() or any guest vk* dispatch
// (vka_a32_init clears the adapter token table). Returns 0 on success, -1 on bad arguments
// or a second call without vka_a32_shutdown().
int vka_a32_init(const vka_a32_host *host);
void vka_a32_shutdown(void);

// 32-bit procedure token for a direct guest import (vk*) or dynamic lookup. Returns 0 when the
// procedure is unknown or known-but-not-yet-covered. The token is in ARM32_HLE_BASE..END and
// is allocated through arm32_hle_register().
uint32_t vka_a32_import_token(const char *name);

// Host-loader strict import: like vka_a32_import_token(), but any unsupported vk* name gets a
// synthetic token whose call logs [RED] and returns VK_ERROR_INITIALIZATION_FAILED, so an
// unsupported direct import can never fall through to a generic stub that reports VK_SUCCESS.
uint32_t vka_a32_import_token_strict(const char *name);

// Host HLE dispatch integration. Both return 1 if this adapter handled the call (and updated
// ctx), 0 otherwise. dispatch_name_at_token also binds the host HLE slot name to the adapter.
int vka_a32_dispatch_token(uint32_t token, arm32_ctx_t *ctx);
int vka_a32_dispatch_name_at_token(const char *name, uint32_t token, arm32_ctx_t *ctx);

// Introspection for tests and loader diagnostics.
int vka_a32_proc_supported(const char *name);
int vka_a32_proc_scope(const char *name);           // vka_a32_scope or -1
const char *vka_a32_proc_known_alias(const char *name); // canonical name or NULL
int vka_a32_is_token(uint32_t token);

#ifdef __cplusplus
}
#endif
