// Where people walk: the earth paths of a map area (part of visuals.c)
//
// On a path stones are trodden into the earth, at its edges less so, and away from it they stand free. So each area gets
// a map, seen from above, of how far a place is from the edge of a path; relief.c.inc's shader lowers the stones by it.
//
// A path is a strip of packed earth: ground with a brown texture that has hardly any stones in it, with other ground
// beside it. Where the earth is all around (a desert, a cave's floor) nobody can say where people walk: not a path.
//
// Like the grass (plant.c.inc), this is worked out in the background from what the game has loaded, also for the area the
// hunter is on the way to. The result is saved in the folder "heights" and named after the area's content.

#define PATHS_VERSION 4       // goes into the file names: to be raised when find_paths gives another result
#define PATH_SIDE 450         // squares each way, over the same ground as the grass (AREA_RADIUS)
#define PATH_TEXEL (2 * AREA_RADIUS / PATH_SIDE)  // a square is 40 units wide
#define PATH_TEXELS (PATH_SIDE * PATH_SIDE)
#define PATH_INSIDE 150.0     // so far inside its edge a path is trodden the most (units)
#define PATH_NEAREST -200.0   // what the map can say: a byte of 0 is so far from the edge (inside),
#define PATH_FARTHEST 1000.0  // and 255 so far or farther. More than C.path_reach can be
#define PATH_AROUND 30        // squares: a path has other ground within this distance
#define MAX_EARTH_STONES 0.085f  // the share of packed earth that stones may cover

// Brown, neither grey like stone nor yellow like dry grass, and nearly free of stones?
static bool is_packed_earth(const Picture *picture) {
    static const char *const others[] = {"mizu", "water", "minamo", "miki", "tree", "kabe", "wall", "kage"};
    for (size_t i = 0; i < sizeof others / sizeof *others; i++) {  // water, trunks, walls, shadows
        if (strstr(picture->name, others[i])) return false;
    }
    int count = picture->width * picture->height;
    double sum[4] = {0};
    for (int i = 0; i < count; i++)
        for (int c = 0; c < 4; c++) sum[c] += picture->pixels[i * 4 + c];
    double red = sum[0], green = sum[1], blue = sum[2];
    bool brown = green < red * .89 && blue < red * .73 && red > 35.0 * count;
    bool yellow = blue < green * .5 && green > red * .7;
    if (!brown || yellow || sum[3] < 250.0 * count) return false;

    uint8_t *pixels = malloc(HEIGHT_SIZE * HEIGHT_SIZE * 4), *stones = malloc(HEIGHT_SIZE * HEIGHT_SIZE);
    int covered = HEIGHT_SIZE * HEIGHT_SIZE;
    for (int i = 0; pixels && i < HEIGHT_SIZE * HEIGHT_SIZE; i++) {
        const float uv[2] = {((float)(i % HEIGHT_SIZE) + .5f) / HEIGHT_SIZE, ((float)(i / HEIGHT_SIZE) + .5f) / HEIGHT_SIZE};
        memcpy(pixels + i * 4, texel(picture, uv), 4);
    }
    if (pixels && stones && stone_heights(pixels, stones)) {
        covered = 0;
        for (int i = 0; i < HEIGHT_SIZE * HEIGHT_SIZE; i++) covered += stones[i] > 50;
    }
    free(pixels);
    free(stones);
    return (float)covered < MAX_EARTH_STONES * HEIGHT_SIZE * HEIGHT_SIZE;
}

typedef struct {
    float height;  // of the ground there; NO_GROUND: none
    float earth;   // how much of what one sees there is packed earth, 0 to 1
} PathSquare;
#define NO_GROUND -1e9f
#define COVERS 100.0f   // ground so far above other ground hides it; what is higher is a roof or an arch
#define TOUCHES 20.0f   // a layer lies so close to its ground

static void note_square(PathSquare *square, float height, float opacity, bool overlay, bool earth) {
    bool empty = square->height == NO_GROUND;
    if (!overlay) {
        if (!empty && (height < square->height || height > square->height + COVERS)) return;
        *square = (PathSquare){height, earth};
        return;
    }
    if (empty || fabsf(height - square->height) > TOUCHES) {
        if (earth) *square = (PathSquare){height, opacity};  // (the other ground is a roof above it)
        return;
    }
    square->earth = square->earth * (1 - opacity) + (earth ? opacity : 0);
}
// Goes through the squares whose middle is in the triangle, seen from above.
static void note_ground(const Surface *surface, const Triangle *triangle, bool earth, PathSquare *squares) {
    const Corner *corners[3];
    float x[3], z[3];
    for (int i = 0; i < 3; i++) {
        corners[i] = &surface->corners[triangle->corners[i]];
        x[i] = (corners[i]->place[0] + AREA_RADIUS) / PATH_TEXEL - .5f;
        z[i] = (corners[i]->place[2] + AREA_RADIUS) / PATH_TEXEL - .5f;
    }
    float twice_area = (x[1] - x[0]) * (z[2] - z[0]) - (z[1] - z[0]) * (x[2] - x[0]);
    if (fabsf(twice_area) < 1e-6f) return;
    int first_x = (int)fmaxf(0, fminf(x[0], fminf(x[1], x[2]))), first_z = (int)fmaxf(0, fminf(z[0], fminf(z[1], z[2])));
    int last_x = (int)fminf((float)PATH_SIDE - 1, fmaxf(x[0], fmaxf(x[1], x[2])));
    int last_z = (int)fminf((float)PATH_SIDE - 1, fmaxf(z[0], fmaxf(z[1], z[2])));
    for (int row = first_z; row <= last_z; row++) {
        for (int column = first_x; column <= last_x; column++) {
            float px = (float)column - x[0], pz = (float)row - z[0];
            float v = (px * (z[2] - z[0]) - pz * (x[2] - x[0])) / twice_area;
            float w = ((x[1] - x[0]) * pz - (z[1] - z[0]) * px) / twice_area;
            float u = 1 - v - w;
            if (u < 0 || v < 0 || w < 0) continue;
            float height = corners[0]->place[1] * u + corners[1]->place[1] * v + corners[2]->place[1] * w;
            float opacity = (corners[0]->colour[3] * u + corners[1]->colour[3] * v + corners[2]->colour[3] * w) / 255;
            note_square(&squares[row * PATH_SIDE + column], height, opacity, surface->overlay, earth);
        }
    }
}

// The mean of the (2 radius + 1)² values around each.
static void path_blur(float *values, int radius) {
    float *sums = malloc((size_t)(PATH_SIDE + 1) * sizeof *sums);
    for (int pass = 0; sums && pass < 2; pass++) {
        int step = pass ? PATH_SIDE : 1, line_step = pass ? 1 : PATH_SIDE;
        for (int line = 0; line < PATH_SIDE; line++) {
            float *value = values + line * line_step;
            sums[0] = 0;
            for (int i = 0; i < PATH_SIDE; i++) sums[i + 1] = sums[i] + value[i * step];
            for (int i = 0; i < PATH_SIDE; i++) {
                int from = i < radius ? 0 : i - radius, to = i + radius >= PATH_SIDE ? PATH_SIDE : i + radius + 1;
                value[i * step] = (sums[to] - sums[from]) / (float)(2 * radius + 1);
            }
        }
    }
    free(sums);
}
// distance: 0 in the squares to start from, a big number elsewhere. Becomes the distance to the nearest of them, in squares.
static void spread_distance(float *distance) {
    static const int dx[4] = {-1, -1, 0, 1}, dz[4] = {0, -1, -1, -1};
    static const float length[4] = {1, 1.4142f, 1, 1.4142f};
    for (int turn = 1; turn >= -1; turn -= 2) {  // from the first square to the last, and back
        for (int i = turn > 0 ? 0 : PATH_TEXELS - 1; i >= 0 && i < PATH_TEXELS; i += turn) {
            for (int k = 0; k < 4; k++) {
                int x = i % PATH_SIDE + dx[k] * turn, z = i / PATH_SIDE + dz[k] * turn;
                if (x < 0 || z < 0 || x >= PATH_SIDE || z >= PATH_SIDE) continue;
                distance[i] = fminf(distance[i], distance[z * PATH_SIDE + x] + length[k]);
            }
        }
    }
}

// out: PATH_TEXELS bytes, from PATH_NEAREST to PATH_FARTHEST. false: there are no paths.
static bool find_paths(const Ground *ground, uint8_t *out) {
    PathSquare *squares = malloc((size_t)PATH_TEXELS * sizeof *squares);
    float *numbers = malloc((size_t)PATH_TEXELS * 4 * sizeof *numbers);
    bool *earth = calloc(ground->material_count + 1, sizeof *earth), *known = calloc(ground->material_count + 1, sizeof *known);
    bool any = false;
    if (!squares || !numbers || !earth || !known) goto end;
    for (int i = 0; i < PATH_TEXELS; i++) squares[i] = (PathSquare){NO_GROUND, 0};
    enum { EARTH, GROUND, LAYERS, PASSES };
    for (int pass = EARTH; pass < PASSES && (any || pass == EARTH); pass++) {
        for (uint32_t m = 0; m < ground->mesh_count; m++) {
            Surface surface;
            if (surface_open(ground, &ground->meshes[m], &surface)) {
                uint32_t material = (uint32_t)(surface.picture - ground->pictures);
                if (!known[material]) {
                    known[material] = true;
                    uint32_t same = 0;  // (several materials can have one texture)
                    while (same < material && !(known[same] && !strcmp(ground->pictures[same].name, surface.picture->name))) same++;
                    earth[material] = same < material ? earth[same] : is_packed_earth(surface.picture);
                    any |= earth[material];
                }
                bool now = pass == LAYERS ? surface.overlay : !surface.overlay && earth[material] == (pass == EARTH);
                // (leaves, water and the like hide nothing)
                if (pass == LAYERS && !earth[material]) now &= !is_cut_out(surface.picture) && !strstr(surface.picture->name, "mizu");
                for (int t = 0; now && t < surface.triangle_count; t++)
                    note_ground(&surface, &surface.triangles[t], earth[material], squares);
            }
            surface_close(&surface);
        }
    }
    if (!any) goto end;

    float *amount = numbers, *share = amount + PATH_TEXELS, *all = share + PATH_TEXELS, *inside = all + PATH_TEXELS;
    for (int i = 0; i < PATH_TEXELS; i++) {
        amount[i] = share[i] = squares[i].earth;
        all[i] = squares[i].height != NO_GROUND;
    }
    path_blur(amount, 1);
    path_blur(share, PATH_AROUND);
    path_blur(all, PATH_AROUND);
    any = false;
    float *outside = share;
    for (int i = 0; i < PATH_TEXELS; i++) {
        float strip = 1 - limit((share[i] / fmaxf(all[i], 1e-3f) - .6f) / .2f, 0, 1);
        bool path = amount[i] * strip > .35f;
        any |= path;
        outside[i] = path ? 0 : 1e6f;
        inside[i] = path ? 1e6f : 0;
    }
    if (!any) goto end;
    spread_distance(outside);
    spread_distance(inside);
    for (int i = 0; i < PATH_TEXELS; i++) {
        float from_edge = (outside[i] > 0 ? outside[i] - .5f : .5f - inside[i]) * PATH_TEXEL;
        float part = (from_edge - (float)PATH_NEAREST) / (float)(PATH_FARTHEST - PATH_NEAREST);
        out[i] = (uint8_t)(255 * limit(part, 0, 1) + .5f);
    }
end:
    free(squares);
    free(numbers);
    free(earth);
    free(known);
    return any;
}

// ======================================== the maps of the areas, in memory the graphics card can read
#define PATH_MAPS 12
#define PATH_FRAMES_UNUSED 600  // after so many frames without use another area may have the place
typedef struct {  // as the shader has it (Paths in relief.c.inc)
    float wear, reach;  // C.path_wear and C.path_reach
    uint32_t unused[2];
    uint8_t squares[PATH_TEXELS];
} PathMemory;
#define EARTH_LAYERS 96
typedef struct {
    char name[32];      // like m01a03d
    char place[PLACE_SIZE];
    _Atomic int state;  // NOT_STARTED to FAILED; READY: "set" can be drawn with
    uint64_t used;
    VkBuffer buffer;
    PathMemory *memory;
    VkDescriptorSet set;
    struct { uint32_t index_count, middle_index; } layers[EARTH_LAYERS];  // its layers of earth and rock
    int layer_count;
} PathMap;
static PathMap path_maps[PATH_MAPS];
static struct {
    VkDescriptorSetLayout set_layout;
    PathMap free_ground;  // no path anywhere
    PathMap *area;        // the one of the area the hunter is in; NULL: not there yet
    VkDescriptorSet now;  // what to draw with
    _Atomic int busy;     // the background thread is at work
    char wanted[PLACE_SIZE];
} paths;

static bool make_path_map(PathMap *map, VkDescriptorPool pool) {
    VkDevice dev = g_vk->dev;
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof(PathMemory),
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    if (d_vkCreateBuffer(dev, &info, NULL, &map->buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements needs;
    d_vkGetBufferMemoryRequirements(dev, map->buffer, &needs);
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = needs.size,
        .memoryTypeIndex = mem_type(needs.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VkDeviceMemory memory;
    VkDescriptorSetAllocateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &paths.set_layout,
    };
    if (d_vkAllocateMemory(dev, &allocate, NULL, &memory) != VK_SUCCESS ||
        r_vkBindBufferMemory(dev, map->buffer, memory, 0) != VK_SUCCESS ||
        r_vkMapMemory(dev, memory, 0, VK_WHOLE_SIZE, 0, (void **)&map->memory) != VK_SUCCESS ||
        d_vkAllocateDescriptorSets(dev, &set_info, &map->set) != VK_SUCCESS) return false;
    memset(map->memory->squares, 255, PATH_TEXELS);
    map->memory->wear = map->memory->reach = 0;
    VkDescriptorBufferInfo buffer = {map->buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = map->set,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &buffer,
    };
    r_vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
    return true;
}
// Called once in the background, with the objects of heights.c.inc. The pool has room for PATH_MAPS + 1 of these sets.
static bool make_path_objects(VkDescriptorPool pool) {
    VkDescriptorSetLayoutBinding binding = {
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    if (d_vkCreateDescriptorSetLayout(g_vk->dev, &info, NULL, &paths.set_layout) != VK_SUCCESS) return false;
    if (!make_path_map(&paths.free_ground, pool)) return false;
    for (int i = 0; i < PATH_MAPS; i++) {
        if (!make_path_map(&path_maps[i], pool)) return false;
    }
    paths.now = paths.free_ground.set;
    return true;
}

// ---- in the background
static uint64_t hash_more(uint64_t hash, const void *data, size_t size) {
    const uint8_t *bytes = data;
    for (; size >= 8; size -= 8, bytes += 8) {
        uint64_t part;
        memcpy(&part, bytes, 8);
        hash = (hash ^ part) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 29;
    }
    for (; size; size--) hash = (hash ^ *bytes++) * 0x100000001B3ull;
    return hash;
}
static uint64_t content_of_ground(const Ground *ground) {
    uint64_t hash = hash_more(0xCBF29CE484222325ull, ground->vertices, ground->vertex_bytes);
    hash = hash_more(hash, ground->indices, (size_t)ground->index_count * 2);
    for (uint32_t i = 0; i < ground->mesh_count; i++) hash = hash_more(hash, &ground->meshes[i].group, 8);
    for (uint32_t i = 0; i < ground->material_count; i++) {
        const Picture *picture = &ground->pictures[i];
        if (picture->pixels) hash = hash_more(hash, picture->pixels, (size_t)picture->width * picture->height * 4);
    }
    return hash;
}
static bool load_paths(const char *file_path, uint8_t *out) {
    FILE *file = fopen(file_path, "rb");
    bool complete = file && fread(out, 1, PATH_TEXELS, file) == PATH_TEXELS && fgetc(file) == EOF;
    if (file) fclose(file);
    return complete;
}
static void save_paths(const char *file_path, const uint8_t *map) {
    char new_path[PATH_SIZE + 64];
    snprintf(new_path, sizeof new_path, "%s/heights/newpaths", mod_dir);
    FILE *file = fopen(new_path, "wb");
    bool saved = file && fwrite(map, 1, PATH_TEXELS, file) == PATH_TEXELS;
    if (file && fclose(file)) saved = false;
    if (saved) replace_file(new_path, file_path);
}

// Layers of earth, gravel or rock laid over the ground. Their shaders can look like those of water and leaves, and water
// has pictures without see-through places too, so the names of the textures decide.
static bool is_earth_or_rock(const Picture *picture) {
    static const char *const words[] = {"jimen", "grd", "jari", "suna", "mud", "iwa", "ishi", "rock", "kabe", "yuka"};
    if (!picture->pixels || is_cut_out(picture)) return false;
    for (size_t i = 0; i < sizeof words / sizeof *words; i++) {  // ground, gravel, sand, rock, stone, cliff, floor
        if (strstr(picture->name, words[i])) return true;
    }
    return false;
}
static void find_earth_layers(const Ground *ground, PathMap *map) {
    map->layer_count = 0;
    for (uint32_t i = 0; i < ground->mesh_count && map->layer_count < EARTH_LAYERS; i++) {
        const GameMesh *mesh = &ground->meshes[i];
        uint32_t material = mesh->group >> 12 & 0xFFF;
        if (!(mesh->flags & 1) || material >= ground->material_count || strncmp(ground->names[material], "XfBA", 4)) continue;
        if ((uint64_t)mesh->first_index + mesh->index_count > ground->index_count || mesh->index_count < 3) continue;
        if (!is_earth_or_rock(&ground->pictures[material])) continue;
        map->layers[map->layer_count].index_count = mesh->index_count;
        map->layers[map->layer_count++].middle_index = ground->indices[mesh->first_index + mesh->index_count / 2];
    }
}

// The place for a new map: a free one, else the one longest unused.
static PathMap *free_path_map(void) {
    PathMap *oldest = NULL;
    for (int i = 0; i < PATH_MAPS; i++) {
        if (atomic_load(&path_maps[i].state) == NOT_STARTED) return &path_maps[i];
        if (!oldest || path_maps[i].used < oldest->used) oldest = &path_maps[i];
    }
    return F.frame > oldest->used + PATH_FRAMES_UNUSED ? oldest : NULL;
}
static void find_wanted_paths(void *unused) {
    (void)unused;
    step_back();
    char name[32];
    uint32_t model = find_area_model(paths.wanted, name);
    PathMap *map = model ? free_path_map() : NULL;
    Ground ground;
    if (map) {
        atomic_store(&map->state, IN_PROGRESS);
        double start = seconds_now();
        bool complete = read_ground(model, &ground);
        if (complete) {
            char file_path[PATH_SIZE + 64];
            snprintf(file_path, sizeof file_path, "%s/heights/paths-%016llx-%d", mod_dir,
                     (unsigned long long)content_of_ground(&ground), PATHS_VERSION);
            bool saved = load_paths(file_path, map->memory->squares);
            if (!saved) {
                if (!find_paths(&ground, map->memory->squares)) memset(map->memory->squares, 255, PATH_TEXELS);
                save_paths(file_path, map->memory->squares);
            }
            find_earth_layers(&ground, map);
            strcpy(map->name, name);
            strcpy(map->place, paths.wanted);
            map->used = F.frame;
            if (C.debug) LOG("area %s: paths %s, %d layers of earth, %.0f ms\n", name, saved ? "read" : "worked out", map->layer_count, (seconds_now() - start) * 1000);
        }
        ground_free(&ground);
        atomic_store(&map->state, complete ? READY : NOT_STARTED);  // (not all of it is loaded yet: again in a moment)
    }
    atomic_store(&paths.busy, 0);
}

// ---- once a frame
static PathMap *paths_of(const char *place) {
    for (int i = 0; place[0] && i < PATH_MAPS; i++) {
        if (atomic_load(&path_maps[i].state) == READY && !strcmp(path_maps[i].place, place)) return &path_maps[i];
    }
    return NULL;
}
static void pick_paths(void) {
    char place[PLACE_SIZE], next[PLACE_SIZE];
    where_we_are(place, next);
    PathMap *found = paths_of(place), *ahead = paths_of(next);
    if (found) {
        found->used = F.frame;
        found->memory->wear = C.path_wear;  // (a frame still being drawn may see it too: no harm)
        found->memory->reach = C.path_reach;
    }
    if (ahead) ahead->used = F.frame;
    paths.now = found ? found->set : paths.free_ground.set;
    paths.area = found;
    static double last_try;
    // Either may not be loaded (at the start of a hunt the game can name a next area that never comes), so if both are
    // missing they take turns.
    static bool next_first;
    bool here_missing = place[0] && !found, next_missing = next[0] && !ahead;
    const char *wanted_place = next_missing && (next_first || !here_missing) ? next : here_missing ? place : "";
    if (!wanted_place[0] || F.time < last_try + .1 || atomic_load(&paths.busy)) return;
    last_try = F.time;
    next_first = !next_first;
    strcpy(paths.wanted, wanted_place);
    atomic_store(&paths.busy, 1);
    run_in_background(find_wanted_paths, NULL);
}

// Is the mesh that is about to be drawn a layer of earth or rock?
static bool is_earth_layer(uint32_t first_index, uint32_t index_count) {
    const PathMap *map = paths.area;
    for (int i = 0; map && i < map->layer_count; i++) {
        if (draws_indices(map->layers[i].index_count, map->layers[i].middle_index, first_index, index_count)) return true;
    }
    return false;
}
