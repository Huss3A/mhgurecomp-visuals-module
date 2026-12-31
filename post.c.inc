// (part of visuals.c) The Vulkan side of the screen stage: outlines, filters, colours. Shaders: post.h.
//
// post() runs once a frame, between the last pass of the 3D scene and the game's own effects:
//   1. copy the scene's picture, because a shader cannot read what it writes to
//   2. write the result over the scene's picture
//   3. put back what the port had bound

// What the screen stage needs for one pair of the game's pictures. The game uses several, and new ones when the
// resolution changes.
typedef struct {
    VkImage colour, depth;  // the game's pictures this is for
    uint32_t w, h;
    bool ok;
    bool dead;      // the game has destroyed its pictures
    uint64_t used;  // the last frame it was drawn in
    // What the shader reads: the scene's depth and our copy of the scene's picture.
    VkImage colour_copy;
    VkDeviceMemory copy_memory;
    VkImageView depth_view, copy_view;
    VkDescriptorSet set;
    // What draws the result over the scene's picture.
    VkRenderPass pass;
    VkFramebuffer target;
    VkPipeline pipeline;
} Post;
#define MAX_POSTS 8
static Post posts[MAX_POSTS];
static int nposts;

// Shared by all of them; made once by post_init.
static VkDescriptorSetLayout post_set_layout;
static VkPipelineLayout post_layout;
static VkDescriptorPool post_pool;
static VkSampler nearest_sampler, linear_sampler;
static VkShaderModule screen_vs, picture_fs;

#define FRAMES_UNTIL_GPU_DONE 60  // after so many frames the GPU no longer uses a picture

// The values the screen shaders get. The layout must match SCREEN_CONSTANTS in post.h.
typedef struct {
    float projection[4];  // depth A, depth B, x scale, y scale
    float size[4];        // width, height, TextureDetail, FarDetail
    float look[4];        // filter, outline, bands, saturation
    float colour[4];      // contrast, warmth, vignette, sharpen
    float cel[4];         // CelTarget, OutlineScales, not used, not used
} ScreenConstants;

// ---- small helpers that create Vulkan objects
static VkImageView make_view(VkImage image, VkFormat format, VkImageAspectFlags aspect) {
    VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    };
    VkImageView view = VK_NULL_HANDLE;
    r_vkCreateImageView(g_vk->dev, &info, NULL, &view);
    return view;
}

static VkImage make_image(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage,
                          VkDeviceMemory *memory_out) {
    VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .usage = usage,
    };
    VkImage image;
    if (r_vkCreateImage(g_vk->dev, &info, NULL, &image) != VK_SUCCESS) return VK_NULL_HANDLE;

    VkMemoryRequirements needs;
    d_vkGetImageMemoryRequirements(g_vk->dev, image, &needs);
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = needs.size,
        .memoryTypeIndex = mem_type(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0),
    };
    VkDeviceMemory memory;
    if (d_vkAllocateMemory(g_vk->dev, &allocate, NULL, &memory) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (d_vkBindImageMemory(g_vk->dev, image, memory, 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    *memory_out = memory;
    return image;
}

// A pass that draws over the whole of one picture.
static VkRenderPass make_pass(VkFormat format) {
    VkAttachmentDescription picture = {
        .format = format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
        .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_GENERAL};
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &reference,
    };
    VkRenderPassCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &picture,
        .subpassCount = 1,
        .pSubpasses = &subpass,
    };
    VkRenderPass pass = VK_NULL_HANDLE;
    d_vkCreateRenderPass(g_vk->dev, &info, NULL, &pass);
    return pass;
}

static VkFramebuffer make_target(VkRenderPass pass, VkImageView view, uint32_t w, uint32_t h) {
    VkFramebufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = pass,
        .attachmentCount = 1,
        .pAttachments = &view,
        .width = w,
        .height = h,
        .layers = 1,
    };
    VkFramebuffer target = VK_NULL_HANDLE;
    r_vkCreateFramebuffer(g_vk->dev, &info, NULL, &target);
    return target;
}

// The pipeline that draws one full-screen triangle with PICTURE_FS. The dynamic states are those of one of the port's own
// pipelines, so that binding ours changes none of the others.
static VkPipeline make_screen_pipeline(VkRenderPass pass, const PipeInfo *like) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = screen_vs,
            .pName = "main",
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = picture_fs,
            .pName = "main",
        },
    };
    VkPipelineVertexInputStateCreateInfo no_vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .lineWidth = 1,
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineDepthStencilStateCreateInfo no_depth_test = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    };
    VkPipelineColorBlendAttachmentState attachment = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                          VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &attachment,
    };
    VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = like->dynamic_count,
        .pDynamicStates = like->dynamic_states,
    };
    VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &no_vertex_input,
        .pInputAssemblyState = &assembly,
        .pViewportState = &viewport,
        .pRasterizationState = &raster,
        .pMultisampleState = &multisample,
        .pDepthStencilState = &no_depth_test,
        .pColorBlendState = &blend,
        .pDynamicState = &dynamic,
        .layout = post_layout,
        .renderPass = pass,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    r_vkCreateGraphicsPipelines(g_vk->dev, VK_NULL_HANDLE, 1, &info, NULL, &pipeline);
    return pipeline;
}

// The two pictures the shader reads. smooth_colour: the colour picture may be read between its pixels.
static VkDescriptorSet make_set(VkImageView depth, VkImageView colour, bool smooth_colour) {
    VkDescriptorSetAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = post_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &post_set_layout,
    };
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (d_vkAllocateDescriptorSets(g_vk->dev, &allocate, &set) != VK_SUCCESS) return VK_NULL_HANDLE;

    VkDescriptorImageInfo pictures[2] = {
        {nearest_sampler, depth, VK_IMAGE_LAYOUT_GENERAL},
        {smooth_colour ? linear_sampler : nearest_sampler, colour, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet writes[2];
    for (uint32_t i = 0; i < 2; i++) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set,
            .dstBinding = i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &pictures[i],
        };
    }
    r_vkUpdateDescriptorSets(g_vk->dev, 2, writes, 0, NULL);
    return set;
}

// ---- made once: layouts, samplers, shaders
static bool make_post_layouts(void) {
    VkDescriptorSetLayoutBinding bindings[2];
    for (uint32_t i = 0; i < 2; i++) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        };
    }
    VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    if (d_vkCreateDescriptorSetLayout(g_vk->dev, &set_info, NULL, &post_set_layout) != VK_SUCCESS) return false;

    // One set of two pictures for each Post.
    VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * MAX_POSTS};
    VkDescriptorPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = MAX_POSTS,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    };
    if (d_vkCreateDescriptorPool(g_vk->dev, &pool_info, NULL, &post_pool) != VK_SUCCESS) return false;

    VkPushConstantRange constants = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ScreenConstants)};
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &post_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &constants,
    };
    return r_vkCreatePipelineLayout(g_vk->dev, &layout_info, NULL, &post_layout) == VK_SUCCESS;
}

static bool make_post_samplers(void) {
    VkSamplerCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    if (d_vkCreateSampler(g_vk->dev, &info, NULL, &nearest_sampler) != VK_SUCCESS) return false;
    info.magFilter = VK_FILTER_LINEAR;
    info.minFilter = VK_FILTER_LINEAR;
    return d_vkCreateSampler(g_vk->dev, &info, NULL, &linear_sampler) == VK_SUCCESS;
}

static bool post_init(void) {
    static int state;  // 0 not tried yet, 1 ready, -1 failed
    if (state) return state > 0;
    state = -1;
    if (!make_post_layouts() || !make_post_samplers()) return false;
    screen_vs = p_compile(SCREEN_VS, 0, "visuals screen vs");
    picture_fs = p_compile(PICTURE_FS, 1, "visuals picture fs");
    if (!screen_vs || !picture_fs) {
        LOG("the screen stage's shaders failed\n");
        return false;
    }
    state = 1;
    return true;
}

// ---- barriers
// Everything recorded so far is finished before anything that follows starts.
static void full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    d_vkCmdPipelineBarrier(cb, all, all, 0, 1, &barrier, 0, NULL, 0, NULL);
}

// Makes a new picture usable (layout "general", which the port uses for everything).
static void to_general(VkCommandBuffer cb, VkImage image) {
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    d_vkCmdPipelineBarrier(cb, all, all, 0, 0, NULL, 0, NULL, 1, &barrier);
}

// ---- one Post per pair of the game's pictures
static void post_free(Post *p) {
    VkDevice dev = g_vk->dev;
    if (p->set) d_vkFreeDescriptorSets(dev, post_pool, 1, &p->set);
    d_vkDestroyPipeline(dev, p->pipeline, NULL);
    d_vkDestroyFramebuffer(dev, p->target, NULL);
    d_vkDestroyRenderPass(dev, p->pass, NULL);
    d_vkDestroyImageView(dev, p->depth_view, NULL);
    d_vkDestroyImageView(dev, p->copy_view, NULL);
    r_vkDestroyImage(dev, p->colour_copy, NULL);
    d_vkFreeMemory(dev, p->copy_memory, NULL);
    memset(p, 0, sizeof *p);
}

// A place in posts[]: one whose pictures are gone, or that was not used for minutes, else a new one. NULL: none free.
static Post *free_post(void) {
    for (int i = 0; i < nposts; i++) {
        bool gone = posts[i].dead && F.frame > posts[i].used + FRAMES_UNTIL_GPU_DONE;
        if (gone || F.frame > posts[i].used + FRAMES_UNUSED) {
            post_free(&posts[i]);
            return &posts[i];
        }
    }
    return nposts == MAX_POSTS ? NULL : &posts[nposts++];
}

// Creates everything a Post needs. scene: the pass that draws the 3D scene, colour_index: which of its pictures is the
// colour picture.
static bool post_create(VkCommandBuffer cb, Post *p, const FbInfo *scene, int colour_index) {
    const ImgInfo *colour = mget(&img_info, (uint64_t)p->colour);
    const ImgInfo *depth = mget(&img_info, (uint64_t)p->depth);
    if (!colour || !depth || colour->samples != VK_SAMPLE_COUNT_1_BIT ||
        !(colour->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(depth->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
        LOG("the scene's picture cannot be read (samples %d, usage %x / %x): no filters\n",
            colour ? (int)colour->samples : 0, colour ? colour->usage : 0, depth ? depth->usage : 0);
        return false;
    }

    // what the shader reads
    const VkImageUsageFlags copy_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    p->colour_copy = make_image(p->w, p->h, colour->fmt, copy_usage, &p->copy_memory);
    if (!p->colour_copy) return false;
    to_general(cb, p->colour_copy);
    p->depth_view = make_view(p->depth, depth->fmt, VK_IMAGE_ASPECT_DEPTH_BIT);
    p->copy_view = make_view(p->colour_copy, colour->fmt, VK_IMAGE_ASPECT_COLOR_BIT);
    VkFormatProperties format_can;
    p_fmtprops(g_vk->phys, colour->fmt, &format_can);
    bool smooth_colour = format_can.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    p->set = make_set(p->depth_view, p->copy_view, smooth_colour);

    // what draws the result
    VkFormat picture_format = scene->view_infos[colour_index]->fmt;
    p->pass = make_pass(picture_format);
    p->target = make_target(p->pass, scene->views[colour_index], p->w, p->h);
    p->pipeline = make_screen_pipeline(p->pass, F.scene_pipeline);

    bool ok = p->set && p->target && p->pipeline;
    LOG("screen stage %ux%u, picture format %d: %s\n", p->w, p->h, (int)picture_format, ok ? "ready" : "failed");
    return ok;
}

// The Post for the scene's pictures, created at first use. NULL: the screen stage cannot run for them.
static Post *post_for(VkCommandBuffer cb, const FbInfo *scene, int colour_index) {
    VkImage colour = scene->view_infos[colour_index]->image;
    VkImage depth = scene->view_infos[scene->depth_index]->image;
    for (int i = 0; i < nposts; i++) {
        Post *p = &posts[i];
        if (!p->dead && p->colour == colour && p->depth == depth && p->w == scene->width && p->h == scene->height) {
            return p->ok ? p : NULL;
        }
    }
    if (!post_init()) return NULL;
    Post *p = free_post();
    if (!p) return NULL;
    *p = (Post){.colour = colour, .depth = depth, .w = scene->width, .h = scene->height, .used = F.frame};
    p->ok = post_create(cb, p, scene, colour_index);
    return p->ok ? p : NULL;
}

// ---- drawing
// Fills in what the shaders need. false: the scene's matrix is unusable.
static bool screen_constants(const Post *p, ScreenConstants *out) {
    // F.vp turns a point of the world (x, y, z, 1) into the screen's x, y, depth * w and w, one column of the matrix
    // each. depth = -A + B / w, where w is the distance from the camera; the shaders use it the other way round.
    const float *m = F.vp;
    float w_length_squared = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
    if (w_length_squared < 1e-12f) return false;
    float depth_a = -(m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / w_length_squared;
    float depth_b = m[14] + depth_a * m[15];
    float x_scale = sqrtf(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]);
    float y_scale = sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]);
    *out = (ScreenConstants){
        .projection = {depth_a, depth_b, x_scale, y_scale},
        .size = {(float)p->w, (float)p->h, C.texture_detail, C.far_detail},
        .look = {(float)C.filter, C.outline, C.bands, C.saturation},
        .colour = {C.contrast, C.warmth, C.vignette, C.sharpen},
        .cel = {(float)C.cel_target, (float)C.outline_scales},
    };
    static bool logged;
    if (C.debug && !logged) {
        logged = true;
        LOG("projection A %g B %g near %g far %g x %g y %g\n", depth_a, depth_b, depth_b / depth_a,
            depth_b / (1 + depth_a), x_scale, y_scale);
    }
    return true;
}

static void copy_colour(VkCommandBuffer cb, const Post *p) {
    VkImageCopy whole_picture = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .extent = {p->w, p->h, 1},
    };
    const VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    d_vkCmdCopyImage(cb, p->colour, layout, p->colour_copy, layout, 1, &whole_picture);
    full_barrier(cb);
}

static void draw_result(VkCommandBuffer cb, const Post *p, const ScreenConstants *constants) {
    VkViewport viewport = {0, 0, (float)p->w, (float)p->h, 0, 1};
    VkRect2D area = {{0, 0}, {p->w, p->h}};
    VkRenderPassBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = p->pass,
        .framebuffer = p->target,
        .renderArea = area,
    };
    r_vkCmdSetViewport(cb, 0, 1, &viewport);
    r_vkCmdSetScissor(cb, 0, 1, &area);
    r_vkCmdBeginRenderPass(cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    r_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipeline);
    r_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &p->set, 0, NULL);
    d_vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof *constants, constants);
    r_vkCmdDraw(cb, 3, 1, 0, 0);
    r_vkCmdEndRenderPass(cb);
    full_barrier(cb);
}

// The screen stage. scene: the pass that drew the 3D scene.
static void post(VkCommandBuffer cb, const FbInfo *scene) {
    if (!screen_stage_wanted()) return;
    if (!F.have_vp || !F.scene_pipeline || !dev_ready()) return;

    int colour_index = scene->depth_index == 0 ? 1 : 0;
    if (!scene->view_infos[colour_index] || !scene->view_infos[scene->depth_index]) return;
    Post *p = post_for(cb, scene, colour_index);
    if (!p) return;
    p->used = F.frame;
    ScreenConstants constants;
    if (!screen_constants(p, &constants)) return;

    full_barrier(cb);
    copy_colour(cb, p);
    draw_result(cb, p, &constants);

    F.stage_depth = scene->view_infos[scene->depth_index]->image;

    // Back to what the port last set (it does not set again what it believes is still bound).
    if (F.pipeline) r_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, F.pipeline);
    if (F.have_viewport) {
        r_vkCmdSetViewport(cb, 0, 1, &F.viewport);
        r_vkCmdSetScissor(cb, 0, 1, &F.scissor);
    }
}
