// Vulkan 1.3 compute bridge implementing metal_bridge.h for Linux.
// Uses buffer device addresses + push constants (zero descriptor sets) and wave32 subgroup control.
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "metal_bridge.h"
#include "vk_defs.h"

static const uint8_t spv_lane_map[]      = {
#embed "kernels_vk/spv/lane_map.spv"
};
static const uint8_t spv_pcm_unfold[]    = {
#embed "kernels_vk/spv/pcm_unfold.spv"
};
static const uint8_t spv_mel_log[]       = {
#embed "kernels_vk/spv/mel_log.spv"
};
static const uint8_t spv_mel_window[]    = {
#embed "kernels_vk/spv/mel_window.spv"
};
static const uint8_t spv_unfold2[]       = {
#embed "kernels_vk/spv/unfold2.spv"
};
static const uint8_t spv_add_ln[]        = {
#embed "kernels_vk/spv/add_ln.spv"
};
static const uint8_t spv_kv_store[]      = {
#embed "kernels_vk/spv/kv_store.spv"
};
static const uint8_t spv_embed_tok[]     = {
#embed "kernels_vk/spv/embed_tok.spv"
};
static const uint8_t spv_pick[]          = {
#embed "kernels_vk/spv/pick.spv"
};
static const uint8_t spv_mm_enc_f16[]    = {
#embed "kernels_vk/spv/mm_enc_f16.spv"
};
static const uint8_t spv_mm_enc_f32[]    = {
#embed "kernels_vk/spv/mm_enc_f32.spv"
};
static const uint8_t spv_mm_dec_f16_r8[] = {
#embed "kernels_vk/spv/mm_dec_f16_r8.spv"
};
static const uint8_t spv_mm_dec_f16_r1[] = {
#embed "kernels_vk/spv/mm_dec_f16_r1.spv"
};
static const uint8_t spv_enc_attn[]      = {
#embed "kernels_vk/spv/enc_attn.spv"
};
static const uint8_t spv_dec_attn[]      = {
#embed "kernels_vk/spv/dec_attn.spv"
};

typedef struct {
    const char *name;
    const uint8_t *spv;
    size_t spv_len;
    uint32_t n_bufs;
    uint32_t buf_slots[6];
    int32_t param_slot;
    uint32_t n_params;
    uint32_t dynamic_tx;
} KernelSpec;

static const KernelSpec KERNELS[] = {
    { "lane_map",      spv_lane_map,      sizeof spv_lane_map,      2, {0, 1, 0, 0, 0, 0}, -1, 0, 0 },
    { "pcm_unfold",    spv_pcm_unfold,    sizeof spv_pcm_unfold,    3, {0, 1, 2, 0, 0, 0},  3, 4, 0 },
    { "mel_log",       spv_mel_log,       sizeof spv_mel_log,       4, {0, 1, 2, 3, 0, 0},  4, 4, 0 },
    { "mel_window",    spv_mel_window,    sizeof spv_mel_window,    2, {0, 1, 0, 0, 0, 0},  2, 5, 0 },
    { "unfold2",       spv_unfold2,       sizeof spv_unfold2,       2, {0, 1, 0, 0, 0, 0},  2, 4, 0 },
    { "add_ln",        spv_add_ln,        sizeof spv_add_ln,        6, {0, 1, 2, 3, 4, 5},  6, 4, 0 },
    { "kv_store",      spv_kv_store,      sizeof spv_kv_store,      4, {0, 1, 2, 3, 0, 0},  4, 5, 0 },
    { "embed_tok",     spv_embed_tok,     sizeof spv_embed_tok,     6, {0, 1, 2, 3, 4, 5},  6, 2, 0 },
    { "pick",          spv_pick,          sizeof spv_pick,          4, {0, 1, 2, 3, 0, 0},  4, 4, 0 },
    { "mm_enc_f16",    spv_mm_enc_f16,    sizeof spv_mm_enc_f16,    4, {0, 1, 2, 4, 0, 0},  3, 4, 0 },
    { "mm_enc_f32",    spv_mm_enc_f32,    sizeof spv_mm_enc_f32,    4, {0, 1, 2, 4, 0, 0},  3, 4, 0 },
    { "mm_dec_f16_r8", spv_mm_dec_f16_r8, sizeof spv_mm_dec_f16_r8, 4, {0, 1, 2, 4, 0, 0},  3, 4, 0 },
    { "mm_dec_f16_r1", spv_mm_dec_f16_r1, sizeof spv_mm_dec_f16_r1, 4, {0, 1, 2, 4, 0, 0},  3, 4, 0 },
    { "enc_attn",      spv_enc_attn,      sizeof spv_enc_attn,      4, {0, 1, 2, 3, 0, 0},  4, 4, 0 },
    { "dec_attn",      spv_dec_attn,      sizeof spv_dec_attn,      6, {0, 1, 2, 3, 5, 6},  4, 4, 1 },
};
#define N_KERNELS (sizeof(KERNELS) / sizeof(KERNELS[0]))

enum {
    WB_KIND_DEV = 1,
    WB_KIND_QUEUE,
    WB_KIND_BUF,
    WB_KIND_LIB,
    WB_KIND_PIPE,
    WB_KIND_RESIDENCY,
    WB_KIND_CB,
    WB_KIND_ENC,
};

typedef struct {
    uint32_t kind;
} WbHdr;

typedef struct {
    WbHdr hdr;
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;
    VkPipelineLayout layout;
    uint32_t qfamily;
    uint32_t has_timestamps;
    float timestamp_period;
    uint32_t need_sg_ctrl;
    uint64_t max_buf_len;
    uint64_t rec_working_set;
    uint64_t allocated;
    VkPhysicalDeviceMemoryProperties mem_props;
} WbDev;

typedef struct {
    WbHdr hdr;
    WbDev *dev;
} WbQueue;

typedef struct {
    WbHdr hdr;
    WbDev *dev;
    uint64_t len;
    uint64_t alloc_len;
    void *mapped;
    uint32_t is_file;
    size_t file_map_len;
    VkBuffer vk_buf;
    VkDeviceMemory vk_mem;
    VkDeviceAddress dev_addr;
} WbBuf;

typedef struct {
    WbHdr hdr;
    WbDev *dev;
    VkShaderModule mods[N_KERNELS];
} WbLib;

typedef struct {
    WbHdr hdr;
    WbDev *dev;
    const KernelSpec *spec;
    VkShaderModule mod;
    uint32_t consts[4];
    size_t n_consts;
    VkPipeline fixed;
    VkPipeline by_sg[33]; // for dynamic_tx: indexed by tx / 32 (1..32)
} WbPipe;

typedef struct {
    WbHdr hdr;
} WbResidency;

typedef struct {
    WbHdr hdr;
    WbDev *dev;
    VkCommandBuffer cmd;
    VkFence fence;
    VkQueryPool qp;
    uint32_t submitted;
} WbCb;

typedef struct {
    WbHdr hdr;
    WbCb *cb;
    WbPipe *pipe;
    VkPipeline bound;
    uint64_t buf_addrs[31];
    uint8_t buf_set[31];
    uint32_t u32s[16];
    int32_t u32_slot;
    size_t u32_count;
} WbEnc;

static _Thread_local char wb_err[2048];
static int32_t wb_fail(const char *msg) {
    if (!msg) msg = "unknown error";
    size_t n = strlen(msg);
    if (n >= sizeof wb_err) n = sizeof wb_err - 1;
    memcpy(wb_err, msg, n);
    wb_err[n] = '\0';
    return -1;
}
static int32_t wb_fail_vk(const char *what, VkResult r) {
    char buf[256];
    snprintf(buf, sizeof buf, "Vulkan %s failed (VkResult %d)", what, (int)r);
    return wb_fail(buf);
}

uint64_t wb_last_error(uint8_t *buf, size_t len) {
    size_t n = strlen(wb_err);
    size_t m = n < len ? n : len;
    if (m) memcpy(buf, wb_err, m);
    return m;
}

static int32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, uint32_t req) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req) return (int32_t)i;
    }
    return -1;
}

static int32_t pick_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, uint32_t prefer_cached) {
    int32_t idx;
    if (prefer_cached) {
        idx = find_mem_type(mp, bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (idx >= 0) return idx;
    }
    idx = find_mem_type(mp, bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (idx >= 0) return idx;
    idx = find_mem_type(mp, bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    return idx;
}

static int32_t alloc_vk_buffer(WbDev *d, uint64_t len, uint32_t prefer_cached,
                               VkBuffer *out_buf, VkDeviceMemory *out_mem, void **out_ptr,
                               VkDeviceAddress *out_addr, uint64_t *out_alloc_len) {
    uint64_t sz = len < 16 ? 16 : ((len + 3u) & ~3ULL);
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sz,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
               | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer vb = 0;
    VkResult r = vkCreateBuffer(d->dev, &bci, NULL, &vb);
    if (r != VK_SUCCESS) return wb_fail_vk("vkCreateBuffer", r);

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d->dev, vb, &req);
    int32_t mt = pick_mem_type(&d->mem_props, req.memoryTypeBits, prefer_cached);
    if (mt < 0) {
        vkDestroyBuffer(d->dev, vb, NULL);
        return wb_fail("no host-visible coherent Vulkan memory type");
    }

    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &afi,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkDeviceMemory mem = 0;
    r = vkAllocateMemory(d->dev, &mai, NULL, &mem);
    if (r != VK_SUCCESS) {
        vkDestroyBuffer(d->dev, vb, NULL);
        return wb_fail_vk("vkAllocateMemory", r);
    }
    r = vkBindBufferMemory(d->dev, vb, mem, 0);
    if (r != VK_SUCCESS) {
        vkFreeMemory(d->dev, mem, NULL);
        vkDestroyBuffer(d->dev, vb, NULL);
        return wb_fail_vk("vkBindBufferMemory", r);
    }
    void *ptr = NULL;
    r = vkMapMemory(d->dev, mem, 0, VK_WHOLE_SIZE, 0, &ptr);
    if (r != VK_SUCCESS) {
        vkFreeMemory(d->dev, mem, NULL);
        vkDestroyBuffer(d->dev, vb, NULL);
        return wb_fail_vk("vkMapMemory", r);
    }
    VkBufferDeviceAddressInfo bdai = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = vb,
    };
    VkDeviceAddress addr = vkGetBufferDeviceAddress(d->dev, &bdai);
    d->allocated += req.size;
    *out_buf = vb;
    *out_mem = mem;
    *out_ptr = ptr;
    *out_addr = addr;
    *out_alloc_len = req.size;
    return 0;
}

static int32_t wb_buf_ensure_gpu(WbBuf *b) {
    if (b->vk_buf) return 0;
    void *gpu_ptr = NULL;
    int32_t rc = alloc_vk_buffer(b->dev, b->len, 0, &b->vk_buf, &b->vk_mem, &gpu_ptr, &b->dev_addr, &b->alloc_len);
    if (rc != 0) return rc;
    if (b->len > 0) memcpy(gpu_ptr, b->mapped, b->len);
    // Keep file mmap for fast cached CPU reads (wb_buffer_read/copy); vk_mem stays mapped for GPU.
    return 0;
}

int32_t wb_device_open(uint64_t *out_dev, uint64_t *out_queue) {
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "whisper.blood",
        .applicationVersion = 1,
        .pEngineName = "whisper.blood",
        .engineVersion = 1,
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkInstance inst = NULL;
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS) return wb_fail_vk("vkCreateInstance", r);

    uint32_t n_phys = 0;
    r = vkEnumeratePhysicalDevices(inst, &n_phys, NULL);
    if (r != VK_SUCCESS || n_phys == 0) {
        vkDestroyInstance(inst, NULL);
        return wb_fail("no Vulkan GPU found");
    }
    if (n_phys > 16) n_phys = 16;
    VkPhysicalDevice phys_list[16];
    vkEnumeratePhysicalDevices(inst, &n_phys, phys_list);

    VkPhysicalDevice best_phys = NULL;
    int best_score = -1;
    uint32_t best_qf = 0;
    uint32_t best_has_ts = 0;
    float best_ts_period = 1.0f;
    uint32_t best_sg_ctrl = 0;
    uint64_t best_max_buf = 0;
    uint64_t best_workset = 0;
    VkPhysicalDeviceMemoryProperties best_mp;
    memset(&best_mp, 0, sizeof best_mp);

    for (uint32_t i = 0; i < n_phys; i++) {
        VkPhysicalDeviceSubgroupSizeControlProperties ssc = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES,
        };
        VkPhysicalDeviceSubgroupProperties sg = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES,
            .pNext = &ssc,
        };
        VkPhysicalDeviceProperties2 p2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &sg,
        };
        vkGetPhysicalDeviceProperties2(phys_list[i], &p2);
        if (p2.properties.apiVersion < VK_API_VERSION_1_3) continue;

        VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
        VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13 };
        VkPhysicalDeviceVulkan11Features f11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12 };
        VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11 };
        vkGetPhysicalDeviceFeatures2(phys_list[i], &f2);

        if (!f2.features.shaderInt64 || !f2.features.shaderInt16) continue;
        if (!f11.storageBuffer16BitAccess) continue;
        if (!f12.shaderFloat16 || !f12.bufferDeviceAddress || !f12.scalarBlockLayout) continue;

        uint32_t need_sg_ctrl = 0;
        if (sg.subgroupSize != 32) {
            if (!f13.subgroupSizeControl || !f13.computeFullSubgroups) continue;
            if (ssc.minSubgroupSize > 32 || ssc.maxSubgroupSize < 32) continue;
            if ((ssc.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) == 0) continue;
            need_sg_ctrl = 1;
        } else if (f13.subgroupSizeControl && f13.computeFullSubgroups &&
                   (ssc.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT)) {
            need_sg_ctrl = 1;
        }

        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys_list[i], &qn, NULL);
        if (qn > 16) qn = 16;
        VkQueueFamilyProperties qf[16];
        vkGetPhysicalDeviceQueueFamilyProperties(phys_list[i], &qn, qf);
        int32_t chosen_q = -1;
        for (uint32_t q = 0; q < qn; q++) {
            if ((qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && qf[q].timestampValidBits > 0) {
                chosen_q = (int32_t)q;
                break;
            }
        }
        if (chosen_q < 0) {
            for (uint32_t q = 0; q < qn; q++) {
                if (qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT) { chosen_q = (int32_t)q; break; }
            }
        }
        if (chosen_q < 0) continue;

        int score = 1;
        if (p2.properties.deviceType == 2) score = 100;      // DISCRETE_GPU
        else if (p2.properties.deviceType == 1) score = 80;  // INTEGRATED_GPU
        else if (p2.properties.deviceType == 3) score = 40;  // VIRTUAL_GPU

        if (score > best_score) {
            best_score = score;
            best_phys = phys_list[i];
            best_qf = (uint32_t)chosen_q;
            best_has_ts = qf[chosen_q].timestampValidBits > 0 ? 1u : 0u;
            best_ts_period = p2.properties.limits.timestampPeriod;
            best_sg_ctrl = need_sg_ctrl;
            best_max_buf = p2.properties.limits.maxStorageBufferRange;
            vkGetPhysicalDeviceMemoryProperties(phys_list[i], &best_mp);
            best_workset = 0;
            for (uint32_t h = 0; h < best_mp.memoryHeapCount; h++) {
                if (best_mp.memoryHeaps[h].flags & 1u) best_workset += best_mp.memoryHeaps[h].size;
            }
        }
    }

    if (!best_phys) {
        vkDestroyInstance(inst, NULL);
        return wb_fail("no Vulkan 1.3 compute GPU with FP16, BDA, and wave32 subgroup support found");
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = best_qf,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkPhysicalDeviceVulkan13Features en13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .subgroupSizeControl = best_sg_ctrl,
        .computeFullSubgroups = best_sg_ctrl,
    };
    VkPhysicalDeviceVulkan12Features en12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &en13,
        .shaderFloat16 = 1,
        .scalarBlockLayout = 1,
        .bufferDeviceAddress = 1,
    };
    VkPhysicalDeviceVulkan11Features en11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &en12,
        .storageBuffer16BitAccess = 1,
    };
    VkPhysicalDeviceFeatures2 en2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &en11,
        .features = { .shaderInt64 = 1, .shaderInt16 = 1 },
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &en2,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev = NULL;
    r = vkCreateDevice(best_phys, &dci, NULL, &dev);
    if (r != VK_SUCCESS) {
        vkDestroyInstance(inst, NULL);
        return wb_fail_vk("vkCreateDevice", r);
    }
    VkQueue queue = NULL;
    vkGetDeviceQueue(dev, best_qf, 0, &queue);

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = best_qf,
    };
    VkCommandPool pool = 0;
    r = vkCreateCommandPool(dev, &cpci, NULL, &pool);
    if (r != VK_SUCCESS) {
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(inst, NULL);
        return wb_fail_vk("vkCreateCommandPool", r);
    }

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = 128,
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout layout = 0;
    r = vkCreatePipelineLayout(dev, &plci, NULL, &layout);
    if (r != VK_SUCCESS) {
        vkDestroyCommandPool(dev, pool, NULL);
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(inst, NULL);
        return wb_fail_vk("vkCreatePipelineLayout", r);
    }

    WbDev *wd = calloc(1, sizeof *wd);
    WbQueue *wq = calloc(1, sizeof *wq);
    if (!wd || !wq) {
        free(wd); free(wq);
        vkDestroyPipelineLayout(dev, layout, NULL);
        vkDestroyCommandPool(dev, pool, NULL);
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(inst, NULL);
        return wb_fail("out of memory");
    }
    wd->hdr.kind = WB_KIND_DEV;
    wd->inst = inst;
    wd->phys = best_phys;
    wd->dev = dev;
    wd->queue = queue;
    wd->pool = pool;
    wd->layout = layout;
    wd->qfamily = best_qf;
    wd->has_timestamps = best_has_ts;
    wd->timestamp_period = best_ts_period;
    wd->need_sg_ctrl = best_sg_ctrl;
    wd->max_buf_len = best_max_buf;
    wd->rec_working_set = best_workset;
    wd->mem_props = best_mp;

    wq->hdr.kind = WB_KIND_QUEUE;
    wq->dev = wd;

    *out_dev = (uint64_t)(uintptr_t)wd;
    *out_queue = (uint64_t)(uintptr_t)wq;
    return 0;
}

uint64_t wb_device_info(uint64_t dev, uint32_t what) {
    WbDev *d = (WbDev *)(uintptr_t)dev;
    switch (what) {
        case 0: return d->max_buf_len;
        case 1: return d->rec_working_set;
        case 2: return d->allocated;
        case 3: return 0; // Apple9 family (macOS only)
        case 5: return (uint64_t)getpagesize();
        default: return 0;
    }
}

int32_t wb_map_file(uint64_t dev, const uint8_t *path, size_t path_len, uint64_t *out_buf, uint64_t *out_file_len) {
    WbDev *d = (WbDev *)(uintptr_t)dev;
    char p[4096];
    if (path_len >= sizeof p) return wb_fail("path too long");
    memcpy(p, path, path_len);
    p[path_len] = '\0';
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return wb_fail(strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return wb_fail("cannot stat model file");
    }
    size_t page = (size_t)getpagesize();
    size_t map_len = ((size_t)st.st_size + page - 1) & ~(page - 1);
    void *m = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return wb_fail(strerror(errno));

    WbBuf *b = calloc(1, sizeof *b);
    if (!b) { munmap(m, map_len); return wb_fail("out of memory"); }
    b->hdr.kind = WB_KIND_BUF;
    b->dev = d;
    b->len = (uint64_t)st.st_size;
    b->mapped = m;
    b->is_file = 1;
    b->file_map_len = map_len;

    *out_buf = (uint64_t)(uintptr_t)b;
    *out_file_len = (uint64_t)st.st_size;
    return 0;
}

int32_t wb_buffer_new(uint64_t dev, uint64_t len, uint64_t *out_buf) {
    WbDev *d = (WbDev *)(uintptr_t)dev;
    WbBuf *b = calloc(1, sizeof *b);
    if (!b) return wb_fail("out of memory");
    b->hdr.kind = WB_KIND_BUF;
    b->dev = d;
    b->len = len;
    int32_t rc = alloc_vk_buffer(d, len, 0, &b->vk_buf, &b->vk_mem, &b->mapped, &b->dev_addr, &b->alloc_len);
    if (rc != 0) { free(b); return rc; }
    // Match Metal's zero-initialized buffer guarantee (used by Model.open for conv1 padding).
    if (len > 0) memset(b->mapped, 0, len);
    *out_buf = (uint64_t)(uintptr_t)b;
    return 0;
}

int32_t wb_buffer_write(uint64_t buf, uint64_t off, const uint8_t *src, size_t len) {
    WbBuf *b = (WbBuf *)(uintptr_t)buf;
    if (b->is_file) return wb_fail("cannot write to read-only mapped file");
    if (off > b->len || len > b->len - off) return wb_fail("buffer write out of range");
    if (len > 0) memcpy((uint8_t *)b->mapped + off, src, len);
    return 0;
}

int32_t wb_buffer_read(uint64_t buf, uint64_t off, uint8_t *dst, size_t len) {
    WbBuf *b = (WbBuf *)(uintptr_t)buf;
    if (off > b->len || len > b->len - off) return wb_fail("buffer read out of range");
    if (len > 0) memcpy(dst, (const uint8_t *)b->mapped + off, len);
    return 0;
}

int32_t wb_buffer_copy(uint64_t src, uint64_t src_off, uint64_t dst, uint64_t dst_off, uint64_t len) {
    WbBuf *s = (WbBuf *)(uintptr_t)src;
    WbBuf *d = (WbBuf *)(uintptr_t)dst;
    if (d->is_file) return wb_fail("cannot copy into read-only mapped file");
    if (src_off > s->len || len > s->len - src_off) return wb_fail("buffer copy: source range out of bounds");
    if (dst_off > d->len || len > d->len - dst_off) return wb_fail("buffer copy: target range out of bounds");
    if (len > 0) memmove((uint8_t *)d->mapped + dst_off, (const uint8_t *)s->mapped + src_off, len);
    return 0;
}

int32_t wb_library_new(uint64_t dev, uint64_t *out_lib) {
    WbDev *d = (WbDev *)(uintptr_t)dev;
    WbLib *l = calloc(1, sizeof *l);
    if (!l) return wb_fail("out of memory");
    l->hdr.kind = WB_KIND_LIB;
    l->dev = d;
    for (size_t i = 0; i < N_KERNELS; i++) {
        VkShaderModuleCreateInfo smci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = KERNELS[i].spv_len,
            .pCode = (const uint32_t *)KERNELS[i].spv,
        };
        VkResult r = vkCreateShaderModule(d->dev, &smci, NULL, &l->mods[i]);
        if (r != VK_SUCCESS) {
            for (size_t j = 0; j < i; j++) vkDestroyShaderModule(d->dev, l->mods[j], NULL);
            free(l);
            return wb_fail_vk("vkCreateShaderModule", r);
        }
    }
    *out_lib = (uint64_t)(uintptr_t)l;
    return 0;
}

static int32_t compile_vk_pipe(WbDev *d, VkShaderModule mod, const uint32_t *consts, size_t n_consts,
                               uint32_t dynamic_tx, uint32_t tx, VkPipeline *out_p) {
    VkSpecializationMapEntry entries[5];
    uint32_t data[5];
    uint32_t n = 0;
    size_t nc = n_consts > 4 ? 4 : n_consts;
    for (size_t i = 0; i < nc; i++) {
        entries[n].constantID = (uint32_t)i;
        entries[n].offset = n * 4;
        entries[n].size = 4;
        data[n] = consts[i];
        n++;
    }
    if (dynamic_tx) {
        entries[n].constantID = 4;
        entries[n].offset = n * 4;
        entries[n].size = 4;
        data[n] = tx;
        n++;
    }
    VkSpecializationInfo si = {
        .mapEntryCount = n,
        .pMapEntries = entries,
        .dataSize = n * 4,
        .pData = data,
    };
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = 32,
    };
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = d->need_sg_ctrl ? &rss : NULL,
            .flags = d->need_sg_ctrl ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0u,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = mod,
            .pName = "main",
            .pSpecializationInfo = n > 0 ? &si : NULL,
        },
        .layout = d->layout,
    };
    VkResult r = vkCreateComputePipelines(d->dev, 0, 1, &cpci, NULL, out_p);
    if (r != VK_SUCCESS) return wb_fail_vk("vkCreateComputePipelines", r);
    return 0;
}

int32_t wb_pipeline_new(uint64_t dev, uint64_t lib, const uint8_t *name, size_t name_len,
                        const uint32_t *consts, size_t n_consts, uint64_t *out_pipe) {
    WbDev *d = (WbDev *)(uintptr_t)dev;
    WbLib *l = (WbLib *)(uintptr_t)lib;
    size_t idx = N_KERNELS;
    for (size_t i = 0; i < N_KERNELS; i++) {
        if (strlen(KERNELS[i].name) == name_len && memcmp(KERNELS[i].name, name, name_len) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == N_KERNELS) return wb_fail("kernel not found");

    WbPipe *p = calloc(1, sizeof *p);
    if (!p) return wb_fail("out of memory");
    p->hdr.kind = WB_KIND_PIPE;
    p->dev = d;
    p->spec = &KERNELS[idx];
    p->mod = l->mods[idx];
    p->n_consts = n_consts > 4 ? 4 : n_consts;
    if (p->n_consts > 0) memcpy(p->consts, consts, p->n_consts * 4);

    if (!p->spec->dynamic_tx) {
        int32_t rc = compile_vk_pipe(d, p->mod, p->consts, p->n_consts, 0, 0, &p->fixed);
        if (rc != 0) { free(p); return rc; }
    }
    *out_pipe = (uint64_t)(uintptr_t)p;
    return 0;
}

uint64_t wb_pipeline_info(uint64_t pipe, uint32_t what) {
    (void)pipe;
    return what == 0 ? 1024 : what == 1 ? 32 : 0;
}

int32_t wb_residency_new(uint64_t dev, uint64_t queue, const uint64_t *bufs, size_t n, uint64_t *out_set) {
    (void)dev; (void)queue; (void)bufs; (void)n;
    WbResidency *rs = calloc(1, sizeof *rs);
    if (!rs) return wb_fail("out of memory");
    rs->hdr.kind = WB_KIND_RESIDENCY;
    *out_set = (uint64_t)(uintptr_t)rs;
    return 0;
}

int32_t wb_cb_begin(uint64_t queue, uint64_t *out_cb, uint64_t *out_enc) {
    WbQueue *wq = (WbQueue *)(uintptr_t)queue;
    WbDev *d = wq->dev;

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = d->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = NULL;
    VkResult r = vkAllocateCommandBuffers(d->dev, &cbai, &cmd);
    if (r != VK_SUCCESS) return wb_fail_vk("vkAllocateCommandBuffers", r);

    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = 0;
    r = vkCreateFence(d->dev, &fci, NULL, &fence);
    if (r != VK_SUCCESS) {
        vkFreeCommandBuffers(d->dev, d->pool, 1, &cmd);
        return wb_fail_vk("vkCreateFence", r);
    }

    VkQueryPool qp = 0;
    if (d->has_timestamps) {
        VkQueryPoolCreateInfo qpci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = 2,
        };
        if (vkCreateQueryPool(d->dev, &qpci, NULL, &qp) != VK_SUCCESS) qp = 0;
    }

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    r = vkBeginCommandBuffer(cmd, &cbbi);
    if (r != VK_SUCCESS) {
        if (qp) vkDestroyQueryPool(d->dev, qp, NULL);
        vkDestroyFence(d->dev, fence, NULL);
        vkFreeCommandBuffers(d->dev, d->pool, 1, &cmd);
        return wb_fail_vk("vkBeginCommandBuffer", r);
    }

    if (qp) {
        vkCmdResetQueryPool(cmd, qp, 0, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
    }

    WbCb *cb = calloc(1, sizeof *cb);
    WbEnc *enc = calloc(1, sizeof *enc);
    if (!cb || !enc) {
        free(cb); free(enc);
        if (qp) vkDestroyQueryPool(d->dev, qp, NULL);
        vkDestroyFence(d->dev, fence, NULL);
        vkFreeCommandBuffers(d->dev, d->pool, 1, &cmd);
        return wb_fail("out of memory");
    }
    cb->hdr.kind = WB_KIND_CB;
    cb->dev = d;
    cb->cmd = cmd;
    cb->fence = fence;
    cb->qp = qp;

    enc->hdr.kind = WB_KIND_ENC;
    enc->cb = cb;
    enc->u32_slot = -1;

    *out_cb = (uint64_t)(uintptr_t)cb;
    *out_enc = (uint64_t)(uintptr_t)enc;
    return 0;
}

int32_t wb_enc_pipeline(uint64_t enc, uint64_t pipe) {
    WbEnc *e = (WbEnc *)(uintptr_t)enc;
    e->pipe = (WbPipe *)(uintptr_t)pipe;
    return 0;
}

int32_t wb_enc_buffer(uint64_t enc, uint32_t index, uint64_t buf, uint64_t off) {
    WbEnc *e = (WbEnc *)(uintptr_t)enc;
    WbBuf *b = (WbBuf *)(uintptr_t)buf;
    if (!b || off >= b->len || index > 30) return wb_fail("bad buffer binding");
    int32_t rc = wb_buf_ensure_gpu(b);
    if (rc != 0) return rc;
    e->buf_addrs[index] = b->dev_addr + off;
    e->buf_set[index] = 1;
    return 0;
}

int32_t wb_enc_u32s(uint64_t enc, uint32_t index, const uint32_t *src, size_t n) {
    WbEnc *e = (WbEnc *)(uintptr_t)enc;
    if (n == 0 || n > 16 || index > 30) return wb_fail("bad params binding");
    memcpy(e->u32s, src, n * 4);
    e->u32_slot = (int32_t)index;
    e->u32_count = n;
    return 0;
}

int32_t wb_enc_threadgroup_mem(uint64_t enc, uint32_t index, uint64_t bytes) {
    (void)enc; (void)index;
    if (bytes % 16 != 0) return wb_fail("threadgroup memory must be a multiple of 16");
    return 0;
}

int32_t wb_enc_dispatch(uint64_t enc, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t tx, uint32_t ty, uint32_t tz) {
    (void)ty; (void)tz;
    WbEnc *e = (WbEnc *)(uintptr_t)enc;
    WbPipe *p = e->pipe;
    if (!p) return wb_fail("no pipeline bound");
    const KernelSpec *spec = p->spec;

    VkPipeline vk_p = p->fixed;
    if (spec->dynamic_tx) {
        if (tx == 0 || tx > 1024 || tx % 32 != 0) return wb_fail("invalid dynamic threadgroup width");
        uint32_t k = tx / 32;
        if (!p->by_sg[k]) {
            int32_t rc = compile_vk_pipe(p->dev, p->mod, p->consts, p->n_consts, 1, tx, &p->by_sg[k]);
            if (rc != 0) return rc;
        }
        vk_p = p->by_sg[k];
    }

    uint8_t pc[128];
    size_t off = 0;
    for (uint32_t i = 0; i < spec->n_bufs; i++) {
        uint32_t slot = spec->buf_slots[i];
        if (!e->buf_set[slot]) return wb_fail("missing buffer binding");
        memcpy(pc + off, &e->buf_addrs[slot], 8);
        off += 8;
    }
    if (spec->n_params > 0) {
        if (e->u32_slot != spec->param_slot || e->u32_count < spec->n_params) {
            return wb_fail("missing params binding");
        }
        memcpy(pc + off, e->u32s, spec->n_params * 4);
        off += spec->n_params * 4;
    }

    VkCommandBuffer cmd = e->cb->cmd;
    if (e->bound != vk_p) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk_p);
        e->bound = vk_p;
    }
    if (off > 0) {
        vkCmdPushConstants(cmd, p->dev->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)off, pc);
    }
    vkCmdDispatch(cmd, gx, gy, gz);
    return 0;
}

int32_t wb_enc_barrier(uint64_t enc) {
    WbEnc *e = (WbEnc *)(uintptr_t)enc;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    vkCmdPipelineBarrier(e->cb->cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
    return 0;
}

int32_t wb_cb_commit(uint64_t cb_h, uint64_t enc_h) {
    WbCb *cb = (WbCb *)(uintptr_t)cb_h;
    WbEnc *enc = (WbEnc *)(uintptr_t)enc_h;
    free(enc);

    // Ensure all shader writes are visible to host reads after fence wait.
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(cb->cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
    if (cb->qp) {
        vkCmdWriteTimestamp(cb->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, cb->qp, 1);
    }
    VkResult r = vkEndCommandBuffer(cb->cmd);
    if (r != VK_SUCCESS) return wb_fail_vk("vkEndCommandBuffer", r);

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb->cmd,
    };
    r = vkQueueSubmit(cb->dev->queue, 1, &si, cb->fence);
    if (r != VK_SUCCESS) return wb_fail_vk("vkQueueSubmit", r);
    cb->submitted = 1;
    return 0;
}

int32_t wb_cb_wait(uint64_t cb_h, uint64_t *t0, uint64_t *t1) {
    WbCb *cb = (WbCb *)(uintptr_t)cb_h;
    WbDev *d = cb->dev;
    VkResult r = vkWaitForFences(d->dev, 1, &cb->fence, 1, UINT64_MAX);
    *t0 = 0;
    *t1 = 0;
    if (r == VK_SUCCESS && cb->qp) {
        uint64_t ts[2] = {0, 0};
        if (vkGetQueryPoolResults(d->dev, cb->qp, 0, 2, sizeof ts, ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            *t0 = (uint64_t)((double)ts[0] * (double)d->timestamp_period);
            *t1 = (uint64_t)((double)ts[1] * (double)d->timestamp_period);
        }
    }
    if (cb->qp) vkDestroyQueryPool(d->dev, cb->qp, NULL);
    vkDestroyFence(d->dev, cb->fence, NULL);
    vkFreeCommandBuffers(d->dev, d->pool, 1, &cb->cmd);
    free(cb);
    if (r != VK_SUCCESS) return wb_fail_vk("vkWaitForFences", r);
    return 0;
}

void wb_release(uint64_t h) {
    if (!h) return;
    WbHdr *hdr = (WbHdr *)(uintptr_t)h;
    switch (hdr->kind) {
        case WB_KIND_BUF: {
            WbBuf *b = (WbBuf *)hdr;
            if (b->is_file && b->mapped) munmap(b->mapped, b->file_map_len);
            if (b->vk_buf) vkDestroyBuffer(b->dev->dev, b->vk_buf, NULL);
            if (b->vk_mem) {
                vkUnmapMemory(b->dev->dev, b->vk_mem);
                vkFreeMemory(b->dev->dev, b->vk_mem, NULL);
                b->dev->allocated -= b->alloc_len;
            }
            free(b);
            break;
        }
        case WB_KIND_PIPE: {
            WbPipe *p = (WbPipe *)hdr;
            if (p->fixed) vkDestroyPipeline(p->dev->dev, p->fixed, NULL);
            for (size_t i = 0; i < 33; i++) {
                if (p->by_sg[i]) vkDestroyPipeline(p->dev->dev, p->by_sg[i], NULL);
            }
            free(p);
            break;
        }
        case WB_KIND_LIB: {
            WbLib *l = (WbLib *)hdr;
            for (size_t i = 0; i < N_KERNELS; i++) {
                if (l->mods[i]) vkDestroyShaderModule(l->dev->dev, l->mods[i], NULL);
            }
            free(l);
            break;
        }
        case WB_KIND_QUEUE:
        case WB_KIND_RESIDENCY:
        case WB_KIND_ENC:
            free(hdr);
            break;
        case WB_KIND_CB: {
            WbCb *cb = (WbCb *)hdr;
            if (cb->qp) vkDestroyQueryPool(cb->dev->dev, cb->qp, NULL);
            if (cb->fence) vkDestroyFence(cb->dev->dev, cb->fence, NULL);
            if (cb->cmd) vkFreeCommandBuffers(cb->dev->dev, cb->dev->pool, 1, &cb->cmd);
            free(cb);
            break;
        }
        case WB_KIND_DEV: {
            WbDev *d = (WbDev *)hdr;
            vkDestroyPipelineLayout(d->dev, d->layout, NULL);
            vkDestroyCommandPool(d->dev, d->pool, NULL);
            vkDestroyDevice(d->dev, NULL);
            vkDestroyInstance(d->inst, NULL);
            free(d);
            break;
        }
        default:
            break;
    }
}
