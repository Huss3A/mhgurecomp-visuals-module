// Depth on the surfaces of the map (part of visuals.c)
//
// Ground, cliffs and rocks are flat pictures in the game. Here each pixel looks along the camera's line into the surface
// and takes the texture from where the line meets it: cracks sink in and stones stand out. The outline of a mesh stays.
//
// It is done in the game's own pixel shader, so light, shadow and fog are the map's. Level ground has heights worked out
// from its texture, so that stones stand up as a whole (stones.c.inc, heights.c.inc). Cliffs and boulders are stone all
// over: there, what is darker than its surroundings lies deeper.

#define RELIEF_FROM 1500  // from here to RELIEF_TO (units from the camera) it fades away
#define RELIEF_TO 2800

// Added to the vertex shader: the pixel's place in the world and the camera's, from the draw's own matrices.
static const char *RELIEF_VS =
    "\nlayout(location = 12) out vec3 relief_world;\n"
    "layout(location = 13) flat out vec3 relief_eye;\n"
    "void main() {\n"
    "  game_main();\n"
    "  vec4 place = vec4(a0.xyz, 1.0);\n"
    "  relief_world = vec3(dot(uintBitsToFloat(cb3[0]), place), dot(uintBitsToFloat(cb3[1]), place),\n"
    "                      dot(uintBitsToFloat(cb3[2]), place));\n"
    // the camera: where the screen's x, y and w are all 0
    "  mat4 m = mat4(uintBitsToFloat(cb4[0]), uintBitsToFloat(cb4[1]), uintBitsToFloat(cb4[2]), uintBitsToFloat(cb4[3]));\n"
    "  vec3 x = vec3(m[0].x, m[1].x, m[2].x), y = vec3(m[0].y, m[1].y, m[2].y), w = vec3(m[0].w, m[1].w, m[2].w);\n"
    "  float d = dot(x, cross(y, w));\n"
    "  relief_eye = abs(d) < 1e-12 ? vec3(1e9)\n"
    "      : -(m[3].x * cross(y, w) + m[3].y * cross(w, x) + m[3].w * cross(x, y)) / d;\n"
    "}\n";

// Put in front of the pixel shader's main. RELIEF_TEXTURE: the colour texture. RELIEF_STRENGTH: 1 = as meant.
static const char *RELIEF_FS =
    "layout(location = 12) in vec3 relief_world;\n"
    "layout(location = 13) flat in vec3 relief_eye;\n"
    "vec2 relief_uv, relief_dx, relief_dy;\n"
    "float relief_light = 1.0, relief_around = 0.0;\n"
    "float relief_grey(vec2 at, float level) {\n"
    "  return dot(textureLod(RELIEF_TEXTURE, at, level).rgb, vec3(0.3, 0.59, 0.11)) + 0.02;\n"
    "}\n"
    // how high a place stands, 1 = surface, 0 = deepest. Level ground has heights of its own (heights.c.inc); on cliffs
    // and boulders what is darker than around it lies deeper, and the texture's smaller copies give the surroundings
    "layout(set = RELIEF_SET, binding = 0) uniform sampler2D relief_heights;\n"
    "float relief_level_ground = 0.0, relief_ground_level = 0.0, relief_free = 1.0;\n"
    // how far stones may stand out at a place: on paths they are trodden in (paths.c.inc)
    "layout(set = RELIEF_SET + 1, binding = 0) readonly buffer Paths { float relief_wear, relief_reach; uint unused[2]; uint relief_paths[]; };\n"
    "float relief_path(ivec2 at) {\n"
    "  at = clamp(at, ivec2(0), ivec2(" AS_TEXT(PATH_SIDE) " - 1));\n"
    "  int number = at.y * " AS_TEXT(PATH_SIDE) " + at.x;\n"
    "  return float(relief_paths[number >> 2] >> uint((number & 3) * 8) & 255u) / 255.0;\n"
    "}\n"
    "float relief_free_at(vec2 place) {\n"
    "  vec2 at = (place + " AS_TEXT(AREA_RADIUS) ") * " AS_TEXT(PATH_SIDE) ".0 / (2.0 * " AS_TEXT(AREA_RADIUS) ") - 0.5, part = fract(at);\n"
    "  ivec2 whole = ivec2(floor(at));\n"
    "  float there = mix(mix(relief_path(whole), relief_path(whole + ivec2(1, 0)), part.x),\n"
    "                    mix(relief_path(whole + ivec2(0, 1)), relief_path(whole + 1), part.x), part.y);\n"
    "  float from_edge = mix(" AS_TEXT(PATH_NEAREST) ", " AS_TEXT(PATH_FARTHEST) ", there);\n"
    "  return 1.0 - relief_wear * (1.0 - smoothstep(-" AS_TEXT(PATH_INSIDE) ", max(relief_reach, 1.0), from_edge));\n"
    "}\n"
    "float relief_height(vec2 at, float level) {\n"
    "  float ground = 0.0;\n"
    "  if (relief_level_ground > 0.0) ground = textureLod(relief_heights, at, relief_ground_level).r * relief_free;\n"
    "  if (relief_level_ground >= 1.0) return ground;\n"
    "  float shape = log2(relief_grey(at, level + 1.5) / relief_around), fine = log2(relief_grey(at, level) / relief_around);\n"
    "  return mix(clamp(0.65 + 0.45 * shape + 0.12 * fine, 0.0, 1.0), ground, relief_level_ground);\n"
    "}\n"
    "void relief() {\n"
    "  relief_uv = v6.xy;\n"
    "  relief_dx = dFdx(v6.xy);\n"
    "  relief_dy = dFdy(v6.xy);\n"
    "  vec3 p1 = dFdx(relief_world), p2 = dFdy(relief_world), normal = cross(p1, p2);\n"
    "  float near = 1.0 - smoothstep(" AS_TEXT(RELIEF_FROM) ".0, " AS_TEXT(RELIEF_TO) ".0, distance(relief_world, relief_eye));\n"
    "  float area = length(normal), turn = relief_dx.x * relief_dy.y - relief_dx.y * relief_dy.x;\n"
    "  if (near <= 0.0 || !(area > 1e-9) || !(abs(turn) > 1e-14) ||\n"
    "      textureLod(RELIEF_TEXTURE, relief_uv, 20.0).a < 0.99) return;\n"
    "  normal /= area;\n"
    "  vec3 view = normalize(relief_world - relief_eye);\n"
    "  if (dot(normal, view) > 0.0) normal = -normal;\n"
    // how many units one repeat of the texture covers, both ways; none where the map stretches it
    "  float wide = length(p1 * relief_dy.y - p2 * relief_dx.y) / abs(turn);\n"
    "  float high = length(p2 * relief_dx.x - p1 * relief_dy.x) / abs(turn);\n"
    "  float tile = min(wide, high);\n"
    "  near *= 1.0 - smoothstep(1.5, 2.4, max(wide, high) / tile);\n"
    "  relief_level_ground = smoothstep(0.55, 0.8, abs(normal.y));\n"
    "  if (textureSize(relief_heights, 0).x == 1) {\n"  // (not there yet, or not to have any: heights.c.inc)
    "    if (texelFetch(relief_heights, ivec2(0), 0).r < 0.5) return;\n"
    "    near *= 1.0 - relief_level_ground;\n"
    "    relief_level_ground = 0.0;\n"
    "  }\n"
    "  if (near <= 0.0) return;\n"
    "  if (relief_level_ground > 0.0) relief_free = relief_free_at(relief_world.xz);\n"
    "  vec2 size = vec2(textureSize(RELIEF_TEXTURE, 0));\n"
    "  float full = log2(max(size.x, size.y));\n"
    "  vec3 tone = textureLod(RELIEF_TEXTURE, relief_uv, max(full - 3.0, 0.0)).rgb;\n"
    // plants get less: green ones, and dry ones, which are yellow (earth is redder, stone greyer)
    "  float green = smoothstep(1.05, 1.5, tone.g / max(max(tone.r, tone.b), 0.01));\n"
    "  float dry = smoothstep(0.88, 1.0, tone.g / max(tone.r, 0.01)) * smoothstep(0.2, 0.45, 1.0 - tone.b / max(tone.g, 0.01));\n"
    "  float deep = clamp(tile * 0.03, 1.5, 20.0) * near * RELIEF_STRENGTH * (1.0 - 0.7 * max(green, dry))\n"
    "      * mix(1.0, 0.58, relief_level_ground);\n"
    "  float seen = log2(max(length(relief_dx * size), length(relief_dy * size)));\n"
    "  relief_ground_level = max(log2(max(length(relief_dx), length(relief_dy)) * " AS_TEXT(HEIGHT_SIZE) ".0) - 0.5, 0.0);\n"
    "  float level = max(max(seen, full - 7.5), 0.0);\n"  // (at most 180 texels a side: finer detail is noise)
    "  relief_around = relief_grey(relief_uv, max(full - 3.5, level + 1.0));\n"
    "  vec3 q1 = cross(normal, p1), q2 = cross(p2, normal);\n"
    "  float span = dot(p1, q2), facing = dot(normal, view);\n"
    "  if (!(abs(span) > 1e-9)) return;\n"
    "  vec3 slide = (view - normal * facing) / max(-facing, 0.25);\n"
    "  vec2 way = (dot(slide, q2) * relief_dx + dot(slide, q1) * relief_dy) / span * deep;\n"
    // Level ground stays where it is, and its stones stand up from it: the way starts as far above it as they can reach.
    // (Otherwise all the earth would slide, and no longer fit a layer of the same earth drawn without depth.)
    "  relief_uv -= way * relief_level_ground;\n"
    "  int steps = int(clamp(length(way * size) / exp2(level) * 1.5, 6.0, 32.0));\n"
    "  float one = 1.0 / float(steps), k = 0.0, now = relief_height(relief_uv, level), before = now;\n"
    "  for (int i = 0; i < steps && 1.0 - now > k; i++) {\n"
    "    before = now;\n"
    "    k += one;\n"
    "    now = relief_height(relief_uv + way * k, level);\n"
    "  }\n"
    "  float under = (1.0 - now) - k, over = (1.0 - before) - (k - one);\n"
    "  if (k > 0.0) k = clamp(k - one * under / min(under - over, -1e-4), 0.0, 1.0);\n"
    "  relief_uv += way * k;\n"
    // a soft light from above and the side across it, and darker in the depth
    "  vec3 sun = vec3(0.45, 0.8, 0.35), along = sun - normal * dot(normal, sun);\n"
    "  vec2 to_sun = (dot(along, q2) * relief_dx + dot(along, q1) * relief_dy) / span;\n"
    "  float pace = tile / size.x * 1.5 * exp2(level), here = relief_height(relief_uv, level);\n"
    "  float slope = (here - relief_height(relief_uv + to_sun * pace, level)) * deep / pace, shadow = 0.0;\n"
    "  for (int i = 1; i <= 4; i++) {\n"
    "    float t = float(i) / 4.0;\n"
    "    shadow = max(shadow, relief_height(relief_uv + to_sun * deep * 1.2 * t, level) - here - t * 0.8);\n"
    "  }\n"
    "  float light = (1.0 + 0.35 * clamp(slope, -0.8, 0.8)) * (1.0 - 0.4 * smoothstep(0.02, 0.35, shadow))\n"
    "      * mix(mix(0.84, 1.05, here), 1.0 + 0.05 * here, relief_level_ground);\n"
    "  relief_light = mix(1.0, light, near);\n"
    "}\n"
    "vec4 relief_lit(vec4 colour) { return vec4(colour.rgb * relief_light, colour.a); }\n";

// "call" is a "texture(t2, vec2(as_f(r8), as_f(r9)))" in "text". Is its place the surface's own, v6?
static bool reads_surface(const char *text, const char *call) {
    char set[24];
    int number;
    if (!strncmp(strchr(call, ',') + 1, " v6.xy)", 7)) return true;
    if (sscanf(call, "texture(t%*d, vec2(as_f(r%d)", &number) != 1) return false;
    int length = snprintf(set, sizeof set, "r%d = ", number);
    for (const char *p = call; p > text; p--) {
        if (strncmp(p, set, (size_t)length) || p[-1] != ' ') continue;
        return !strncmp(p + length, "as_u(v6[0]", strlen("as_u(v6[0]"));
    }
    return false;
}

// Is the picture read by "call" used as a colour? (A bump map gives two channels only.)
static bool is_colour_read(const char *call) {
    const char *end = strstr(call, "\n    }");
    const char *blue = strstr(call, "t[2]");
    return blue && end && blue < end;
}

// Where the game's own code starts. With SmoothGradients or HDR on, the port has it in a function of its own, and main
// only calls that and keeps the result in range.
static char *game_code(const char *text, const char **head) {
    static const char *const heads[] = {"void hdr_guarded_main() {", "void main() {"};
    for (int i = 0; i < 2; i++) {
        char *found = strstr(text, heads[i]);
        *head = heads[i];
        if (found) return found;
    }
    return NULL;
}

// Does it leave out pixels? Leaves are cut out that way. In a blended layer it can be just what nobody would see.
static bool has_holes(const char *text) {
    return strstr(text, "discard;") != NULL;
}

// The pixel shader with depth for one of the game's; NULL: it has no colour texture of its own, or holes in it.
// colour_out: the number of its colour texture. heights_set: the descriptor set the heights come in.
static char *make_relief_fs(const char *game_text, bool holes_allowed, int strength_percent, uint32_t heights_set,
                            int *colour_out) {
    const char *head;
    char *main_at = game_code(game_text, &head);
    if (!main_at || !strstr(game_text, "in vec4 v6;") || (has_holes(game_text) && !holes_allowed)) return NULL;
    int colour = -1;
    for (const char *p = main_at; (p = strstr(p, "texture(t")); p++) {
        if (colour < 0 && reads_surface(main_at, p) && is_colour_read(p)) colour = atoi(p + strlen("texture(t"));
    }
    if (colour < 0) return NULL;
    *colour_out = colour;

    char *result = malloc(strlen(game_text) * 2 + strlen(RELIEF_FS) + 512);
    size_t before = (size_t)(main_at - game_text);
    memcpy(result, game_text, before);
    char *write = result + before;
    write += sprintf(write, "#define RELIEF_TEXTURE t%d\n#define RELIEF_STRENGTH %d.%02d\n#define RELIEF_SET %u\n%s",
                     colour, strength_percent / 100, strength_percent % 100, heights_set, RELIEF_FS);
    write += sprintf(write, "%s\n  relief();\n", head);
    const char *read = main_at + strlen(head);
    for (const char *found; (found = strstr(read, "texture(t")); ) {
        memcpy(write, read, (size_t)(found - read));
        write += found - read;
        const char *close = strstr(found, ")))") ? strstr(found, ")))") + 3 : found;
        bool own = reads_surface(main_at, found);
        if (own && !strncmp(strchr(found, ',') + 1, " v6.xy)", 7)) close = strchr(found, ')') + 1;
        if (own) {
            int number = atoi(found + strlen("texture(t"));
            const char *form = number == colour ? "relief_lit(textureGrad(t%d, relief_uv, relief_dx, relief_dy))"
                                                : "textureGrad(t%d, relief_uv, relief_dx, relief_dy)";
            write += sprintf(write, form, number);
            read = close;
        } else {
            *write++ = *found;
            read = found + 1;
        }
    }
    strcpy(write, read);
    return result;
}

static char *make_relief_vs(const char *game_text) {
    char *text = replace_all(_strdup(game_text), "void main() {", "void game_main() {");
    return append(text, RELIEF_VS);
}

// ---- the pipeline with depth: a copy of the game's with these two shaders, made in the background when first needed
typedef struct Relief {
    PipeInfo game;  // as the port made it
    VkPipelineInputAssemblyStateCreateInfo assembly;
    VkPipelineLayout layout;      // the port's, and after its own a set for the heights and one for the paths
    uint32_t heights_set;         // the number of that set
    uint32_t colour_set;          // which of the port's sets its colour texture is in,
    int colour_index;             // and where in it (picture_index)
    _Atomic int state;            // NOT_STARTED to FAILED
    _Atomic uint64_t pipeline;    // what to draw with; 0: none yet
    bool doubtful;                // a blended layer that may be water or leaves: only with depth if it is_earth_layer
    int strength;                 // percent: that of "pipeline", or of the one being made
    VkPipeline old;               // of the strength before; frames in flight may still use it
} Relief;

static void note_relief(PipeInfo *p, const VkGraphicsPipelineCreateInfo *info) {
    // Solid surfaces, and layers of earth or rock laid over them (blended by the vertex colour). Leaves, mist and water
    // are blended too: is_earth_layer tells them apart. Light that is added is left out.
    if (!p->attachment_count || !p->pixel_shader || p->vertex_shader->lit) return;
    const VkPipelineColorBlendAttachmentState *blend = &p->attachments[0];
    if (blend->blendEnable && blend->dstColorBlendFactor != VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) return;
    if (!p->depth_stencil.depthTestEnable) return;
    Relief *relief = calloc(1, sizeof *relief);
    if (!relief) return;
    relief->game = *p;
    relief->assembly = *info->pInputAssemblyState;
    relief->assembly.pNext = NULL;
    relief->doubtful = blend->blendEnable && (strstr(p->pixel_shader->text, "samplerCube") || has_holes(p->pixel_shader->text));
    p->relief = relief;
}

static bool make_relief_layout(Relief *relief) {
    const LayoutSets *game = mget(&layout_sets, (uint64_t)relief->game.layout);
    if (!game || game->count + 2 > MAX_SETS) return false;  // (every graphics card takes 4)
    VkDescriptorSetLayout sets[MAX_SETS];
    memcpy(sets, game->sets, game->count * sizeof *sets);
    sets[game->count] = heights.set_layout;
    sets[game->count + 1] = paths.set_layout;
    relief->heights_set = game->count;
    VkPipelineLayoutCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = game->count + 2,
        .pSetLayouts = sets,
    };
    return r_vkCreatePipelineLayout(g_vk->dev, &info, NULL, &relief->layout) == VK_SUCCESS;
}

// Where the port puts texture number "colour": "layout(set = 1, binding = 34) uniform sampler2D t2;"
static bool find_colour_texture(Relief *relief, const char *text, int colour) {
    char name[32];
    snprintf(name, sizeof name, "uniform sampler2D t%d;", colour);
    const char *end = strstr(text, name), *start = end;
    while (start && start > text && *start != '\n') start--;
    unsigned set, binding;
    if (!start || sscanf(start, " layout(set = %u, binding = %u)", &set, &binding) != 2) return false;
    relief->colour_set = set;
    relief->colour_index = picture_index(binding);
    return set < MAX_SETS && relief->colour_index >= 0;
}

static void build_relief(void *argument) {
    Relief *relief = argument;
    PipeInfo *p = &relief->game;
    int colour = -1;
    char *pixel_text = NULL;
    if (relief->layout || make_relief_layout(relief)) {
        pixel_text = make_relief_fs(p->pixel_shader->text, relief->doubtful, relief->strength, relief->heights_set, &colour);
    }
    if (pixel_text && !find_colour_texture(relief, p->pixel_shader->text, colour)) {
        free(pixel_text);
        pixel_text = NULL;
    }
    if (!pixel_text) {  // (nothing to do here: no colour texture, or one with holes)
        atomic_store(&relief->state, FAILED);
        return;
    }
    char *vertex_text = make_relief_vs(p->vertex_shader->text);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = p_compile(vertex_text, 0, "visuals depth vs"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = p_compile(pixel_text, 1, "visuals depth fs"), .pName = "main"},
    };
    VkPipeline made = VK_NULL_HANDLE;
    if (stages[0].module && stages[1].module) {
        VkVertexInputBindingDescription binding = {0, p->stride, VK_VERTEX_INPUT_RATE_VERTEX};
        VkPipelineVertexInputStateCreateInfo vertex_input = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = p->attribute_count, .pVertexAttributeDescriptions = p->attributes,
        };
        VkPipelineColorBlendStateCreateInfo blend = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = p->attachment_count, .pAttachments = p->attachments,
        };
        VkPipelineDynamicStateCreateInfo dynamic = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = p->dynamic_count, .pDynamicStates = p->dynamic_states,
        };
        VkGraphicsPipelineCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
            .pVertexInputState = &vertex_input, .pInputAssemblyState = &relief->assembly,
            .pViewportState = &p->viewport, .pRasterizationState = &p->raster, .pMultisampleState = &p->multisample,
            .pDepthStencilState = &p->depth_stencil, .pColorBlendState = &blend, .pDynamicState = &dynamic,
            .layout = relief->layout, .renderPass = p->render_pass,
        };
        if (r_vkCreateGraphicsPipelines(g_vk->dev, VK_NULL_HANDLE, 1, &info, NULL, &made) != VK_SUCCESS) made = 0;
    }
    if (!made && C.debug) {
        write_debug_file("failed_depth_vs.glsl", vertex_text);
        write_debug_file("failed_depth_fs.glsl", pixel_text);
    }
    if (!made || C.debug) LOG("depth on surfaces, %u-byte vertices: %s\n", p->stride, made ? "ready" : "failed");
    free(pixel_text);
    free(vertex_text);
    if (made) {
        if (relief->old) d_vkDestroyPipeline(g_vk->dev, relief->old, NULL);
        relief->old = (VkPipeline)atomic_load(&relief->pipeline);
        atomic_store(&relief->pipeline, (uint64_t)made);
    }
    atomic_store(&relief->state, made ? READY : FAILED);
}

// The strength in percent, once it has not moved for half a second (the slider in the menu).
static int settled_strength(void) {
    static int last = -1, settled;
    static double since;
    int now = (int)(C.surface_depth * 100 + .5f);
    if (last < 0) settled = now;
    if (now != last) {
        last = now;
        since = F.time;
    }
    if (settled != now && F.time > since + .5) settled = now;
    return settled;
}

// The pipeline with depth in place of "pipeline", if there is one. bound: it, or NULL.
static VkPipeline relief_or_itself(PipeInfo *ground, VkPipeline pipeline, Relief **bound) {
    Relief *relief = ground->relief;
    if (!relief || !heights_ready()) return pipeline;
    int strength = settled_strength(), state = atomic_load(&relief->state);
    if (strength > 0 && (state == NOT_STARTED || (state == READY && relief->strength != strength))) {
        relief->strength = strength;
        atomic_store(&relief->state, IN_PROGRESS);
        run_in_background(build_relief, relief);
    }
    VkPipeline made = (VkPipeline)atomic_load(&relief->pipeline);
    *bound = made ? relief : NULL;
    return made ? made : pipeline;
}

// Before each draw with such a pipeline: the heights that belong to the texture of this draw.
static void bind_heights(VkCommandBuffer cb, const Relief *relief, bool earth_layer) {
    VkDescriptorSet sets[2] = {heights.none, paths.now};
    if (!relief->doubtful || earth_layer) {
        sets[0] = heights_for(F.sets[relief->colour_set], relief->colour_index, relief->game.attachments[0].blendEnable);
    }
    r_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, relief->layout, relief->heights_set, 2, sets, 0, NULL);
}
