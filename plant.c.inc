// plant.c.inc: plants the grass of a map area from the ground the game has in memory. Included by visuals.c.
//
// The game keeps everything it has loaded in one table: the area's model, its materials and their textures. So nothing
// has to be shipped or read from files, and a mod that changes a map or its textures gets grass that fits.
//
// Where: on triangles that face up and whose texture is grass there (a green texel), but not where a path of gravel or
// earth lies on top (a see-through mesh). A tuft is one vertex in the ground mesh's own format, so that the ground's
// shader draws it with the ground's light and colour, and GRASS_BYTES more: height, look, slope.
//
// All of this runs on a background thread. It first copies what it needs (read_ground), then works on the copies.
#define TUFTS_PER_SQUARE_METRE 34.0f  // (100 units = 1 metre)
#define CELL_SIZE 800.0f
#define AREA_RADIUS 9000.0f     // from the middle of the map; what is farther is only scenery
#define MIN_UP 0.72f            // how much a triangle has to face up (1 = flat ground)
#define MIN_TUFTS 50            // a mesh with fewer gets none
#define COVER_TEXEL 10.0f       // paths on top of the grass are noted in squares of this size

// ------------------------------------------------------------------ what the game has loaded
#define RESOURCE_MANAGER 0x2126A64u  // in the game's program: where the table is
#define TABLE_CODE 0xBC6F48u         // two instructions of the game: the table's place in the manager, and its size
#define TYPE_MODEL 0x58A15856u
#define TYPE_MATERIAL 0x2749C8A8u
#define TYPE_TEXTURE 0x241F5DEBu
typedef struct {  // how every resource starts
    uint32_t functions;
    uint32_t unknown;
    char path[64];  // like stage\m02d\m02a04d\m02a04d
    uint32_t unknown2[2];
    uint32_t flags;  // bit 0: loaded
    uint32_t size, unknown3;
    uint32_t type;
} Resource;
_Static_assert(offsetof(Resource, type) == 0x5C, "Resource must be as in the game");

static bool read_resource(uint32_t address, uint32_t type, Resource *out) {
    if (!read_game(address, out, sizeof *out)) return false;
    out->path[sizeof out->path - 1] = 0;
    return out->type == type && (out->flags & 1);
}
static void *read_block(uint32_t address, size_t size) {  // to be freed; NULL: there is no such memory
    void *block = size && size < 64u << 20 ? malloc(size) : NULL;
    if (block && read_game(address, block, (uint32_t)size)) return block;
    free(block);
    return NULL;
}

// The number that an ARM instruction puts into a register (movw or mov); 0: it is another instruction.
static uint32_t number_in(uint32_t instruction) {
    uint32_t low = instruction & 0xFFF;
    if ((instruction & 0xFFF00000u) == 0xE3000000u) return (instruction >> 4 & 0xF000) | low;  // movw
    if ((instruction & 0xFFFF0000u) != 0xE3A00000u) return 0;                                  // mov
    uint32_t value = low & 0xFF, turn = (low >> 8) * 2;
    return turn ? value >> turn | value << (32 - turn) : value;
}
// The addresses of everything the game has loaded (0: an empty place). To be freed. NULL: not found.
// The game's table has 15360 places at +0x4034. The port moved and enlarged it after 0.24.2, and changed the game's
// instructions to match, so they are asked.
static uint32_t *loaded_resources(uint32_t *count) {
    uint32_t manager = read_game_u32(MAIN_BASE + RESOURCE_MANAGER);
    uint32_t place = number_in(read_game_u32(MAIN_BASE + TABLE_CODE));
    uint32_t size = number_in(read_game_u32(MAIN_BASE + TABLE_CODE + 4));
    *count = size / 4;
    if (!manager) return NULL;
    if (!place || !size || size > 4u << 20) {
        static atomic_bool told;
        if (!atomic_exchange(&told, true)) LOG("the game's table of loaded files was not found: no grass\n");
        return NULL;
    }
    return read_block(manager + place, size);
}

// Is this the ground of a place? place: a map's area like m02a04, or a village like v01 (where_we_are in visuals.c).
//   stage\m02d\m02a04d\m02a04d   by day; n at night
//   stage\v01\v01a00\v01a00      a village; other models in the same folder are houses and the like
static bool is_ground_of(const char *path, const char *place) {
    const char *file = strrchr(path, '\\');
    if (!file || strncmp(path, "stage\\", 6) || strncmp(file + 1, place, strlen(place))) return false;
    if (place[0] != 'v') return strlen(file + 1) == 7;
    return strlen(file + 1) == 6 && file - path > 7 && file[-7] == '\\' && !strncmp(file - 6, file + 1, 6);
}
// The model of a place's ground, and its name (like m02a04d or v01a00). 0: not loaded.
static uint32_t find_area_model(const char *place, char *name) {
    uint32_t count;
    uint32_t *table = loaded_resources(&count);
    uint32_t model = 0;
    for (uint32_t i = 0; table && i < count && !model; i++) {
        Resource resource;
        if (!table[i] || !read_resource(table[i], TYPE_MODEL, &resource)) continue;
        if (!is_ground_of(resource.path, place)) continue;
        strcpy(name, strrchr(resource.path, '\\') + 1);
        model = table[i];
    }
    free(table);
    return model;
}
// The materials have the same path as the model.
static uint32_t find_materials(const char *path) {
    uint32_t count;
    uint32_t *table = loaded_resources(&count);
    uint32_t materials = 0;
    for (uint32_t i = 0; table && i < count && !materials; i++) {
        Resource resource;
        if (table[i] && read_resource(table[i], TYPE_MATERIAL, &resource) && !strcmp(resource.path, path)) materials = table[i];
    }
    free(table);
    return materials;
}
static bool is_loaded(uint32_t model, const char *name) {
    Resource resource;
    if (!model || !read_resource(model, TYPE_MODEL, &resource)) return false;
    const char *file = strrchr(resource.path, '\\');
    return file && !strcmp(file + 1, name);
}

// ------------------------------------------------------------------ textures
typedef struct {
    char name[64];    // without the folder
    int width, height;
    uint8_t *pixels;  // red, green, blue, opacity; NULL: could not be read
} Picture;

static void unpack_565(uint32_t colour, uint8_t *out) {
    uint32_t r = colour >> 11 & 31, g = colour >> 5 & 63, b = colour & 31;
    out[0] = (uint8_t)(r << 3 | r >> 2);
    out[1] = (uint8_t)(g << 2 | g >> 4);
    out[2] = (uint8_t)(b << 3 | b >> 2);
    out[3] = 255;
}
// Block compression: 4 x 4 pixels in 8 bytes, two colours and two bits per pixel that mix them. always_four: BC3's
// colours never have the see-through one.
static void unpack_colours(const uint8_t *block, bool always_four, uint8_t out[16][4]) {
    uint32_t first = block[0] | block[1] << 8;
    uint32_t second = block[2] | block[3] << 8;
    uint8_t mix[4][4];
    unpack_565(first, mix[0]);
    unpack_565(second, mix[1]);
    bool four = always_four || first > second;
    for (int c = 0; c < 4; c++) {
        mix[2][c] = (uint8_t)(four ? (2 * mix[0][c] + mix[1][c]) / 3 : (mix[0][c] + mix[1][c]) / 2);
        mix[3][c] = (uint8_t)(four ? (mix[0][c] + 2 * mix[1][c]) / 3 : 0);
    }
    for (int i = 0; i < 16; i++) memcpy(out[i], mix[block[4 + i / 4] >> i % 4 * 2 & 3], 4);
}
// BC3's opacity: two values and three bits per pixel.
static void unpack_opacity(const uint8_t *block, uint8_t out[16][4]) {
    int mix[8] = {block[0], block[1]};
    bool eight = mix[0] > mix[1];
    int steps = eight ? 7 : 5;
    for (int i = 1; i < steps; i++) mix[i + 1] = ((steps - i) * mix[0] + i * mix[1]) / steps;
    if (!eight) {
        mix[6] = 0;
        mix[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)block[2 + i] << 8 * i;
    for (int i = 0; i < 16; i++) out[i][3] = (uint8_t)mix[bits >> 3 * i & 7];
}

#include "bc7.c.inc"

// The console's textures are stored in tiles of 64 bytes x 8 rows, and up to 16 of those in a column make a block.
static int tiles_in_block(int rows) {
    int tiles = 16;
    while (tiles > 1 && rows <= tiles / 2 * 8) tiles /= 2;
    return tiles;
}
static size_t tile_offset(int x, int y, int row_tiles, int block) {  // x in bytes
    size_t tile_y = (size_t)y / 8;
    size_t tile = (tile_y / (size_t)block * (size_t)row_tiles + (size_t)x / 64) * (size_t)block + tile_y % (size_t)block;
    int inside = x % 64 / 32 * 256 + y % 8 / 2 * 64 + x % 32 / 16 * 32 + y % 2 * 16 + x % 16;
    return tile * 512 + (size_t)inside;
}

typedef enum { UNREADABLE, RGBA8, BC1, BC3, BC7 } TextureFormat;
static TextureFormat texture_format(uint32_t number) {  // (NVN's numbers; the second of two is the sRGB one)
    switch (number) {
    case 0x25: case 0x38: return RGBA8;
    case 0x41: case 0x42: case 0x45: case 0x46: return BC1;
    case 0x44: case 0x48: return BC3;
    case 0x4D: case 0x4E: return BC7;
    default: return UNREADABLE;
    }
}

// Reads a loaded texture at an eighth of its size: enough to tell grass from earth.
#define TEXTURE_LEVEL 3
static bool read_picture(uint32_t texture, Picture *out) {
    Resource resource;
    if (!read_resource(texture, TYPE_TEXTURE, &resource)) return false;
    const char *file = strrchr(resource.path, '\\');
    snprintf(out->name, sizeof out->name, "%s", file ? file + 1 : resource.path);

    int width = (int)read_game_u32(texture + 0xDC);
    int height = (int)read_game_u32(texture + 0xE0);
    uint32_t gpu = read_game_u32(texture + 0xD0);
    uint32_t all_bytes = read_game_u32(gpu + 0x14);
    TextureFormat format = texture_format(read_game_u32(gpu + 0x30));
    uint32_t pixels = read_game_u32(gpu + 0x1C4);
    if (width < 1 || height < 1 || width > 16384 || height > 16384 || !pixels) return false;
    if (format == UNREADABLE) return false;
    int unit = format == RGBA8 ? 1 : 4;  // pixels in one element, across and down
    int unit_bytes = format == RGBA8 ? 4 : format == BC1 ? 8 : 16;

    // The sizes come one after another. Take the wanted one, or the last there is.
    size_t offset = 0, size = 0;
    int across = 0, down = 0, row_tiles = 0, block = 0;
    for (int level = 0; level <= TEXTURE_LEVEL; level++) {
        int w = width >> level > 0 ? width >> level : 1;
        int h = height >> level > 0 ? height >> level : 1;
        int next_across = (w + unit - 1) / unit, next_down = (h + unit - 1) / unit;
        int next_row_tiles = (next_across * unit_bytes + 63) / 64, next_block = tiles_in_block(next_down);
        int block_rows = next_block * 8;
        size_t next_size = (size_t)next_row_tiles * 64 * (size_t)((next_down + block_rows - 1) / block_rows * block_rows);
        if (level && offset + size + next_size > all_bytes) break;
        offset += size;
        size = next_size;
        across = next_across, down = next_down, row_tiles = next_row_tiles, block = next_block;
        out->width = w, out->height = h;
    }
    uint8_t *data = read_block(pixels + (uint32_t)offset, size);
    if (!data) return false;
    out->pixels = malloc((size_t)out->width * (size_t)out->height * 4);
    for (int y = 0; y < down; y++) {
        for (int x = 0; x < across; x++) {
            const uint8_t *element = data + tile_offset(x * unit_bytes, y, row_tiles, block);
            uint8_t colours[16][4];
            if (format == RGBA8) memcpy(colours[0], element, 4);
            if (format == BC1) unpack_colours(element, false, colours);
            if (format == BC3) unpack_colours(element + 8, true, colours);
            if (format == BC3) unpack_opacity(element, colours);
            if (format == BC7) unpack_bc7(element, colours);
            for (int i = 0; i < unit * unit; i++) {
                int px = x * unit + i % unit, py = y * unit + i / unit;
                if (px < out->width && py < out->height)
                    memcpy(out->pixels + (py * out->width + px) * 4, colours[i], 4);
            }
        }
    }
    free(data);
    return true;
}

static int round_down(float value) {  // (floorf is a call, and this runs millions of times)
    int whole = (int)value;
    return whole - ((float)whole > value);
}
static bool is_green(float r, float g, float b) {
    return g > r * .98f && g > b * 1.25f && g > 40;
}
static const uint8_t *texel(const Picture *picture, const float *uv) {
    int x = (int)((uv[0] - (float)round_down(uv[0])) * (float)picture->width);
    int y = (int)((uv[1] - (float)round_down(uv[1])) * (float)picture->height);
    if (x >= picture->width) x = picture->width - 1;
    if (y >= picture->height) y = picture->height - 1;
    return picture->pixels + (y * picture->width + x) * 4;
}
static bool green_texel(const uint8_t *pixel) {
    return is_green(pixel[0], pixel[1], pixel[2]);
}
static void average_colour(const Picture *picture, float *out) {
    double sum[3] = {0};
    int count = picture->width * picture->height;
    for (int i = 0; i < count; i++)
        for (int c = 0; c < 3; c++) sum[c] += picture->pixels[i * 4 + c];
    for (int c = 0; c < 3; c++) out[c] = (float)(sum[c] / count);
}
static bool green_on_average(const Picture *picture) {
    float colour[3];
    average_colour(picture, colour);
    return is_green(colour[0], colour[1], colour[2]);
}
// Some maps number their grounds (m01a06d-grd04, m03a09d-g00), so the name does not tell a meadow from gravel. The colour
// does: gravel with moss between the stones is green too, but a greyer green. At night a meadow is bluish, so what counts
// is how far green stands out from both other colours.
static float greenness(float r, float g, float b) {
    return g > 40 ? (g - (r + b) / 2) / ((r + g + b) / 3) : 0;
}
static bool is_numbered_ground(const Picture *picture) {
    const char *number = strstr(picture->name, "-g");
    if (!number) return false;
    number += strncmp(number, "-grd", 4) ? 2 : 4;
    return *number >= '0' && *number <= '9';
}
static bool is_meadow(const Picture *picture) {
    float colour[3];
    average_colour(picture, colour);
    float green = greenness(colour[0], colour[1], colour[2]);
    return green > .29f || (green > .21f && colour[1] > colour[2] * 1.5f);  // (bluish gravel: up to .28, other gravel: .20)
}
// A picture of leaves or of a whole plant is cut out: around it the texture is empty. Grass painted on the ground has no
// empty places (in the game's maps: none at all, against a fifth and more). Both are called "kusa" there.
static bool is_cut_out(const Picture *picture) {
    int count = picture->width * picture->height, empty = 0;
    for (int i = 0; i < count; i++) empty += picture->pixels[i * 4 + 3] < 40;
    return empty > count / 20;
}

// ------------------------------------------------------------------ the ground
#define NAME_BYTES 128
typedef struct {  // a mesh of the model, as the game has it
    uint16_t draw_mode, vertex_count;
    uint32_t group;   // bits 12 to 23: its material
    uint32_t flags;   // bit 0: visible; bits 16 to 23: bytes per vertex
    uint32_t first_vertex, stream;
    uint32_t format;
    uint32_t first_index, index_count, index_base;
    uint32_t unknown[3];
} GameMesh;
_Static_assert(sizeof(GameMesh) == 48, "GameMesh must be as in the game");

typedef struct {  // copies of what is needed from the game's memory
    GameMesh *meshes;
    uint32_t mesh_count;
    char (*names)[NAME_BYTES];  // of the materials
    Picture *pictures;          // the materials' textures
    uint32_t material_count;
    uint8_t *vertices;
    uint32_t vertex_bytes;
    uint16_t *indices;  // strips, 0xFFFF between them
    uint32_t index_count;
} Ground;

static void ground_free(Ground *ground) {
    for (uint32_t i = 0; ground->pictures && i < ground->material_count; i++) free(ground->pictures[i].pixels);
    free(ground->pictures);
    free(ground->meshes);
    free(ground->names);
    free(ground->vertices);
    free(ground->indices);
}

static uint32_t name_hash(const char *name) {  // (CRC-32 without the last step)
    uint32_t hash = 0xFFFFFFFF;
    for (; *name; name++) {
        hash ^= (uint8_t)*name;
        for (int bit = 0; bit < 8; bit++) hash = hash >> 1 ^ (hash & 1 ? 0xEDB88320u : 0);
    }
    return hash;
}
// The texture that belongs to a graphics object. 0: none of the materials file's.
static uint32_t texture_of(uint32_t materials_file, uint32_t graphics) {
    enum { TEXTURE_ENTRY_BYTES = 76 };
    uint32_t count = read_game_u32(materials_file + 0xC);
    uint32_t table = read_game_u32(materials_file + 0x14);
    for (uint32_t i = 0; graphics && i < count && i < 1024; i++) {
        uint32_t texture = read_game_u32(table + i * TEXTURE_ENTRY_BYTES + 4);
        if (texture && read_game_u32(texture + 0xD0) == graphics) return texture;
    }
    return 0;
}
// The texture of a material that has its colours. 0: none.
static uint32_t colour_texture(uint32_t materials_file, uint32_t hash) {
    enum { MATERIAL_WORDS = 15, NAME_HASH = 1, PARAMETER_BYTES = 2, PARAMETERS = 13 };
    uint32_t count = read_game_u32(materials_file + 0x8);
    uint32_t table = read_game_u32(materials_file + 0x18);
    for (uint32_t i = 0; i < count && i < 1024; i++) {
        uint32_t material[MATERIAL_WORDS];
        if (!read_game(table + i * sizeof material, material, sizeof material)) return 0;
        if (material[NAME_HASH] != hash) continue;
        for (uint32_t at = 0; at + 12 <= material[PARAMETER_BYTES] && at < 4096; at += 12) {
            uint32_t parameter[3];  // kind, value, meaning
            if (!read_game(material[PARAMETERS] + at, parameter, sizeof parameter)) return 0;
            if ((parameter[0] & 15) == 3 && parameter[2] >> 12 == 0xCD06F) return texture_of(materials_file, parameter[1]);
        }
    }
    return 0;
}

// false: something is not there (yet).
static bool read_ground(uint32_t model, Ground *ground) {
    memset(ground, 0, sizeof *ground);
    Resource resource;
    uint32_t fields[17];  // the model from +0x64 on
    if (!read_resource(model, TYPE_MODEL, &resource) || !read_game(model + 0x64, fields, sizeof fields)) return false;
    uint32_t materials = find_materials(resource.path);
    uint32_t materials_file = materials ? read_game_u32(materials + 0x64) : 0;
#define FIELD(offset) fields[((offset) - 0x64) / 4]
    ground->mesh_count = FIELD(0x78);
    ground->material_count = FIELD(0x84);
    ground->index_count = FIELD(0x90);
    ground->vertex_bytes = FIELD(0x9C);
    if (!materials_file || ground->mesh_count > 4096 || ground->material_count > 4096) return false;
    ground->names = read_block(FIELD(0x64), ground->material_count * NAME_BYTES);
    ground->meshes = read_block(FIELD(0x74), ground->mesh_count * sizeof *ground->meshes);
    ground->indices = read_block(read_game_u32(FIELD(0xA0) + 0x18), (size_t)ground->index_count * 2);
    ground->vertices = read_block(read_game_u32(FIELD(0xA4) + 0x18), ground->vertex_bytes);
#undef FIELD
    if (!ground->names || !ground->meshes || !ground->indices || !ground->vertices) return false;

    ground->pictures = calloc(ground->material_count, sizeof *ground->pictures);
    for (uint32_t i = 0; i < ground->material_count; i++) {
        ground->names[i][NAME_BYTES - 1] = 0;
        if (strncmp(ground->names[i], "XfB", 3)) continue;
        uint32_t texture = colour_texture(materials_file, name_hash(ground->names[i]));
        if (!texture) continue;
        bool loaded = read_game_u32(texture + 0x50) & 1;
        if (!loaded) return false;
        if (!read_picture(texture, &ground->pictures[i]) && C.debug)
            LOG("%s: a texture in a format the grass cannot read\n", ground->pictures[i].name);
    }
    return is_loaded(model, strrchr(resource.path, '\\') + 1);  // (nothing of it was given away meanwhile)
}

// ------------------------------------------------------------------ geometry
typedef struct {
    int uv, colour;  // where they are in a vertex
    bool lit;        // no colour, but the place in the light map instead (the middle of a village)
} VertexFormat;
static bool vertex_format(const GameMesh *mesh, VertexFormat *format) {
    uint32_t stride = mesh->flags >> 16 & 0xFF;
    switch (mesh->format) {
    case 0x207D603B: *format = (VertexFormat){16, 20, false}; return stride == 24;
    case 0xD1A4703C: *format = (VertexFormat){16, 20, true}; return stride == LIT_STRIDE;
    case 0x49B4F02D: *format = (VertexFormat){20, 24, false}; return stride == 28;
    case 0x926FD032: *format = (VertexFormat){20, 28, false}; return stride == 32;
    // with a second texture place, which the ground makes no use of
    case 0xA14E0040: *format = (VertexFormat){16, 24, false}; return stride == 28;
    case 0x9399C037: *format = (VertexFormat){20, 28, false}; return stride == 32;
    case 0xB6681038: *format = (VertexFormat){20, 28, false}; return stride == 36;
    default: return false;
    }
}

static float from_half(uint16_t half) {
    uint32_t sign = (half & 0x8000u) << 16, exponent = half >> 10 & 31, fraction = half & 0x3FF;
    if (!exponent) return (sign ? -1.0f : 1.0f) * (float)fraction * 0x1p-24f;
    uint32_t bits = sign | (exponent == 31 ? 255 : exponent + 112) << 23 | fraction << 13;
    float value;
    memcpy(&value, &bits, 4);
    return value;
}
static uint16_t to_half(float value) {
    uint16_t sign = value < 0 ? 0x8000 : 0;
    value = fabsf(value);
    if (!(value < 65504)) return sign | 0x7BFF;
    if (value < 0x1p-14f) return (uint16_t)(sign | (uint16_t)(value * 0x1p24f + .5f));
    uint32_t bits;
    memcpy(&bits, &value, 4);
    return (uint16_t)(sign | (uint16_t)((bits - (112u << 23) + 0x1000) >> 13));
}

typedef struct {
    float place[3], uv[2], colour[4];  // colour: 0 to 255
    float light[2];                    // the place in the light map
} Corner;
typedef struct {
    uint16_t corners[3];
    float slope[2];  // how much it leans to x and z
    float area;
} Triangle;
typedef struct {  // a mesh, unpacked: only the triangles that face up
    const GameMesh *mesh;
    const Picture *picture;
    VertexFormat format;
    const uint8_t *vertices;
    uint32_t stride;
    bool overlay;  // see-through, lies on other ground
    bool meadow;   // a numbered ground with grass on it
    bool hides;    // no grass of the ground below grows through it, not even where it is green itself
    Corner *corners;
    Triangle *triangles;
    int triangle_count;
} Surface;

static void surface_add(Surface *surface, uint32_t a, uint32_t b, uint32_t c) {
    const float *p = surface->corners[a].place, *q = surface->corners[b].place, *r = surface->corners[c].place;
    if (fabsf(p[0] + q[0] + r[0]) >= 3 * AREA_RADIUS || fabsf(p[2] + q[2] + r[2]) >= 3 * AREA_RADIUS) return;
    float u[3], v[3];
    for (int i = 0; i < 3; i++) u[i] = q[i] - p[i], v[i] = r[i] - p[i];
    float normal[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    float length = sqrtf(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
    if (fabsf(normal[1]) <= MIN_UP * length || length < 1e-9f) return;
    float turn = normal[1] < 0 ? -1 / length : 1 / length;  // (a strip's triangles face either way)
    surface->triangles[surface->triangle_count++] = (Triangle){
        .corners = {(uint16_t)a, (uint16_t)b, (uint16_t)c},
        .slope = {normal[0] * turn, normal[2] * turn},
        .area = length / 2,
    };
}
// false: nothing for the grass in this mesh.
static bool surface_open(const Ground *ground, const GameMesh *mesh, Surface *surface) {
    uint32_t material = mesh->group >> 12 & 0xFFF;
    memset(surface, 0, sizeof *surface);
    surface->mesh = mesh;
    surface->stride = mesh->flags >> 16 & 0xFF;
    if (!(mesh->flags & 1) || material >= ground->material_count || !vertex_format(mesh, &surface->format)) return false;
    surface->picture = &ground->pictures[material];
    if (!surface->picture->pixels) return false;
    surface->overlay = !strncmp(ground->names[material], "XfBA", 4);
    bool numbered = is_numbered_ground(surface->picture);
    surface->meadow = numbered && is_meadow(surface->picture);
    surface->hides = surface->overlay && numbered;  // (gravel, or a meadow with its own grass)
    uint64_t start = mesh->stream + (uint64_t)mesh->first_vertex * surface->stride;
    if (start + (uint64_t)mesh->vertex_count * surface->stride > ground->vertex_bytes) return false;
    if ((uint64_t)mesh->first_index + mesh->index_count > ground->index_count || mesh->index_count < 3) return false;
    surface->vertices = ground->vertices + start;

    surface->corners = malloc(mesh->vertex_count * sizeof *surface->corners + 1);
    for (int i = 0; i < mesh->vertex_count; i++) {
        const uint8_t *vertex = surface->vertices + (size_t)i * surface->stride;
        Corner *corner = &surface->corners[i];
        uint16_t uv[2];
        memcpy(corner->place, vertex, 12);
        memcpy(uv, vertex + surface->format.uv, 4);
        for (int k = 0; k < 2; k++) corner->uv[k] = from_half(uv[k]);
        for (int k = 0; k < 4; k++) corner->colour[k] = surface->format.lit ? 255 : vertex[surface->format.colour + k];
        memcpy(uv, vertex + surface->format.colour, 4);
        for (int k = 0; k < 2; k++) corner->light[k] = surface->format.lit ? from_half(uv[k]) : 0;
    }
    surface->triangles = malloc(mesh->index_count * sizeof *surface->triangles);
    const uint16_t *indices = ground->indices + mesh->first_index;
    uint32_t a = 0, b = 0;
    int run = 0;  // how many corners of the strip there are so far
    for (uint32_t i = 0; i < mesh->index_count; i++) {
        if (indices[i] == 0xFFFF) {
            run = 0;
            continue;
        }
        uint32_t c = indices[i] - mesh->first_vertex - mesh->index_base;
        if (c >= mesh->vertex_count) return false;
        if (++run >= 3 && a != b && b != c && a != c) surface_add(surface, a, b, c);
        a = b;
        b = c;
    }
    return surface->triangle_count > 0;
}
static void surface_close(Surface *surface) {
    free(surface->corners);
    free(surface->triangles);
}

// ------------------------------------------------------------------ chance
// The same numbers every time, so an area's grass always stands in the same places.
typedef uint32_t Chance;
static uint32_t chance_bits(Chance *chance) {
    *chance ^= *chance << 13;
    *chance ^= *chance >> 17;
    *chance ^= *chance << 5;
    return *chance;
}
static float chance_to_1(Chance *chance) {
    return (float)(chance_bits(chance) >> 8) * 0x1p-24f;
}
static int random_count(Chance *chance, float expected) {  // on average as many as expected
    return round_down(expected + chance_to_1(chance));
}
// A random point of a triangle.
static inline Corner random_point(const Surface *surface, const Triangle *triangle, Chance *chance, int *nearest) {
    float u = chance_to_1(chance), v = chance_to_1(chance);
    if (u + v > 1) u = 1 - u, v = 1 - v;
    const float share[3] = {1 - u - v, u, v};
    const Corner *a = &surface->corners[triangle->corners[0]];
    const Corner *b = &surface->corners[triangle->corners[1]];
    const Corner *c = &surface->corners[triangle->corners[2]];
    Corner point;
#define MIX(part) point.part = a->part * share[0] + b->part * share[1] + c->part * share[2]
    MIX(place[0]), MIX(place[1]), MIX(place[2]);
    MIX(uv[0]), MIX(uv[1]);
    MIX(colour[0]), MIX(colour[1]), MIX(colour[2]), MIX(colour[3]);
    MIX(light[0]), MIX(light[1]);
#undef MIX
    *nearest = triangle->corners[share[1] > share[0] ? (share[2] > share[1] ? 2 : 1) : (share[2] > share[0] ? 2 : 0)];
    return point;
}

// ------------------------------------------------------------------ what lies on the grass
#define COVER_SIDE ((int)(2 * AREA_RADIUS / COVER_TEXEL))
typedef struct {
    float height, amount;  // of the path there; amount 0 to 1
} Cover;
static Cover *cover_at(Cover *map, const float *place) {  // NULL: outside
    int x = round_down((place[0] + AREA_RADIUS) / COVER_TEXEL);
    int z = round_down((place[2] + AREA_RADIUS) / COVER_TEXEL);
    return x >= 0 && z >= 0 && x < COVER_SIDE && z < COVER_SIDE ? &map[z * COVER_SIDE + x] : NULL;
}
static bool is_path(const Surface *surface) {
    const char *name = surface->picture->name;
    if (!surface->overlay || strstr(name, "kusa") || strstr(name, "kage") || strstr(name, "mizu")) return false;  // grass, shadow, water
    float sum = 0;  // (nearly black ones are painted shadows)
    for (int i = 0; i < surface->mesh->vertex_count; i++)
        for (int c = 0; c < 3; c++) sum += surface->corners[i].colour[c];
    return sum / (float)(3 * surface->mesh->vertex_count) >= 13;
}
// In a village solid things lie on the grass: rugs, logs, flat stones. They get a map of their own, where height is the
// height of the ground and amount is 1 under a thing. (Not on the hunting maps: nothing of the kind lies there.)
#define THING_LOWEST 1.0f    // so far above the ground a thing is: lower is ground that touches the grass,
#define THING_HIGHEST 70.0f  // higher leaves room for the grass
typedef enum { NOTE_PATH, NOTE_GROUND, NOTE_THING } Note;

// Goes through the squares whose middle is in the triangle, seen from above.
static void note_triangle(const Surface *surface, const Triangle *triangle, Cover *map, Note note) {
    const Corner *a = &surface->corners[triangle->corners[0]];
    const Corner *b = &surface->corners[triangle->corners[1]];
    const Corner *c = &surface->corners[triangle->corners[2]];
#define SQUARES(value) (((value) + AREA_RADIUS) / COVER_TEXEL - .5f)  // whole numbers are the squares' middles
    float ax = SQUARES(a->place[0]), az = SQUARES(a->place[2]);
    float bx = SQUARES(b->place[0]) - ax, bz = SQUARES(b->place[2]) - az;
    float cx = SQUARES(c->place[0]) - ax, cz = SQUARES(c->place[2]) - az;
#undef SQUARES
    float twice_area = bx * cz - bz * cx;
    if (fabsf(twice_area) < 1e-6f) return;
    int first_x = round_down(ax + fminf(0, fminf(bx, cx))), last_x = round_down(ax + fmaxf(0, fmaxf(bx, cx))) + 1;
    int first_z = round_down(az + fminf(0, fminf(bz, cz))), last_z = round_down(az + fmaxf(0, fmaxf(bz, cz))) + 1;
    if (first_x < 0) first_x = 0;
    if (first_z < 0) first_z = 0;
    if (last_x >= COVER_SIDE) last_x = COVER_SIDE - 1;
    if (last_z >= COVER_SIDE) last_z = COVER_SIDE - 1;
    for (int z = first_z; z <= last_z; z++) {
        for (int x = first_x; x <= last_x; x++) {
            float px = (float)x - ax, pz = (float)z - az;
            float v = (px * cz - pz * cx) / twice_area;
            float w = (bx * pz - bz * px) / twice_area;
            float u = 1 - v - w;
            if (u < 0 || v < 0 || w < 0) continue;
            Cover *cover = &map[z * COVER_SIDE + x];
            float height = a->place[1] * u + b->place[1] * v + c->place[1] * w;
            if (note == NOTE_GROUND) {
                cover->height = fmaxf(cover->height, height);
                continue;
            }
            if (note == NOTE_THING) {
                float above = height - cover->height;
                if (above > THING_LOWEST && above < THING_HIGHEST) cover->amount = 1;
                continue;
            }
            cover->height = height;
            if (cover->amount >= 1) continue;
            const float uv[2] = {a->uv[0] * u + b->uv[0] * v + c->uv[0] * w, a->uv[1] * u + b->uv[1] * v + c->uv[1] * w};
            const uint8_t *pixel = texel(surface->picture, uv);
            float opacity = (a->colour[3] * u + b->colour[3] * v + c->colour[3] * w) / 255;
            float amount = green_texel(pixel) && !surface->hides ? 0 : opacity * (float)pixel[3] / 255;
            if (amount > cover->amount) cover->amount = amount;
        }
    }
}

// ------------------------------------------------------------------ planting
static bool is_grass(const Surface *surface) {
    static const char *const words[] = {"kusa", "jimen", "shiba", "koke", "grass"};  // grass, ground, lawn, moss
    const char *name = surface->picture->name;
    if (strstr(name, "kinokoke") || strstr(name, "mizukusa")) return false;  // moss on a tree, water lilies
    if (!strstr(name, "jimen") && is_cut_out(surface->picture)) return false;  // (ground can have holes: clover)
    if (is_numbered_ground(surface->picture)) return surface->meadow;
    bool named = false;
    for (size_t i = 0; i < sizeof words / sizeof *words; i++) named |= strstr(name, words[i]) != NULL;
    return named && green_on_average(surface->picture);
}

typedef struct {  // tufts in the order they were made
    uint8_t *bytes;
    uint16_t *cell;  // in which cell each stands
    uint32_t count, room;
} Tufts;
#define CELLS_ACROSS ((int)(2 * AREA_RADIUS / CELL_SIZE) + 2)
static int cell_of(const float *place) {
    int x = round_down((place[0] + AREA_RADIUS) / CELL_SIZE);
    int z = round_down((place[2] + AREA_RADIUS) / CELL_SIZE);
    return z * CELLS_ACROSS + x;
}

// The bytes the grass shaders get for a tuft (GRASS_BYTES of them, behind the ground's own vertex).
enum { TUFT_SEED, TUFT_HEIGHT, TUFT_LOOK, TUFT_RANK, TUFT_SLOPE_X, TUFT_SLOPE_Z };
static void add_tuft(Tufts *tufts, const Surface *surface, const Triangle *triangle, const Corner *point, int nearest,
                     float cover, Chance *chance) {
    uint32_t size = surface->stride + GRASS_BYTES;
    if (tufts->count == tufts->room) {
        tufts->room = tufts->room ? tufts->room * 2 : 4096;
        tufts->bytes = realloc(tufts->bytes, (size_t)tufts->room * size);
        tufts->cell = realloc(tufts->cell, tufts->room * sizeof *tufts->cell);
    }
    uint8_t *tuft = tufts->bytes + (size_t)tufts->count * size;
    memcpy(tuft, surface->vertices + (size_t)nearest * surface->stride, surface->stride);
    memcpy(tuft, point->place, 12);
    uint16_t uv[2] = {to_half(point->uv[0]), to_half(point->uv[1])};
    memcpy(tuft + surface->format.uv, uv, 4);
    if (surface->format.lit) {
        uint16_t light[2] = {to_half(point->light[0]), to_half(point->light[1])};
        memcpy(tuft + surface->format.colour, light, 4);
    } else {
        for (int i = 0; i < 4; i++) tuft[surface->format.colour + i] = (uint8_t)point->colour[i];
        if (surface->overlay) tuft[surface->format.colour + 3] = 255;
    }

    uint8_t *own = tuft + surface->stride;
    uint32_t bits = chance_bits(chance);
    float height = (.75f + .5f * chance_to_1(chance)) * (1 - .5f * cover);  // (shorter at the edge of a path)
    memset(own, 0, GRASS_BYTES);
    own[TUFT_SEED] = (uint8_t)(bits >> 8);
    own[TUFT_HEIGHT] = (uint8_t)(height * 160);
    own[TUFT_LOOK] = (uint8_t)(bits >> 16);
    own[TUFT_SLOPE_X] = (uint8_t)(int8_t)(triangle->slope[0] * 127);
    own[TUFT_SLOPE_Z] = (uint8_t)(int8_t)(triangle->slope[1] * 127);
    tufts->cell[tufts->count++] = (uint16_t)cell_of(point->place);
}

// things: NULL on the hunting maps
static void plant_surface(const Surface *surface, Cover *map, Cover *things, Tufts *tufts, Chance *chance) {
    for (int t = 0; t < surface->triangle_count; t++) {
        const Triangle *triangle = &surface->triangles[t];
        int tries = random_count(chance, triangle->area / 1e4f * TUFTS_PER_SQUARE_METRE);
        for (int i = 0; i < tries; i++) {
            int nearest;
            Corner point = random_point(surface, triangle, chance, &nearest);
            Cover *cover = cover_at(map, point.place);
            const uint8_t *pixel = texel(surface->picture, point.uv);
            bool green = surface->meadow ? greenness(pixel[0], pixel[1], pixel[2]) > .12f : green_texel(pixel);
            if (!cover || !green) continue;
            if (things && things[cover - map].amount > 0) continue;
            float covered = 0;
            if (surface->overlay) {
                if (point.colour[3] * (float)pixel[3] / 255 <= 110) continue;
            } else if (fabsf(cover->height - point.place[1]) < 40) {
                covered = cover->amount;
            }
            if (covered < .35f + .25f * chance_to_1(chance)) add_tuft(tufts, surface, triangle, &point, nearest, covered, chance);
        }
    }
}

// Sorts the tufts by cell. In a cell they are in random order, because with distance the last ones are left out; each
// gets its rank (0 to 255), by which it shrinks away before that.
static void sort_into_cells(const Tufts *tufts, uint32_t size, uint8_t *out, GrassMesh *mesh, Chance *chance) {
    int cells = CELLS_ACROSS * CELLS_ACROSS;
    uint32_t *counts = calloc((size_t)cells, sizeof *counts), *next = malloc((size_t)cells * sizeof *next);
    for (uint32_t i = 0; i < tufts->count; i++) counts[tufts->cell[i]]++;
    mesh->cells = malloc((size_t)cells * sizeof *mesh->cells);
    uint32_t first = 0;
    for (int i = 0; i < cells; i++) {
        next[i] = first;
        if (counts[i]) {
            mesh->cells[mesh->cell_count++] = (Cell){
                .lo = {1e30f, 1e30f, 1e30f}, .hi = {-1e30f, -1e30f, -1e30f}, .first = first, .count = counts[i]};
        }
        first += counts[i];
    }
    uint32_t *order = malloc(tufts->count * sizeof *order);
    for (uint32_t i = 0; i < tufts->count; i++) order[next[tufts->cell[i]]++] = i;
    for (uint32_t c = 0; c < mesh->cell_count; c++) {
        Cell *cell = &mesh->cells[c];
        for (uint32_t k = 0; k < cell->count; k++) {
            uint32_t *here = &order[cell->first + k];
            uint32_t *other = here + chance_bits(chance) % (cell->count - k);
            uint32_t tuft = *other;
            *other = *here;
            *here = tuft;
            uint8_t *place = out + (size_t)(cell->first + k) * size;
            memcpy(place, tufts->bytes + (size_t)tuft * size, size);
            place[size - GRASS_BYTES + TUFT_RANK] = (uint8_t)((uint64_t)k * 255 / cell->count);
            float at[3];
            memcpy(at, place, 12);
            for (int i = 0; i < 3; i++) {
                cell->lo[i] = fminf(cell->lo[i], at[i]);
                cell->hi[i] = fmaxf(cell->hi[i], at[i]);
            }
        }
    }
    free(order);
    free(counts);
    free(next);
}

static void note_things(const Ground *ground, Cover *things) {
    for (Note note = NOTE_GROUND; note <= NOTE_THING; note++) {
        for (uint32_t i = 0; i < ground->mesh_count; i++) {
            Surface surface;
            bool ok = surface_open(ground, &ground->meshes[i], &surface);
            bool grass = ok && is_grass(&surface);
            bool wanted = note == NOTE_GROUND ? grass : ok && !grass && !surface.overlay;
            for (int t = 0; wanted && t < surface.triangle_count; t++)
                note_triangle(&surface, &surface.triangles[t], things, note);
            surface_close(&surface);
        }
    }
}

// Fills the area's meshes and data. false: the ground could not be read.
static bool plant_area(Area *area) {
    Ground ground;
    bool ok = read_ground(area->model, &ground);
    if (ok) {
        Chance chance = 0x9E3779B9;
        Cover *map = calloc((size_t)COVER_SIDE * (size_t)COVER_SIDE, sizeof *map);
        for (int i = 0; i < COVER_SIDE * COVER_SIDE; i++) map[i].height = -1e9f;
        Cover *things = NULL;
        if (area->name[0] == 'v') {
            things = malloc((size_t)COVER_SIDE * (size_t)COVER_SIDE * sizeof *things);
            memcpy(things, map, (size_t)COVER_SIDE * (size_t)COVER_SIDE * sizeof *things);
            note_things(&ground, things);
        }
        area->meshes = calloc(ground.mesh_count + 1, sizeof *area->meshes);
        for (int pass = 0; pass < 2; pass++) {  // first the paths, then the grass around them
            for (uint32_t i = 0; i < ground.mesh_count; i++) {
                Surface surface;
                if (!surface_open(&ground, &ground.meshes[i], &surface)) {
                    surface_close(&surface);
                    continue;
                }
                bool path = pass == 0 && is_path(&surface);
                for (int t = 0; path && t < surface.triangle_count; t++)
                    note_triangle(&surface, &surface.triangles[t], map, NOTE_PATH);
                if (pass == 1 && is_grass(&surface)) {
                    Tufts tufts = {0};
                    plant_surface(&surface, map, things, &tufts, &chance);
                    if (tufts.count >= MIN_TUFTS) {
                        GrassMesh *mesh = &area->meshes[area->mesh_count++];
                        mesh->index_count = surface.mesh->index_count;
                        mesh->middle_index = ground.indices[surface.mesh->first_index + mesh->index_count / 2];
                        mesh->tuft_count = tufts.count;
                        mesh->stride = surface.stride + GRASS_BYTES;
                        mesh->lit = surface.format.lit;
                        mesh->uv = (uint32_t)surface.format.uv;
                        mesh->offset = area->size;
                        size_t bytes = (size_t)tufts.count * mesh->stride;
                        area->data = realloc(area->data, area->size + bytes);
                        sort_into_cells(&tufts, mesh->stride, area->data + area->size, mesh, &chance);
                        area->size += (uint32_t)bytes;
                    }
                    free(tufts.bytes);
                    free(tufts.cell);
                }
                surface_close(&surface);
            }
        }
        free(things);
        free(map);
    }
    ground_free(&ground);
    return ok;
}
