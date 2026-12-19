// PEANUTS: Direct ARM64 Vulkan imports for a build with a verified embedded shader bank.
// The Android loader owns dispatch; the VI surface is presented through the current game window.
#if defined(__ANDROID__)
#include "vka.h"
#include "vk_android.h"
#include "vka_guest_ext.h"
#include "vka_guest_crop.h"
#include "vka_spvpatch.h"
#include "game_profile.h"
#include <dlfcn.h>

static void *loader;
static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr real_gdpa;
static PFN_vkCreateInstance create_instance;
static PFN_vkEnumerateInstanceExtensionProperties enumerate_extensions;
static PFN_vkCreateGraphicsPipelines compile_pipelines __attribute__((used));  // read by the entry below

// KH2 draws on a 72 KiB nn::os fiber. A cold Android pipeline compile may use
// more stack than the entire fiber. All six Vulkan arguments are in x0-x5;
// use the same guarded host stack as the Metal backend, without copying them.
// PEANUTS (Hades): every entry the guest gets for a call that can reach the driver's compiler, device creation or WSI runs on the big
// host stack (dm_bigstack_enter carries x0-x7) with the host's FPCR (vka_fpenv.h, as vka_gl.c's HOOK): the driver's compiler and the threads it starts at
// device creation must not inherit the game's flush-to-zero FPCR. Hades creates ~1,900 pipelines a minute on game threads.
#define GUEST_BIGSTACK(fn) extern const char fn##_bs[];                                              \
    __asm__(".text\n.p2align 2\n.hidden " #fn "_bs\n" #fn "_bs:\n"                                  \
            "    adrp x16, " #fn "\n    add x16, x16, :lo12:" #fn "\n    b dm_bigstack_enter\n");
#define FP_IN uint64_t fp_ = vka_fp_enter(vka_fp_guest())
#define FP_OUT vka_fp_leave(fp_)
static VkResult fp_vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out) __attribute__((used));
static VkResult fp_vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out) {
    FP_IN; VkResult r = compile_pipelines(d, c, n, ci, NULL, out); FP_OUT; return r;
}
GUEST_BIGSTACK(fp_vkCreateGraphicsPipelines)
// The other calls the host FPCR matters for: (name, return, params, args)
#define GUEST_FP(X) \
    X(vkCreateComputePipelines, VkResult, (VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out), (d, c, n, ci, NULL, out)) \
    X(vkDeviceWaitIdle, VkResult, (VkDevice d), (d)) \
    X(vkWaitForFences, VkResult, (VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t t), (d, n, f, all, t)) \
    X(vkEnumeratePhysicalDevices, VkResult, (VkInstance i, uint32_t *n, VkPhysicalDevice *out), (i, n, out)) \
    X(vkCreatePipelineCache, VkResult, (VkDevice d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *out), (d, ci, NULL, out))
#define UNPAREN(...) __VA_ARGS__
#define FP_WRAP(f, ret, params, args) static PFN_##f fpreal_##f;                                     \
    static ret fp_##f params __attribute__((used));                                                   \
    static ret fp_##f params { FP_IN; ret r = fpreal_##f args; FP_OUT; return r; }                   \
    GUEST_BIGSTACK(fp_##f)
GUEST_FP(FP_WRAP)
#undef FP_WRAP
// The descriptor-array patch (vka_spv_nu_buffers) can only be used when the device enables the two non-uniform list indexing features. Those need Vulkan 1.2,
// or VK_EXT_descriptor_indexing enabled on the device (the guest enables it itself in the latter case); the query needs Vulkan 1.1 or VK_KHR_get_physical_device_properties2.
static int guest_nu_on(void) { static int v = -1; if (v < 0) { const char *s = getenv("DM_VK_GUEST_NU"); v = !(s && !atoi(s)); } return v; }
static int guest_nu_ok;
static uint32_t guest_api = VK_API_VERSION_1_0;   // the API version the guest created its instance with
static int guest_have_gpd2;                      // vkGetPhysicalDeviceFeatures2 (or its KHR form) can be used with that instance
// Hagi's modules carry two illegal layout decorations: an ArrayStride on a struct member (it belongs on the member's array type) and a MatrixStride
// with no RowMajor / ColMajor. NVIDIA tolerates both; Turnip does not lay the same constants out, and Sunshine drew a magnified copy of another part
// of the world as its background until the modules were normalized (vka_spv_layout). DM_VK_GUEST_LAYOUT=0 leaves them as the game made them; =row
// gives the matrices RowMajor instead of the GLSL default ColMajor.
static int guest_layout_on(void) { static int v = -1; if (v < 0) { const char *s = getenv("DM_VK_GUEST_LAYOUT"); v = !(s && !strcmp(s, "0")); } return v; }
static int guest_layout_row(void) { const char *s = getenv("DM_VK_GUEST_LAYOUT"); return s && !strcmp(s, "row"); }
static PFN_vkCreateShaderModule fpreal_vkCreateShaderModule;
static VkResult fp_vkCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out) __attribute__((used));
static VkResult fp_vkCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out) {
    uint32_t *lay = NULL, *nu = NULL; size_t ln = 0, nn = 0; VkShaderModuleCreateInfo patched;
    const uint32_t *code = ci ? ci->pCode : NULL; size_t cn = ci ? ci->codeSize / 4 : 0; char err[128] = "";
    if (guest_layout_on() && code && cn >= 5) {
        lay = vka_spv_layout(code, cn, guest_layout_row(), &ln, err, sizeof err);
        if (lay) { code = lay; cn = ln; }
        else if (err[0]) VRED("guest shader: layout normalization: %s", err);
    }
    if (guest_nu_on() && guest_nu_ok && code && cn >= 5) {
        err[0] = 0;
        nu = vka_spv_nu_buffers(code, cn, &nn, err, sizeof err);
        if (!nu && err[0]) VRED("guest shader: a descriptor array could not be marked NonUniform: %s", err);
        if (nu) { code = nu; cn = nn; }
    }
    if (ci && code != ci->pCode) { patched = *ci; patched.pCode = (uint32_t *)code; patched.codeSize = cn * 4; ci = &patched; }
    FP_IN; VkResult r = fpreal_vkCreateShaderModule(d, ci, NULL, out); FP_OUT;
    free(lay); free(nu);
    return r;
}
GUEST_BIGSTACK(fp_vkCreateShaderModule)
// PEANUTS (Hades): submissions and queue waits hold their queue's lock (queue_lock below): the host's present copy may go on another queue than the
// present's (Hades presents on Turnip's queue family 1, which runs no commands), one the game may be submitting to from another thread
static pthread_mutex_t *queue_lock(VkQueue q);
static PFN_vkQueueSubmit fpreal_vkQueueSubmit; static PFN_vkQueueWaitIdle fpreal_vkQueueWaitIdle;
static VkResult fp_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) __attribute__((used));
static VkResult fp_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    pthread_mutex_t *m = queue_lock(q); pthread_mutex_lock(m);
    FP_IN; VkResult r = fpreal_vkQueueSubmit(q, n, s, f); FP_OUT;
    pthread_mutex_unlock(m); return r;
}
GUEST_BIGSTACK(fp_vkQueueSubmit)
static VkResult fp_vkQueueWaitIdle(VkQueue q) __attribute__((used));
static VkResult fp_vkQueueWaitIdle(VkQueue q) {
    pthread_mutex_t *m = queue_lock(q); pthread_mutex_lock(m);
    FP_IN; VkResult r = fpreal_vkQueueWaitIdle(q); FP_OUT;
    pthread_mutex_unlock(m); return r;
}
GUEST_BIGSTACK(fp_vkQueueWaitIdle)
// vkCreateDevice also remembers the device's physical device: the swapchain wrapper checks the game's transform and alpha against the Android surface.
static PFN_vkCreateDevice fpreal_vkCreateDevice;
static VkPhysicalDevice last_physical; static VkDevice last_device;
static VkResult fp_vkCreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out) __attribute__((used));
static VkResult fp_vkCreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out) {
    // The patch above needs two descriptor-indexing features enabled on the guest's device. They are core in Vulkan 1.2; before that the device must enable
    // VK_EXT_descriptor_indexing, and only the guest can decide to. Add them only where the spec allows it, in the representation the guest already uses,
    // and never write through the guest's own structures (they are const, and may be in read-only memory): a host copy is added when the chain has neither.
    VkPhysicalDeviceDescriptorIndexingFeatures sup, di; VkDeviceCreateInfo ci2; const VkDeviceCreateInfo *use = ci;
    static const char *DI = "VK_EXT_descriptor_indexing";
    int core = guest_api >= VK_API_VERSION_1_2, ext = 0;
    memset(&sup, 0, sizeof sup); sup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
    if (ci) for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) if (ci->ppEnabledExtensionNames[i] && !strcmp(ci->ppEnabledExtensionNames[i], DI)) ext = 1;
    if (guest_nu_on() && ci && (core || ext) && guest_have_gpd2) {
        static PFN_vkGetPhysicalDeviceFeatures2 gf2;
        if (!gf2) gf2 = (PFN_vkGetPhysicalDeviceFeatures2)dlsym(loader, "vkGetPhysicalDeviceFeatures2");
        if (!gf2) gf2 = (PFN_vkGetPhysicalDeviceFeatures2)dlsym(loader, "vkGetPhysicalDeviceFeatures2KHR");
        if (gf2) {
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &sup};
            gf2(p, &f2);
            guest_nu_ok = sup.shaderUniformBufferArrayNonUniformIndexing && sup.shaderStorageBufferArrayNonUniformIndexing;
        }
        if (guest_nu_ok) {
            VkPhysicalDeviceDescriptorIndexingFeatures *gdi = NULL; VkPhysicalDeviceVulkan12Features *g12 = NULL;
            for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
                if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES) gdi = (void *)s;
                else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) g12 = (void *)s;
            }
            if (gdi || g12) {
                // The chain already has the one legal representation. If the guest did not ask for both features, the shaders it made are not written for
                // them and the patch stays off: the guest's structure is not modified.
                VkBool32 have = gdi ? (gdi->shaderUniformBufferArrayNonUniformIndexing && gdi->shaderStorageBufferArrayNonUniformIndexing)
                                    : (g12->shaderUniformBufferArrayNonUniformIndexing && g12->shaderStorageBufferArrayNonUniformIndexing);
                if (!have) {
                    guest_nu_ok = 0;
                    VLOG("guest vkCreateDevice: the guest's own descriptor-indexing structure does not ask for the non-uniform array indexing; no NonUniform patch");
                }
            } else {
                memset(&di, 0, sizeof di); di.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
                di.shaderUniformBufferArrayNonUniformIndexing = VK_TRUE;
                di.shaderStorageBufferArrayNonUniformIndexing = VK_TRUE;
                di.pNext = (void *)ci->pNext;
                ci2 = *ci; ci2.pNext = &di; use = &ci2;
            }
        }
    } else if (guest_nu_on() && ci) {
        VLOG("guest vkCreateDevice: descriptor indexing needs Vulkan 1.2 or %s on the device%s; no NonUniform patch",
             DI, guest_have_gpd2 ? "" : ", and the instance has no features query");
    }
    FP_IN; VkResult r = fpreal_vkCreateDevice(p, use, NULL, out); FP_OUT;
    VLOG("guest vkCreateDevice: %d (%u queue families, %u extensions)", r, ci ? ci->queueCreateInfoCount : 0, ci ? ci->enabledExtensionCount : 0);
    if (r == VK_SUCCESS) { last_physical = p; last_device = *out; }
    return r;
}
GUEST_BIGSTACK(fp_vkCreateDevice)
#define GUEST_WSI(X) X(vkQueuePresentKHR) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkDestroySurfaceKHR) X(vkAcquireNextImageKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkGetSwapchainImagesKHR) X(vkGetDeviceQueue)
#define DECLARE(f) static PFN_##f real_##f;
GUEST_WSI(DECLARE)
#undef DECLARE
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void load_noalloc(void);
static void load_proxy(void);
static void open_loader(void) {
    loader = vka_driver_open();
    if (!loader) loader = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!loader) die("[RED] guest Vulkan: cannot open Android's Vulkan loader: %s", dlerror());
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr");
    create_instance = (PFN_vkCreateInstance)dlsym(loader, "vkCreateInstance");
    enumerate_extensions = (PFN_vkEnumerateInstanceExtensionProperties)dlsym(loader, "vkEnumerateInstanceExtensionProperties");
    compile_pipelines = (PFN_vkCreateGraphicsPipelines)dlsym(loader, "vkCreateGraphicsPipelines");
    if (!compile_pipelines) die("[RED] guest Vulkan: selected loader lacks vkCreateGraphicsPipelines");
    real_gdpa = (PFN_vkGetDeviceProcAddr)dlsym(loader, "vkGetDeviceProcAddr");
#define LOADFP(f, ret, params, args) fpreal_##f = (PFN_##f)dlsym(loader, #f); if (!fpreal_##f) die("[RED] guest Vulkan: selected loader lacks " #f);
    GUEST_FP(LOADFP)
    LOADFP(vkCreateDevice, , , )
    LOADFP(vkCreateShaderModule, , , )
    LOADFP(vkQueueSubmit, , , )
    LOADFP(vkQueueWaitIdle, , , )
#undef LOADFP
#define LOAD(f) real_##f = (PFN_##f)dlsym(loader, #f); if (!real_##f) die("[RED] guest Vulkan: selected loader lacks " #f);
    GUEST_WSI(LOAD)
#undef LOAD
    if (!gipa || !create_instance || !enumerate_extensions) die("[RED] guest Vulkan: selected loader lacks Vulkan instance dispatch");
    load_noalloc();
    load_proxy();
    VLOG("guest Vulkan: Android loader (%s), mapping VI surfaces to the game window", vka_driver_tag() ? vka_driver_tag() : "system");
}

static VkResult enumerate(const char *layer, uint32_t *count, VkExtensionProperties *props) {
    VkResult r = enumerate_extensions(layer, count, props);
    if (props && (r == VK_SUCCESS || r == VK_INCOMPLETE)) guest_extension_names(props, *count);
    return r;
}

static VkResult create(const VkInstanceCreateInfo *in, const VkAllocationCallbacks *alloc, VkInstance *instance) {
    const char *local[8], **names = local;
    if (in->enabledExtensionCount > sizeof local / sizeof *local) {
        names = malloc((size_t)in->enabledExtensionCount * sizeof *names);
        if (!names) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    for (uint32_t i = 0; i < in->enabledExtensionCount; ++i) names[i] = android_extension_name(in->ppEnabledExtensionNames[i]);
    VkInstanceCreateInfo ci = *in;
    ci.ppEnabledExtensionNames = names;
    // Nintendo's own VI swapchain layer (Hagi enables VK_LAYER_NN_vi_swapchain): on the Switch it turns vkCreateXcbSurfaceKHR's VI surfaces into the display
    // path. The host's own WSI does that here (a surface whose Android window is made again, a proxy swapchain, vkCreateAndroidSurfaceKHR), so the layer is
    // dropped: the Android loader has no such layer and answered VK_ERROR_LAYER_NOT_PRESENT (-6), which Hagi did not check (a null instance, then a crash in
    // the SDK). Other layers are passed through as before
    const char *layers[8], **ln = layers;
    if (in->enabledLayerCount > sizeof layers / sizeof *layers) {
        ln = malloc((size_t)in->enabledLayerCount * sizeof *ln);
        if (!ln) { if (names != local) free(names); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    }
    uint32_t nl = 0;
    for (uint32_t i = 0; i < in->enabledLayerCount; ++i) {
        const char *l = in->ppEnabledLayerNames[i];
        if (!strcmp(l, "VK_LAYER_NN_vi_swapchain")) { VLOG("guest vkCreateInstance: layer %s dropped (the host maps VI surfaces to its own window)", l); continue; }
        ln[nl++] = l;
    }
    if (in->enabledLayerCount) VLOG("guest vkCreateInstance: %u layer(s) asked for, %u passed on", in->enabledLayerCount, nl);
    ci.enabledLayerCount = nl;
    ci.ppEnabledLayerNames = nl ? ln : NULL;
    FP_IN; VkResult r = create_instance(&ci, NULL, instance); FP_OUT;
    if (ln != layers) free(ln);
    if (names != local) free(names);
    guest_api = in->pApplicationInfo && in->pApplicationInfo->apiVersion ? in->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    guest_have_gpd2 = guest_api >= VK_API_VERSION_1_1;
    for (uint32_t i = 0; i < in->enabledExtensionCount; ++i)
        if (in->ppEnabledExtensionNames[i] && !strcmp(in->ppEnabledExtensionNames[i], "VK_KHR_get_physical_device_properties2")) guest_have_gpd2 = 1;
    VLOG("guest vkCreateInstance: %d (API %u.%u)", r, VK_API_VERSION_MAJOR(guest_api), VK_API_VERSION_MINOR(guest_api));
    return r;
}

// PEANUTS (Hades): the guest's swapchain outlives the Android window. On the Switch the VI layer never goes away, so a Switch game has no path for a lost
// surface: Hades given VK_ERROR_SURFACE_LOST_KHR after the Home button ... (see the game's README). The guest gets handles of the host's own:
//  - a surface (GSurf) whose Android surface is made again on the window Android gives back;
//  - a swapchain (GSwap) whose images are plain images of the host's (proxies). Each present copies the proxy into an image of the real Android
//    swapchain and presents that. The real swapchain is made again on a new window; while there is none, acquire and present wait (the game is
//    in the background, and the launcher has paused it) in 16 ms slices that never hold the window, so surfaceDestroyed is not held up.
// The guest has exactly the images it asked for (a guest may index its per-frame arrays with the image index) and gets them in turn; the real
// swapchain has as many where Android allows it, more where it does not (Android 15 and later: at least 4). Each present goes to the real image
// its acquire took; after a window change a present may copy into another real image (acquired by the host itself).
// The swap extent is in the same pre-transform buffer coordinates as the VI source crop (not the display size).
enum { GMAX = 8 };
typedef struct GSurf { struct GSurf *next; VkInstance inst; VkSurfaceKHR real; uint64_t epoch; } GSurf;
typedef struct GSwap {
    struct GSwap *next; VkDevice dev; GSurf *surf; VkSwapchainCreateInfoKHR ci; uint32_t asked, want_min;
    VkSwapchainKHR real; uint64_t epoch; uint32_t nreal; VkImage img[GMAX]; VkSemaphore copied[GMAX], acq[GMAX]; uint32_t acq_at;
    VkExtent2D rext;   // the Android swapchain's own extent (the window), which the copy scales the guest's image into
    uint32_t real_of[GMAX]; int real_has[GMAX];   // the Android image the guest image i's acquire took (Android may give more images than the guest asked)
    uint32_t n; VkImage proxy[GMAX]; VkDeviceMemory mem[GMAX]; VkFence done[GMAX]; int busy[GMAX];
    uint32_t family; VkQueue cq; VkCommandPool pool; VkCommandBuffer cb[GMAX];
    uint32_t turn, real_of[GMAX];   // the guest's next image; the real image each guest image was acquired from
} GSwap;
static GSurf *surfaces; static GSwap *swaps;
static pthread_mutex_t present_mu = PTHREAD_MUTEX_INITIALIZER;   // the surface / swapchain lists and every real swapchain call but the acquire
static struct { VkQueue q; uint32_t family; pthread_mutex_t mu; } queues[16] = {[0 ... 15] = {.mu = PTHREAD_MUTEX_INITIALIZER}}; static _Atomic unsigned nqueues;
static pthread_mutex_t other_queue_mu = PTHREAD_MUTEX_INITIALIZER;   // a queue not from vkGetDeviceQueue
static pthread_mutex_t *queue_lock(VkQueue q) {
    unsigned n = atomic_load(&nqueues);
    for (unsigned i = 0; i < n; i++) if (queues[i].q == q) return &queues[i].mu;
    return &other_queue_mu;
}
#define PROXY_FNS(X) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCreateFence) X(vkDestroyFence) X(vkResetFences) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties)
#define PX_DECL(f) static PFN_##f px_##f;
PROXY_FNS(PX_DECL)
#undef PX_DECL
static void load_proxy(void) {
#define PX_LOAD(f) px_##f = (PFN_##f)dlsym(loader, #f); if (!px_##f) die("[RED] guest Vulkan: selected loader lacks " #f);
    PROXY_FNS(PX_LOAD)
#undef PX_LOAD
}
static GSurf *surf_of(VkSurfaceKHR h) { for (GSurf *s = surfaces; s; s = s->next) if ((uint64_t)(uintptr_t)s == (uint64_t)h) return s; return NULL; }
static GSwap *swap_of(VkSwapchainKHR h) { for (GSwap *s = swaps; s; s = s->next) if ((uint64_t)(uintptr_t)s == (uint64_t)h) return s; return NULL; }
static uint64_t now_epoch(void) { uint64_t e; ANativeWindow *w = vka_guest_acquire_window(&e); if (!w) return 0; ANativeWindow_release(w); vka_guest_end_wsi(); return e; }

static VkResult surface(VkInstance instance, const VkViSurfaceCreateInfoNN *in, const VkAllocationCallbacks *alloc, VkSurfaceKHR *out) {
    if (!in || in->sType != VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN || !in->window || in->flags || in->pNext) return VK_ERROR_INITIALIZATION_FAILED;
    // vi::GetNativeWindow returns the guest's VI token, not an ANativeWindow pointer: the Android surface is made on the game window (surf_window)
    GSurf *s = calloc(1, sizeof *s);
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->inst = instance;
    pthread_mutex_lock(&present_mu);
    s->next = surfaces; surfaces = s;
    pthread_mutex_unlock(&present_mu);
    *out = (VkSurfaceKHR)(uintptr_t)s;
    VLOG("guest vkCreateViSurfaceNN: %d", VK_SUCCESS);
    return VK_SUCCESS;
}

// The real swapchain's images, semaphores, the copies' command buffers; under present_mu
static void swap_drop_real(GSwap *s) {
    for (uint32_t i = 0; i < s->n; i++) if (s->busy[i]) { FP_IN; fpreal_vkWaitForFences(s->dev, 1, &s->done[i], VK_TRUE, UINT64_MAX); FP_OUT; s->busy[i] = 0; }
    for (uint32_t i = 0; i < GMAX; i++) s->img[i] = VK_NULL_HANDLE;   // the semaphores stay: a failed present still waits on its semaphore, and they serve the next swapchain
    for (uint32_t i = 0; i < GMAX; i++) s->real_has[i] = 0;   // the guest's acquires belong to the swapchain being dropped
    if (s->real) real_vkDestroySwapchainKHR(s->dev, s->real, NULL);
    s->real = VK_NULL_HANDLE; s->nreal = 0; s->epoch = 0;
}
// The Android surface of the current window for s; under present_mu. 0: no window now
static int surf_window(GSurf *g) {
    uint64_t e; ANativeWindow *w = vka_guest_acquire_window(&e);
    if (!w) return 0;
    if (g->real && g->epoch == e) { ANativeWindow_release(w); vka_guest_end_wsi(); return 1; }
    for (GSwap *s = swaps; s; s = s->next) if (s->surf == g && s->real) swap_drop_real(s);   // made on the old window
    if (g->real) real_vkDestroySurfaceKHR(g->inst, g->real, NULL);
    g->real = VK_NULL_HANDLE;
    PFN_vkCreateAndroidSurfaceKHR fn = (PFN_vkCreateAndroidSurfaceKHR)gipa(g->inst, "vkCreateAndroidSurfaceKHR");
    VkAndroidSurfaceCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, .window = w};
    FP_IN; VkResult r = fn ? fn(g->inst, &ci, NULL, &g->real) : VK_ERROR_EXTENSION_NOT_PRESENT; FP_OUT;
    ANativeWindow_release(w); vka_guest_end_wsi();
    if (r != VK_SUCCESS) { g->real = VK_NULL_HANDLE; VRED("guest Vulkan: the Android surface on window %p: %d", (void *)w, r); return 0; }
    static int n; if (n++ < 8) VLOG("guest surface: Android surface on window %p (window generation %llu)", (void *)w, (unsigned long long)e);
    g->epoch = e;
    return 1;
}
// The real swapchain on the current window, as many images as the guest asked for; under present_mu. 0: no window now
static int swap_window(GSwap *s) {
    if (!surf_window(s->surf)) return 0;
    if (s->real && s->epoch == s->surf->epoch) return 1;
    if (s->real) swap_drop_real(s);
    uint64_t e = s->surf->epoch;
    if (!vka_guest_begin_wsi(e)) return 0;
    VkSwapchainCreateInfoKHR ci = s->ci;
    ci.surface = s->surf->real; ci.oldSwapchain = VK_NULL_HANDLE; ci.minImageCount = s->want_min;
    ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;    uint32_t least = 1;   // the fewest images worth asking Android for
    if (last_physical) {   // Android lists IDENTITY / rotations and OPAQUE / INHERIT; a Switch game may ask for a transform or alpha the Android surface lacks
        VkSurfaceCapabilitiesKHR caps;
        if (real_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(last_physical, ci.surface, &caps) == VK_SUCCESS) {
            // The Android window's own size and no rotation: a swapchain at the guest's smaller extent (1280x720 on a 1920x1080 window) or its INHERIT
            // transform comes back VK_ERROR_OUT_OF_DATE_KHR on the next acquire, and the game would see a swapchain made again every frame. The copy below
            // scales the guest's image into this one, as the NVN present path does (vka_present.c swap_create)
            if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.height != UINT32_MAX) ci.imageExtent = caps.currentExtent;
            if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            else if (!(caps.supportedTransforms & ci.preTransform)) ci.preTransform = caps.currentTransform;
            if (!(caps.supportedCompositeAlpha & ci.compositeAlpha))
                ci.compositeAlpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
            // The surface's minimum is above the guest's ask (Android 15 and later: 4): asking for fewer is outside the spec and gives no fewer images
            if (caps.minImageCount > s->asked) { least = caps.minImageCount; if (ci.minImageCount < least) ci.minImageCount = least; }
            if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) VRED("guest swapchain: the Android surface lists no transfer destination use (0x%x)", caps.supportedUsageFlags);
            static int told; if (told++ < 4) VLOG("guest surface caps: current %ux%u transform 0x%x (supported 0x%x), alpha 0x%x, images %u..%u", caps.currentExtent.width, caps.currentExtent.height,
                 caps.currentTransform, caps.supportedTransforms, caps.supportedCompositeAlpha, caps.minImageCount, caps.maxImageCount);
        }
    }
    // Android's WSI adds the compositor's undequeued buffers and needs its own minimum (3 on this phone): a swapchain made below it came back
    // VK_ERROR_OUT_OF_DATE_KHR on every acquire. The guest keeps its own count (the proxy images); the present remembers which Android image each acquire took
    s->rext = ci.imageExtent;
    FP_IN; VkResult r = real_vkCreateSwapchainKHR(s->dev, &ci, NULL, &s->real); FP_OUT;
    uint32_t n = 0;
    for (int tries = 0; r == VK_SUCCESS && tries < 4; tries++) {
        n = 0; real_vkGetSwapchainImagesKHR(s->dev, s->real, &n, NULL);
        VLOG("guest swapchain: %u images for minImageCount %u (game asked %u)", n, ci.minImageCount, s->asked);
        if (n <= s->asked || ci.minImageCount <= least) break;
        uint32_t want = ci.minImageCount > n - s->asked ? ci.minImageCount - (n - s->asked) : 1;
        real_vkDestroySwapchainKHR(s->dev, s->real, NULL); s->real = VK_NULL_HANDLE;
        ci.minImageCount = want;
        FP_IN; r = real_vkCreateSwapchainKHR(s->dev, &ci, NULL, &s->real); FP_OUT;
    }
    if (r == VK_SUCCESS && (!n || n > GMAX)) { real_vkDestroySwapchainKHR(s->dev, s->real, NULL); r = VK_ERROR_INITIALIZATION_FAILED; }
    if (r == VK_SUCCESS) { s->nreal = n; real_vkGetSwapchainImagesKHR(s->dev, s->real, &s->nreal, s->img); }
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; r == VK_SUCCESS && i < s->nreal; i++) {
        if (!s->copied[i]) r = px_vkCreateSemaphore(s->dev, &sci, NULL, &s->copied[i]);
        if (r == VK_SUCCESS && !s->acq[i]) r = px_vkCreateSemaphore(s->dev, &sci, NULL, &s->acq[i]);
    }
    VLOG("guest vkCreateSwapchainKHR: %d (%ux%u, format %d, %u images, transform 0x%x, present mode %d; Android swapchain under the guest's)", r, ci.imageExtent.width, ci.imageExtent.height,
         ci.imageFormat, s->nreal, ci.preTransform, ci.presentMode);
    vka_guest_end_wsi();
    if (r != VK_SUCCESS) { if (s->real) swap_drop_real(s); s->real = VK_NULL_HANDLE; return 0; }
    s->want_min = ci.minImageCount; s->epoch = e;
    if (s->nreal < s->n) VRED("guest swapchain: %u Android images for the guest's %u", s->nreal, s->n);
    else if (s->nreal > s->n) VLOG("guest swapchain: %u Android images for the guest's %u (the guest gets its own in turn)", s->nreal, s->n);
    return 1;
}

static void swap_free(GSwap *s) {   // under present_mu
    swap_drop_real(s);
    for (uint32_t i = 0; i < GMAX; i++) {
        if (s->copied[i]) px_vkDestroySemaphore(s->dev, s->copied[i], NULL);
        if (s->acq[i]) px_vkDestroySemaphore(s->dev, s->acq[i], NULL);
    }
    for (uint32_t i = 0; i < s->n; i++) {
        if (s->done[i]) px_vkDestroyFence(s->dev, s->done[i], NULL);
        if (s->proxy[i]) px_vkDestroyImage(s->dev, s->proxy[i], NULL);
        if (s->mem[i]) px_vkFreeMemory(s->dev, s->mem[i], NULL);
    }
    if (s->pool) px_vkDestroyCommandPool(s->dev, s->pool, NULL);
    free(s);
}

static void guest_vkDestroySurfaceKHR(VkInstance i, VkSurfaceKHR h, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&present_mu);
    for (GSurf **p = &surfaces; *p; p = &(*p)->next) if ((uint64_t)(uintptr_t)*p == (uint64_t)h) {
        GSurf *g = *p; *p = g->next;
        static int n; if (n++ < 8) VLOG("guest vkDestroySurfaceKHR %p", (void *)g);
        if (g->real) real_vkDestroySurfaceKHR(i, g->real, NULL);
        free(g); break;
    }
    pthread_mutex_unlock(&present_mu);
}

static VkResult guest_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *out) {
    pthread_mutex_lock(&present_mu);
    GSurf *g = surf_of(ci->surface);
    GSwap *s = g && ci->minImageCount && ci->minImageCount <= GMAX ? calloc(1, sizeof *s) : NULL;
    if (!s) { pthread_mutex_unlock(&present_mu); VRED("guest vkCreateSwapchainKHR: unknown surface or %u images", ci->minImageCount); return g ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_SURFACE_LOST_KHR; }
    s->dev = d; s->surf = g; s->ci = *ci; s->ci.pNext = NULL; s->ci.oldSwapchain = VK_NULL_HANDLE; s->ci.flags = 0;
    s->ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; s->ci.queueFamilyIndexCount = 0; s->ci.pQueueFamilyIndices = NULL;
    s->asked = s->want_min = s->n = ci->minImageCount;
    GSwap *old = swap_of(ci->oldSwapchain);
    if (old) { swap_drop_real(old); s->want_min = old->want_min; }   // retired: its images stay the guest's until it destroys it
    // The guest's images: plain device-local images of the swapchain's format, size and use, which a copy reads at the present
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = ci->imageFormat,
        .extent = {ci->imageExtent.width, ci->imageExtent.height, 1}, .mipLevels = 1, .arrayLayers = ci->imageArrayLayers ? ci->imageArrayLayers : 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkPhysicalDeviceMemoryProperties mp = {0};
    if (last_physical) px_vkGetPhysicalDeviceMemoryProperties(last_physical, &mp);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkResult r = VK_SUCCESS;
    for (uint32_t i = 0; r == VK_SUCCESS && i < s->n; i++) {
        r = px_vkCreateImage(d, &ii, NULL, &s->proxy[i]);
        if (r != VK_SUCCESS) break;
        VkMemoryRequirements mr; px_vkGetImageMemoryRequirements(d, s->proxy[i], &mr);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount && type == UINT32_MAX; t++)
            if ((mr.memoryTypeBits >> t & 1) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = t;
        for (uint32_t t = 0; t < 32 && type == UINT32_MAX; t++) if (mr.memoryTypeBits >> t & 1) type = t;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = type};
        r = px_vkAllocateMemory(d, &ai, NULL, &s->mem[i]);
        if (r == VK_SUCCESS) r = px_vkBindImageMemory(d, s->proxy[i], s->mem[i], 0);
        if (r == VK_SUCCESS) r = px_vkCreateFence(d, &fci, NULL, &s->done[i]);
    }
    if (r != VK_SUCCESS) { VRED("guest swapchain: its images: %d", r); swap_free(s); pthread_mutex_unlock(&present_mu); return r; }
    s->next = swaps; swaps = s;
    if (!swap_window(s)) VLOG("guest vkCreateSwapchainKHR: no window now; the Android swapchain is made when one comes");
    pthread_mutex_unlock(&present_mu);
    *out = (VkSwapchainKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

static void guest_vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR h, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&present_mu);
    for (GSwap **p = &swaps; *p; p = &(*p)->next) if ((uint64_t)(uintptr_t)*p == (uint64_t)h) { GSwap *s = *p; *p = s->next; swap_free(s); break; }
    static int n; if (n++ < 8) VLOG("guest vkDestroySwapchainKHR %p", (void *)(uintptr_t)h);
    pthread_mutex_unlock(&present_mu);
}

static VkResult guest_vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR h, uint32_t *n, VkImage *out) {
    pthread_mutex_lock(&present_mu);
    GSwap *s = swap_of(h);
    VkResult r = VK_ERROR_SURFACE_LOST_KHR;
    if (s) {
        if (!out) { *n = s->n; r = VK_SUCCESS; }
        else { uint32_t k = *n < s->n ? *n : s->n; memcpy(out, s->proxy, k * sizeof *out); *n = k; r = k < s->n ? VK_INCOMPLETE : VK_SUCCESS; }
    }
    pthread_mutex_unlock(&present_mu);
    static int told; if (told++ < 6) VLOG("guest vkGetSwapchainImagesKHR %p: %d (%u)", (void *)(uintptr_t)h, r, *n);
    return r;
}

static void guest_vkGetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue *q) {
    real_vkGetDeviceQueue(d, family, index, q);
    pthread_mutex_lock(&present_mu);
    unsigned n = atomic_load(&nqueues), i = 0;
    while (i < n && queues[i].q != *q) i++;
    if (i == n && n < sizeof queues / sizeof *queues) { queues[i].q = *q; queues[i].family = family; atomic_store(&nqueues, n + 1); VLOG("guest vkGetDeviceQueue: family %u queue %u", family, index); }
    pthread_mutex_unlock(&present_mu);
}

// PEANUTS: the guest's surface contract is the Switch's VI layer, not the Android driver's. On the console a Vulkan game enables VK_LAYER_NN_vi_swapchain, and that
// layer answers these queries; the host drops the layer and presents VI surfaces itself, so it must answer them too. A console-first client (Sunshine's Hagi) builds its
// format and present-mode lists from these answers and rejects its own swapchain when they do not match. They also must not depend on the Android window: Sunshine asks
// at nnMain, before the window exists, and the driver's answer then is VK_ERROR_SURFACE_LOST_KHR, which Hagi treats as a fatal init failure. The real Android swapchain
// stays behind the proxy (swap_window), which chooses what the phone surface supports
void dm_vi_layer_size(int *w, int *h);
static void guest_surface_ext(VkExtent2D *e) {
    int w = 0, h = 0; dm_vi_layer_size(&w, &h);
    if (w <= 0 || h <= 0) { w = 1280; h = 720; }   // no VI layer yet (a Vulkan title that never creates one): the handheld output
    e->width = (uint32_t)w; e->height = (uint32_t)h;
}
static VkResult guest_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice d, uint32_t family, VkSurfaceKHR s, VkBool32 *out) {
    (void)d; (void)family; (void)s;
    *out = VK_TRUE;   // present is the host queue's business (swap_window), not the guest queue family's
    return VK_SUCCESS;
}
static VkResult guest_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice d, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *out) {
    (void)d; (void)s; memset(out, 0, sizeof *out);
    guest_surface_ext(&out->currentExtent);
    // A guest may ask for the surface's minimum image count, yet size its per-frame arrays for 3 and index them with the acquired image index.
    // Android 15 and later surfaces report a minimum of 4; the VI contract above is the host's own, so the guest's minimum stays at 3, what
    // Android 13 reports (Hades, 2026-11-30). The guest gets its own images in turn; the real Android swapchain keeps its own minimum (swap_window)
    if (out->minImageCount > 3) out->minImageCount = 3;
    out->minImageExtent = (VkExtent2D){1, 1};
    out->maxImageExtent = (VkExtent2D){out->currentExtent.width > 4096 ? out->currentExtent.width : 4096, out->currentExtent.height > 2160 ? out->currentExtent.height : 2160};
    out->maxImageArrayLayers = 1;
    out->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR | VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR;   // INHERIT: Super Mario Galaxy asserts without it (upstream's hle_vk.m)
    out->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    out->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    out->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    static int told; if (told++ < 4) VLOG("guest surface: VI contract %ux%u, images %u..%u", out->currentExtent.width, out->currentExtent.height, out->minImageCount, out->maxImageCount);
    return VK_SUCCESS;
}
static const VkSurfaceFormatKHR guest_surface_formats[] = {
    {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},   // 37: what Sunshine's Hagi asks for
    {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
};
static VkResult guest_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice d, VkSurfaceKHR s, uint32_t *n, VkSurfaceFormatKHR *out) {
    (void)d; (void)s;
    const uint32_t k = sizeof guest_surface_formats / sizeof *guest_surface_formats;
    if (!out) { *n = k; return VK_SUCCESS; }
    uint32_t m = *n < k ? *n : k; memcpy(out, guest_surface_formats, m * sizeof *out); *n = m;
    return m < k ? VK_INCOMPLETE : VK_SUCCESS;
}
static VkResult guest_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice d, VkSurfaceKHR s, uint32_t *n, VkPresentModeKHR *out) {
    (void)d; (void)s;
    if (!out) { *n = 1; return VK_SUCCESS; }
    if (!*n) return VK_INCOMPLETE;
    *n = 1; out[0] = VK_PRESENT_MODE_FIFO_KHR;   // as upstream's Mac layer: FIFO only, so a console client picks the mode it does there
    return VK_SUCCESS;
}

// A real image for s on the current window, made again if the window changed. idx: the real index. sem / fence: what the acquire signals.
// VK_NOT_READY: no window now (the caller waits). Called without present_mu, takes it to (re)make the swapchain
static VkResult real_acquire(GSwap *s, uint64_t timeout, VkSemaphore sem, VkFence f, uint32_t *idx) {
    pthread_mutex_lock(&present_mu);
    int ok = swap_window(s);
    VkSwapchainKHR real = s->real; uint64_t e = s->epoch;
    pthread_mutex_unlock(&present_mu);
    if (!ok) {
        static int told;
        if (told++ < 6) VLOG("guest swapchain: no window for swap_window (epoch %llu, surf epoch %llu)", (unsigned long long)s->epoch, (unsigned long long)s->surf->epoch);
        return VK_NOT_READY;
    }
    if (!vka_guest_begin_wsi(e)) {
        static int told;
        if (told++ < 6) VLOG("guest swapchain: window went between swap_window and the acquire (epoch %llu)", (unsigned long long)e);
        return VK_NOT_READY;
    }
    FP_IN; VkResult r = real_vkAcquireNextImageKHR(s->dev, real, timeout, sem, f, idx); FP_OUT;
    vka_guest_end_wsi();
    if (r == VK_SUBOPTIMAL_KHR) r = VK_SUCCESS;   // as at present, the image is usable
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) {
        static int n; if (n++ < 8) VLOG("guest swapchain: the Android acquire gave %d: made again on the next window", r);
        pthread_mutex_lock(&present_mu); if (s->real == real) swap_drop_real(s); pthread_mutex_unlock(&present_mu);
        return VK_NOT_READY;
    }
    return r;
}
static void wait_window(void) { struct timespec t = {0, 16000000}; nanosleep(&t, NULL); }

static VkResult guest_vkAcquireNextImageKHR(VkDevice d, VkSwapchainKHR h, uint64_t timeout, VkSemaphore sem, VkFence f, uint32_t *image) {
    pthread_mutex_lock(&present_mu); GSwap *s = swap_of(h); pthread_mutex_unlock(&present_mu);
    if (!s) return VK_ERROR_SURFACE_LOST_KHR;
    const uint64_t slice = 16000000, start = now_ns();
    static int waiting;
    for (;;) {
        uint64_t spent = now_ns() - start, left = timeout == UINT64_MAX ? UINT64_MAX : timeout > spent ? timeout - spent : 0;
        uint32_t j = 0;
        // An infinite acquire on a disappearing window must not deadlock surfaceDestroyed: the driver is asked in slices
        VkResult r = real_acquire(s, left < slice ? left : slice, sem, f, &j);
        if (r == VK_SUCCESS) {
            pthread_mutex_lock(&present_mu);
            uint32_t i = s->turn++ % s->n;   // in turn, as the Switch gives them: Android may have more real images than the guest
            s->real_of[i] = j; s->real_has[i] = 1;
            if (s->busy[i]) { FP_IN; fpreal_vkWaitForFences(s->dev, 1, &s->done[i], VK_TRUE, UINT64_MAX); FP_OUT; }   // the last copy out of this image (a present after a window change)
            pthread_mutex_unlock(&present_mu);
            if (waiting) { VLOG("guest vkAcquireNextImageKHR: a window again after %d waits", waiting); waiting = 0; }
            *image = i;
            return VK_SUCCESS;
        }
        if (r != VK_TIMEOUT && r != VK_NOT_READY) return r;
        if (timeout != UINT64_MAX && now_ns() - start >= timeout) return VK_TIMEOUT;
        if (r == VK_NOT_READY) { if (!waiting++) VLOG("guest vkAcquireNextImageKHR: no window: waiting for one"); wait_window(); }
    }
}

void dm_guest_frame_tick(void);
void dm_vi_layer_crop(int c[4]);
__attribute__((weak)) void peanuts_tick(void);
void dm_fps_lock_tick(void);
// PEANUTS (Hades): frame times between the guest's presents, as the NVN path's summary: every 30 s one line with the window's p50 / p95 / max and the same
// over the whole run (0.25 ms bins up to 250 ms, longer frames in the last bin and in the max). Called under the present statistics lock
static int float_order(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static void guest_frame_times(uint64_t t) {
    enum { WIN = 4096, BINS = 1000 };
    static uint64_t last, win_t0; static float win[WIN]; static unsigned nwin; static uint32_t hist[BINS + 1]; static uint64_t total; static float run_max;
    if (last && t > last) {
        float ms = (float)((t - last) / 1e6);
        if (nwin < WIN) win[nwin++] = ms;
        unsigned b = (unsigned)(ms * 4); hist[b < BINS ? b : BINS]++; total++; if (ms > run_max) run_max = ms;
    }
    last = t;
    if (!win_t0) win_t0 = t;
    if (t - win_t0 < 30000000000ull || !nwin) return;
    qsort(win, nwin, sizeof *win, float_order);
    uint64_t at50 = total / 2, at95 = total * 95 / 100, c = 0; float r50 = 0, r95 = 0; int got50 = 0;
    for (unsigned b = 0; b <= BINS; b++) { c += hist[b]; if (!got50 && c > at50) { r50 = (b + 0.5f) / 4; got50 = 1; } if (c > at95) { r95 = (b + 0.5f) / 4; break; } }
    VLOG("guest frame times: last %.0f s p50 %.2f / p95 %.2f / max %.2f ms (%u frames); run p50 %.2f / p95 %.2f / max %.2f ms (%llu frames)", (t - win_t0) / 1e9,
         win[nwin / 2], win[nwin * 95 / 100], win[nwin - 1], nwin, r50, r95, run_max, (unsigned long long)total);
    win_t0 = t; nwin = 0;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = src, .dstAccessMask = dst, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
    px_vkCmdPipelineBarrier(cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}
// Copy the guest's image i into real image j and submit it on q after the guest's waits (and the host's own acquire, own_acq); under present_mu
static VkResult copy_submit(GSwap *s, VkQueue q, uint32_t i, uint32_t j, const VkPresentInfoKHR *info, VkSemaphore own_acq) {
    if (!s->pool) {
        // The copy goes on a queue whose family runs transfer commands: the present's if it does, else one the game took of a graphics family
        VkQueueFamilyProperties fp[16]; uint32_t nf = 16;
        px_vkGetPhysicalDeviceQueueFamilyProperties(last_physical, &nf, fp);
        uint32_t fam = UINT32_MAX; VkQueue cq = VK_NULL_HANDLE; unsigned nq = atomic_load(&nqueues);
        const VkQueueFlags runs = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        for (unsigned k = 0; k < nq; k++) if (queues[k].q == q && queues[k].family < nf && (fp[queues[k].family].queueFlags & runs)) { cq = q; fam = queues[k].family; }
        for (unsigned k = 0; k < nq && !cq; k++) if (queues[k].family < nf && (fp[queues[k].family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { cq = queues[k].q; fam = queues[k].family; }
        if (!cq) { VRED("guest present: no queue of the game's runs transfer commands (present queue %p)", (void *)q); return VK_ERROR_INITIALIZATION_FAILED; }
        for (unsigned k = 0; k < nq; k++) if (queues[k].q == q) VLOG("guest present: on family %u (flags 0x%x); the copy on family %u (flags 0x%x)%s", queues[k].family,
            queues[k].family < nf ? fp[queues[k].family].queueFlags : 0, fam, fp[fam].queueFlags, cq == q ? "" : ", another queue");
        s->cq = cq;
        VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = fam};
        VkResult r = px_vkCreateCommandPool(s->dev, &pci, NULL, &s->pool);
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = s->n};
        if (r == VK_SUCCESS) r = px_vkAllocateCommandBuffers(s->dev, &ai, s->cb);
        if (r != VK_SUCCESS) { VRED("guest present: the copy's command buffers: %d", r); if (s->pool) px_vkDestroyCommandPool(s->dev, s->pool, NULL); s->pool = VK_NULL_HANDLE; return r; }
        s->family = fam;
    }
    if (s->busy[i]) { FP_IN; fpreal_vkWaitForFences(s->dev, 1, &s->done[i], VK_TRUE, UINT64_MAX); FP_OUT; s->busy[i] = 0; }
    px_vkResetFences(s->dev, 1, &s->done[i]);
    // CommandBuffers are dispatchable: the loader's trampolines need the device's dispatch in them (vkAllocateCommandBuffers did it)
    VkCommandBuffer cb = s->cb[i];
    px_vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    px_vkBeginCommandBuffer(cb, &bi);
    barrier(cb, s->proxy[i], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(cb, s->img[j], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    int xywh[4]; dm_vi_layer_crop(xywh);
    guest_crop_rect cro = guest_buffer_crop(xywh, s->ci.imageExtent.width, s->ci.imageExtent.height);
    int32_t sx0 = cro.right ? cro.left : 0, sy0 = cro.bottom ? cro.top : 0;
    int32_t sx1 = cro.right ? cro.right : (int32_t)s->ci.imageExtent.width, sy1 = cro.bottom ? cro.bottom : (int32_t)s->ci.imageExtent.height;
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx1, sy1, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .dstOffsets = {{0, 0, 0}, {(int32_t)(s->rext.width ? s->rext.width : s->ci.imageExtent.width),
                                                 (int32_t)(s->rext.height ? s->rext.height : s->ci.imageExtent.height), 1}}};
    px_vkCmdBlitImage(cb, s->proxy[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->img[j], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
    barrier(cb, s->img[j], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    barrier(cb, s->proxy[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, 0, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    px_vkEndCommandBuffer(cb);
    VkSemaphore waits[17]; VkPipelineStageFlags stages[17]; uint32_t nw = 0;
    for (uint32_t k = 0; k < info->waitSemaphoreCount && nw < 16; k++) { waits[nw] = info->pWaitSemaphores[k]; stages[nw++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; }
    if (own_acq) { waits[nw] = own_acq; stages[nw++] = VK_PIPELINE_STAGE_TRANSFER_BIT; }
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = nw, .pWaitSemaphores = waits, .pWaitDstStageMask = stages,
        .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &s->copied[j]};
    pthread_mutex_t *m = queue_lock(s->cq); pthread_mutex_lock(m);
    FP_IN; VkResult r = fpreal_vkQueueSubmit(s->cq, 1, &si, s->done[i]); FP_OUT;
    pthread_mutex_unlock(m);
    if (r == VK_SUCCESS) s->busy[i] = 1;
    return r;
}

static VkResult guest_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *info) {
    // PEANUTS (Hades): the host's frame limit (game.tsv fps_limit, DM_FPS_LIMIT, the in-game panel; hle_fpslock.c fps_limit_wait) waits here on the game's
    // thread before the present, as nvnQueuePresentTexture does, and before the window is held (a wait must not hold off surfaceDestroyed)
    dm_fps_lock_tick();
    pthread_mutex_lock(&present_mu);
    GSwap *s = info->swapchainCount == 1 ? swap_of(info->pSwapchains[0]) : NULL;
    if (!s || info->pImageIndices[0] >= s->n) {
        pthread_mutex_unlock(&present_mu);
        VRED("guest vkQueuePresentKHR: %u swapchains (one known one is supported)", info->swapchainCount);
        if (info->pResults) for (uint32_t i = 0; i < info->swapchainCount; ++i) info->pResults[i] = VK_ERROR_SURFACE_LOST_KHR;
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    uint32_t i = info->pImageIndices[0], j = s->real_of[i];
    VkSemaphore own = VK_NULL_HANDLE;
    VkResult r = VK_SUCCESS;
    // The guest's image i goes to the real image its acquire took; Android may give more images than the guest asked, so the mapping is remembered.
    // After a window change that real image is not acquired: the host takes one itself (its own semaphore), waiting for a window as the acquire does
    int same = s->real && s->epoch == s->surf->epoch && s->epoch == now_epoch();
    if (!same) {
        static int waits;
        for (;;) {
            VkSemaphore sem = VK_NULL_HANDLE;
            if (swap_window(s)) { sem = s->acq[s->acq_at++ % s->nreal]; }
            pthread_mutex_unlock(&present_mu);
            r = sem ? real_acquire(s, 16000000, sem, VK_NULL_HANDLE, &j) : VK_NOT_READY;
            pthread_mutex_lock(&present_mu);
            if (r == VK_SUCCESS) { own = sem; break; }
            if (r != VK_TIMEOUT && r != VK_NOT_READY) break;
            if (s != swap_of(info->pSwapchains[0])) { r = VK_ERROR_SURFACE_LOST_KHR; s = NULL; break; }   // destroyed meanwhile
            if (!waits++) VLOG("guest vkQueuePresentKHR: no window: waiting for one");
            pthread_mutex_unlock(&present_mu); wait_window(); pthread_mutex_lock(&present_mu);
        }
        if (r == VK_SUCCESS && waits) { VLOG("guest vkQueuePresentKHR: a window again after %d waits (guest image %u into Android image %u)", waits, i, j); waits = 0; }
    }
    if (r == VK_SUCCESS && !own) {   // the guest's own acquire: the Android image it took, not the guest index
        if (s->real_has[i] && s->real_of[i] < s->nreal) j = s->real_of[i];
        else if (s->nreal != s->n) { VRED("guest present: guest image %u has no Android acquire (%u images)", i, s->nreal); r = VK_ERROR_OUT_OF_DATE_KHR; }
    }
    if (r == VK_SUCCESS) s->real_has[i] = 0;
    ANativeWindow *win = r == VK_SUCCESS ? vka_guest_begin_wsi(s->epoch) : NULL;
    if (r == VK_SUCCESS && !win) {   // the window went since: the host's own acquire semaphore stays signalled, so its slot gets a new one
        r = VK_ERROR_OUT_OF_DATE_KHR;
        if (own) for (uint32_t k = 0; k < GMAX; k++) if (s->acq[k] == own) {
            VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            if (px_vkCreateSemaphore(s->dev, &sci, NULL, &s->acq[k]) != VK_SUCCESS) s->acq[k] = VK_NULL_HANDLE;
        }
        swap_drop_real(s); r = VK_SUCCESS; win = NULL;   // dropped frame; the next acquire waits for the window
        goto done;
    }
    if (r == VK_SUCCESS) {
        // The VI crop goes into the copy's blit (the cropped part of the guest image to the whole window), not through NATIVE_WINDOW_SET_CROP: setting the
        // window's crop made the Android swapchain out of date, so the next acquire came back OUT_OF_DATE and the swapchain was made again about every
        // other frame (Sunshine, 2026-12-07)
        int xywh[4]; dm_vi_layer_crop(xywh);
        guest_crop_rect rect = guest_buffer_crop(xywh, s->ci.imageExtent.width, s->ci.imageExtent.height);
        static int told; if (told++ < 4) VLOG("guest VI source [%d,%d..%d,%d] on %ux%u (empty = full), scaled into the window", rect.left, rect.top, rect.right, rect.bottom, s->ci.imageExtent.width, s->ci.imageExtent.height);
        r = copy_submit(s, q, i, j, info, own);
        if (r == VK_SUCCESS) {
            VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &s->copied[j],
                                   .swapchainCount = 1, .pSwapchains = &s->real, .pImageIndices = &j};
            FP_IN; r = real_vkQueuePresentKHR(q, &pi); FP_OUT;
        }
        vka_guest_end_wsi();
        static int presents; if (presents < 3 || (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)) { if (presents < 50) VLOG("guest vkQueuePresentKHR #%d: %d (guest image %u, Android image %u, %u waits, swapchain %p)", presents, r, i, j, info->waitSemaphoreCount, (void *)s); } presents++;
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) {   // the window went: the next acquire waits for a new one
            static int n; if (n++ < 8) VLOG("guest swapchain: the Android present gave %d: made again on the next window", r);
            swap_drop_real(s);
        }
        // Android reports SUBOPTIMAL when the swapchain's transform or size differs from the window's; the VI layer has no such result and
        // Hades' renderer then tore its frame objects down (a dead command pool reset, SIGSEGV in Turnip). The image was presented
        if (r == VK_SUBOPTIMAL_KHR) { static int told; if (!told++) VLOG("guest vkQueuePresentKHR: SUBOPTIMAL reported to the game as SUCCESS (Android window transform/size differ)"); }
        if (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) r = VK_SUCCESS;
    }
done:
    pthread_mutex_unlock(&present_mu);
    if (info->pResults) info->pResults[0] = r;
    if (r == VK_SUCCESS) {
        static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&mu);  // vka_fps_note normally has one present thread; Vulkan permits several queues.
        vka_fps_note(1, 0);
        guest_frame_times(now_ns());
        pthread_mutex_unlock(&mu);
        dm_guest_frame_tick();
        if (peanuts_tick) peanuts_tick();
    }
    return r;
}

// PEANUTS (Hades): the guest's VkAllocationCallbacks never reach the driver. Hades passes its own allocator; Turnip then placed a command
// buffer over a live command pool's memory (vkResetCommandPool read a COMMAND_BUFFER object, SIGSEGV in libvulkan_freedreno.so, 2026-11-30).
// Every driver object is allocated by the driver itself. Create-shaped: (dispatchable, info, allocator, out); destroy-shaped: (dispatchable, handle, allocator).
#define NA_CREATE(X) X(vkAllocateMemory) X(vkCreateBuffer) X(vkCreateBufferView) X(vkCreateImage) X(vkCreateImageView) X(vkCreateSampler) \
    X(vkCreateFence) X(vkCreateSemaphore) X(vkCreateEvent) X(vkCreateQueryPool) X(vkCreateRenderPass) X(vkCreateFramebuffer) \
    X(vkCreatePipelineLayout) X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkCreatePipelineCache) \
    X(vkCreateDescriptorUpdateTemplate) X(vkCreateSamplerYcbcrConversion) X(vkCreateRenderPass2)
#define NA_DESTROY(X) X(vkFreeMemory) X(vkDestroyBuffer) X(vkDestroyBufferView) X(vkDestroyImage) X(vkDestroyImageView) X(vkDestroySampler) \
    X(vkDestroyFence) X(vkDestroySemaphore) X(vkDestroyEvent) X(vkDestroyQueryPool) X(vkDestroyRenderPass) X(vkDestroyFramebuffer) \
    X(vkDestroyPipelineLayout) X(vkDestroyDescriptorSetLayout) X(vkDestroyDescriptorPool) \
    X(vkDestroyDescriptorUpdateTemplate) X(vkDestroySamplerYcbcrConversion) X(vkDestroyPipeline) X(vkDestroyShaderModule) X(vkDestroyPipelineCache)
#define NA_DESTROY_SELF(X) X(vkDestroyDevice) X(vkDestroyInstance)
typedef VkResult (*na_create_fn)(void *, const void *, const void *, void *);
typedef void (*na_destroy_fn)(void *, uint64_t, const void *);
typedef void (*na_self_fn)(void *, const void *);
#define NA_C(f) static na_create_fn na_real_##f; static VkResult na_##f(void *d, const void *ci, const void *a, void *o) { (void)a; return na_real_##f(d, ci, NULL, o); }
#define NA_D(f) static na_destroy_fn na_real_##f; static void na_##f(void *d, uint64_t h, const void *a) { (void)a; na_real_##f(d, h, NULL); }
#define NA_S(f) static na_self_fn na_real_##f; static void na_##f(void *d, const void *a) { (void)a; na_real_##f(d, NULL); }
NA_CREATE(NA_C) NA_DESTROY(NA_D) NA_DESTROY_SELF(NA_S)
#undef NA_C
#undef NA_D
#undef NA_S
// PEANUTS (Hades): Hades' renderer passes a VkCommandBuffer to vkResetCommandPool (after its first frames; NVIDIA's driver ignores it, Turnip
// dereferences it as a pool: SIGSEGV). Pools and command buffers are tracked; a command buffer given as a pool is reset on its own, an unknown handle is ignored.
typedef struct { uint64_t key; int kind; } track_slot;   // kind 1 = pool, 2 = command buffer
#define TRACK_N 65536
static track_slot track[TRACK_N];
static pthread_mutex_t track_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned track_at(uint64_t k) { return (unsigned)((k >> 4) * 0x9E3779B97F4A7C15ull >> 48) & (TRACK_N - 1); }
static void track_put(uint64_t k, int kind) {
    if (!k) return;
    pthread_mutex_lock(&track_mu);
    for (unsigned i = track_at(k), n = 0; n < TRACK_N; i = (i + 1) & (TRACK_N - 1), n++)
        if (track[i].key == k || track[i].key == 0 || track[i].kind == 0) { track[i].key = k; track[i].kind = kind; break; }
    pthread_mutex_unlock(&track_mu);
}
static int track_get(uint64_t k) {
    int kind = 0;
    pthread_mutex_lock(&track_mu);
    for (unsigned i = track_at(k), n = 0; n < TRACK_N && track[i].key; i = (i + 1) & (TRACK_N - 1), n++)
        if (track[i].key == k) { kind = track[i].kind; break; }
    pthread_mutex_unlock(&track_mu);
    return kind;
}
static void track_del(uint64_t k) {   // a tombstone (kind 0) keeps the probe chain
    pthread_mutex_lock(&track_mu);
    for (unsigned i = track_at(k), n = 0; n < TRACK_N && track[i].key; i = (i + 1) & (TRACK_N - 1), n++)
        if (track[i].key == k) { track[i].kind = 0; break; }
    pthread_mutex_unlock(&track_mu);
}
static PFN_vkCreateCommandPool tr_create_pool; static PFN_vkDestroyCommandPool tr_destroy_pool; static PFN_vkResetCommandPool tr_reset_pool;
static PFN_vkAllocateCommandBuffers tr_alloc_cbs; static PFN_vkFreeCommandBuffers tr_free_cbs; static PFN_vkResetCommandBuffer tr_reset_cb;
static VkResult tr_vkCreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *out) {
    (void)a; VkResult r = tr_create_pool(d, ci, NULL, out);
    if (r == VK_SUCCESS) track_put((uint64_t)*out, 1);
    return r;
}
static void tr_vkDestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) {
    (void)a; if (p) track_del((uint64_t)p); tr_destroy_pool(d, p, NULL);   // (its command buffers stay in the table: a later lookup of a freed one is ignored by the driver's reuse only)
}
static VkResult tr_vkAllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out) {
    VkResult r = tr_alloc_cbs(d, ai, out);
    if (r == VK_SUCCESS) for (uint32_t i = 0; i < ai->commandBufferCount; i++) track_put((uint64_t)(uintptr_t)out[i], 2);
    return r;
}
static void tr_vkFreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cbs) {
    for (uint32_t i = 0; i < n; i++) if (cbs[i]) track_del((uint64_t)(uintptr_t)cbs[i]);
    tr_free_cbs(d, p, n, cbs);
}
static VkResult tr_vkResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) {
    int kind = track_get((uint64_t)p);
    if (kind == 1) return tr_reset_pool(d, p, f);
    static int told[3];
    if (kind == 2) {
        if (told[2]++ < 3) VLOG("guest vkResetCommandPool: handle 0x%llx is a command buffer: reset as one", (unsigned long long)p);
        return tr_reset_cb((VkCommandBuffer)(uintptr_t)p, 0);
    }
    if (told[0]++ < 3) VLOG("guest vkResetCommandPool: unknown handle 0x%llx ignored", (unsigned long long)p);
    return VK_SUCCESS;
}
static void load_noalloc(void) {
    tr_create_pool = (PFN_vkCreateCommandPool)dlsym(loader, "vkCreateCommandPool"); tr_destroy_pool = (PFN_vkDestroyCommandPool)dlsym(loader, "vkDestroyCommandPool");
    tr_reset_pool = (PFN_vkResetCommandPool)dlsym(loader, "vkResetCommandPool"); tr_alloc_cbs = (PFN_vkAllocateCommandBuffers)dlsym(loader, "vkAllocateCommandBuffers");
    tr_free_cbs = (PFN_vkFreeCommandBuffers)dlsym(loader, "vkFreeCommandBuffers"); tr_reset_cb = (PFN_vkResetCommandBuffer)dlsym(loader, "vkResetCommandBuffer");
    if (!tr_create_pool || !tr_destroy_pool || !tr_reset_pool || !tr_alloc_cbs || !tr_free_cbs || !tr_reset_cb) die("[RED] guest Vulkan: selected loader lacks the command pool functions");
#define NA_L(f) na_real_##f = (__typeof__(na_real_##f))dlsym(loader, #f);
    NA_CREATE(NA_L) NA_DESTROY(NA_L) NA_DESTROY_SELF(NA_L)
#undef NA_L
}

// PEANUTS (Hades): the WSI entries, the instance and the VI surface run on the big host stack too (loader and driver code, deep on a fiber).
#define BS_WSI(f) GUEST_BIGSTACK(guest_##f)
GUEST_WSI(BS_WSI)
#undef BS_WSI
GUEST_BIGSTACK(create)
GUEST_BIGSTACK(surface)
// The entries above name these functions only from assembly: keep them (and their names) at -O2.
#define KEEP_WSI(f) (void *)guest_##f,
static void *const keep_bigstack_targets[] __attribute__((used)) = { GUEST_WSI(KEEP_WSI) (void *)create, (void *)surface };
#undef KEEP_WSI

// Only these direct, platform-independent loader exports are exposed. Never resolve arbitrary
// guest strings with dlsym: a handle also searches dependencies. Loader trampolines dispatch on
// VkInstance/VkDevice/VkQueue etc.; no process-global guest instance or device is assumed.
static const char *const direct[] = {
    "vkAllocateCommandBuffers", "vkAllocateDescriptorSets", "vkAllocateMemory", "vkBeginCommandBuffer",
    "vkBindBufferMemory", "vkBindImageMemory", "vkCmdBeginRenderPass", "vkCmdBindDescriptorSets", "vkCmdBindIndexBuffer",
    "vkCmdBindPipeline", "vkCmdBindVertexBuffers", "vkCmdClearAttachments", "vkCmdCopyBufferToImage", "vkCmdCopyImage",
    "vkCmdCopyImageToBuffer", "vkCmdDraw", "vkCmdDrawIndexed", "vkCmdEndRenderPass", "vkCmdPipelineBarrier", "vkCmdResetQueryPool",
    "vkCmdResolveImage", "vkCmdSetBlendConstants", "vkCmdSetScissor", "vkCmdSetStencilReference", "vkCmdSetViewport", "vkCmdWriteTimestamp",
    "vkCreateBuffer", "vkCreateCommandPool", "vkCreateDescriptorPool", "vkCreateDescriptorSetLayout", "vkCreateFence",
    "vkCreateFramebuffer", "vkCreateImage", "vkCreateImageView", "vkCreatePipelineLayout", "vkCreateQueryPool",
    "vkCreateRenderPass", "vkCreateSampler", "vkCreateSemaphore", "vkDestroyBuffer",
    "vkDestroyCommandPool", "vkDestroyDescriptorPool", "vkDestroyDescriptorSetLayout", "vkDestroyDevice", "vkDestroyFence", "vkDestroyFramebuffer",
    "vkDestroyImage", "vkDestroyImageView", "vkDestroyInstance", "vkDestroyPipeline", "vkDestroyPipelineLayout", "vkDestroyQueryPool",
    "vkDestroyRenderPass", "vkDestroySampler", "vkDestroySemaphore", "vkDestroyShaderModule",
    "vkEndCommandBuffer", "vkEnumerateDeviceExtensionProperties", "vkFlushMappedMemoryRanges",
    "vkFreeCommandBuffers", "vkFreeDescriptorSets", "vkFreeMemory", "vkGetBufferMemoryRequirements", "vkGetDeviceQueue", "vkGetImageMemoryRequirements",
    "vkGetPhysicalDeviceFeatures", "vkGetPhysicalDeviceMemoryProperties", "vkGetPhysicalDeviceProperties", "vkGetPhysicalDeviceQueueFamilyProperties",
    "vkGetQueryPoolResults", "vkGetSwapchainImagesKHR", "vkMapMemory",
    "vkResetFences", "vkUnmapMemory", "vkUpdateDescriptorSets",
    // PEANUTS (Hades): the rest of the Vulkan 1.0 / 1.1 core the Android loader exports (Hades imports 100 vk* names, ~72 called in a minute).
    // vkQueueBindSparse and the sparse queries stay out: no Switch game is known to use them.
    "vkCreateBufferView", "vkDestroyBufferView", "vkEnumerateDeviceLayerProperties", "vkEnumerateInstanceLayerProperties", "vkEnumerateInstanceVersion",
    "vkGetFenceStatus", "vkResetCommandPool", "vkResetCommandBuffer", "vkResetDescriptorPool", "vkResetEvent", "vkSetEvent", "vkGetEventStatus",
    "vkCreateEvent", "vkDestroyEvent", "vkGetPhysicalDeviceFormatProperties", "vkGetPhysicalDeviceImageFormatProperties",
    "vkGetPhysicalDeviceFeatures2", "vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceFormatProperties2", "vkGetPhysicalDeviceImageFormatProperties2",
    "vkGetPhysicalDeviceQueueFamilyProperties2", "vkGetPhysicalDeviceMemoryProperties2", "vkGetPhysicalDeviceExternalBufferProperties",
    "vkGetPhysicalDeviceExternalFenceProperties", "vkGetPhysicalDeviceExternalSemaphoreProperties", "vkEnumeratePhysicalDeviceGroups",
    "vkGetDeviceGroupPeerMemoryFeatures", "vkCmdSetDeviceMask", "vkCmdDispatchBase", "vkGetDeviceQueue2", "vkTrimCommandPool",
    "vkBindBufferMemory2", "vkBindImageMemory2", "vkGetBufferMemoryRequirements2", "vkGetImageMemoryRequirements2",
    "vkCreateDescriptorUpdateTemplate", "vkDestroyDescriptorUpdateTemplate", "vkUpdateDescriptorSetWithTemplate", "vkGetDescriptorSetLayoutSupport",
    "vkCreateSamplerYcbcrConversion", "vkDestroySamplerYcbcrConversion",
    "vkDestroyPipelineCache", "vkGetPipelineCacheData", "vkMergePipelineCaches", "vkInvalidateMappedMemoryRanges",
    "vkGetImageSubresourceLayout", "vkGetDeviceMemoryCommitment", "vkGetRenderAreaGranularity",
    "vkCmdBeginQuery", "vkCmdEndQuery", "vkCmdCopyQueryPoolResults", "vkCmdCopyBuffer", "vkCmdCopyBufferToImage", "vkCmdBlitImage",
    "vkCmdUpdateBuffer", "vkCmdFillBuffer", "vkCmdClearColorImage", "vkCmdClearDepthStencilImage", "vkCmdPushConstants",
    "vkCmdSetLineWidth", "vkCmdSetDepthBias", "vkCmdSetDepthBounds", "vkCmdSetStencilCompareMask", "vkCmdSetStencilWriteMask",
    "vkCmdDrawIndirect", "vkCmdDrawIndexedIndirect", "vkCmdDispatch", "vkCmdDispatchIndirect",
    "vkCmdSetEvent", "vkCmdResetEvent", "vkCmdWaitEvents", "vkCmdNextSubpass", "vkCmdExecuteCommands",
};

int vka_guest_enabled(void) {
    return guest_title_selected(getenv("DM_GUEST_VULKAN"), DM_GAME_ID);
}

// The host's own entry for a wrapped name (WSI, VI surface, instance, the FPCR / big-stack calls, the ProcAddr pair); NULL for a plain one
static void *guest_vkGetInstanceProcAddr(VkInstance instance, const char *name);
static void *guest_vkGetDeviceProcAddr(VkDevice device, const char *name);
static void *wrapped(const char *name) {
    if (!strcmp(name, "vkCreateInstance")) return (void *)create_bs;
    if (!strcmp(name, "vkEnumerateInstanceExtensionProperties")) return enumerate;
    if (!strcmp(name, "vkCreateViSurfaceNN")) return (void *)surface_bs;
    if (!strcmp(name, "vkCreateGraphicsPipelines")) return (void *)fp_vkCreateGraphicsPipelines_bs;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return guest_vkGetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return guest_vkGetDeviceProcAddr;
#define TR_W(f) if (!strcmp(name, #f)) return (void *)tr_##f;
    TR_W(vkCreateCommandPool) TR_W(vkDestroyCommandPool) TR_W(vkResetCommandPool) TR_W(vkAllocateCommandBuffers) TR_W(vkFreeCommandBuffers)
#undef TR_W
    // vkCreatePipelineCache is in NA_CREATE (callbacks suppressed) and also in GUEST_FP (big host
    // stack + host FPCR); keep the GUEST_FP wrapper as the entry the guest gets.
    if (!strcmp(name, "vkCreatePipelineCache")) return (void *)fp_vkCreatePipelineCache_bs;
#define NA_W(f) if (!strcmp(name, #f)) return na_real_##f ? (void *)na_##f : NULL;
    NA_CREATE(NA_W) NA_DESTROY(NA_W) NA_DESTROY_SELF(NA_W)
#undef NA_W
#define WRAPPED(f) if (!strcmp(name, #f)) return (void *)guest_##f##_bs;
    GUEST_WSI(WRAPPED)
#undef WRAPPED
#define WRAPPED_FP(f, ret, params, args) if (!strcmp(name, #f)) return (void *)fp_##f##_bs;
    GUEST_FP(WRAPPED_FP)
    WRAPPED_FP(vkCreateDevice, , , )
    WRAPPED_FP(vkCreateShaderModule, , , )
    WRAPPED_FP(vkQueueSubmit, , , )
    WRAPPED_FP(vkQueueWaitIdle, , , )
#undef WRAPPED_FP
    return NULL;
}

static int is_direct(const char *name) {
    for (size_t i = 0; i < sizeof direct / sizeof *direct; ++i) if (!strcmp(name, direct[i])) return 1;
    return 0;
}

// PEANUTS (Hades): the game looks functions up itself (26 vkGetInstanceProcAddr calls in Hades' first minute). Wrapped names get the host's
// entry; any other goes to the driver's own lookup, with a KHR name retried as its core 1.1 name. Each name is logged once per lookup kind.
static void *proc_lookup(const char *kind, const char *name, void *(*real)(const char *)) {
    if (!name) return NULL;
    void *fn = wrapped(name);
    const char *how = "wrapped";
    size_t n = strlen(name);
    if (!fn && n > 3 && n < 128 && !strcmp(name + n - 3, "KHR") && real(name)) {   // a promoted KHR alias of a wrapped core function: the wrapper
        char core[128]; memcpy(core, name, n - 3); core[n - 3] = 0;
        if ((fn = wrapped(core))) how = "wrapped core (alias)";
    }
    if (!fn) { fn = real(name); how = "driver"; }
    if (!fn && n > 3 && n < 128 && !strcmp(name + n - 3, "KHR")) {
        char core[128]; memcpy(core, name, n - 3); core[n - 3] = 0;
        fn = wrapped(core); how = "wrapped core";
        if (!fn) { fn = real(core); how = "driver core"; }
    }
    if (n < 160) VLOG("guest %s %s -> %s%s", kind, name, fn ? how : "NULL", fn ? "" : " (the game gets no function)");
    return fn;
}
static __thread VkInstance lookup_instance;
static __thread VkDevice lookup_device;
static void *real_instance_lookup(const char *name) { return (void *)gipa(lookup_instance, name); }
static void *real_device_lookup(const char *name) { return real_gdpa ? (void *)real_gdpa(lookup_device, name) : NULL; }
static void *guest_vkGetInstanceProcAddr(VkInstance instance, const char *name) {
    lookup_instance = instance;
    return proc_lookup("vkGetInstanceProcAddr", name, real_instance_lookup);
}
static void *guest_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    lookup_device = device;
    return proc_lookup("vkGetDeviceProcAddr", name, real_device_lookup);
}
static void *real_global_lookup(const char *name) { return gipa ? (void *)gipa(NULL, name) : NULL; }

// PEANUTS: AArch32 adapter host lookup (vk_android.h). Same loader open, wrappers and KHR alias handling as the ARM64 path above.
void *vka_guest_host_proc(int scope, void *handle, const char *name) {
    if (!name || !vka_guest_enabled()) return NULL;
    pthread_once(&once, open_loader);
    if (scope == 1) {
        lookup_instance = (VkInstance)handle;
        return proc_lookup("vkGetInstanceProcAddr", name, real_instance_lookup);
    }
    if (scope == 2) {
        lookup_device = (VkDevice)handle;
        return proc_lookup("vkGetDeviceProcAddr", name, real_device_lookup);
    }
    return proc_lookup("vkGetInstanceProcAddr(global)", name, real_global_lookup);
}

void *vka_guest_import(const char *name) {
    if (name[0] != 'v' || name[1] != 'k') return NULL;
    if (!vka_guest_enabled()) return NULL;
    pthread_once(&once, open_loader);
    void *fn = wrapped(name);
    if (strstr(name, "PhysicalDeviceSurface") || strstr(name, "CreateViSurface"))   // PEANUTS: a title that validates the surface before its swapchain (Sunshine): say what it got
        VLOG("guest Vulkan import %s -> %s", name, fn ? "host wrapper" : "not wrapped");
    if (fn) return fn;
    if (!is_direct(name)) { VLOG("guest Vulkan import %s: not on the list (named stub)", name); return NULL; }
    fn = dlsym(loader, name);
    if (!fn) VRED("guest Vulkan: the selected Android loader does not export %s (named stub)", name);
    return fn;
}
#endif
