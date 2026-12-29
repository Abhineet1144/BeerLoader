#define _GNU_SOURCE
#include "bd12.h"


#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Formats ------------------------------------------------------------------- */

int beer_vulkan_pageable_memory(void);
void beer_vulkan_set_memory_priority(VkDeviceMemory memory, float priority);
extern _Thread_local float t_heap_priority;     /* bd12_device.c */
static int image_gpu_written(VkImageUsageFlags usage)
{
    return (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                     VK_IMAGE_USAGE_STORAGE_BIT)) != 0;
}

static VkImageAspectFlags format_aspect(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

void bd12_format_block(VkFormat f, VkImageAspectFlags aspect,
                       uint32_t *block_width, uint32_t *block_height,
                       uint32_t *block_bytes)
{
    uint32_t w = 1, h = 1, bytes = 4;
    if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
        bytes = 1;
    } else if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        bytes = (f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D16_UNORM_S8_UINT) ?
                2 : 4;
    } else if (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK &&
               f <= VK_FORMAT_BC7_SRGB_BLOCK) {
        w = h = 4;
        bytes = (f <= VK_FORMAT_BC1_RGBA_SRGB_BLOCK ||
                 f == VK_FORMAT_BC4_UNORM_BLOCK ||
                 f == VK_FORMAT_BC4_SNORM_BLOCK) ? 8 : 16;
    } else {
        switch (f) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM:
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT:
        case VK_FORMAT_S8_UINT:
            bytes = 1; break;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM:
        case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM:
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_D16_UNORM:
        /* DXGI B5G6R5 / B5G5R5A1 / B4G4R4A4. Without these a copy's bufferRowLength came out half the row
         * (pitch / 4): RDR2's B5G5R5A1 uploads in DX12 mode hung the GPU (NVIDIA Xid 39). */
        case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
        case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
        case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
        case VK_FORMAT_A4R4G4B4_UNORM_PACK16: case VK_FORMAT_A4B4G4R4_UNORM_PACK16:
            bytes = 2; break;
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM:
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R64_UINT: case VK_FORMAT_R64_SINT:   /* sampler-feedback maps */
            bytes = 8; break;
        case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT:
        case VK_FORMAT_R32G32B32_SFLOAT:
            bytes = 12; break;
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
        case VK_FORMAT_R32G32B32A32_SFLOAT:
            bytes = 16; break;
        default:
            bytes = 4; break;
        }
    }
    if (block_width) *block_width = w;
    if (block_height) *block_height = h;
    if (block_bytes) *block_bytes = bytes;
}

/* States -> layouts ------------------------------------------------------------ */

VkImageLayout bd12_layout_for_state(uint32_t state, int ds)
{
    static int all_general = -1;
    if (all_general < 0) all_general = getenv("BEER_BD12_ALL_GENERAL") != NULL;
    if (all_general) return VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (state & BD12_STATE_DEPTH_READ_STENCIL_WRITE) return VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL;
#define MERGE(l)                                                             \
    do {                                                                     \
        if (layout == VK_IMAGE_LAYOUT_UNDEFINED) layout = (l);               \
        else if (layout != (l)) return VK_IMAGE_LAYOUT_GENERAL;              \
    } while (0)
    if (state & BD12_STATE_RENDER_TARGET)
        MERGE(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (state & BD12_STATE_UNORDERED_ACCESS) MERGE(VK_IMAGE_LAYOUT_GENERAL);
    if (state & BD12_STATE_DEPTH_WRITE)
        MERGE(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if (state & BD12_STATE_DEPTH_READ)
        MERGE(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    if (state & (BD12_STATE_NON_PIXEL_SHADER_RESOURCE |
                 BD12_STATE_PIXEL_SHADER_RESOURCE))
        MERGE(ds ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL :
                   VK_IMAGE_LAYOUT_GENERAL);
    if (state & (BD12_STATE_COPY_DEST | BD12_STATE_RESOLVE_DEST))
        MERGE(VK_IMAGE_LAYOUT_GENERAL);
    if (state & (BD12_STATE_COPY_SOURCE | BD12_STATE_RESOLVE_SOURCE))
        MERGE(VK_IMAGE_LAYOUT_GENERAL);
#undef MERGE
    return layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : layout;
}

/* Creation ----------------------------------------------------------------------- */

static VkImageUsageFlags image_usage_for(const BD12ImageDesc *desc)
{
    /* Sampler-feedback maps (R64_UINT): storage atomics and copies only; 64-bit formats need not be sampleable. */
    if (desc->format == VK_FORMAT_R64_UINT)
        return VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (desc->allow_render_target) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (desc->allow_depth_stencil)
        usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (desc->allow_uav) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    /* D3D12 needs no flag for a shading-rate image: any single-sampled 2D R8_UINT texture may be bound with
     * RSSetShadingRateImage. Vulkan requires the usage at creation. */
    const BeerVulkanModern *m = beer_vulkan_modern();
    if (m && m->vrs_tier >= 2 && desc->format == VK_FORMAT_R8_UINT && desc->type == VK_IMAGE_TYPE_2D &&
        desc->samples <= 1)
        usage |= VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
    return usage;
}

/* BEER_BD12_IMAGE_FORMATS=1 (opt-in experiment): image creation closer to vkd3d-proton, so the driver can keep
 * framebuffer/depth compression. Depth-stencil images get no MUTABLE_FORMAT (their views always use the image's own
 * format, see bd12_image_view), and colour images keep MUTABLE_FORMAT but name the formats views may use
 * (VkImageFormatListCreateInfo: the DXGI family of the format). Every Beer image used to be MUTABLE_FORMAT with no
 * list, which NVIDIA must treat as "any size-compatible format". Views in a format outside the list are logged. */
static int image_formats_on(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_IMAGE_FORMATS"); on = v && *v && strcmp(v, "0"); }
    return on;
}
#define FAMILY_MAX 6
static const VkFormat k_families[][FAMILY_MAX] = {
    { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT },
    { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB },
    { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32 },
    { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT },
    { VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT },
    { VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SINT },
    { VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT },
    { VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT },
    { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT },
    { VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT },
    { VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT },
    { VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT },
    { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK },
    { VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK },
    { VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK },
    { VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC4_SNORM_BLOCK },
    { VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC5_SNORM_BLOCK },
    { VK_FORMAT_BC6H_UFLOAT_BLOCK, VK_FORMAT_BC6H_SFLOAT_BLOCK },
    { VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK },
};
#define FAMILY_COUNT (sizeof(k_families) / sizeof(k_families[0]))
static VkImageFormatListCreateInfo g_family_lists[FAMILY_COUNT];
static pthread_once_t g_family_once = PTHREAD_ONCE_INIT;
static void family_init(void)
{
    for (size_t f = 0; f < FAMILY_COUNT; ++f) {
        uint32_t n = 0;
        while (n < FAMILY_MAX && k_families[f][n]) ++n;
        g_family_lists[f] = (VkImageFormatListCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
                                                           .viewFormatCount = n, .pViewFormats = k_families[f] };
    }
}
/* The family list of `format`, NULL when it has none (MUTABLE_FORMAT then stays unrestricted). */
static const VkImageFormatListCreateInfo *family_list(VkFormat format)
{
    pthread_once(&g_family_once, family_init);
    for (size_t f = 0; f < FAMILY_COUNT; ++f)
        for (uint32_t i = 0; i < FAMILY_MAX && k_families[f][i]; ++i)
            if (k_families[f][i] == format) return &g_family_lists[f];
    return NULL;
}
static void family_check_view(VkFormat image_format, VkFormat view_format)
{
    if (!image_formats_on() || image_format == view_format) return;
    const VkImageFormatListCreateInfo *list = family_list(image_format);
    if (!list) return;
    for (uint32_t i = 0; i < list->viewFormatCount; ++i) if (list->pViewFormats[i] == view_format) return;
    static int logged;
    if (logged++ < 32)
        fprintf(stderr, "[BD12] image view format %d outside the format list of its image (format %d)\n",
                (int)view_format, (int)image_format);
}

static VkImageCreateInfo image_create_info(const BD12ImageDesc *desc,
                                           VkImageUsageFlags usage)
{
    const int is_3d = desc->type == VK_IMAGE_TYPE_3D;
    /* BEER_BD12_NO_MUTABLE=1 (experiment): typed colour textures without MUTABLE_FORMAT, which on NVIDIA can keep
     * framebuffer compression; casts of typed formats then have no valid view. */
    static int no_mutable = -1;
    if (no_mutable < 0) no_mutable = getenv("BEER_BD12_NO_MUTABLE") != NULL;
    int mutable_format = !(no_mutable && !desc->typeless && format_aspect(desc->format) == VK_IMAGE_ASPECT_COLOR_BIT);
    const VkImageFormatListCreateInfo *list = NULL;
    if (image_formats_on()) {
        if (format_aspect(desc->format) != VK_IMAGE_ASPECT_COLOR_BIT) mutable_format = 0;
        else if (mutable_format && (list = family_list(desc->format)) && list->viewFormatCount < 2) {
            mutable_format = 0;
            list = NULL;
        }
    }
    VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = (mutable_format ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0) |
                 (desc->cube_compatible ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) |
                 (is_3d && (desc->allow_render_target || desc->allow_uav) ?
                      VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0),
        .imageType = desc->type,
        .format = desc->format,
        .extent = { desc->width, desc->height ? desc->height : 1,
                    is_3d ? desc->depth_or_layers : 1 },
        .mipLevels = desc->mip_levels ? desc->mip_levels : 1,
        .arrayLayers = is_3d ? 1 : (desc->depth_or_layers ? desc->depth_or_layers : 1),
        .samples = desc->samples ? (VkSampleCountFlagBits)desc->samples :
                   VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    BD12_SHARE(info);
    if (mutable_format && list) info.pNext = list;
    return info;
}

int bd12_image_requirements(BD12Device *device, const BD12ImageDesc *desc,
                            VkDeviceSize *size, VkDeviceSize *alignment)
{
    VkImageCreateInfo info = image_create_info(desc, image_usage_for(desc));
    VkImage image;
    if (device->vk.CreateImage(device->device, &info, NULL, &image) !=
        VK_SUCCESS)
        return 0;
    VkMemoryRequirements requirements;
    device->vk.GetImageMemoryRequirements(device->device, image, &requirements);
    device->vk.DestroyImage(device->device, image, NULL);
    *size = requirements.size;
    *alignment = requirements.alignment;
    return 1;
}

/* Resource monitor (bd12.h): counted once it exists, removed in bd12_image_destroy. */
static void mon_add_image(BD12Image *image, VkDeviceSize bytes, int category)
{
    image->mon_bytes = bytes;
    image->mon_cat = (uint8_t)category;
    __atomic_add_fetch(&g_bd12_mon_bytes[category], bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_mon_count[category], 1, __ATOMIC_RELAXED);
    if (image->sparse) return;
    if (image->owns_heap) __atomic_add_fetch(&g_bd12_mon_owned_bytes, image->heap->size, __ATOMIC_RELAXED);
    else __atomic_add_fetch(&g_bd12_mon_placed_bytes, bytes, __ATOMIC_RELAXED);
}

static BD12Image *image_create(BD12Device *device, BD12Heap *heap,
                               VkDeviceSize offset, const BD12ImageDesc *desc,
                               uint32_t initial_state)
{
    if (!device || !desc || (heap && heap->type != BD12_HEAP_DEFAULT))
        return NULL;
    BD12Image *image = calloc(1, sizeof(*image));
    if (!image) return NULL;
    image->device = device;
    image->desc = *desc;
    image->initial_state = initial_state;
    if (desc->type == VK_IMAGE_TYPE_3D && getenv("BEER_BD12_3D_LOG") && device->get_format_properties) {
        /* Volumes are often sampled with linear filtering, which needs FILTER_LINEAR support for the format (else
         * texels come back point-sampled): GoT's volumetric fog is sampled tricubically through bilinear taps. */
        VkFormatProperties props;
        device->get_format_properties(device->physical_device, desc->format, &props);
        fprintf(stderr, "[BD12 3D] %ux%ux%u mips=%u fmt=%d typeless=%d uav=%d linear-filter=%d storage=%d\n",
                desc->width, desc->height, desc->depth_or_layers, desc->mip_levels, (int)desc->format, desc->typeless,
                desc->allow_uav, (props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0,
                (props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0);
    }
    image->aspect = format_aspect(desc->format);
    image->usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (desc->allow_render_target)
        image->usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (desc->allow_depth_stencil)
        image->usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (desc->allow_uav) image->usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (desc->format == VK_FORMAT_R64_UINT) image->usage = image_usage_for(desc);   /* sampler-feedback map */

    VkImageCreateInfo info = image_create_info(desc, image->usage);
    const int is_3d = desc->type == VK_IMAGE_TYPE_3D;
    (void)is_3d;
    image->desc.mip_levels = info.mipLevels;
    image->desc.depth_or_layers = is_3d ? info.extent.depth : info.arrayLayers;
    uint64_t ct0 = bd12_prof_now();
    VkResult result = device->vk.CreateImage(device->device, &info, NULL,
                                             &image->image);
    BD12_CPROF_ADD(BD12_C_IMG_CREATE, ct0);
    if (result != VK_SUCCESS) {
        beer_vulkan_record_result(result, "BD12 image create");
        free(image);
        return NULL;
    }
    VkMemoryRequirements requirements;
    device->vk.GetImageMemoryRequirements(device->device, image->image,
                                          &requirements);
    if (!(requirements.memoryTypeBits &
          (1u << device->memory_type[BD12_HEAP_DEFAULT])))
        goto fail;
    if (heap) {
        /* Placed in an application heap: the application laid the heap out with GetResourceAllocationInfo's
         * size/alignment (bd12_image_requirements). A bigger real size here overlaps the next resource. */
        {
            ct0 = bd12_prof_now();
            static uint32_t checked, mismatched;
            VkDeviceSize est_size = 0, est_align = 0;
            if (__atomic_fetch_add(&checked, 1, __ATOMIC_RELAXED) < 200000 &&
                bd12_image_requirements(device, desc, &est_size, &est_align) &&
                (requirements.size > est_size || requirements.alignment > est_align) &&
                __atomic_fetch_add(&mismatched, 1, __ATOMIC_RELAXED) < 40)
                fprintf(stderr, "[BD12] placed image needs %llu B align %llu, but allocation info said %llu B align %llu "
                        "(%ux%u fmt %d mips %u usage 0x%x offset 0x%llx)\n",
                        (unsigned long long)requirements.size, (unsigned long long)requirements.alignment,
                        (unsigned long long)est_size, (unsigned long long)est_align, desc->width, desc->height,
                        (int)desc->format, desc->mip_levels, image->usage, (unsigned long long)offset);
            BD12_CPROF_ADD(BD12_C_IMG_CHECK, ct0);
        }
        if ((offset % requirements.alignment) ||
            offset + requirements.size > heap->size)
            goto fail;
        if (!heap->block && !heap->high_priority && beer_vulkan_pageable_memory() && image_gpu_written(image->usage)) {
            heap->high_priority = 1;
            beer_vulkan_set_memory_priority(heap->memory, 1.0f);
        }
    } else {
        /* D3D12 zero-initializes committed resources. Games lean on it (accumulation
         * buffers, partially redrawn atlases), and recycled device memory otherwise shows
         * stale pixels from earlier resources. BEER_BD12_NO_IMAGE_ZERO=1 skips the fill.
         * Packed at the image's own alignment: rounding every committed image to 64 KiB and aligning it to a power of
         * two of its size cost Onimusha ~1.8 GB of VRAM at the title (5.6 GB of driver memory for 3.9 GB of heaps;
         * Wine with vkd3d-proton: 2.4 GB for the whole process). BEER_BD12_IMAGE_64K=1 restores the old layout. */
        static int legacy = -1;
        if (legacy < 0) legacy = getenv("BEER_BD12_IMAGE_64K") != NULL;
        const int zero = !getenv("BEER_BD12_NO_IMAGE_ZERO");
        if (legacy) {
            VkDeviceSize size = (requirements.size + 65535) & ~(VkDeviceSize)65535;
            heap = zero ? bd12_heap_create(device, BD12_HEAP_DEFAULT, size)
                        : bd12_heap_create_unzeroed(device, BD12_HEAP_DEFAULT, size);
        } else
        {   /* what the GPU writes stays in video memory; plain textures go to system memory first */
            t_heap_priority = image_gpu_written(image->usage) ? 1.0f : 0.25f;
            heap = bd12_heap_create_for_image(device, requirements.size, requirements.alignment, zero);
            t_heap_priority = 0.0f;
        }
        if (!heap) goto fail;
        image->heap = heap;
        image->owns_heap = 1;
        offset = 0;
    }
    image->heap = heap;
    image->heap_offset = offset;
    ct0 = bd12_prof_now();
    if (((heap->base + offset) % requirements.alignment) ||
        device->vk.BindImageMemory(device->device, image->image, heap->memory,
                                   heap->base + offset) != VK_SUCCESS)
        goto fail;
    BD12_CPROF_ADD(BD12_C_IMG_BIND, ct0);
    image->serial = bd12_live_serial();
    bd12_live_add(image);
    mon_add_image(image, requirements.size, t_bd12_mon_tag >= 0 ? t_bd12_mon_tag :
                  desc->allow_depth_stencil ? BD12_MON_DEPTH : desc->allow_render_target ? BD12_MON_RENDER_TARGET :
                  desc->allow_uav ? BD12_MON_STORAGE_IMAGE : BD12_MON_TEXTURE);
    bd12_capture_volume_live(image, 1);
    return image;

fail:
    if (image->owns_heap) bd12_heap_destroy(image->heap);
    device->vk.DestroyImage(device->device, image->image, NULL);
    free(image);
    return NULL;
}

BD12Image *bd12_image_create_placed(BD12Heap *heap, VkDeviceSize offset,
                                    const BD12ImageDesc *desc,
                                    uint32_t initial_state)
{
    return heap ? image_create(heap->device, heap, offset, desc, initial_state)
                : NULL;
}

BD12Image *bd12_image_create_committed(BD12Device *device,
                                       const BD12ImageDesc *desc,
                                       uint32_t initial_state)
{
    return image_create(device, NULL, 0, desc, initial_state);
}

/* D3D12 reserved resources (CreateReservedResource) as sparse-residency images. Only the tiles the game maps with
 * UpdateTileMappings take memory, from the game's own heaps; fully resident emulation gave every reserved texture
 * its whole size on top of those heaps (Onimusha: 1.38 GB of reserved textures, 272 MB of tiles actually mapped).
 * The packed mip tail (and any metadata) is backed here by private memory, so tile mappings of packed tiles are
 * not needed. The tile layout must be exactly GetResourceTiling's (standard shape, same first packed mip), or
 * the game's tile coordinates would land elsewhere: anything else returns NULL and the caller falls back. */
BD12Image *bd12_image_create_sparse(BD12Device *device, const BD12ImageDesc *desc, uint32_t initial_state,
                                    const uint32_t block[3], uint32_t standard_mips)
{
    const VkPhysicalDeviceFeatures *f = beer_vulkan_enabled_features();
    const int is_3d = desc && desc->type == VK_IMAGE_TYPE_3D;
    if (!device || !desc || !f || !f->sparseBinding || !f->sparseResidencyAliased ||
        !(is_3d ? f->sparseResidencyImage3D : (desc->type == VK_IMAGE_TYPE_2D && f->sparseResidencyImage2D)) ||
        (desc->samples && desc->samples > 1) || format_aspect(desc->format) != VK_IMAGE_ASPECT_COLOR_BIT) {
        static _Atomic int logged;
        if (atomic_fetch_add(&logged, 1) < 4)
            fprintf(stderr, "[BD12] reserved texture fully resident: sparse unavailable (binding %d aliased %d 2D %d "
                    "3D %d, type %d samples %u fmt %d)\n", f ? (int)f->sparseBinding : -1,
                    f ? (int)f->sparseResidencyAliased : -1, f ? (int)f->sparseResidencyImage2D : -1,
                    f ? (int)f->sparseResidencyImage3D : -1, desc ? (int)desc->type : -1, desc ? desc->samples : 0,
                    desc ? (int)desc->format : -1);
        return NULL;
    }
    BD12Image *image = calloc(1, sizeof(*image));
    if (!image) return NULL;
    image->device = device;
    image->desc = *desc;
    image->initial_state = initial_state;
    image->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    image->usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (desc->allow_render_target) image->usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (desc->allow_uav) image->usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageCreateInfo info = image_create_info(desc, image->usage);
    info.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                  VK_IMAGE_CREATE_SPARSE_ALIASED_BIT;
    image->desc.mip_levels = info.mipLevels;
    image->desc.depth_or_layers = is_3d ? info.extent.depth : info.arrayLayers;
    if (device->vk.CreateImage(device->device, &info, NULL, &image->image) != VK_SUCCESS) {
        free(image);
        return NULL;
    }
    const char *why = NULL;
    VkMemoryRequirements requirements;
    device->vk.GetImageMemoryRequirements(device->device, image->image, &requirements);
    VkSparseImageMemoryRequirements sparse[8];
    uint32_t sparse_count = 0;
    device->vk.GetImageSparseMemoryRequirements(device->device, image->image, &sparse_count, NULL);
    if (sparse_count > 8) sparse_count = 8;
    if (sparse_count) device->vk.GetImageSparseMemoryRequirements(device->device, image->image, &sparse_count, sparse);
    const VkSparseImageMemoryRequirements *color = NULL;
    for (uint32_t i = 0; i < sparse_count; ++i)
        if (sparse[i].formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) color = &sparse[i];
    if (!(requirements.memoryTypeBits & (1u << device->memory_type[BD12_HEAP_DEFAULT])) ||
        requirements.alignment > 65536 || 65536 % requirements.alignment)
        why = "memory type or alignment";
    else if (!color)
        why = "no colour sparse requirements";
    else if (color->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT ||
             color->formatProperties.imageGranularity.width != block[0] ||
             color->formatProperties.imageGranularity.height != block[1] ||
             color->formatProperties.imageGranularity.depth != block[2])
        why = "tile shape differs from the D3D12 standard shape";
    else if ((color->imageMipTailFirstLod < info.mipLevels ? color->imageMipTailFirstLod : info.mipLevels) !=
             standard_mips)
        why = "first packed mip differs";
    if (why) {
        static _Atomic uint32_t logged;
        if (atomic_fetch_add(&logged, 1) < 8)
            fprintf(stderr, "[BD12] reserved %ux%ux%u fmt %d mips %u: fully resident (%s; tile %ux%ux%u, tail at mip "
                    "%u, expected %ux%ux%u / %u)\n", desc->width, desc->height, desc->depth_or_layers,
                    (int)desc->format, info.mipLevels, why,
                    color ? color->formatProperties.imageGranularity.width : 0,
                    color ? color->formatProperties.imageGranularity.height : 0,
                    color ? color->formatProperties.imageGranularity.depth : 0,
                    color ? color->imageMipTailFirstLod : 0, block[0], block[1], block[2], standard_mips);
        goto fail;
    }
    /* Private memory for every mip tail: per array layer unless the driver keeps a single tail. */
    {
        const VkDeviceSize align = requirements.alignment;
        VkDeviceSize total = 0;
        uint32_t bind_count = 0;
        for (uint32_t i = 0; i < sparse_count; ++i) {
            const VkSparseImageMemoryRequirements *s = &sparse[i];
            const int metadata = (s->formatProperties.aspectMask & VK_IMAGE_ASPECT_METADATA_BIT) != 0;
            if (!s->imageMipTailSize || (!metadata && s->imageMipTailFirstLod >= info.mipLevels)) continue;
            const int single = is_3d || (s->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT);
            const uint32_t tails = single ? 1u : info.arrayLayers;
            total += (VkDeviceSize)tails * ((s->imageMipTailSize + align - 1) & ~(align - 1));
            bind_count += tails;
        }
        if (bind_count) {
            image->heap = bd12_heap_create_for_image(device, total, align, 1);
            VkSparseMemoryBind *binds = calloc(bind_count, sizeof(*binds));
            if (!image->heap || !binds || (image->heap->base % align)) {
                free(binds);
                why = "mip tail memory";
                goto fail;
            }
            image->owns_heap = 1;
            VkDeviceSize at = 0;
            uint32_t n = 0;
            for (uint32_t i = 0; i < sparse_count; ++i) {
                const VkSparseImageMemoryRequirements *s = &sparse[i];
                const int metadata = (s->formatProperties.aspectMask & VK_IMAGE_ASPECT_METADATA_BIT) != 0;
                if (!s->imageMipTailSize || (!metadata && s->imageMipTailFirstLod >= info.mipLevels)) continue;
                const int single = is_3d || (s->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT);
                const uint32_t tails = single ? 1u : info.arrayLayers;
                for (uint32_t t = 0; t < tails; ++t) {
                    binds[n++] = (VkSparseMemoryBind){
                        .resourceOffset = s->imageMipTailOffset + (VkDeviceSize)t * s->imageMipTailStride,
                        .size = s->imageMipTailSize,
                        .memory = image->heap->memory,
                        .memoryOffset = image->heap->base + at,
                        .flags = metadata ? VK_SPARSE_MEMORY_BIND_METADATA_BIT : 0
                    };
                    at += (s->imageMipTailSize + align - 1) & ~(align - 1);
                }
            }
            /* Bound before the image is returned: later submissions using it come after this wait. */
            const VkSparseImageOpaqueMemoryBindInfo opaque = { .image = image->image, .bindCount = n, .pBinds = binds };
            const VkBindSparseInfo bind = { .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .imageOpaqueBindCount = 1,
                                            .pImageOpaqueBinds = &opaque };
            VkFence fence = VK_NULL_HANDLE;
            const VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            VkResult result = device->vk.CreateFence(device->device, &fence_info, NULL, &fence);
            if (result == VK_SUCCESS) {
                beer_vulkan_queue_lock();
                beer_vulkan_queue_trace_enter(device->queue, "bd12 opaque sparse bind");
    result = device->vk.QueueBindSparse(device->queue, 1, &bind, fence);
    beer_vulkan_queue_trace_leave(device->queue);
                beer_vulkan_queue_unlock();
                if (result == VK_SUCCESS)
                    result = device->vk.WaitForFences(device->device, 1, &fence, VK_TRUE, UINT64_MAX);
                device->vk.DestroyFence(device->device, fence, NULL);
            }
            free(binds);
            if (result != VK_SUCCESS) {
                beer_vulkan_record_result(result, "BD12 sparse mip tail bind");
                why = "mip tail bind";
                goto fail;
            }
        }
    }
    image->sparse = 1;
    memcpy(image->sparse_block, block, sizeof(image->sparse_block));
    image->sparse_tail_lod = standard_mips;
    image->serial = bd12_live_serial();
    bd12_live_add(image);
    mon_add_image(image, requirements.size, BD12_MON_STREAMED_TEXTURE);
    return image;
fail:
    if (image->owns_heap) bd12_heap_destroy(image->heap);
    device->vk.DestroyImage(device->device, image->image, NULL);
    free(image);
    return NULL;
}

void bd12_image_destroy(BD12Image *image)
{
    if (!image) return;
    BD12Device *device = image->device;
    __atomic_sub_fetch(&g_bd12_mon_bytes[image->mon_cat], image->mon_bytes, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&g_bd12_mon_count[image->mon_cat], 1, __ATOMIC_RELAXED);
    if (image->owns_heap && !image->sparse) __atomic_sub_fetch(&g_bd12_mon_owned_bytes, image->heap->size, __ATOMIC_RELAXED);
    else if (!image->sparse) __atomic_sub_fetch(&g_bd12_mon_placed_bytes, image->mon_bytes, __ATOMIC_RELAXED);
    bd12_live_remove(image);
    bd12_capture_volume_live(image, 0);
    bd12_mirror_forget_image(image);
    bd12_db_forget_image(image);
    for (uint32_t i = 0; i < image->view_count; ++i)
        device->vk.DestroyImageView(device->device, image->views[i].view, NULL);
    free(image->views);
    device->vk.DestroyImage(device->device, image->image, NULL);
    if (image->owns_heap) bd12_heap_destroy(image->heap);
    free(image);
}

/* Views -------------------------------------------------------------------------- */

VkImageView bd12_image_view(BD12Image *image, VkImageViewType type,
                            VkFormat format, VkImageAspectFlags aspect,
                            uint32_t base_mip, uint32_t mip_count,
                            uint32_t base_layer, uint32_t layer_count)
{
    return bd12_image_view_swizzled(image, type, format, aspect, base_mip, mip_count,
                                    base_layer, layer_count, 0);
}

VkImageView bd12_image_view_swizzled(BD12Image *image, VkImageViewType type,
                                     VkFormat format, VkImageAspectFlags aspect,
                                     uint32_t base_mip, uint32_t mip_count,
                                     uint32_t base_layer, uint32_t layer_count,
                                     uint32_t swizzle)
{
    BD12Device *device = image->device;
    const uint32_t mips = image->desc.mip_levels;
    /* A 2D or 2D-array view of a 3D image (created 2D_ARRAY_COMPATIBLE, e.g. a render target on one W slice)
     * addresses the depth slices of its single mip level as array layers. */
    const int slices_as_layers = image->desc.type == VK_IMAGE_TYPE_3D &&
        (type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    const uint32_t slice_count = (image->desc.depth_or_layers >> base_mip) ?
                                 (image->desc.depth_or_layers >> base_mip) : 1;
    const uint32_t layers = slices_as_layers ? slice_count :
                            image->desc.type == VK_IMAGE_TYPE_3D ? 1 :
                            image->desc.depth_or_layers;
    if (slices_as_layers) mip_count = 1;
    if (format == VK_FORMAT_UNDEFINED) format = image->desc.format;
    /* D3D12 depth SRVs use colour-typed formats (R32_FLOAT, R16_UNORM, ...);
     * Vulkan requires the image's own depth format with a depth aspect. A
     * colour-format view of a depth image is invalid and makes NVIDIA read
     * the compressed depth surface incorrectly. */
    if (image->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
        format = image->desc.format;
    if (!aspect) {
        aspect = (image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ?
                 VK_IMAGE_ASPECT_DEPTH_BIT : image->aspect;
    }
    if (base_mip >= mips || base_layer >= layers) return VK_NULL_HANDLE;
    if (mip_count == UINT32_MAX || base_mip + mip_count > mips)
        mip_count = mips - base_mip;
    if (layer_count == UINT32_MAX || base_layer + layer_count > layers)
        layer_count = layers - base_layer;

    VkImageView found = VK_NULL_HANDLE;
    pthread_mutex_lock(&device->view_lock);
    for (uint32_t i = 0; i < image->view_count; ++i) {
        const BD12ImageViewEntry *v = &image->views[i];
        if (v->type == type && v->format == format && v->aspect == aspect &&
            v->base_mip == base_mip && v->mip_count == mip_count &&
            v->base_layer == base_layer && v->layer_count == layer_count &&
            v->swizzle == swizzle) {
            found = v->view;
            break;
        }
    }
    if (!found) {
        family_check_view(image->desc.format, format);
        VkImageViewCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = image->image,
            .viewType = type,
            .format = format,
            .components = { (VkComponentSwizzle)(swizzle & 0xff), (VkComponentSwizzle)((swizzle >> 8) & 0xff),
                            (VkComponentSwizzle)((swizzle >> 16) & 0xff), (VkComponentSwizzle)(swizzle >> 24) },
            .subresourceRange = { aspect, base_mip, mip_count, base_layer,
                                  layer_count }
        };
        if (device->vk.CreateImageView(device->device, &info, NULL, &found) ==
            VK_SUCCESS) {
            if (image->view_count == image->view_capacity) {
                uint32_t capacity = image->view_capacity ?
                    image->view_capacity * 2 : 4;
                BD12ImageViewEntry *grown = realloc(image->views,
                                                    capacity * sizeof(*grown));
                if (!grown) {
                    device->vk.DestroyImageView(device->device, found, NULL);
                    found = VK_NULL_HANDLE;
                } else {
                    image->views = grown;
                    image->view_capacity = capacity;
                }
            }
            if (found)
                image->views[image->view_count++] = (BD12ImageViewEntry){
                    type, format, aspect, base_mip, mip_count, base_layer,
                    layer_count, swizzle, found };
        } else {
            found = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&device->view_lock);
    return found;
}

/* Barriers ---------------------------------------------------------------------- */

static int image_is_ds(const BD12Image *image)
{
    return (image->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT |
                             VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
}

static void image_barrier(BD12CmdList *list, BD12Image *image,
                          const VkImageSubresourceRange *range,
                          VkPipelineStageFlags2 src_stage,
                          VkAccessFlags2 src_access, VkImageLayout old_layout,
                          VkPipelineStageFlags2 dst_stage,
                          VkAccessFlags2 dst_access, VkImageLayout new_layout)
{
    VkImageMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image->image,
        .subresourceRange = *range
    };
    bd12_cmd_add_image_barrier(list, &barrier);
}

static VkImageSubresourceRange whole_range(const BD12Image *image)
{
    return (VkImageSubresourceRange){ image->aspect, 0, VK_REMAINING_MIP_LEVELS,
                                      0, VK_REMAINING_ARRAY_LAYERS };
}

/* First command-list use: UNDEFINED -> layout of the creation state. */
void bd12_image_ensure_initialized(BD12CmdList *list, BD12Image *image)
{
    if (__atomic_load_n(&image->initialized, __ATOMIC_ACQUIRE)) return;   /* lock-free fast path */
    BD12Device *device = image->device;
    pthread_mutex_lock(&device->view_lock);
    const int done = image->initialized;
    __atomic_store_n(&image->initialized, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&device->view_lock);
    if (done) return;
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
    bd12_state_sync(image->initial_state, 0, &stage, &access);
    /* The first-use transition must come before any batched transition of this image: record it on its own. */
    const int batching = list->barrier_batching;
    if (batching) { bd12_cmd_barrier_flush(list); list->barrier_batching = 0; }
    const VkImageSubresourceRange range = whole_range(image);
    image_barrier(list, image, &range, VK_PIPELINE_STAGE_2_NONE, 0,
                  VK_IMAGE_LAYOUT_UNDEFINED, stage, access,
                  bd12_layout_for_state(image->initial_state,
                                        image_is_ds(image)));
    list->barrier_batching = batching;
}

typedef struct {
    VkImageAspectFlags aspect;
    uint32_t mip, layer;
} SubresourceInfo;

static SubresourceInfo decode_subresource(const BD12Image *image,
                                          uint32_t subresource)
{
    const uint32_t mips = image->desc.mip_levels;
    const uint32_t layers = image->desc.type == VK_IMAGE_TYPE_3D ? 1 :
                            image->desc.depth_or_layers;
    const uint32_t plane = subresource / (mips * layers);
    const uint32_t rest = subresource % (mips * layers);
    SubresourceInfo info = { image->aspect, rest % mips, rest / mips };
    if (image->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
        info.aspect = plane ? VK_IMAGE_ASPECT_STENCIL_BIT :
                              VK_IMAGE_ASPECT_DEPTH_BIT;
    return info;
}

void bd12_cmd_transition_image(BD12CmdList *list, BD12Image *image,
                               uint32_t subresource, uint32_t before,
                               uint32_t after)
{
    bd12_image_ensure_initialized(list, image);
    if (before == after) return;
    VkPipelineStageFlags2 src_stage, dst_stage;
    VkAccessFlags2 src_access, dst_access;
    bd12_state_sync(before, 1, &src_stage, &src_access);
    bd12_state_sync(after, 0, &dst_stage, &dst_access);
    VkImageSubresourceRange range = whole_range(image);
    if (subresource != BD12_ALL_SUBRESOURCES) {
        const SubresourceInfo s = decode_subresource(image, subresource);
        range = (VkImageSubresourceRange){ s.aspect, s.mip, 1, s.layer, 1 };
    }
    const int ds = image_is_ds(image);
    if (g_bd12_rt_sync_live && image->desc.type == VK_IMAGE_TYPE_3D && image->desc.format == VK_FORMAT_R16_SFLOAT) {
        static int shown;
        if (shown < 12) {
            ++shown;
            fprintf(stderr, "[RT SYNC] %ux%ux%u %x->%x src %llx/%llx dst %llx/%llx\n", image->desc.width, image->desc.height,
                    image->desc.depth_or_layers, before, after, (unsigned long long)src_stage, (unsigned long long)src_access,
                    (unsigned long long)dst_stage, (unsigned long long)dst_access);
        }
    }
    image_barrier(list, image, &range, src_stage, src_access,
                  bd12_layout_for_state(before, ds), dst_stage, dst_access,
                  bd12_layout_for_state(after, ds));
}

void bd12_cmd_uav_barrier_image(BD12CmdList *list, BD12Image *image)
{
    bd12_image_ensure_initialized(list, image);
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
    bd12_state_sync(BD12_STATE_UNORDERED_ACCESS, 0, &stage, &access);
    const VkImageSubresourceRange range = whole_range(image);
    image_barrier(list, image, &range, stage,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_IMAGE_LAYOUT_GENERAL, stage, access,
                  VK_IMAGE_LAYOUT_GENERAL);
}

/* Copies --------------------------------------------------------------------------- */

static VkImageSubresourceLayers copy_layers(const BD12Image *image,
                                            uint32_t subresource)
{
    const SubresourceInfo s = decode_subresource(image, subresource);
    return (VkImageSubresourceLayers){ s.aspect, s.mip, s.layer, 1 };
}

static void copy_geometry(const BD12Image *image, uint32_t depth,
                          uint32_t *out_depth, uint32_t *layer_count)
{
    (void)layer_count;
    *out_depth = image->desc.type == VK_IMAGE_TYPE_3D ? depth : 1;
}

static VkBufferImageCopy buffer_image_region(const BD12Image *image,
                                             BD12ImagePoint at,
                                             VkDeviceSize buffer_offset,
                                             uint32_t row_pitch, uint32_t width,
                                             uint32_t height, uint32_t depth)
{
    VkBufferImageCopy region = { .bufferOffset = buffer_offset };
    region.imageSubresource = copy_layers(image, at.subresource);
    uint32_t block_w, block_bytes;
    bd12_format_block(image->desc.format, region.imageSubresource.aspectMask,
                      &block_w, NULL, &block_bytes);
    region.bufferRowLength = row_pitch / block_bytes * block_w;
    region.bufferImageHeight = 0;
    region.imageOffset = (VkOffset3D){ at.x, at.y, at.z };
    uint32_t d, unused;
    copy_geometry(image, depth, &d, &unused);
    /* D3D12 footprints of block-compressed mips are whole blocks (a 2x2 BC mip is a 4x4 footprint); Vulkan wants the
     * copy to end at the mip's edge instead, so the extent is clipped to the subresource. */
    const uint32_t mip = region.imageSubresource.mipLevel;
    const uint32_t mip_w = image->desc.width >> mip ? image->desc.width >> mip : 1;
    const uint32_t mip_h = image->desc.height >> mip ? image->desc.height >> mip : 1;
    if (at.x >= 0 && (uint32_t)at.x < mip_w && width > mip_w - (uint32_t)at.x) width = mip_w - (uint32_t)at.x;
    if (at.y >= 0 && (uint32_t)at.y < mip_h && height > mip_h - (uint32_t)at.y) height = mip_h - (uint32_t)at.y;
    if (image->desc.type == VK_IMAGE_TYPE_3D) {
        const uint32_t mip_d = image->desc.depth_or_layers >> mip ? image->desc.depth_or_layers >> mip : 1;
        if (at.z >= 0 && (uint32_t)at.z < mip_d && d > mip_d - (uint32_t)at.z) d = mip_d - (uint32_t)at.z;
    }
    region.imageExtent = (VkExtent3D){ width, height, d };
    return region;
}

void bd12_cmd_copy_buffer_to_image(BD12CmdList *list, BD12Image *dst,
                                   BD12ImagePoint at, BD12Buffer *src,
                                   VkDeviceSize src_offset, uint32_t row_pitch,
                                   uint32_t width, uint32_t height,
                                   uint32_t depth)
{
    bd12_cmd_end_rendering(list);
    bd12_image_ensure_initialized(list, dst);
    if (getenv("BEER_BD12_RES_LOG") && width >= 480)
        fprintf(stderr, "[BD12 RES] copy buffer->image %ux%u fmt=%d pitch=%u dst-subres=%u\n", width, height, (int)dst->desc.format, row_pitch, at.subresource);
    const VkBufferImageCopy region = buffer_image_region(
        dst, at, src_offset, row_pitch, width, height, depth);
    bd12_cmd_record_flight_op(list, BD12_FLIGHT_COPY_BUFFER_IMAGE, 0,
        (uint64_t)width * height * depth, width, height, depth);
    list->device->vk.CmdCopyBufferToImage(
        list->command_buffer, src->buffer, dst->image,
        VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

void bd12_cmd_copy_image_to_buffer(BD12CmdList *list, BD12Buffer *dst,
                                   VkDeviceSize dst_offset, uint32_t row_pitch,
                                   BD12Image *src, BD12ImagePoint from,
                                   uint32_t width, uint32_t height,
                                   uint32_t depth)
{
    if (dst->heap && dst->heap->type == BD12_HEAP_READBACK && getenv("BEER_BD12_RB_LOG"))
        fprintf(stderr, "[RB] image->readback %ux%ux%u fmt=%d\n", width, height, depth,
                (int)src->desc.format);
    bd12_cmd_end_rendering(list);
    bd12_image_ensure_initialized(list, src);
    const VkBufferImageCopy region = buffer_image_region(
        src, from, dst_offset, row_pitch, width, height, depth);
    bd12_cmd_record_flight_op(list, BD12_FLIGHT_COPY_IMAGE_BUFFER, 0,
        (uint64_t)width * height * depth, width, height, depth);
    list->device->vk.CmdCopyImageToBuffer(
        list->command_buffer, src->image, VK_IMAGE_LAYOUT_GENERAL,
        dst->buffer, 1, &region);
}

static void copy_image_impl(BD12CmdList *list, BD12Image *dst, BD12ImagePoint at,
                            BD12Image *src, BD12ImagePoint from, uint32_t width,
                            uint32_t height, uint32_t depth, int both_aspects);

void bd12_cmd_copy_image(BD12CmdList *list, BD12Image *dst, BD12ImagePoint at,
                         BD12Image *src, BD12ImagePoint from, uint32_t width,
                         uint32_t height, uint32_t depth)
{
    copy_image_impl(list, dst, at, src, from, width, height, depth, 0);
}

/* Depth and stencil of one mip/layer in a single vkCmdCopyImage (`at`/`from` name the depth plane's subresource).
 * A whole-resource copy of a depth-stencil image otherwise costs two full-image copies, one per plane. */
void bd12_cmd_copy_image_depth_stencil(BD12CmdList *list, BD12Image *dst, BD12ImagePoint at,
                                       BD12Image *src, BD12ImagePoint from, uint32_t width,
                                       uint32_t height, uint32_t depth)
{
    copy_image_impl(list, dst, at, src, from, width, height, depth, 1);
}

static void copy_image_impl(BD12CmdList *list, BD12Image *dst, BD12ImagePoint at,
                            BD12Image *src, BD12ImagePoint from, uint32_t width,
                            uint32_t height, uint32_t depth, int both_aspects)
{
    bd12_cmd_end_rendering(list);
    bd12_image_ensure_initialized(list, dst);
    bd12_image_ensure_initialized(list, src);
    uint32_t d, unused;
    copy_geometry(src, depth, &d, &unused);
    if (bd12_trace_active() && getenv("BEER_BD12_COPY_LOG"))
        fprintf(stderr, "[COPYIMG] dst %ux%u vk%d samples=%u sub=%u at=%d,%d,%d <- src %ux%u vk%d samples=%u sub=%u from=%d,%d,%d size=%ux%ux%u\n",
                dst->desc.width, dst->desc.height, (int)dst->desc.format, dst->desc.samples,
                at.subresource, at.x, at.y, at.z,
                src->desc.width, src->desc.height, (int)src->desc.format, src->desc.samples,
                from.subresource, from.x, from.y, from.z, width, height, depth);
    {   /* BEER_BD12_COPY_SUMMARY=1 (diagnostic): each distinct image copy is printed when first seen and again at its
         * 1000th use, so the copies a game repeats every frame stand out. */
        static int on = -1;
        if (on < 0) on = getenv("BEER_BD12_COPY_SUMMARY") != NULL;
        if (on) {
            static struct { uint64_t key; uint64_t n; } seen[128];
            static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
            uint64_t key = 1469598103934665603ull;
            const uint64_t parts[] = { dst->desc.width, dst->desc.height, (uint64_t)dst->desc.format, dst->desc.samples,
                                       src->desc.width, src->desc.height, (uint64_t)src->desc.format, at.subresource,
                                       from.subresource, width, height, d, (uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)src };
            for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) key = (key ^ parts[i]) * 1099511628211ull;
            pthread_mutex_lock(&lock);
            uint64_t n = 0;
            for (int i = 0; i < 128; ++i) {
                if (seen[i].key == key || !seen[i].n) { seen[i].key = key; n = ++seen[i].n; break; }
            }
            pthread_mutex_unlock(&lock);
            if (n == 1 || n == 1000)
                fprintf(stderr, "[COPYSUM] use %llu: dst %p %ux%u vk%d mips=%u layers=%u rt/ds/uav=%d%d%d sub=%u <- src %p %ux%u vk%d "
                        "samples=%u rt/ds/uav=%d%d%d sub=%u size=%ux%ux%u\n", (unsigned long long)n, (void *)dst, dst->desc.width,
                        dst->desc.height, (int)dst->desc.format, dst->desc.mip_levels, dst->desc.depth_or_layers,
                        dst->desc.allow_render_target, dst->desc.allow_depth_stencil, dst->desc.allow_uav, at.subresource, (void *)src, src->desc.width, src->desc.height,
                        (int)src->desc.format, src->desc.samples, src->desc.allow_render_target, src->desc.allow_depth_stencil,
                        src->desc.allow_uav, from.subresource, width, height, d);
        }
    }
    bd12_cmd_record_flight_op(list, BD12_FLIGHT_COPY_IMAGE, 0,
        (uint64_t)width * height * d, width, height, d);
    {   /* Block-compressed boxes come in whole blocks (D3D12 footprints); Vulkan ends a compressed copy at the mip
         * edge. The extent is in source texels, so clip by the source, and by the destination when it is compressed too. */
        uint32_t src_bw = 1, dst_bw = 1;
        bd12_format_block(src->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, &src_bw, NULL, NULL);
        bd12_format_block(dst->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, &dst_bw, NULL, NULL);
        if (src_bw > 1) {
            const BD12Image *images[2] = { src, dst };
            const BD12ImagePoint points[2] = { from, at };
            for (int k = 0; k < (dst_bw > 1 ? 2 : 1); ++k) {
                const uint32_t mip = copy_layers(images[k], points[k].subresource).mipLevel;
                const uint32_t mw = images[k]->desc.width >> mip ? images[k]->desc.width >> mip : 1;
                const uint32_t mh = images[k]->desc.height >> mip ? images[k]->desc.height >> mip : 1;
                if (points[k].x >= 0 && (uint32_t)points[k].x < mw && width > mw - (uint32_t)points[k].x)
                    width = mw - (uint32_t)points[k].x;
                if (points[k].y >= 0 && (uint32_t)points[k].y < mh && height > mh - (uint32_t)points[k].y)
                    height = mh - (uint32_t)points[k].y;
            }
        }
    }
    VkImageCopy region = {
        .srcSubresource = copy_layers(src, from.subresource),
        .srcOffset = { from.x, from.y, from.z },
        .dstSubresource = copy_layers(dst, at.subresource),
        .dstOffset = { at.x, at.y, at.z },
        .extent = { width, height, d }
    };
    if (both_aspects)
        region.srcSubresource.aspectMask = region.dstSubresource.aspectMask =
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    list->device->vk.CmdCopyImage(list->command_buffer, src->image,
                                  VK_IMAGE_LAYOUT_GENERAL,
                                  dst->image,
                                  VK_IMAGE_LAYOUT_GENERAL, 1,
                                  &region);
}

/* Image and sampler descriptors ----------------------------------------------------- */

static int write_image_mapped(BD12DescriptorHeap *heap, uint32_t index,
                              BD12DescriptorKind kind, BD12Image *image,
                              VkImageViewType type, VkFormat format, uint32_t base_mip,
                              uint32_t mip_count, uint32_t base_layer,
                              uint32_t layer_count, VkImageAspectFlags aspect, uint32_t swizzle);
static int write_image_aspect(BD12DescriptorHeap *heap, uint32_t index,
                              BD12DescriptorKind kind, BD12Image *image,
                              VkImageViewType type, VkFormat format, uint32_t base_mip,
                              uint32_t mip_count, uint32_t base_layer,
                              uint32_t layer_count, VkImageAspectFlags aspect)
{
    return write_image_mapped(heap, index, kind, image, type, format, base_mip, mip_count,
                              base_layer, layer_count, aspect, 0);
}

static int write_image_mapped(BD12DescriptorHeap *heap, uint32_t index,
                              BD12DescriptorKind kind, BD12Image *image,
                              VkImageViewType type, VkFormat format, uint32_t base_mip,
                              uint32_t mip_count, uint32_t base_layer,
                              uint32_t layer_count, VkImageAspectFlags aspect, uint32_t swizzle)
{
    if (index >= heap->count) return 0;
    BD12Descriptor *d = &heap->descriptors[index];
    memset(d, 0, sizeof(*d));
    if (!image) return 1;                      /* null descriptor */
    VkImageView view = bd12_image_view_swizzled(image, type, format, aspect, base_mip, mip_count, base_layer,
                                                layer_count, kind == BD12_DESC_UAV_IMAGE ? 0 : swizzle);
    if (!view) return 0;
    d->kind = kind;
    d->image = image;
    d->image_serial = image->serial;
    d->image_view = view;
    d->view_mip = base_mip;
    d->view_base_layer = base_layer;
    d->view_layers = layer_count;
    d->image_layout = kind == BD12_DESC_UAV_IMAGE ? VK_IMAGE_LAYOUT_GENERAL :
        bd12_layout_for_state(BD12_STATE_PIXEL_SHADER_RESOURCE,
                              image_is_ds(image));
    return 1;
}

static int write_image(BD12DescriptorHeap *heap, uint32_t index,
                       BD12DescriptorKind kind, BD12Image *image,
                       VkImageViewType type, VkFormat format, uint32_t base_mip,
                       uint32_t mip_count, uint32_t base_layer,
                       uint32_t layer_count)
{
    return write_image_aspect(heap, index, kind, image, type, format, base_mip,
                              mip_count, base_layer, layer_count, 0);
}

/* Sampled view of one plane of a depth-stencil image (aspect = DEPTH or STENCIL). */
int bd12_descriptor_write_image_srv_aspect(BD12DescriptorHeap *heap, uint32_t index,
                                           BD12Image *image, VkImageViewType type,
                                           VkFormat format, uint32_t base_mip,
                                           uint32_t mip_count, uint32_t base_layer,
                                           uint32_t layer_count,
                                           VkImageAspectFlags aspect)
{
    return write_image_aspect(heap, index, BD12_DESC_SRV_IMAGE, image, type, format,
                              base_mip, mip_count, base_layer, layer_count, aspect);
}

int bd12_descriptor_write_image_srv(BD12DescriptorHeap *heap, uint32_t index,
                                    BD12Image *image, VkImageViewType type,
                                    VkFormat format, uint32_t base_mip,
                                    uint32_t mip_count, uint32_t base_layer,
                                    uint32_t layer_count)
{
    return write_image(heap, index, BD12_DESC_SRV_IMAGE, image, type, format,
                       base_mip, mip_count, base_layer, layer_count);
}

int bd12_descriptor_write_image_uav(BD12DescriptorHeap *heap, uint32_t index,
                                    BD12Image *image, VkImageViewType type,
                                    VkFormat format, uint32_t mip,
                                    uint32_t base_layer, uint32_t layer_count)
{
    return write_image(heap, index, BD12_DESC_UAV_IMAGE, image, type, format,
                       mip, 1, base_layer, layer_count);
}

static int sampler_equal(const VkSamplerCreateInfo *a,
                         const VkSamplerCreateInfo *b)
{
    return a->flags == b->flags && a->magFilter == b->magFilter &&
           a->minFilter == b->minFilter && a->mipmapMode == b->mipmapMode &&
           a->addressModeU == b->addressModeU &&
           a->addressModeV == b->addressModeV &&
           a->addressModeW == b->addressModeW &&
           a->mipLodBias == b->mipLodBias &&
           a->anisotropyEnable == b->anisotropyEnable &&
           a->maxAnisotropy == b->maxAnisotropy &&
           a->compareEnable == b->compareEnable &&
           a->compareOp == b->compareOp && a->minLod == b->minLod &&
           a->maxLod == b->maxLod && a->borderColor == b->borderColor &&
           a->unnormalizedCoordinates == b->unnormalizedCoordinates;
}

VkSampler bd12_sampler_get(BD12Device *device, const VkSamplerCreateInfo *info)
{
    VkSampler sampler = VK_NULL_HANDLE;
    pthread_mutex_lock(&device->view_lock);
    for (size_t i = 0; i < device->sampler_count; ++i) {
        if (sampler_equal(&device->samplers[i].info, info)) {
            sampler = device->samplers[i].sampler;
            break;
        }
    }
    if (!sampler) {
        VkSamplerCreateInfo create = *info;
        create.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        create.pNext = NULL;
        if (device->vk.CreateSampler(device->device, &create, NULL, &sampler) ==
            VK_SUCCESS) {
            if (device->sampler_count == device->sampler_capacity) {
                size_t capacity = device->sampler_capacity ?
                    device->sampler_capacity * 2 : 64;
                BD12SamplerEntry *grown = realloc(device->samplers,
                                                  capacity * sizeof(*grown));
                if (!grown) {
                    device->vk.DestroySampler(device->device, sampler, NULL);
                    sampler = VK_NULL_HANDLE;
                } else {
                    device->samplers = grown;
                    device->sampler_capacity = capacity;
                }
            }
            if (sampler) {
                device->samplers[device->sampler_count++] =
                    (BD12SamplerEntry){ create, sampler };
            }
        } else {
            sampler = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&device->view_lock);
    return sampler;
}

int bd12_descriptor_write_sampler(BD12DescriptorHeap *heap, uint32_t index,
                                  const VkSamplerCreateInfo *info)
{
    if (index >= heap->count) return 0;
    BD12Descriptor *d = &heap->descriptors[index];
    memset(d, 0, sizeof(*d));
    ++heap->sampler_gen;
    if (!info) return 1;
    VkSampler sampler = bd12_sampler_get(heap->device, info);
    if (!sampler) return 0;
    d->kind = BD12_DESC_SAMPLER;
    d->sampler = sampler;
    ++heap->sampler_gen;
    return 1;
}

/* Render target and depth-stencil descriptors ---------------------------------------- */

static int write_attachment(BD12DescriptorHeap *heap, uint32_t index,
                            BD12DescriptorKind kind, BD12Image *image,
                            VkFormat format, uint32_t mip, uint32_t base_layer,
                            uint32_t layer_count, VkImageLayout layout)
{
    static int all_general = -1;
    if (all_general < 0) all_general = getenv("BEER_BD12_ALL_GENERAL") != NULL;     /* diagnostic: layout bugs show as a changed picture */
    if (all_general) layout = VK_IMAGE_LAYOUT_GENERAL;
    if (index >= heap->count) return 0;
    BD12Descriptor *d = &heap->descriptors[index];
    memset(d, 0, sizeof(*d));
    if (!image) return 1;
    const int array = image->desc.type == VK_IMAGE_TYPE_3D ||
                      image->desc.depth_or_layers > 1 || layer_count > 1;
    VkImageAspectFlags aspect = image->aspect;
    VkImageView view = bd12_image_view(
        image, array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
        format, aspect, mip, 1, base_layer, layer_count);
    if (!view) return 0;
    const uint32_t layers = layer_count == UINT32_MAX ?
        (image->desc.type == VK_IMAGE_TYPE_3D ? image->desc.depth_or_layers :
         image->desc.depth_or_layers) - base_layer : layer_count;
    d->kind = kind;
    d->image = image;
    d->image_serial = image->serial;
    d->image_view = view;
    d->image_layout = layout;
    d->format = format == VK_FORMAT_UNDEFINED ? image->desc.format : format;
    d->aspect = aspect;
    d->width = image->desc.width >> mip ? image->desc.width >> mip : 1;
    d->height = image->desc.height >> mip ? image->desc.height >> mip : 1;
    d->layer_count = layers;
    return 1;
}

int bd12_descriptor_write_rtv(BD12DescriptorHeap *heap, uint32_t index,
                              BD12Image *image, VkFormat format, uint32_t mip,
                              uint32_t base_layer, uint32_t layer_count)
{
    return write_attachment(heap, index, BD12_DESC_RTV, image, format, mip,
                            base_layer, layer_count,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

int bd12_descriptor_write_dsv(BD12DescriptorHeap *heap, uint32_t index,
                              BD12Image *image, VkFormat format, uint32_t mip,
                              uint32_t base_layer, uint32_t layer_count,
                              int read_only_depth, int read_only_stencil)
{
    const int read_only = read_only_depth &&
        (read_only_stencil || !(image && (image->aspect &
                                          VK_IMAGE_ASPECT_STENCIL_BIT)));
    return write_attachment(heap, index, BD12_DESC_DSV, image, format, mip,
                            base_layer, layer_count,
                            read_only ?
                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL :
                            (read_only_depth && image && (image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) ?
                                VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL :
                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
}

/* SRV of one aspect (0: the image's default) with a component swizzle (bd12_dxgi_srv_swizzle). */
int bd12_descriptor_write_image_srv_view(BD12DescriptorHeap *heap, uint32_t index,
                                         BD12Image *image, VkImageViewType type,
                                         VkFormat format, uint32_t base_mip,
                                         uint32_t mip_count, uint32_t base_layer,
                                         uint32_t layer_count, VkImageAspectFlags aspect, uint32_t swizzle)
{
    return write_image_mapped(heap, index, BD12_DESC_SRV_IMAGE, image, type, format, base_mip,
                              mip_count, base_layer, layer_count, aspect, swizzle);
}

int bd12_descriptor_write_image_srv_mapped(BD12DescriptorHeap *heap, uint32_t index,
                                           BD12Image *image, VkImageViewType type,
                                           VkFormat format, uint32_t base_mip,
                                           uint32_t mip_count, uint32_t base_layer,
                                           uint32_t layer_count, uint32_t swizzle)
{
    return write_image_mapped(heap, index, BD12_DESC_SRV_IMAGE, image, type, format, base_mip,
                              mip_count, base_layer, layer_count, 0, swizzle);
}
