// PEANUTS: AArch32 guest-Vulkan adapter host glue.
// Initializes vka_a32 with host hooks backed by vka_guest.c's Android loader path (open loader, wrappers,
// instance/device gipa/gdpa, WSI), gated by the same guest-Vulkan enable semantics as the ARM64 path:
// DM_GUEST_VULKAN must select this title (the launcher sets it only for a profile with guest_vulkan).
#if defined(__ANDROID__)
#define DM_ARM32_IMPL 1
#include "vka_a32.h"
#include "vk_android.h"
#include "vka.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static pthread_once_t g_a32_host_once = PTHREAD_ONCE_INIT;
static int g_a32_host_state = -1;

static void a32_host_log(void *user, int red, const char *msg) {
    (void)user;
    if (red) LOG("[RED] %s", msg);
    else LOG("[vk] %s", msg);
}

static void *a32_host_get_proc(void *user, vka_a32_scope scope, void *handle, const char *name) {
    (void)user;
    return vka_guest_host_proc((int)scope, handle, name);
}

// ---------- mapped-memory broker ----------
// vkMapMemory from a real driver returns a 64-bit address outside the 32-bit guest window.
// Place the whole VkDeviceMemory allocation inside the reserved guest window with
// VK_EXT_map_memory_placed/vkMapMemory2 (the adapter enables the extension on the host device
// when available) and return guest_base + offset. When placed maps are unavailable, map into a
// guest-window shadow only for non-coherent memory and mirror the range on flush/invalidate
// through sync_memory. Coherent memory without placed maps cannot be shadowed safely, so it
// fails honestly with [RED] and VK_ERROR_MEMORY_MAP_FAILED.
typedef struct a32_host_gap {
    uint64_t lo, hi;
} a32_host_gap;

typedef struct a32_host_dev {
    void *device;
    PFN_vkMapMemory map;
    PFN_vkUnmapMemory unmap;
    PFN_vkMapMemory2KHR map2;
    PFN_vkUnmapMemory2KHR unmap2;
    PFN_vkInvalidateMappedMemoryRanges invalidate;
    int props_queried, props_valid;
    VkPhysicalDeviceMemoryProperties memp;
    int align_queried;
    uint64_t min_align;
    struct a32_host_dev *next;
} a32_host_dev;

typedef struct a32_host_map {
    void *device;
    uint64_t memory;
    uint32_t guest_base;
    uint64_t guest_size;   // reserved guest-window bytes
    uint32_t guest_ret;    // pointer returned to the guest
    uint64_t offset;       // allocation offset of the mapped range
    uint64_t size;         // mapped range size
    uint64_t alloc_size;
    void *host_ptr;        // driver pointer (shadow only)
    int kind;              // 0 = placed, 1 = shadow
    int used_map2;
    struct a32_host_map *next;
} a32_host_map;

static pthread_mutex_t g_a32_map_mu = PTHREAD_MUTEX_INITIALIZER;
static a32_host_gap *g_a32_gaps;
static size_t g_a32_ngaps, g_a32_gap_cap;
static int g_a32_gaps_state;   // 0 uninitialized, 1 ready, -1 failed
static a32_host_dev *g_a32_devs;
static a32_host_map *g_a32_maps;

static uint64_t a32_page_size(void) {
    long ps = sysconf(_SC_PAGESIZE);
    uint64_t v = ps > 0 ? (uint64_t)ps : 4096u;
    return (v & (v - 1)) ? 4096u : v;
}

static uint64_t a32_align_up(uint64_t v, uint64_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static uint64_t a32_norm_align(uint64_t a, uint64_t floor) {
    if (a < floor || a > (1ULL << 30)) a = floor;
    if (a & (a - 1u)) {
        uint64_t p = 1;
        while (p < a && p < (1ULL << 30)) p <<= 1;
        a = p;
    }
    return a;
}

static int a32_gap_reserve(size_t need) {
    if (need <= g_a32_gap_cap) return 1;
    size_t cap = g_a32_gap_cap ? g_a32_gap_cap * 2 : 8;
    while (cap < need) cap *= 2;
    a32_host_gap *p = realloc(g_a32_gaps, cap * sizeof *p);
    if (!p) return 0;
    g_a32_gaps = p;
    g_a32_gap_cap = cap;
    return 1;
}

static int a32_gap_push(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return 1;
    if (!a32_gap_reserve(g_a32_ngaps + 1)) return 0;
    g_a32_gaps[g_a32_ngaps++] = (a32_host_gap){ lo, hi };
    return 1;
}

static int a32_gaps_init_locked(void) {
    if (g_a32_gaps_state == 1) return 1;
    if (g_a32_gaps_state < 0) return 0;
    g_a32_gaps_state = -1;
    if (!g_guest32_base) return 0;
    struct iv { uint64_t lo, hi; } occ[16];
    int no = 0;
    const uint64_t top = 0x100000000ULL;
#define ADD_OCC(base, size) do { \
        uint64_t lo_ = (uint64_t)(base), hi_ = lo_ + (uint64_t)(size); \
        if (hi_ > top) hi_ = top; \
        if (hi_ > lo_ && lo_ < top && no < (int)(sizeof occ / sizeof occ[0])) \
            occ[no++] = (struct iv){ lo_, hi_ }; \
    } while (0)
    const arm32_layout_t *l = arm32_layout_get();
    if (l) {
        ADD_OCC(l->mod_start, l->mod_end > l->mod_start ? l->mod_end - l->mod_start : 0);
        ADD_OCC(l->tls_start, l->tls_size);
        ADD_OCC(l->aux_start, l->aux_size);
        ADD_OCC(l->stack_start, l->stack_size);
        ADD_OCC(l->alias_start, l->alias_size);
        ADD_OCC(l->heap_start, l->heap_size);
    }
    ADD_OCC(ARM32_HLE_BASE, ARM32_HLE_RESERVE_END - ARM32_HLE_BASE);
#undef ADD_OCC
    for (int i = 1; i < no; i++) {
        struct iv v = occ[i];
        int j = i - 1;
        while (j >= 0 && occ[j].lo > v.lo) { occ[j + 1] = occ[j]; j--; }
        occ[j + 1] = v;
    }
    struct iv merged[16];
    int nm = 0;
    for (int i = 0; i < no; i++) {
        if (nm && occ[i].lo <= merged[nm - 1].hi) {
            if (occ[i].hi > merged[nm - 1].hi) merged[nm - 1].hi = occ[i].hi;
        } else {
            merged[nm++] = occ[i];
        }
    }
    uint64_t cur = 0x10000ULL;   // keep guest address 0 and the null page unused
    for (int i = 0; i < nm; i++) {
        if (merged[i].lo > cur && !a32_gap_push(cur, merged[i].lo)) return 0;
        if (merged[i].hi > cur) cur = merged[i].hi;
    }
    if (cur < top && !a32_gap_push(cur, top)) return 0;
    g_a32_gaps_state = 1;
    return 1;
}

static int a32_gap_alloc_locked(uint64_t size, uint64_t align, uint32_t *base_out) {
    if (!a32_gaps_init_locked()) return 0;
    if (!size || size > 0x100000000ULL) return 0;
    align = a32_norm_align(align, a32_page_size());
    for (size_t i = 0; i < g_a32_ngaps; i++) {
        uint64_t g_lo = g_a32_gaps[i].lo, g_hi = g_a32_gaps[i].hi;
        uint64_t a = a32_align_up(g_lo, align);
        if (a < g_lo || a > g_hi || size > g_hi - a) continue;
        uint64_t end = a + size;
        if (a > g_lo && end < g_hi) {
            if (!a32_gap_reserve(g_a32_ngaps + 1)) return 0;
            memmove(&g_a32_gaps[i + 2], &g_a32_gaps[i + 1],
                    (g_a32_ngaps - i - 1) * sizeof *g_a32_gaps);
            g_a32_gaps[i] = (a32_host_gap){ g_lo, a };
            g_a32_gaps[i + 1] = (a32_host_gap){ end, g_hi };
            g_a32_ngaps++;
        } else if (a == g_lo && end == g_hi) {
            memmove(&g_a32_gaps[i], &g_a32_gaps[i + 1],
                    (g_a32_ngaps - i - 1) * sizeof *g_a32_gaps);
            g_a32_ngaps--;
        } else if (a == g_lo) {
            g_a32_gaps[i].lo = end;
        } else {
            g_a32_gaps[i].hi = a;
        }
        *base_out = (uint32_t)a;
        return 1;
    }
    return 0;
}

static void a32_gap_free_locked(uint64_t lo, uint64_t hi) {
    if (hi <= lo || g_a32_gaps_state != 1) return;
    if (!a32_gap_reserve(g_a32_ngaps + 1)) return;
    size_t i = 0;
    while (i < g_a32_ngaps && g_a32_gaps[i].hi < lo) i++;
    if (i > 0 && g_a32_gaps[i - 1].hi >= lo) {
        lo = g_a32_gaps[i - 1].lo;
        if (g_a32_gaps[i - 1].hi > hi) hi = g_a32_gaps[i - 1].hi;
        memmove(&g_a32_gaps[i - 1], &g_a32_gaps[i],
                (g_a32_ngaps - i) * sizeof *g_a32_gaps);
        g_a32_ngaps--;
        i--;
    }
    while (i < g_a32_ngaps && g_a32_gaps[i].lo <= hi) {
        if (g_a32_gaps[i].hi > hi) hi = g_a32_gaps[i].hi;
        memmove(&g_a32_gaps[i], &g_a32_gaps[i + 1],
                (g_a32_ngaps - i - 1) * sizeof *g_a32_gaps);
        g_a32_ngaps--;
    }
    memmove(&g_a32_gaps[i + 1], &g_a32_gaps[i],
            (g_a32_ngaps - i) * sizeof *g_a32_gaps);
    g_a32_gaps[i] = (a32_host_gap){ lo, hi };
    g_a32_ngaps++;
}

static a32_host_dev *a32_dev_find_locked(void *device) {
    for (a32_host_dev *d = g_a32_devs; d; d = d->next)
        if (d->device == device) return d;
    return NULL;
}

static a32_host_dev *a32_dev_get_locked(const vka_a32_map_request *req) {
    a32_host_dev *d = a32_dev_find_locked(req->device);
    if (d) return d;
    d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->device = req->device;
    d->min_align = a32_page_size();
    if (vka_guest_enabled()) {
        d->map = (PFN_vkMapMemory)vka_guest_host_proc(2, req->device, "vkMapMemory");
        d->unmap = (PFN_vkUnmapMemory)vka_guest_host_proc(2, req->device, "vkUnmapMemory");
        d->map2 = (PFN_vkMapMemory2KHR)vka_guest_host_proc(2, req->device, "vkMapMemory2KHR");
        d->unmap2 = (PFN_vkUnmapMemory2KHR)vka_guest_host_proc(2, req->device, "vkUnmapMemory2KHR");
        d->invalidate = (PFN_vkInvalidateMappedMemoryRanges)vka_guest_host_proc(
            2, req->device, "vkInvalidateMappedMemoryRanges");
    }
    if (req->instance && req->physical_device) {
        d->align_queried = 1;
        PFN_vkGetPhysicalDeviceProperties2 p2 =
            (PFN_vkGetPhysicalDeviceProperties2)vka_guest_host_proc(
                1, req->instance, "vkGetPhysicalDeviceProperties2");
        if (!p2)
            p2 = (PFN_vkGetPhysicalDeviceProperties2)vka_guest_host_proc(
                1, req->instance, "vkGetPhysicalDeviceProperties2KHR");
        if (p2) {
            VkPhysicalDeviceMapMemoryPlacedPropertiesEXT pp;
            memset(&pp, 0, sizeof pp);
            pp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT;
            VkPhysicalDeviceProperties2 props;
            memset(&props, 0, sizeof props);
            props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props.pNext = &pp;
            p2((VkPhysicalDevice)req->physical_device, &props);
            if (pp.minPlacedMemoryMapAlignment > d->min_align)
                d->min_align = pp.minPlacedMemoryMapAlignment;
        }
        d->props_queried = 1;
        PFN_vkGetPhysicalDeviceMemoryProperties gp =
            (PFN_vkGetPhysicalDeviceMemoryProperties)vka_guest_host_proc(
                1, req->instance, "vkGetPhysicalDeviceMemoryProperties");
        if (gp) {
            gp((VkPhysicalDevice)req->physical_device, &d->memp);
            d->props_valid = 1;
        }
    }
    d->next = g_a32_devs;
    g_a32_devs = d;
    return d;
}

static a32_host_map *a32_map_find_locked(uint32_t guest32) {
    for (a32_host_map *m = g_a32_maps; m; m = m->next)
        if (m->guest_ret == guest32) return m;
    return NULL;
}

static int a32_restore_reserved_locked(uint32_t guest_base, uint64_t guest_size) {
    void *want = g_guest32_base + (uint64_t)guest_base;
    void *p = mmap(want, (size_t)guest_size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED || p != want) {
        LOG("[RED] vka_a32: mapped memory: cannot restore PROT_NONE guest reservation at +%#x (%#llx bytes, errno %d)",
            guest_base, (unsigned long long)guest_size, errno);
        return 0;
    }
    return 1;
}

static VkResult a32_host_try_placed_locked(a32_host_dev *d, const vka_a32_map_request *req,
                                           a32_host_map *e, uint32_t *guest_ret_out) {
    uint64_t page = a32_page_size();
    uint64_t align = a32_norm_align(d->min_align, page);
    if (!d->map2 || req->allocation_size > 0x100000000ULL) return VK_ERROR_EXTENSION_NOT_PRESENT;
    uint64_t reserve = a32_align_up(req->allocation_size, align);
    if (reserve < req->allocation_size || reserve > 0x100000000ULL)
        return VK_ERROR_MEMORY_MAP_FAILED;
    uint32_t gbase = 0;
    if (!a32_gap_alloc_locked(reserve, align, &gbase))
        return VK_ERROR_MEMORY_MAP_FAILED;
    void *target = g_guest32_base + (uint64_t)gbase;
    VkMemoryMapPlacedInfoEXT pi;
    memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT;
    pi.pPlacedAddress = target;
    VkMemoryMapInfoKHR mi;
    memset(&mi, 0, sizeof mi);
    mi.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR;
    mi.pNext = &pi;
    mi.flags = VK_MEMORY_MAP_PLACED_BIT_EXT;
    mi.memory = (VkDeviceMemory)(uintptr_t)req->memory;
    mi.offset = 0;
    mi.size = VK_WHOLE_SIZE;
    void *q = NULL;
    VkResult r = d->map2((VkDevice)req->device, &mi, &q);
    if (r == VK_SUCCESS && q == target) {
        e->device = req->device;
        e->memory = req->memory;
        e->guest_base = gbase;
        e->guest_size = reserve;
        e->guest_ret = gbase + (uint32_t)req->offset;
        e->offset = req->offset;
        e->size = req->size;
        e->alloc_size = req->allocation_size;
        e->kind = 0;
        e->used_map2 = d->unmap2 != NULL;
        *guest_ret_out = e->guest_ret;
        return VK_SUCCESS;
    }
    if (r == VK_SUCCESS && q != target) {
        if (d->unmap2) {
            VkMemoryUnmapInfoKHR ui;
            memset(&ui, 0, sizeof ui);
            ui.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR;
            ui.memory = (VkDeviceMemory)(uintptr_t)req->memory;
            d->unmap2((VkDevice)req->device, &ui);
        } else if (d->unmap) {
            d->unmap((VkDevice)req->device, (VkDeviceMemory)(uintptr_t)req->memory);
        }
        r = VK_ERROR_MEMORY_MAP_FAILED;
    }
    a32_gap_free_locked(gbase, (uint64_t)gbase + reserve);
    return r;
}

static VkResult a32_host_map_memory(void *user, const vka_a32_map_request *req,
                                    vka_a32_map_result *out) {
    (void)user;
    if (!req || !out || !req->device || !req->memory) return VK_ERROR_INITIALIZATION_FAILED;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_a32_map_mu);
    if (!g_guest32_base) {
        LOG("[RED] vka_a32: mapped memory: no 32-bit guest window is reserved");
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    if (!req->size || req->offset > req->allocation_size ||
        req->size > req->allocation_size - req->offset) {
        LOG("[RED] vka_a32: mapped memory: invalid range offset %llu size %llu allocation %llu",
            (unsigned long long)req->offset, (unsigned long long)req->size,
            (unsigned long long)req->allocation_size);
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    a32_host_dev *d = a32_dev_get_locked(req);
    if (!d) {
        LOG("[RED] vka_a32: mapped memory: out of memory for device record");
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    a32_host_map *e = calloc(1, sizeof *e);
    if (!e) {
        LOG("[RED] vka_a32: mapped memory: out of memory for mapping record");
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    VkResult placed_res = VK_ERROR_EXTENSION_NOT_PRESENT;
    if (req->offset <= 0xFFFFFFFFULL)
        placed_res = a32_host_try_placed_locked(d, req, e, &out->guest32);
    if (placed_res == VK_SUCCESS) {
        e->next = g_a32_maps;
        g_a32_maps = e;
        out->staged = 0;
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_SUCCESS;
    }

    // Shadow fallback: only non-coherent memory can be mirrored safely on flush/invalidate.
    uint32_t mflags = 0;
    int props_ok = d->props_valid && req->memory_type_index < d->memp.memoryTypeCount;
    if (props_ok) mflags = d->memp.memoryTypes[req->memory_type_index].propertyFlags;
    if (!props_ok) {
        LOG("[RED] vka_a32: mapped memory: placed map failed (%d) and memory type properties are unavailable; cannot shadow",
            (int)placed_res);
        free(e);
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    if (mflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
        LOG("[RED] vka_a32: mapped memory: placed map failed (%d) and memory type %u is HOST_COHERENT; a shadow mapping cannot preserve coherence",
            (int)placed_res, req->memory_type_index);
        free(e);
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    if (!d->map || !d->unmap) {
        LOG("[RED] vka_a32: mapped memory: placed map failed (%d) and host vkMapMemory/vkUnmapMemory are unavailable",
            (int)placed_res);
        free(e);
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    uint64_t page = a32_page_size();
    uint64_t sreserve = a32_align_up(req->size, page);
    uint32_t sbase = 0;
    if (sreserve < req->size || sreserve > 0x100000000ULL ||
        !a32_gap_alloc_locked(sreserve, page, &sbase)) {
        LOG("[RED] vka_a32: mapped memory: no free guest window range for shadow mapping of %llu bytes",
            (unsigned long long)req->size);
        free(e);
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    void *want = g_guest32_base + (uint64_t)sbase;
    void *shadow = mmap(want, (size_t)sreserve, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    if (shadow == MAP_FAILED || shadow != want) {
        LOG("[RED] vka_a32: mapped memory: shadow mmap at guest+%#x failed (errno %d)",
            sbase, errno);
        free(e);
        a32_gap_free_locked(sbase, (uint64_t)sbase + sreserve);
        pthread_mutex_unlock(&g_a32_map_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    void *host = NULL;
    VkDeviceSize vsize = req->whole_size ? VK_WHOLE_SIZE : (VkDeviceSize)req->size;
    VkResult r = d->map((VkDevice)req->device, (VkDeviceMemory)(uintptr_t)req->memory,
                        (VkDeviceSize)req->offset, vsize, (VkMemoryMapFlags)req->flags, &host);
    if (r != VK_SUCCESS || !host) {
        LOG("[RED] vka_a32: mapped memory: host vkMapMemory failed (%d) for shadow mapping", (int)r);
        a32_restore_reserved_locked(sbase, sreserve);
        free(e);
        a32_gap_free_locked(sbase, (uint64_t)sbase + sreserve);
        pthread_mutex_unlock(&g_a32_map_mu);
        return r != VK_SUCCESS ? r : VK_ERROR_MEMORY_MAP_FAILED;
    }
    if (d->invalidate) {
        VkMappedMemoryRange mr;
        memset(&mr, 0, sizeof mr);
        mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        mr.memory = (VkDeviceMemory)(uintptr_t)req->memory;
        mr.offset = (VkDeviceSize)req->offset;
        mr.size = req->whole_size ? VK_WHOLE_SIZE : (VkDeviceSize)req->size;
        (void)d->invalidate((VkDevice)req->device, 1, &mr);
    }
    memcpy(shadow, host, (size_t)req->size);

    e->device = req->device;
    e->memory = req->memory;
    e->guest_base = sbase;
    e->guest_size = sreserve;
    e->guest_ret = sbase;
    e->offset = req->offset;
    e->size = req->size;
    e->alloc_size = req->allocation_size;
    e->host_ptr = host;
    e->kind = 1;
    e->next = g_a32_maps;
    g_a32_maps = e;
    out->guest32 = sbase;
    out->staged = 1;
    pthread_mutex_unlock(&g_a32_map_mu);
    return VK_SUCCESS;
}

static void a32_host_unmap_memory(void *user, uint32_t guest32) {
    (void)user;
    pthread_mutex_lock(&g_a32_map_mu);
    a32_host_map **pp = &g_a32_maps;
    a32_host_map *e = NULL;
    while (*pp) {
        if ((*pp)->guest_ret == guest32) {
            e = *pp;
            *pp = e->next;
            break;
        }
        pp = &(*pp)->next;
    }
    if (!e) {
        LOG("[RED] vka_a32: mapped memory: unmap of unknown guest address 0x%08x", guest32);
        pthread_mutex_unlock(&g_a32_map_mu);
        return;
    }
    a32_host_dev *d = a32_dev_find_locked(e->device);
    if (e->kind == 0) {
        if (d && e->used_map2 && d->unmap2) {
            VkMemoryUnmapInfoKHR ui;
            memset(&ui, 0, sizeof ui);
            ui.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR;
            ui.memory = (VkDeviceMemory)(uintptr_t)e->memory;
            d->unmap2((VkDevice)e->device, &ui);
        } else if (d && d->unmap) {
            d->unmap((VkDevice)e->device, (VkDeviceMemory)(uintptr_t)e->memory);
        } else {
            LOG("[RED] vka_a32: mapped memory: no host unmap procedure for placed mapping");
        }
    } else {
        if (d && d->unmap) d->unmap((VkDevice)e->device, (VkDeviceMemory)(uintptr_t)e->memory);
        else LOG("[RED] vka_a32: mapped memory: no host vkUnmapMemory for shadow mapping");
    }
    if (a32_restore_reserved_locked(e->guest_base, e->guest_size))
        a32_gap_free_locked(e->guest_base, (uint64_t)e->guest_base + e->guest_size);
    free(e);
    pthread_mutex_unlock(&g_a32_map_mu);
}

static void a32_host_sync_memory(void *user, uint32_t guest32, uint64_t offset,
                                 uint64_t size, int to_device) {
    (void)user;
    if (!size) return;
    pthread_mutex_lock(&g_a32_map_mu);
    a32_host_map *e = a32_map_find_locked(guest32);
    if (!e || e->kind != 1 || !e->host_ptr || !g_guest32_base) {
        pthread_mutex_unlock(&g_a32_map_mu);
        return;
    }
    if (offset < e->offset) {
        uint64_t d = e->offset - offset;
        if (d >= size) { pthread_mutex_unlock(&g_a32_map_mu); return; }
        offset += d;
        size -= d;
    }
    uint64_t rel = offset - e->offset;
    if (rel >= e->size) { pthread_mutex_unlock(&g_a32_map_mu); return; }
    if (size > e->size - rel) size = e->size - rel;
    uint8_t *shadow = g_guest32_base + (uint64_t)e->guest_base;
    uint8_t *host = (uint8_t *)e->host_ptr;
    if (to_device) memcpy(host + rel, shadow + rel, (size_t)size);
    else memcpy(shadow + rel, host + rel, (size_t)size);
    pthread_mutex_unlock(&g_a32_map_mu);
}

static void a32_host_device_destroy(void *user, void *device) {
    (void)user;
    pthread_mutex_lock(&g_a32_map_mu);
    a32_host_dev **pp = &g_a32_devs;
    while (*pp) {
        if ((*pp)->device == device) {
            a32_host_dev *d = *pp;
            *pp = d->next;
            free(d);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_a32_map_mu);
}

static void a32_host_init_once(void) {
    if (!vka_guest_enabled()) {
        g_a32_host_state = 0;
        LOG("[vk] arm32 guest Vulkan: disabled (DM_GUEST_VULKAN does not select %s; the profile's guest_vulkan row is unset or does not match this build); vk* imports stay on the guest/generic path", DM_GAME_ID);
        return;
    }
    vka_a32_host h;
    memset(&h, 0, sizeof h);
    h.log = a32_host_log;
    h.get_proc = a32_host_get_proc;
    h.map_memory = a32_host_map_memory;
    h.unmap_memory = a32_host_unmap_memory;
    h.sync_memory = a32_host_sync_memory;
    h.device_destroy = a32_host_device_destroy;
    if (vka_a32_init(&h) != 0) {
        g_a32_host_state = -1;
        LOG("[RED] arm32 guest Vulkan: A32 adapter initialization failed");
        return;
    }
    g_a32_host_state = 1;
    LOG("[vk] arm32 guest Vulkan: AArch32 adapter enabled; host procedures use vka_guest.c's Android loader path");
}

int vka_a32_host_ensure(void) {
    pthread_once(&g_a32_host_once, a32_host_init_once);
    return g_a32_host_state;
}

uint32_t vka_a32_host_import_token(const char *name) {
    if (vka_a32_host_ensure() != 1) return 0;
    return vka_a32_import_token_strict(name);
}

int vka_a32_host_dispatch_token(uint32_t token, struct arm32_ctx *ctx) {
    if (vka_a32_host_ensure() != 1) return 0;
    return vka_a32_dispatch_token(token, (arm32_ctx_t *)ctx);
}

int vka_a32_host_dispatch_name_at_token(const char *name, uint32_t token, struct arm32_ctx *ctx) {
    if (vka_a32_host_ensure() != 1) return 0;
    return vka_a32_dispatch_name_at_token(name, token, (arm32_ctx_t *)ctx);
}
#endif
