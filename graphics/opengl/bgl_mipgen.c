/* Beer OpenGL (BGL): glGenerateMipmap in compute.
 *
 * The blit path records one vkCmdBlitImage per level with a full barrier between consecutive levels (each blit reads
 * the level the previous one wrote): ~10 GPU drains per screen-sized texture, and BSL mipmaps two of them every frame.
 * Here one dispatch writes up to six levels: a 16x16 workgroup reduces a 64x64 tile of the source level through
 * shared memory, 2x2 box filtered (a texel's parents clamped to the level's edge), level by level. Two dispatches with
 * one full barrier between them cover a 2560x1440 chain. Only full barriers are used (bgl_check / bgl_sync /
 * bgl_barrier), the same kind every other BGL path uses.
 *
 * On by default since 2026-12-07 (BSL: 20 mip barriers a frame down to 3, ~290 -> ~300 fps at one spot, visuals
 * checked); BEER_GL_MIPGEN_COMPUTE=0 goes back to blits. Textures it cannot take (not plain 2D, depth, integer, sRGB,
 * no storage usage) keep the blit path. */
#include "bgl_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t *bgl_compile_internal(const char *source, int compute_kind, size_t *words);

static const char k_source[] =
    "#version 450\n"
    "layout(local_size_x = 16, local_size_y = 16) in;\n"
    "layout(binding = 0) uniform sampler2D src;\n"
    "layout(binding = 1) writeonly uniform image2D dst[6];\n"
    "layout(push_constant) uniform Push { ivec2 size; int levels; } pc;\n"   /* size: the source level's size */
    "shared vec4 sa[32 * 32];\n"
    "shared vec4 sb[16 * 16];\n"
    "ivec2 level_size(int k) { return max(pc.size >> k, ivec2(1)); }\n"
    "void main() {\n"
    "    ivec2 l = ivec2(gl_LocalInvocationID.xy), g = ivec2(gl_WorkGroupID.xy);\n"
    /* Level 1: each thread makes a 2x2 block of the 32x32 tile from the source level. */
    "    ivec2 s1 = level_size(1), m0 = pc.size - 1;\n"
    "    for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i) {\n"
    "        ivec2 t = l * 2 + ivec2(i, j), p = g * 32 + t, q = p * 2;\n"
    "        vec4 v = 0.25 * (texelFetch(src, min(q, m0), 0) + texelFetch(src, min(q + ivec2(1, 0), m0), 0) +\n"
    "                         texelFetch(src, min(q + ivec2(0, 1), m0), 0) + texelFetch(src, min(q + ivec2(1, 1), m0), 0));\n"
    "        sa[t.y * 32 + t.x] = v;\n"
    "        if (pc.levels >= 1 && all(lessThan(p, s1))) imageStore(dst[0], p, v);\n"
    "    }\n"
    "    barrier();\n"
    /* Levels 2..6 from shared memory, ping-ponging sa (tile 32, 8, 2) and sb (tile 16, 4, 1). */
    "    for (int k = 2; k <= 6; ++k) {\n"
    "        int tile = 64 >> k, parent_tile = tile * 2;\n"
    "        ivec2 sk = level_size(k), sp = level_size(k - 1);\n"
    "        if (all(lessThan(l, ivec2(tile)))) {\n"
    "            ivec2 origin = g * parent_tile;\n"   /* this tile's parent texels start here in level k-1 */
    "            ivec2 lim = max(min(ivec2(parent_tile), sp - origin) - 1, ivec2(0));\n"
    "            ivec2 a = min(l * 2, lim), b = min(l * 2 + 1, lim);\n"
    "            vec4 v;\n"
    "            if ((k & 1) == 0) v = 0.25 * (sa[a.y * 32 + a.x] + sa[a.y * 32 + b.x] + sa[b.y * 32 + a.x] + sa[b.y * 32 + b.x]);\n"
    "            else v = 0.25 * (sb[a.y * 16 + a.x] + sb[a.y * 16 + b.x] + sb[b.y * 16 + a.x] + sb[b.y * 16 + b.x]);\n"
    "            if ((k & 1) == 0) sb[l.y * 16 + l.x] = v; else sa[l.y * 32 + l.x] = v;\n"
    "            ivec2 p = g * tile + l;\n"
    "            if (pc.levels >= k && all(lessThan(p, sk))) imageStore(dst[k - 1], p, v);\n"
    "        }\n"
    "        barrier();\n"
    "    }\n"
    "}\n";

static struct {
    int state;                         /* 0 untried, 1 ready, -1 unavailable */
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkSampler sampler;
} g_mip;

static int enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("BEER_GL_MIPGEN_COMPUTE"); on = !(e && *e == '0'); }
    return on;
}

static int ready(void)
{
    if (g_mip.state) return g_mip.state > 0;
    g_mip.state = -1;
    BD12Device *dev = g_bgl.device;
    size_t words = 0;
    uint32_t *code = bgl_compile_internal(k_source, 2 /* compute */, &words);
    if (!code) return 0;
    VkShaderModule module = VK_NULL_HANDLE;
    const VkShaderModuleCreateInfo module_info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                   .codeSize = words * 4, .pCode = code };
    const VkResult made = dev->vk.CreateShaderModule(dev->device, &module_info, NULL, &module);
    free(code);
    if (made != VK_SUCCESS) return 0;
    const VkDescriptorSetLayoutBinding bindings[2] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 6, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    const VkDescriptorSetLayoutCreateInfo set_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                       .bindingCount = 2, .pBindings = bindings };
    const VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 12 };
    if (dev->vk.CreateDescriptorSetLayout(dev->device, &set_info, NULL, &g_mip.set_layout) != VK_SUCCESS) goto fail;
    const VkPipelineLayoutCreateInfo layout_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                     .setLayoutCount = 1, .pSetLayouts = &g_mip.set_layout,
                                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
    if (dev->vk.CreatePipelineLayout(dev->device, &layout_info, NULL, &g_mip.layout) != VK_SUCCESS) goto fail;
    const VkComputePipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = module, .pName = "main" },
        .layout = g_mip.layout,
    };
    if (dev->vk.CreateComputePipelines(dev->device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &g_mip.pipeline) != VK_SUCCESS)
        goto fail;
    const VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    if (dev->vk.CreateSampler(dev->device, &sampler_info, NULL, &g_mip.sampler) != VK_SUCCESS) goto fail;
    dev->vk.DestroyShaderModule(dev->device, module, NULL);
    g_mip.state = 1;
    fprintf(stderr, "[GL] glGenerateMipmap: compute downsampler ready\n");
    return 1;
fail:
    dev->vk.DestroyShaderModule(dev->device, module, NULL);
    fprintf(stderr, "[GL] glGenerateMipmap: compute downsampler unavailable\n");
    return 0;
}

/* Generates levels base+1..top of a plain 2D color texture in compute; 0 when the texture needs the blit path. */
int bgl_mipgen_compute(BglContext *ctx, BglTexture *texture, uint32_t base, uint32_t top)
{
    if (!enabled() || texture->target != GL_TEXTURE_2D || texture->depth > 1 || texture->format->depth ||
        texture->format->stencil || texture->format->integer || texture->samples > 1 ||
        !(texture->image->image->usage & VK_IMAGE_USAGE_STORAGE_BIT) || !ready())
        return 0;
    const VkFormat vk = texture->format->vk;
    if (vk == VK_FORMAT_R8G8B8A8_SRGB || vk == VK_FORMAT_B8G8R8A8_SRGB) return 0;
    if (!bgl_cmd(ctx)) return 0;
    BD12Device *dev = g_bgl.device;
    BD12Image *image = texture->image->image;
    bgl_end_rendering(ctx);
    bgl_image_init(ctx, texture->image);
    bgl_check(ctx, texture->image);      /* the base level was probably just rendered */
    { extern int g_bgl_barrier_why; g_bgl_barrier_why = 3; }
    bgl_sync(ctx);
    VkCommandBuffer cb = ctx->cmd->command_buffer;
    dev->vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_mip.pipeline);
    for (uint32_t src = base; src < top;) {
        const uint32_t levels = top - src < 6 ? top - src : 6;
        if (src > base) { extern int g_bgl_barrier_why; g_bgl_barrier_why = 3; bgl_barrier(ctx); }   /* reads the last dispatch's level */
        VkDescriptorSet set = bgl_descriptor_set(ctx, g_mip.set_layout);
        if (!set) return src == base ? 0 : 1;
        const VkDescriptorImageInfo source = {
            g_mip.sampler, bd12_image_view(image, VK_IMAGE_VIEW_TYPE_2D, vk, VK_IMAGE_ASPECT_COLOR_BIT, src, 1, 0, 1),
            VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo targets[6];
        for (uint32_t i = 0; i < 6; ++i) {
            const uint32_t level = src + 1 + (i < levels ? i : levels - 1);   /* unused slots repeat the last level */
            targets[i] = (VkDescriptorImageInfo){
                VK_NULL_HANDLE, bd12_image_view(image, VK_IMAGE_VIEW_TYPE_2D, vk, VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, 1),
                VK_IMAGE_LAYOUT_GENERAL };
        }
        const VkWriteDescriptorSet writes[2] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &source },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 6,
              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = targets },
        };
        dev->vk.UpdateDescriptorSets(dev->device, 2, writes, 0, NULL);
        dev->vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_mip.layout, 0, 1, &set, 0, NULL);
        uint32_t w = texture->width >> src, h = texture->height >> src;
        if (!w) w = 1;
        if (!h) h = 1;
        const int32_t push[3] = { (int32_t)w, (int32_t)h, (int32_t)levels };
        dev->vk.CmdPushConstants(cb, g_mip.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        dev->vk.CmdDispatch(cb, (w + 63) / 64, (h + 63) / 64, 1);
        src += levels;
    }
    for (uint32_t level = base + 1; level <= top; ++level) texture->defined |= 1u << level;
    bgl_wrote(ctx, texture->image);
    bgl_ref(ctx, texture->image);
    g_bgl_stats.dispatches++;
    return 1;
}
