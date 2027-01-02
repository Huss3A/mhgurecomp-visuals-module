// The heights of the ground's textures: where they come from and where they are kept (part of visuals.c)
//
// stones.c.inc works out how high each place of a texture stands. That takes a tenth of a second, so it is done once per
// texture and saved in the folder "heights" next to this module. The texture itself is taken from the graphics card, just
// as the port shows it: so texture packs get heights of their own, whatever their format.
//
// The way of a texture, a few at a time (struct Job):
//   1. a draw needs its heights (heights_for): it is put on the list of this frame
//   2. before the next pass it is drawn into a small picture, which is copied to where the processor can read it
//   3. when the graphics card is done, a thread in the background looks for the saved heights, or works them out and
//      saves them. A saved file is named after the texture's content, so it does not matter which map it is from
//   4. the heights go into a picture of their own (struct HeightSlot), which relief.c.inc's shader reads
// Until then the ground is drawn without depth. heights_step() does all of it that needs a command buffer.

#define HEIGHTS_VERSION 3  // goes into the file names: to be raised when stones.c.inc gives other heights
#define HEIGHT_LEVELS 10   // 512, 256 .. 1
#define MAX_JOBS 8
#define MAX_HEIGHT_SLOTS 128      // pictures of heights kept on the graphics card, 350 KB each
#define SLOT_FRAMES_UNUSED 600    // after so many frames without use another texture may have the place
#define FRAMES_UNTIL_READ 10      // the port has at most 8 submissions under way
#define HEIGHT_FORMAT VK_FORMAT_R8_UNORM
#define COPY_FORMAT VK_FORMAT_R8G8B8A8_UNORM
#define COPY_BYTES (HEIGHT_SIZE * HEIGHT_SIZE * 4)

// One of the port's textures, known by its image.
enum { UNSEEN, ON_ITS_WAY, HAS_HEIGHTS, NO_HEIGHTS };
typedef struct {
    _Atomic int state;
    _Atomic uint32_t version;    // counts up when the port writes to it or destroys it
    _Atomic uint64_t not_before; // the frame from which on it may be looked at (again)
    uint64_t content;            // of which its heights are
    int slot;
    bool pale;                   // almost white
} SurfaceTexture;
typedef struct {
    SurfaceTexture *texture;
    bool srgb;  // reading it gives linear colours
} SurfaceView;
static Map surface_textures;  // VkImage -> SurfaceTexture
static Map surface_views;     // VkImageView -> SurfaceView

typedef struct {
    VkImage image;
    VkDescriptorSet set;
    uint64_t content;  // 0: none yet
    uint64_t used;     // last frame it was drawn with
} HeightSlot;
static HeightSlot height_slots[MAX_HEIGHT_SLOTS];
static int height_slot_count;

enum { JOB_FREE, JOB_COPYING, JOB_WORKING, JOB_WORKED, JOB_UPLOADING };
typedef struct {
    _Atomic int state;
    uint64_t frame;  // in which its last commands were recorded
    SurfaceTexture *texture;
    uint32_t version;
    // the small picture, and the memory both sides use: first its pixels, then the heights in all sizes
    VkImage image;
    VkFramebuffer target;
    VkDescriptorSet set;
    VkBuffer buffer;
    uint8_t *memory;
    // the result
    bool found, pale;
    uint64_t content;
} Job;
static Job jobs[MAX_JOBS];

static struct {
    VkImageView view;
    SurfaceView *surface;
} wanted_heights[MAX_JOBS];  // of this frame
static int wanted_heights_count;
static uint64_t wanted_heights_frame;

static struct {
    _Atomic int state;  // NOT_STARTED to FAILED
    bool objects_made;
    const PipeInfo *like;
    VkDescriptorSetLayout set_layout;  // one texture for the pixel shader
    VkDescriptorPool pool;
    VkSampler sampler;
    VkPipelineLayout layout;
    VkRenderPass pass;
    VkPipeline pipeline;
    // Two pictures of 1 x 1 that stand for "no heights": level ground gets no depth, or nothing at all does.
    VkImage blank_image, none_image;
    VkDescriptorSet blank, none;
} heights;

static const char *COPY_FS =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D picture;\n"
    "layout(push_constant) uniform Constants { float linear_colours; };\n"
    "layout(location = 0) out vec4 colour;\n"
    "void main() {\n"
    "  ivec2 size = textureSize(picture, 0);\n"
    "  float level = max(log2(float(max(size.x, size.y)) / " AS_TEXT(HEIGHT_SIZE) ".0), 0.0);\n"
    "  colour = textureLod(picture, gl_FragCoord.xy / " AS_TEXT(HEIGHT_SIZE) ".0, level);\n"
    "  if (linear_colours > 0.5) colour.rgb = mix(colour.rgb * 12.92, 1.055 * pow(colour.rgb, vec3(1.0 / 2.4)) - 0.055,\n"
    "                                             step(0.0031308, colour.rgb));\n"
    "}\n";

// For the log (Debug = 1): how far the ground's textures get.
static struct {
    _Atomic uint32_t views, drawable;              // views the port made: of textures, of pictures it may draw into
    uint32_t draws, no_set, no_view, with_heights; // draws with the depth pipeline
    _Atomic uint32_t started, holes, no_stones, worked_out, outdated, no_place;
} depth_log;
static void note_drawable_view(void) {
    depth_log.drawable++;
}
static void log_depth(void) {
    LOG("depth: views %u + %u drawable, draws %u (set unknown %u, view unknown %u, with heights %u), textures started %u, "
        "see-through %u, no stones %u, heights %u, outdated %u, no place %u\n",
        depth_log.views, depth_log.drawable, depth_log.draws, depth_log.no_set, depth_log.no_view,
        depth_log.with_heights, depth_log.started, depth_log.holes, depth_log.no_stones, depth_log.worked_out,
        depth_log.outdated, depth_log.no_place);
    depth_log.draws = depth_log.no_set = depth_log.no_view = depth_log.with_heights = 0;
}

// ======================================== what the port does with its textures
static SurfaceTexture *surface_texture(VkImage image) {
    SurfaceTexture *texture = mget(&surface_textures, (uint64_t)image);
    if (!texture && (texture = calloc(1, sizeof *texture))) mput(&surface_textures, (uint64_t)image, texture);
    return texture;
}
static void note_surface_view(const VkImageViewCreateInfo *info, VkImageView view) {
    SurfaceView *surface = mget(&surface_views, (uint64_t)view);  // (a handle may come back for another view)
    bool usable = info->viewType == VK_IMAGE_VIEW_TYPE_2D && info->subresourceRange.baseMipLevel == 0 &&
                  info->subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT;
    depth_log.views++;
    if (!surface && !usable) return;
    if (!surface) {
        surface = calloc(1, sizeof *surface);
        if (!surface) return;
        mput(&surface_views, (uint64_t)view, surface);
    }
    surface->texture = usable ? surface_texture(info->image) : NULL;
    surface->srgb = info->format == VK_FORMAT_BC1_RGB_SRGB_BLOCK || info->format == VK_FORMAT_BC1_RGBA_SRGB_BLOCK ||
                    info->format == VK_FORMAT_BC2_SRGB_BLOCK || info->format == VK_FORMAT_BC3_SRGB_BLOCK ||
                    info->format == VK_FORMAT_BC7_SRGB_BLOCK || info->format == VK_FORMAT_R8G8B8A8_SRGB ||
                    info->format == VK_FORMAT_B8G8R8A8_SRGB;
}
// The port has written to a texture, or destroyed it: its heights are another texture's now.
static void surface_changed(VkImage image) {
    SurfaceTexture *texture = mget(&surface_textures, (uint64_t)image);
    if (!texture) return;
    atomic_fetch_add(&texture->version, 1);
    atomic_store(&texture->not_before, F.frame + 2);
    int state = atomic_load(&texture->state);
    if (state != ON_ITS_WAY) atomic_store(&texture->state, UNSEEN);
}
static void VKAPI_CALL h_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer buffer, VkImage image, VkImageLayout layout,
                                                uint32_t count, const VkBufferImageCopy *regions) {
    surface_changed(image);
    r_vkCmdCopyBufferToImage(cb, buffer, image, layout, count, regions);
}

// Which textures a descriptor set names: like set_cb3, a fixed table that is filled anew every frame.
#define SET_PICTURES 8
#define FIRST_PICTURE_BINDING 32  // the port's: texture 0 is binding 32
typedef struct {
    VkDescriptorSet set;
    VkImageView views[SET_PICTURES];
} SetPictures;
static SetPictures set_pictures[SET_SLOTS];

static int picture_index(uint32_t binding) {
    uint32_t index = binding >= FIRST_PICTURE_BINDING ? binding - FIRST_PICTURE_BINDING : binding;
    return index < SET_PICTURES ? (int)index : -1;
}
static void note_picture(const VkWriteDescriptorSet *write) {
    int index = picture_index(write->dstBinding);
    if (index < 0) return;
    SetPictures *pictures = &set_pictures[set_slot(write->dstSet)];
    pictures->set = write->dstSet;
    pictures->views[index] = write->pImageInfo->imageView;
}

// ======================================== which heights a draw gets
// The set to draw with: the texture's heights, or "blank" until they are there. layer: is it blended over something?
// An almost white layer is foam on water (the Primal Forest, area 3), not ground: "none".
static VkDescriptorSet heights_for(VkDescriptorSet port_set, int index, bool layer) {
    const SetPictures *pictures = &set_pictures[set_slot(port_set)];
    depth_log.draws++;
    if (pictures->set != port_set) {
        depth_log.no_set++;
        return heights.blank;
    }
    VkImageView view = pictures->views[index];
    SurfaceView *surface = mget(&surface_views, (uint64_t)view);
    SurfaceTexture *texture = surface ? surface->texture : NULL;
    if (!texture) {
        depth_log.no_view++;
        return heights.blank;
    }

    int state = atomic_load(&texture->state);
    if (state == HAS_HEIGHTS) {
        HeightSlot *slot = &height_slots[texture->slot];
        if (slot->content == texture->content) {
            slot->used = F.frame;
            depth_log.with_heights++;
            return layer && texture->pale ? heights.none : slot->set;
        }
        atomic_store(&texture->state, state = UNSEEN);  // (its place was given to another texture)
    }
    if (state != UNSEEN || F.frame < atomic_load(&texture->not_before)) return heights.blank;
    if (wanted_heights_frame != F.frame) {
        wanted_heights_frame = F.frame;
        wanted_heights_count = 0;
    }
    for (int i = 0; i < wanted_heights_count; i++) {
        if (wanted_heights[i].surface->texture == texture) return heights.blank;
    }
    if (wanted_heights_count < MAX_JOBS) {
        wanted_heights[wanted_heights_count].view = view;
        wanted_heights[wanted_heights_count++].surface = surface;
    }
    return heights.blank;
}

// ======================================== in the background: the saved heights, or new ones
static uint64_t content_of(const uint8_t *pixels) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < COPY_BYTES; i += 8) {
        uint64_t part;
        memcpy(&part, pixels + i, sizeof part);
        hash = (hash ^ part) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 29;
    }
    return hash ? hash : 1;
}

static bool read_heights(const char *path, uint8_t *out) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool complete = fread(out, 1, HEIGHT_SIZE * HEIGHT_SIZE, file) == HEIGHT_SIZE * HEIGHT_SIZE && fgetc(file) == EOF;
    fclose(file);
    return complete;
}
static void save_heights(const char *path, const uint8_t *picture, int job_number) {
    char new_path[PATH_SIZE + 64];
    snprintf(new_path, sizeof new_path, "%s/heights/new%d", mod_dir, job_number);
    FILE *file = fopen(new_path, "wb");
    bool saved = file && fwrite(picture, 1, HEIGHT_SIZE * HEIGHT_SIZE, file) == HEIGHT_SIZE * HEIGHT_SIZE;
    if (file && fclose(file)) saved = false;
    if (saved) saved = replace_file(new_path, path);
    if (!saved) remove(new_path);
    static _Atomic bool reported;
    if (!saved && !atomic_exchange(&reported, true)) LOG("the heights cannot be saved in %s/heights\n", mod_dir);
}

// Writes the heights in all sizes behind each other, as add_upload expects them. picture: the biggest.
static uint32_t level_bytes(int level) {
    uint32_t size = HEIGHT_SIZE >> level;
    return (size * size + 3) & ~3u;
}
static void write_levels(const uint8_t *picture, uint8_t *out) {
    uint8_t *smaller = malloc(HEIGHT_SIZE * HEIGHT_SIZE);
    if (!smaller) return;
    memcpy(smaller, picture, HEIGHT_SIZE * HEIGHT_SIZE);
    for (int level = 0, size = HEIGHT_SIZE; level < HEIGHT_LEVELS; level++, size /= 2) {
        memcpy(out, smaller, (size_t)size * size);
        out += level_bytes(level);
        for (int y = 0; y < size / 2; y++) {
            for (int x = 0; x < size / 2; x++) {  // (each is read before it is written over)
                const uint8_t *from = smaller + (size_t)y * 2 * size + x * 2;
                smaller[y * (size / 2) + x] = (uint8_t)((from[0] + from[1] + from[size] + from[size + 1] + 2) / 4);
            }
        }
    }
    free(smaller);
}

static void find_heights(void *argument) {
    Job *job = argument;
    step_back();
    double start = seconds_now();
    uint8_t *pixels = malloc(COPY_BYTES), *picture = malloc(HEIGHT_SIZE * HEIGHT_SIZE);
    job->found = false;
    if (!pixels || !picture) goto end;
    memcpy(pixels, job->memory, COPY_BYTES);
    job->content = content_of(pixels);

    // Textures with see-through places are leaves, mist, water: nothing that stands on the ground.
    uint64_t light = 0;
    for (int i = 3; i < COPY_BYTES; i += 4) {
        if (pixels[i] < 250) {
            depth_log.holes++;
            goto end;
        }
        light += pixels[i - 3] + pixels[i - 2] + pixels[i - 1];
    }
    job->pale = light / (COPY_BYTES / 4) > 3 * 175;
    char path[PATH_SIZE + 64];
    snprintf(path, sizeof path, "%s/heights/%016llx-%d", mod_dir, (unsigned long long)job->content, HEIGHTS_VERSION);
    bool saved = read_heights(path, picture);
    if (!saved) {
        if (!stone_heights(pixels, picture)) {
            depth_log.no_stones++;
            goto end;
        }
        save_heights(path, picture, (int)(job - jobs));
    }
    write_levels(picture, job->memory + COPY_BYTES);
    job->found = true;
    depth_log.worked_out++;
    if (C.debug) {
        LOG("heights %016llx: %s, %.0f ms\n", (unsigned long long)job->content, saved ? "read" : "worked out",
            (seconds_now() - start) * 1000);
    }
end:
    free(pixels);
    free(picture);
    atomic_store(&job->state, JOB_WORKED);
}

// ======================================== the Vulkan objects
static VkImage make_height_image(uint32_t size, uint32_t levels) {
    VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = HEIGHT_FORMAT,
        .extent = {size, size, 1},
        .mipLevels = levels,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    VkDeviceMemory memory;
    return make_image_from(&info, &memory);
}

static VkDescriptorSet make_picture_set(void) {
    VkDescriptorSetAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = heights.pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &heights.set_layout,
    };
    VkDescriptorSet set = VK_NULL_HANDLE;
    d_vkAllocateDescriptorSets(g_vk->dev, &info, &set);
    return set;
}
static void point_at(VkDescriptorSet set, VkImageView view) {
    VkDescriptorImageInfo picture = {heights.sampler, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &picture,
    };
    r_vkUpdateDescriptorSets(g_vk->dev, 1, &write, 0, NULL);
}
// A set for a picture of heights, with all its sizes.
static VkDescriptorSet make_height_set(VkImage image) {
    VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = HEIGHT_FORMAT,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1},
    };
    VkImageView view;
    VkDescriptorSet set = make_picture_set();
    if (!set || r_vkCreateImageView(g_vk->dev, &info, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    point_at(set, view);
    return set;
}

static bool make_job(Job *job) {
    VkDeviceMemory memory;
    job->image = make_image(HEIGHT_SIZE, HEIGHT_SIZE, COPY_FORMAT,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &memory);
    if (!job->image) return false;
    VkImageView view = make_view(job->image, COPY_FORMAT, VK_IMAGE_ASPECT_COLOR_BIT);
    job->target = view ? make_target(heights.pass, view, HEIGHT_SIZE, HEIGHT_SIZE) : VK_NULL_HANDLE;
    job->set = make_picture_set();

    VkDeviceSize bytes = COPY_BYTES;
    for (int level = 0; level < HEIGHT_LEVELS; level++) bytes += level_bytes(level);
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    if (!job->target || !job->set || d_vkCreateBuffer(g_vk->dev, &info, NULL, &job->buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements needs;
    d_vkGetBufferMemoryRequirements(g_vk->dev, job->buffer, &needs);
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = needs.size,
        .memoryTypeIndex = mem_type(needs.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT),
    };
    return d_vkAllocateMemory(g_vk->dev, &allocate, NULL, &memory) == VK_SUCCESS &&
           r_vkBindBufferMemory(g_vk->dev, job->buffer, memory, 0) == VK_SUCCESS &&
           r_vkMapMemory(g_vk->dev, memory, 0, VK_WHOLE_SIZE, 0, (void **)&job->memory) == VK_SUCCESS;
}

static bool make_height_objects(void) {
    VkDevice dev = g_vk->dev;
    VkDescriptorSetLayoutBinding binding = {
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    const uint32_t sets = MAX_HEIGHT_SLOTS + MAX_JOBS + 2;
    VkDescriptorPoolSize pool_sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, PATH_MAPS + 1},
    };
    VkDescriptorPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = sets + PATH_MAPS + 1,
        .poolSizeCount = 2,
        .pPoolSizes = pool_sizes,
    };
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    VkPushConstantRange constants = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(float)};
    if (d_vkCreateDescriptorSetLayout(dev, &set_info, NULL, &heights.set_layout) != VK_SUCCESS) return false;
    if (d_vkCreateDescriptorPool(dev, &pool_info, NULL, &heights.pool) != VK_SUCCESS) return false;
    if (d_vkCreateSampler(dev, &sampler_info, NULL, &heights.sampler) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &heights.set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &constants,
    };
    if (r_vkCreatePipelineLayout(dev, &layout_info, NULL, &heights.layout) != VK_SUCCESS) return false;

    VkShaderModule vertex = p_compile(SCREEN_VS, 0, "visuals copy vs"), pixel = p_compile(COPY_FS, 1, "visuals copy fs");
    heights.pass = make_pass(COPY_FORMAT, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    if (!vertex || !pixel || !heights.pass) return false;
    heights.pipeline = make_screen_pipeline(heights.pass, heights.layout, vertex, pixel, false, heights.like);
    heights.blank_image = make_height_image(1, 1);
    heights.none_image = make_height_image(1, 1);
    if (!heights.pipeline || !heights.blank_image || !heights.none_image) return false;
    heights.blank = make_height_set(heights.blank_image);
    heights.none = make_height_set(heights.none_image);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!make_job(&jobs[i])) return false;
    }
    char path[PATH_SIZE + 16];
    snprintf(path, sizeof path, "%s/heights", mod_dir);
    make_folder(path);
    return heights.blank && heights.none && make_path_objects(heights.pool);
}
static void prepare_heights(void *argument) {
    (void)argument;
    heights.objects_made = make_height_objects();
    if (!heights.objects_made) LOG("no heights for the ground: a Vulkan object could not be made\n");
    atomic_store(&heights.state, heights.objects_made ? READY : FAILED);
}

// ======================================== what needs a command buffer
static void whole_image_to_general(VkCommandBuffer cb, VkImage image) {
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1},
    };
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    d_vkCmdPipelineBarrier(cb, all, all, 0, 0, NULL, 0, NULL, 1, &barrier);
}

// Draws a texture into the job's small picture and copies that to where the processor can read it.
static void start_job(VkCommandBuffer cb, Job *job, VkImageView view, SurfaceView *surface) {
    depth_log.started++;
    job->texture = surface->texture;
    job->version = atomic_load(&job->texture->version);
    job->frame = F.frame;
    atomic_store(&job->texture->state, ON_ITS_WAY);
    atomic_store(&job->state, JOB_COPYING);

    point_at(job->set, view);
    to_general(cb, job->image);
    VkViewport viewport = {0, 0, HEIGHT_SIZE, HEIGHT_SIZE, 0, 1};
    VkRect2D area = {{0, 0}, {HEIGHT_SIZE, HEIGHT_SIZE}};
    VkRenderPassBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = heights.pass,
        .framebuffer = job->target,
        .renderArea = area,
    };
    float linear_colours = surface->srgb;
    r_vkCmdSetViewport(cb, 0, 1, &viewport);
    r_vkCmdSetScissor(cb, 0, 1, &area);
    r_vkCmdBeginRenderPass(cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    r_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, heights.pipeline);
    r_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, heights.layout, 0, 1, &job->set, 0, NULL);
    d_vkCmdPushConstants(cb, heights.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof linear_colours, &linear_colours);
    r_vkCmdDraw(cb, 3, 1, 0, 0);
    r_vkCmdEndRenderPass(cb);
    full_barrier(cb);
    VkBufferImageCopy whole = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {HEIGHT_SIZE, HEIGHT_SIZE, 1},
    };
    d_vkCmdCopyImageToBuffer(cb, job->image, VK_IMAGE_LAYOUT_GENERAL, job->buffer, 1, &whole);
    VkMemoryBarrier for_reading = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    d_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &for_reading, 0, NULL, 0,
                           NULL);
}

// The place of a picture of heights: the one that has it already, else a new one, else one long unused. -1: none free.
static int slot_for(VkCommandBuffer cb, uint64_t content) {
    int oldest = -1;
    for (int i = 0; i < height_slot_count; i++) {
        if (height_slots[i].content == content) return i;
        if (oldest < 0 || height_slots[i].used < height_slots[oldest].used) oldest = i;
    }
    if (height_slot_count == MAX_HEIGHT_SLOTS) {
        return F.frame > height_slots[oldest].used + SLOT_FRAMES_UNUSED ? oldest : -1;
    }
    HeightSlot *slot = &height_slots[height_slot_count];
    if (!slot->image) slot->image = make_height_image(HEIGHT_SIZE, HEIGHT_LEVELS);
    if (slot->image && !slot->set) slot->set = make_height_set(slot->image);
    if (!slot->set) return -1;
    whole_image_to_general(cb, slot->image);
    return height_slot_count++;
}

static void upload_heights(VkCommandBuffer cb, const Job *job, HeightSlot *slot) {
    VkBufferImageCopy regions[HEIGHT_LEVELS];
    VkDeviceSize offset = COPY_BYTES;
    for (int level = 0; level < HEIGHT_LEVELS; level++) {
        uint32_t size = HEIGHT_SIZE >> level;
        regions[level] = (VkBufferImageCopy){
            .bufferOffset = offset,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level, 0, 1},
            .imageExtent = {size, size, 1},
        };
        offset += level_bytes(level);
    }
    full_barrier(cb);  // (frames before this one may still read it)
    r_vkCmdCopyBufferToImage(cb, job->buffer, slot->image, VK_IMAGE_LAYOUT_GENERAL, HEIGHT_LEVELS, regions);
    full_barrier(cb);
    slot->content = job->content;
}

// The background thread is done with a job. true: commands were recorded.
static bool finish_job(VkCommandBuffer cb, Job *job) {
    SurfaceTexture *texture = job->texture;
    atomic_store(&job->state, JOB_FREE);
    if (atomic_load(&texture->version) != job->version) {  // (written to in the meantime)
        depth_log.outdated++;
        atomic_store(&texture->state, UNSEEN);
        return false;
    }
    if (!job->found) {
        atomic_store(&texture->state, NO_HEIGHTS);
        return false;
    }
    int number = slot_for(cb, job->content);
    if (number < 0) {
        depth_log.no_place++;
        atomic_store(&texture->not_before, F.frame + SLOT_FRAMES_UNUSED);
        atomic_store(&texture->state, UNSEEN);
        return false;
    }
    HeightSlot *slot = &height_slots[number];
    bool upload = slot->content != job->content;
    if (upload) {
        upload_heights(cb, job, slot);
        job->frame = F.frame;
        atomic_store(&job->state, JOB_UPLOADING);
    }
    slot->used = F.frame;
    texture->slot = number;
    texture->content = job->content;
    texture->pale = job->pale;
    atomic_store(&texture->state, HAS_HEIGHTS);
    return upload;
}

// Can surfaces be drawn with depth? Starts the preparations when first asked.
static bool heights_ready(void) {
    if (atomic_load(&heights.state) == NOT_STARTED && F.scene_pipeline && dev_ready()) {
        heights.like = F.scene_pipeline;
        atomic_store(&heights.state, IN_PROGRESS);
        run_in_background(prepare_heights, NULL);
    }
    return atomic_load(&heights.state) == READY;
}

// Called before every pass.
static void heights_step(VkCommandBuffer cb) {
    if (!heights_ready()) return;
    bool recorded = false;
    static bool blank_cleared;
    if (!blank_cleared) {
        blank_cleared = true;
        whole_image_to_general(cb, heights.blank_image);
        whole_image_to_general(cb, heights.none_image);
        VkClearColorValue top = {.float32 = {1, 1, 1, 1}}, bottom = {0};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        d_vkCmdClearColorImage(cb, heights.blank_image, VK_IMAGE_LAYOUT_GENERAL, &top, 1, &all);
        d_vkCmdClearColorImage(cb, heights.none_image, VK_IMAGE_LAYOUT_GENERAL, &bottom, 1, &all);
        full_barrier(cb);
    }
    int next = 0, wanted_now = wanted_heights_frame == F.frame ? wanted_heights_count : 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        Job *job = &jobs[i];
        int state = atomic_load(&job->state);
        bool gpu_done = F.frame > job->frame + FRAMES_UNTIL_READ;
        if (state == JOB_COPYING && gpu_done) {
            atomic_store(&job->state, JOB_WORKING);
            run_in_background(find_heights, job);
        } else if (state == JOB_WORKED) {
            recorded |= finish_job(cb, job);
        } else if (state == JOB_UPLOADING && gpu_done) {
            atomic_store(&job->state, JOB_FREE);
        } else if (state == JOB_FREE && next < wanted_now && F.frame > job->frame + FRAMES_UNTIL_READ) {
            if (!recorded) full_barrier(cb);
            start_job(cb, job, wanted_heights[next].view, wanted_heights[next].surface);
            next++;
            recorded = true;
        }
    }
    wanted_heights_count = 0;
    if (recorded) restore_port_state(cb);
}
