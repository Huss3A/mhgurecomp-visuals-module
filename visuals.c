// "Visuals": an engine module for MHGU Recomp (Windows and Linux, x64). It adds moving grass on the game's maps,
// depth on ground and rocks, contact shadows and picture filters (cel shading, painting, ink, colours ..).
//
// It changes none of the port's files. The port draws with Vulkan; the module puts its own functions (h_vk...) in front
// of the port's Vulkan calls. Each of them calls the real function (r_vk...) and notes or adds what the module needs.
// How it works in more detail: README.md.
//
// While the game loads
//   - my_glsl_to_spirv, h_vkCreateShaderModule and h_vkCreateGraphicsPipelines find out which pipelines draw ground.
//   - h_vkCreateImage, h_vkCreateImageView and h_vkCreateFramebuffer note which pictures the port draws into.
//
// What happens in a frame, in order
//   1. The first pass with depth in a new command buffer starts a frame: new_frame() reads the clock, the filter key,
//      the settings, which area is on screen, and where hunters and monsters stand.
//   2. The port draws depth, shadows and the 3D scene. After each draw, h_vkCmdDrawIndexed looks whether it was a
//      ground mesh that has grass, and if so draws its tufts right after it (draw_grass).
//      With depth on, h_vkCmdBindPipeline takes a copy of the game's pipeline that gives ground and rocks depth.
//   3. h_vkCmdEndRenderPass notes the last pass with picture and depth: that is the finished 3D scene.
//   4. The next pass has no depth (particles and bloom, later the HUD). Just before it, h_vkCmdBeginRenderPass runs the
//      screen stage: contact shading and filters (post() in post.c.inc, shaders in post.h).
//
// Parts of this file: game memory, settings, the port's Vulkan calls, a handle map, pipelines, grass shaders, constants
// of a draw, the frame's state, grass data, drawing the grass, hooks while drawing, start. In files of their own: the
// screen stage (post.c.inc, post.h), depth (relief.c.inc, heights.c.inc, stones.c.inc, paths.c.inc), the section in the Forge menu (menu.c.inc), and what differs between Windows and Linux
// (windows.c.inc, linux.c.inc).
//
// Distances are in game units: 100 units = 1 metre. Matrices are the game's: 16 floats, a point is multiplied from the
// left (x, y, z, 1), so the columns give screen x, y, depth and w.
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "engine_module_api.h"

static const MhguHost *H;       // what the port offers a module: its log, its version
#define LOG(...) H->log("[visuals] " __VA_ARGS__)

// Something that is made in the background: a grass pipeline, an area's grass.
enum { NOT_STARTED, IN_PROGRESS, READY, FAILED };

// ======================================== what the system does
// windows.c.inc and linux.c.inc both have these:
//   PATH_SIZE                         enough for the path of the module's folder
//   this_thread()                     which thread runs this (a ThreadId)
//   run_in_background(function, argument)
//   step_back()                       this thread only gets the time that others leave
//   lock_maps(), unlock_maps()        one lock for everything several threads use
//   read_memory(address, out, size)   copies memory of this process; false where there is none
//   seconds_now(), milliseconds_now()
//   file_time(path)                   when it was last written (any unit), 0 = no such file
//   replace_file(new_path, path)      renames; a file that has the name already is replaced
//   make_folder(path)                 makes a folder if there is none of that name
//   keys_start(), key_is_down(key)    is it held down in the game's window? KEY_F1 to KEY_F12 work on both
//   port_export(name), vulkan_function(name), sdl_function(name)
//                                     the address of something the port exports, of a Vulkan function, of one of SDL's
//                                     (if SDL is a library of its own); NULL = none
//   symbols_open(), symbol_address(name), symbols_close()
//                                     the same for what the port does not export: by its name in the exe's symbol table
//   hook_import(name, replacement, &original), undo_imports()
//                                     the port's calls of a Vulkan function go to the replacement
//   redirect(function, replacement)   whoever calls the function runs the replacement instead
//   hook_function(function, replacement)
//                                     the same, but returns a function that still does what the old one did (NULL: not
//                                     possible, nothing changed)
enum { KEY_F1 = 0x70, KEY_F6 = KEY_F1 + 5, KEY_F12 = KEY_F1 + 11 };  // Windows key numbers, as in visuals.ini

// How many bytes of machine code at the start of a function (at least `needed`) can also run at another address: whole
// instructions, and only kinds that functions start with. 0: there is another kind among them.
static int movable_instruction(const uint8_t *p) {
    if (!memcmp(p, "\xF3\x0F\x1E\xFA", 4)) return 4;           // endbr64
    if (!memcmp(p, "\x64\x48\x89", 3) && (p[3] & 0xC7) == 0x04 && p[4] == 0x25) return 9;  // mov fs:[number], register
    int prefix = (*p & 0xF0) == 0x40;                           // REX
    const uint8_t *op = p + prefix;
    bool registers_only = op[1] >= 0xC0;
    if ((*op & 0xF8) == 0x50) return prefix + 1;                // push register
    if (op[0] == 0x83 && op[1] == 0xEC) return prefix + 3;      // sub rsp, small number
    if (op[0] == 0x81 && op[1] == 0xEC) return prefix + 6;      // sub rsp, number
    if ((op[0] == 0x89 || op[0] == 0x8B) && registers_only) return prefix + 2;                    // mov
    if ((op[0] == 0x31 || op[0] == 0x33 || op[0] == 0x85) && registers_only) return prefix + 2;   // xor, test
    return 0;
}
static int movable_bytes(const uint8_t *function, int needed) {
    int bytes = 0;
    while (bytes < needed) {
        int length = movable_instruction(function + bytes);
        if (!length) return 0;
        bytes += length;
    }
    return bytes;
}

#ifdef _WIN32
#include "windows.c.inc"
#else
#include "linux.c.inc"
#endif

static char mod_dir[PATH_SIZE];  // the module's own folder

// ======================================== the game's memory
#define GUEST_BASE 0x10000000000ull  // where the port puts the game's 32-bit memory
#define MAIN_BASE 0x00200000u        // where the game's program ("main") starts in it
typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;

// Reads the game's memory; false (and zeros) where there is none.
static bool read_game(uint32_t address, void *out, uint32_t size) {
    bool possible = address >= 0x1000u && address < 0xFFFFF000u;
    if (possible && read_memory((const void *)(uintptr_t)(GUEST_BASE + address), out, size)) return true;
    memset(out, 0, size);
    return false;
}
static uint32_t read_game_u32(uint32_t address) {
    uint32_t value;
    read_game(address, &value, 4);
    return value;
}

// ======================================== settings (visuals.ini and the Forge menu)
#define MAXBLADE 12
#define MAX_PATH_REACH 900
enum {
    CEL_EVERYTHING,
    CEL_NO_PLANT_LINES,  // everything, but the game's plants get no lines
    CEL_CHARACTERS,      // only hunters, monsters and whatever else moves with bones
};
typedef struct {
    // grass
    int grass;                          // 1 on, 0 off
    int blades;                         // blades per tuft, 1 to MAXBLADE
    float height, width;                // of a blade, in units
    float density;                      // 1 = every tuft
    float distance;                     // how far the grass reaches, in units
    float detail;                       // higher: distant blades stay fine for longer
    float wind, wind_direction;         // strength (0 = still), degrees
    float root_brightness, tip_brightness;
    float tint[3];                      // red, green, blue: 1 = the ground's colour, 0 to 1.99
    float surface_depth;                // depth on ground and rocks: 0 = off, 1 = as meant, up to 2
    float path_wear;                    // how much lower stones are in the middle of a path: 0 = not at all, 1 = flat
    float path_reach;                   // so far beside a path stones have their full height again, in units
    // contact shading
    int ao;                             // 1 on, 0 off
    float ao_radius, ao_strength;
    // filters
    int filter;                         // see filter_name
    float outline;                      // thickness, 0 = no lines
    int outline_scales;                 // cel shading: 1 = the lines get thinner with distance, 0 = always as wide
    float bands;                        // cel shading: steps of light
    float texture_detail;               // cel shading: 1 = textures as they are, 0 = flattened
    float far_detail;                   // the same from about 25 m on, as a part of texture_detail
    int cel_target;                     // cel shading: what gets it, CEL_EVERYTHING to CEL_CHARACTERS
    float saturation, contrast, warmth, vignette, sharpen;
    int debug;
    int filter_key;                     // Windows key number, 0 = none
} Settings;
static const Settings defaults = {
    .grass = 1,
    .blades = 6,
    .height = 36,
    .width = 3.2f,
    .density = 1,
    .distance = 6500,
    .detail = 1,
    .wind = 1,
    .wind_direction = 35,
    .root_brightness = .62f,
    .tip_brightness = 1.12f,
    .tint = {1, 1, 1},
    .path_wear = .6f,
    .path_reach = 200,
    .ao_radius = 70,
    .ao_strength = 1.25f,
    .filter = 0,
    .outline = 1.8f,
    .bands = 3,
    .texture_detail = 1,
    .far_detail = 1,
    .cel_target = CEL_CHARACTERS,
    .saturation = 1,
    .contrast = 1,
    .filter_key = KEY_F6,
};
static Settings C;  // the settings in use

// The names in visuals.ini, and which part of a look a setting belongs to (see "looks").
enum { INT_SETTING, FLOAT_SETTING };
enum { PICTURE, GRASS, PLAYERS_OWN };
static const struct {
    const char *name;
    void *p;  // where the value goes
    int type;
    int part;
} keys[] = {
    {"Grass", &C.grass, INT_SETTING, GRASS},
    {"GrassBlades", &C.blades, INT_SETTING, GRASS},
    {"GrassHeight", &C.height, FLOAT_SETTING, GRASS},
    {"GrassWidth", &C.width, FLOAT_SETTING, GRASS},
    {"GrassDensity", &C.density, FLOAT_SETTING, GRASS},
    {"GrassDistance", &C.distance, FLOAT_SETTING, GRASS},
    {"GrassDetail", &C.detail, FLOAT_SETTING, GRASS},
    {"Wind", &C.wind, FLOAT_SETTING, GRASS},
    {"WindDirection", &C.wind_direction, FLOAT_SETTING, GRASS},
    {"GrassRoot", &C.root_brightness, FLOAT_SETTING, GRASS},
    {"GrassTip", &C.tip_brightness, FLOAT_SETTING, GRASS},
    {"GrassRed", &C.tint[0], FLOAT_SETTING, GRASS},
    {"GrassGreen", &C.tint[1], FLOAT_SETTING, GRASS},
    {"GrassBlue", &C.tint[2], FLOAT_SETTING, GRASS},
    {"SurfaceDepth", &C.surface_depth, FLOAT_SETTING, PICTURE},
    {"PathWear", &C.path_wear, FLOAT_SETTING, PICTURE},
    {"PathReach", &C.path_reach, FLOAT_SETTING, PICTURE},
    {"ContactShading", &C.ao, INT_SETTING, PICTURE},
    {"ContactRadius", &C.ao_radius, FLOAT_SETTING, PICTURE},
    {"ContactStrength", &C.ao_strength, FLOAT_SETTING, PICTURE},
    {"Filter", &C.filter, INT_SETTING, PICTURE},
    {"Outline", &C.outline, FLOAT_SETTING, PICTURE},
    {"OutlineScales", &C.outline_scales, INT_SETTING, PICTURE},
    {"CelTarget", &C.cel_target, INT_SETTING, PICTURE},
    {"Bands", &C.bands, FLOAT_SETTING, PICTURE},
    {"TextureDetail", &C.texture_detail, FLOAT_SETTING, PICTURE},
    {"FarDetail", &C.far_detail, FLOAT_SETTING, PICTURE},
    {"Saturation", &C.saturation, FLOAT_SETTING, PICTURE},
    {"Contrast", &C.contrast, FLOAT_SETTING, PICTURE},
    {"Warmth", &C.warmth, FLOAT_SETTING, PICTURE},
    {"Vignette", &C.vignette, FLOAT_SETTING, PICTURE},
    {"Sharpen", &C.sharpen, FLOAT_SETTING, PICTURE},
    {"Debug", &C.debug, INT_SETTING, PLAYERS_OWN},
    {"FilterKey", &C.filter_key, INT_SETTING, PLAYERS_OWN},
};

#define KEY_COUNT (sizeof keys / sizeof *keys)

static size_t key_by_name(const char *name) {  // KEY_COUNT: no such setting
    size_t key = 0;
    while (key < KEY_COUNT && _stricmp(name, keys[key].name)) key++;
    return key;
}

// ---- places the player wants without grass
// A place is a village like v01, or an area of a hunting map like m01a05 (area 5 of map 1, by day and by night).
#define PLACE_SIZE 8
#define MAX_IGNORED 256
static char ignored[MAX_IGNORED][PLACE_SIZE];
static int ignored_count;

static int ignored_index(const char *place) {  // -1: it has its grass
    for (int i = 0; i < ignored_count; i++) {
        if (!strcmp(ignored[i], place)) return i;
    }
    return -1;
}
static void set_ignored(const char *place, bool ignore) {
    int i = ignored_index(place);
    if (ignore && i < 0 && ignored_count < MAX_IGNORED) {
        snprintf(ignored[ignored_count++], PLACE_SIZE, "%s", place);
    } else if (!ignore && i >= 0) {
        memmove(ignored[i], ignored[i + 1], (size_t)(ignored_count - i - 1) * PLACE_SIZE);
        ignored_count--;
    }
}
static bool is_place(const char *text) {
    unsigned map, area;
    int end = 0;
    if (sscanf(text, "v%2u%n", &map, &end) == 1 && end == 3 && !text[end]) return true;
    end = 0;
    return sscanf(text, "m%2ua%2u%n", &map, &area, &end) == 2 && end == 6 && !text[end];
}

static const char *const filter_name[] = {
    "off", "cel shading", "painting", "ink", "vivid", "film", "old photograph", "night",
};
#define FILTER_COUNT 8
#define FILTER_CEL 1

static void keep_in_range(void) {
    if (C.blades < 1) C.blades = 1;
    if (C.blades > MAXBLADE) C.blades = MAXBLADE;
    if (!(C.detail >= .1f)) C.detail = .1f;  // (written like this it catches "not a number" too)
    if (!(C.surface_depth >= 0)) C.surface_depth = 0;
    if (C.surface_depth > 2) C.surface_depth = 2;
    if (!(C.path_wear >= 0)) C.path_wear = 0;
    if (C.path_wear > 1) C.path_wear = 1;
    if (!(C.path_reach >= 0)) C.path_reach = 0;
    if (C.path_reach > MAX_PATH_REACH) C.path_reach = MAX_PATH_REACH;
    if (C.filter < 0 || C.filter >= FILTER_COUNT) C.filter = 0;
    if (C.cel_target < CEL_EVERYTHING || C.cel_target > CEL_CHARACTERS) C.cel_target = defaults.cel_target;
}

static float get_setting(size_t key) {
    return keys[key].type == FLOAT_SETTING ? *(float *)keys[key].p : (float)*(int *)keys[key].p;
}
static void set_setting(size_t key, float value) {
    if (keys[key].type == FLOAT_SETTING) *(float *)keys[key].p = value;
    else *(int *)keys[key].p = (int)value;
}
static float default_of(size_t key) {
    const char *p = (const char *)&defaults + ((const char *)keys[key].p - (const char *)&C);
    return keys[key].type == FLOAT_SETTING ? *(const float *)p : (float)*(const int *)p;
}

// ---- looks: the settings as one line of text, to share
//   [Visuals] Filter=1, Outline=2.2, Saturation=1.15, Grass=1, GrassHeight=50
// A look has a part for the picture, one for the grass, or both. What a part does not mention is at its default; a part
// that is not there at all leaves the player's settings alone. The filter key, the places without grass and Debug are
// the player's own: never in a look, and ignored if somebody writes them into one.
#define LOOK_MARK "[Visuals]"
#define LOOK_SIZE 2000

static float in_menu_range(const void *setting, float value);  // (menu.c.inc)

static const char *find_look(const char *text) {  // NULL: there is none
    size_t length = strlen(LOOK_MARK);
    for (; *text; text++) {
        if (*text == '[' && !_strnicmp(text, LOOK_MARK, length)) return text + length;
    }
    return NULL;
}

static float two_decimals(float value) {
    return roundf(value * 100) / 100;
}
static void write_look(char out[LOOK_SIZE], bool with_grass) {
    size_t length = (size_t)snprintf(out, LOOK_SIZE, LOOK_MARK);
    for (int part = PICTURE; part <= (with_grass ? GRASS : PICTURE); part++) {
        const char *first = part == GRASS ? "Grass" : "Filter";  // always there: it says that the look has this part
        size_t first_key = key_by_name(first);
        length += (size_t)snprintf(out + length, LOOK_SIZE - length, "%s %s=%g", part == GRASS ? "," : "", first,
                                   get_setting(first_key));
        for (size_t key = 0; key < KEY_COUNT; key++) {
            float value = two_decimals(get_setting(key));
            if (keys[key].part != part || key == first_key || value == two_decimals(default_of(key))) continue;
            length += (size_t)snprintf(out + length, LOOK_SIZE - length, ", %s=%g", keys[key].name, value);
        }
    }
}

// Applies the first look in a text. How many settings it had; 0: there is no look in it, nothing changed.
// unknown: how many this version does not have.
static int apply_look(const char *text, int *unknown) {
    const char *start = find_look(text);
    char look[LOOK_SIZE];
    snprintf(look, sizeof look, "%s", start ? start : text);  // (somebody may have copied it without the mark)

    bool given[KEY_COUNT] = {0}, part_given[PLAYERS_OWN + 1] = {0};
    float values[KEY_COUNT];
    int count = 0;
    *unknown = 0;
    for (const char *p = look;;) {
        char name[32];
        float value;
        int length = 0;
        p += strspn(p, " \t\r\n,;`");  // (a chat may have wrapped the line)
        if (sscanf(p, "%31[A-Za-z0-9] = %f%n", name, &value, &length) != 2) break;
        p += length;
        size_t key = key_by_name(name);
        if (key == KEY_COUNT) ++*unknown;
        if (key == KEY_COUNT || keys[key].part == PLAYERS_OWN || !isfinite(value)) continue;
        count += !given[key];
        given[key] = true;
        part_given[keys[key].part] = true;
        values[key] = in_menu_range(keys[key].p, value);
    }
    for (size_t key = 0; count && key < KEY_COUNT; key++) {
        if (part_given[keys[key].part]) set_setting(key, given[key] ? values[key] : default_of(key));
    }
    keep_in_range();
    return count;
}

#define IGNORED_KEY "NoGrass"  // (in visuals.ini: one line for each place)
static char ini_path[PATH_SIZE + 32];
static uint64_t ini_time;  // when the version last read or written here was saved

// The menu (on the game's thread) and the filter key change the settings directly and then call this.
static _Atomic bool unsaved;
static _Atomic uint64_t last_change;  // milliseconds
static void settings_changed(void) {
    atomic_store(&last_change, milliseconds_now());
    atomic_store(&unsaved, true);
}

static bool is_look_line(const char *line) {
    return line[0] != ';' && line[0] != '#' && find_look(line);
}

// Reads visuals.ini if it was changed since the last time. A look in it is applied last; it is gone when the file is
// written the next time, with its settings in their places.
static void read_ini(void) {
    uint64_t time = file_time(ini_path);
    if (!time || time == ini_time) return;
    ini_time = time;
    FILE *file = fopen(ini_path, "r");
    if (!file) return;

    C = defaults;
    ignored_count = 0;
    char line[LOOK_SIZE], look[LOOK_SIZE] = "";
    while (fgets(line, sizeof line, file)) {
        if (is_look_line(line)) {
            strcpy(look, line);
            continue;
        }
        char name[64], place[PLACE_SIZE];
        float value;
        bool comment = line[0] == ';' || line[0] == '#';
        if (!comment && sscanf(line, " %63[A-Za-z] = %7[a-z0-9]", name, place) == 2 && !_stricmp(name, IGNORED_KEY)) {
            if (is_place(place)) set_ignored(place, true);
            continue;
        }
        if (comment || sscanf(line, " %63[A-Za-z] = %f", name, &value) != 2) continue;
        size_t key = key_by_name(name);
        if (key == KEY_COUNT) continue;
        set_setting(key, value);
    }
    fclose(file);
    keep_in_range();
    int unknown;
    if (look[0] && apply_look(look, &unknown)) settings_changed();
    LOG("settings read: grass %d, filter %d, places without grass %d\n", C.grass, C.filter, ignored_count);
}

static void write_setting(FILE *file, size_t key) {
    if (keys[key].type == FLOAT_SETTING) fprintf(file, "%s = %g\n", keys[key].name, *(float *)keys[key].p);
    else fprintf(file, "%s = %d\n", keys[key].name, *(int *)keys[key].p);
}

static void write_ignored(FILE *file) {
    for (int i = 0; i < ignored_count; i++) fprintf(file, IGNORED_KEY " = %s\n", ignored[i]);
}

// Writes the settings into visuals.ini. Its other lines (the explanations) stay; a setting it does not have is added at
// the end. Everything goes into a second file first, which then takes its place: a crash cannot leave half a file.
static void write_ini(void) {
    char new_path[PATH_SIZE + 40];
    snprintf(new_path, sizeof new_path, "%s.new", ini_path);
    FILE *new_file = fopen(new_path, "w");
    if (!new_file) {
        LOG("visuals.ini cannot be written\n");
        return;
    }
    bool written[KEY_COUNT] = {0};
    bool ignored_written = false;
    FILE *old_file = fopen(ini_path, "r");
    char line[LOOK_SIZE];
    while (old_file && fgets(line, sizeof line, old_file)) {
        if (is_look_line(line)) continue;
        char name[64];
        bool is_setting = sscanf(line, " %63[A-Za-z]", name) == 1 && strchr(line, '=');
        size_t key = is_setting ? key_by_name(name) : KEY_COUNT;
        if (is_setting && !_stricmp(name, IGNORED_KEY)) {  // all of them where the first one was
            if (!ignored_written) write_ignored(new_file);
            ignored_written = true;
        } else if (key < KEY_COUNT) {
            write_setting(new_file, key);
            written[key] = true;
        } else {
            fputs(line, new_file);
            if (!strchr(line, '\n')) fputc('\n', new_file);
        }
    }
    if (old_file) fclose(old_file);
    for (size_t key = 0; key < KEY_COUNT; key++) {
        if (!written[key]) write_setting(new_file, key);
    }
    if (!ignored_written) write_ignored(new_file);
    bool complete = !ferror(new_file);
    if (fclose(new_file)) complete = false;
    if (!complete || !replace_file(new_path, ini_path)) {
        LOG("visuals.ini cannot be written\n");
        return;
    }
    ini_time = file_time(ini_path);  // (what was just written need not be read again)
}

// Called a few times a second. Saves changes once they have been left alone for half a second (a slider being dragged
// changes all the time); with nothing to save, looks whether somebody edited the file.
static void sync_ini(void) {
    if (!atomic_load(&unsaved)) {
        read_ini();
    } else if (milliseconds_now() - atomic_load(&last_change) > 500) {
        atomic_store(&unsaved, false);
        write_ini();
    }
}

// Is there anything for the screen stage to do?
static bool colours_as_they_are(void) {
    return !C.filter && C.saturation == 1 && C.contrast == 1 && !C.warmth && !C.vignette && !C.sharpen;
}
static bool screen_stage_wanted(void) {
    return C.ao || !colours_as_they_are();
}

// The filter key (F6) takes the next filter, while the game's window is the active one.
static void check_filter_key(void) {
    static bool was_down;
    bool down = C.filter_key > 0 && C.filter_key < 256 && key_is_down(C.filter_key);
    if (down && !was_down) {
        C.filter = (C.filter + 1) % FILTER_COUNT;
        LOG("filter %d (%s)\n", C.filter, filter_name[C.filter]);
        settings_changed();
    }
    was_down = down;
}

// ======================================== the port and its Vulkan calls
static struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
} *g_vk;  // (the start of the port's own g_vk)

// functions of the port (GLSL to SPIR-V, GLSL to a shader module) and of Vulkan
static uint32_t *(*p_spirv_ex)(const char *source, size_t length, int stage, const char *name, const char *const *, int,
                               uint64_t, int, size_t *word_count);
static VkShaderModule (*p_compile)(const char *source, int stage, const char *name);
static PFN_vkGetDeviceProcAddr p_gdpa;
static PFN_vkGetPhysicalDeviceMemoryProperties p_memprops;
static PFN_vkGetPhysicalDeviceFormatProperties p_fmtprops;

// d_vk...: Vulkan functions the module calls but does not intercept. (vkResetDescriptorPool is not used at present.)
#define DEVICE_FUNCTIONS(X) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkCmdPushConstants) \
    X(vkCreateDescriptorSetLayout) \
    X(vkCreateDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkResetDescriptorPool) \
    X(vkCreateRenderPass) \
    X(vkDestroyFramebuffer) \
    X(vkDestroyImageView) \
    X(vkGetImageMemoryRequirements) \
    X(vkBindImageMemory) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdCopyImage) \
    X(vkCmdCopyImageToBuffer) \
    X(vkCmdClearColorImage) \
    X(vkCreateSampler) \
    X(vkDestroyPipeline) \
    X(vkDestroyRenderPass) \
    X(vkFreeDescriptorSets)
#define X(name) static PFN_##name d_##name;
DEVICE_FUNCTIONS(X)
#undef X

// The port's Vulkan calls that are intercepted: h_vk... is the module's function, r_vk... the real one.
#define HOOKS(X) \
    X(vkCreateShaderModule) \
    X(vkCreateGraphicsPipelines) \
    X(vkCreatePipelineLayout) \
    X(vkUpdateDescriptorSets) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindVertexBuffers) \
    X(vkCmdBindIndexBuffer) \
    X(vkCmdDraw) \
    X(vkCmdDrawIndexed) \
    X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) \
    X(vkCreateFramebuffer) \
    X(vkCreateImage) \
    X(vkDestroyImage) \
    X(vkCreateImageView) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdSetViewport) \
    X(vkCmdSetScissor) \
    X(vkQueuePresentKHR) \
    X(vkMapMemory) \
    X(vkBindBufferMemory) \
    X(vkBindBufferMemory2)
#define X(name) static PFN_##name r_##name;
HOOKS(X)
#undef X

// Fetches the d_vk... functions once the port has its device. false: not yet, or one is missing.
static bool dev_ready(void) {
    static int state;  // 0 not tried yet, 1 ready, -1 failed
    if (state) return state > 0;
    if (!g_vk->dev) return false;
    state = 1;
#define X(name) \
    d_##name = (PFN_##name)(void *)p_gdpa(g_vk->dev, #name); \
    if (!d_##name) state = -1;
    DEVICE_FUNCTIONS(X)
#undef X
    if (state < 0) LOG("a Vulkan function is missing: off\n");
    return state > 0;
}

// ======================================== what is known about Vulkan handles: a map
// Open addressing; it never shrinks, and entries are never removed. Several threads use it, hence the lock.
typedef struct {
    uint64_t *k;      // keys, 0 = free place
    void **v;         // values
    uint32_t cap, n;  // places, used places
} Map;

// The place of a key: where it is, or the free place where it belongs.
static uint32_t mslot(const Map *m, uint64_t key) {
    uint32_t i = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 32) & (m->cap - 1);
    while (m->k[i] && m->k[i] != key) i = (i + 1) & (m->cap - 1);
    return i;
}
static void mgrow(Map *m) {
    Map old = *m;
    m->cap = old.cap ? old.cap * 2 : 1024;
    m->k = calloc(m->cap, sizeof *m->k);
    m->v = calloc(m->cap, sizeof *m->v);
    for (uint32_t i = 0; i < old.cap; i++) {
        if (!old.k[i]) continue;
        uint32_t slot = mslot(m, old.k[i]);
        m->k[slot] = old.k[i];
        m->v[slot] = old.v[i];
    }
    free(old.k);
    free(old.v);
}
static void mput(Map *m, uint64_t key, void *value) {
    if (!key) return;
    lock_maps();
    if (m->n * 2 >= m->cap) mgrow(m);
    uint32_t slot = mslot(m, key);
    if (!m->k[slot]) m->n++;
    m->k[slot] = key;
    m->v[slot] = value;
    unlock_maps();
}
static void *mget(Map *m, uint64_t key) {
    void *value = NULL;
    lock_maps();
    if (m->cap && key) {
        uint32_t slot = mslot(m, key);
        if (m->k[slot]) value = m->v[slot];
    }
    unlock_maps();
    return value;
}

// ======================================== shader sources and pipelines: which ones draw ground
// The port writes its shaders as GLSL text. The module follows them from the text to the finished pipeline: text ->
// SPIR-V words (recognised by their hash) -> shader module -> pipeline.
typedef struct {
    int stage;      // 0 vertex shader, 1 pixel shader
    bool ground;    // a vertex shader of meshes that stand still, like the ground
    bool lit;       // the same for a mesh with a light map (see is_lit_shader)
    bool textured;  // a pixel shader that puts a texture on such a mesh
    char *text;
} Src;
static Map src_by_text;    // hash of the text -> Src
static Map src_by_spirv;   // hash of the SPIR-V -> Src
static Map src_by_module;  // VkShaderModule -> Src
static Map layout_sets;    // VkPipelineLayout -> LayoutSets
static Map pipe_info;      // VkPipeline -> PipeInfo (ground-like pipelines only)
static Map twins_of;       // VkPipeline -> Twins, the versions of it that write marks for the cel shading

static uint64_t hash_bytes(const void *data, size_t size) {  // (FNV-1a)
    const uint8_t *bytes = data;
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; i++) hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    return hash;
}
static uint64_t hash_words(const uint32_t *words, size_t count) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < count; i++) {
        hash = (hash ^ words[i]) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 29;
    }
    return hash;
}

// Of meshes that stand still: the world matrix in cb3, view * projection in cb4, no bones.
static bool stands_still(const char *text) {
    const char *body = strstr(text, "void main()");
    return body && strstr(body, "cb4[3][3]") && strstr(body, "cb3[0][3]") && !strstr(body, "cbr(");
}
// A vertex shader of ground-like meshes. (a5: a third texture place, in the largest format.)
static bool is_ground_shader(const char *text) {
    bool inputs_fit = strstr(text, "in vec4 a0;") && strstr(text, "in vec4 a3;") && !strstr(text, "in vec4 a6;");
    return inputs_fit && stands_still(text);
}
// The middle of a village has its light and shadows painted in a light map. Its ground has no colour per vertex, but a
// second texture place: a0 position, a1 normal, a2 both texture places. (A few other meshes have such a shader too;
// is_lit_vertex tells them apart.)
static bool is_lit_shader(const char *text) {
    bool inputs_fit = strstr(text, "in vec4 a0;") && strstr(text, "in vec4 a2;") && !strstr(text, "in vec4 a3;") &&
                      !strstr(text, "in vec4 a4;") && !strstr(text, "in vec4 a5;");
    return inputs_fit && stands_still(text);
}
#define LIT_STRIDE 24
static bool is_lit_vertex(const VkPipelineVertexInputStateCreateInfo *vertex) {
    if (!vertex || !vertex->vertexBindingDescriptionCount) return false;
    if (vertex->pVertexBindingDescriptions[0].stride != LIT_STRIDE) return false;
    for (uint32_t i = 0; i < vertex->vertexAttributeDescriptionCount; i++) {
        const VkVertexInputAttributeDescription *a = &vertex->pVertexAttributeDescriptions[i];
        if (a->location == 2) return a->format == VK_FORMAT_R16G16B16A16_SFLOAT && a->offset == 16;
    }
    return false;
}

// Remembers a shader's text if the module may need it, else NULL.
static Src *src_note(const char *text, int stage) {
    uint64_t hash = hash_bytes(text, strlen(text)) ^ (uint64_t)stage;
    Src *src = mget(&src_by_text, hash);
    if (src) return src;
    bool ground = stage == 0 && is_ground_shader(text), lit = stage == 0 && is_lit_shader(text);
    bool wanted = stage == 0 ? ground || lit : strstr(text, "out vec4 c0;") != NULL;
    if (!wanted) return NULL;
    src = calloc(1, sizeof *src);
    src->stage = stage;
    src->ground = ground;
    src->lit = lit;
    src->textured = stage == 1 && strstr(text, "in vec4 v6;");
    src->text = _strdup(text);
    mput(&src_by_text, hash, src);
    return src;
}

// Takes the place of the port's vk_glsl_to_spirv.
static uint32_t *my_glsl_to_spirv(const char *text, int stage, const char *name, size_t *word_count) {
    uint32_t *words = p_spirv_ex(text, strlen(text), stage, name, NULL, 0, 0, 0, word_count);
    if (words && (stage == 0 || stage == 1)) {
        Src *src = src_note(text, stage);
        if (src) mput(&src_by_spirv, hash_words(words, *word_count) ^ (uint64_t)stage, src);
    }
    return words;
}

static VkResult VKAPI_CALL h_vkCreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo *info,
                                                  const VkAllocationCallbacks *allocator, VkShaderModule *out) {
    VkResult result = r_vkCreateShaderModule(dev, info, allocator, out);
    if (result == VK_SUCCESS) {
        uint64_t hash = hash_words(info->pCode, info->codeSize / 4);
        // The key is the hash ^ the stage (my_glsl_to_spirv): 0 for a vertex shader, 1 for a pixel shader.
        Src *src = mget(&src_by_spirv, hash);
        if (!src) src = mget(&src_by_spirv, hash ^ 1);
        mput(&src_by_module, (uint64_t)*out, src);
    }
    return result;
}

#define MAX_SETS 4
typedef struct {
    uint32_t count;
    VkDescriptorSetLayout sets[MAX_SETS];
} LayoutSets;
static VkResult VKAPI_CALL h_vkCreatePipelineLayout(VkDevice dev, const VkPipelineLayoutCreateInfo *info,
                                                    const VkAllocationCallbacks *allocator, VkPipelineLayout *out) {
    VkResult result = r_vkCreatePipelineLayout(dev, info, allocator, out);
    if (result == VK_SUCCESS && info->setLayoutCount && info->setLayoutCount <= MAX_SETS) {
        LayoutSets *layout = calloc(1, sizeof *layout);
        layout->count = info->setLayoutCount;
        memcpy(layout->sets, info->pSetLayouts, layout->count * sizeof *layout->sets);
        mput(&layout_sets, (uint64_t)*out, layout);
    }
    return result;
}

// A pipeline that draws ground-like meshes: all that is needed to make a copy of it that draws grass.
#define MAX_ATTRIBUTES 8
#define MAX_ATTACHMENTS 8
#define MAX_DYNAMIC_STATES 16
typedef struct PipeInfo {
    Src *vertex_shader, *pixel_shader;
    VkPipelineLayout layout;
    VkRenderPass render_pass;
    uint32_t stride;  // bytes per vertex
    uint32_t attribute_count;
    VkVertexInputAttributeDescription attributes[MAX_ATTRIBUTES];
    VkPipelineViewportStateCreateInfo viewport;
    VkPipelineRasterizationStateCreateInfo raster;
    VkPipelineMultisampleStateCreateInfo multisample;
    VkPipelineDepthStencilStateCreateInfo depth_stencil;
    uint32_t attachment_count;  // pictures it draws into; 0 = depth only
    VkPipelineColorBlendAttachmentState attachments[MAX_ATTACHMENTS];
    uint32_t dynamic_count;
    VkDynamicState dynamic_states[MAX_DYNAMIC_STATES];
    // the grass pipeline, made when it is first needed (build_grass)
    _Atomic int state;  // NOT_STARTED to FAILED
    VkPipeline grass_pipeline;
    VkPipelineLayout grass_layout;
    struct Relief *relief;  // NULL: no depth on what this pipeline draws
} PipeInfo;

// ---- marks for the cel shading
// The cel shading has to know what a pixel shows: plants get no lines, or only characters are shaded at all (setting
// CelTarget). The game puts nothing it needs into the scene picture's fourth channel, so the draws in question are made
// with a twin of their pipeline that writes 0 there. The screen stage reads the marks and puts 1 back.
typedef struct {
    VkPipeline plant;      // writes the mark; 0: this pipeline draws no plants
    VkPipeline character;  // writes the mark; or, for something see-through, leaves the mark of what is behind it, so
                           // that a hunter in smoke stays marked. 0: neither
} Twins;

static bool is_ground_like(const VkGraphicsPipelineCreateInfo *info, const Src *vertex_shader) {
    if (!vertex_shader) return false;
    return vertex_shader->ground || (vertex_shader->lit && is_lit_vertex(info->pVertexInputState));
}

// Two kinds of plants: what the game's own grass renderer draws (tall blades and weeds: triangle lists with 8 bytes a
// vertex), and meshes without bones that have holes in their texture (bushes, leaves, vines).
static bool is_plant(const VkGraphicsPipelineCreateInfo *info, const Src *vertex_shader, const Src *pixel_shader) {
    const VkPipelineVertexInputStateCreateInfo *vertex = info->pVertexInputState;
    if (!strstr(pixel_shader->text, "discard")) return false;
    if (is_ground_like(info, vertex_shader)) {
        return info->pDepthStencilState && info->pDepthStencilState->depthWriteEnable;
    }
    return info->pInputAssemblyState && info->pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST &&
           vertex && vertex->vertexBindingDescriptionCount == 1 && vertex->pVertexBindingDescriptions[0].stride == 8;
}
// Characters: solid meshes with bones, that is, all that are not made like the map's.
static bool is_character(const VkGraphicsPipelineCreateInfo *info, const Src *vertex_shader) {
    if (is_ground_like(info, vertex_shader)) return false;
    return info->pDepthStencilState && info->pDepthStencilState->depthWriteEnable &&
           info->pInputAssemblyState && info->pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
}

enum { WRITE_MARK, KEEP_MARK };
static VkPipeline make_twin(VkDevice dev, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *original,
                            int use) {
    VkPipelineColorBlendStateCreateInfo blend = *original->pColorBlendState;
    VkPipelineColorBlendAttachmentState attachments[MAX_ATTACHMENTS];
    memcpy(attachments, blend.pAttachments, blend.attachmentCount * sizeof *attachments);
    blend.pAttachments = attachments;
    if (use == KEEP_MARK) {
        attachments[0].colorWriteMask &= ~(VkColorComponentFlags)VK_COLOR_COMPONENT_A_BIT;
    } else {  // blending on: colour as it is, fourth channel times 0
        attachments[0].blendEnable = VK_TRUE;
        attachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        attachments[0].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        attachments[0].colorBlendOp = VK_BLEND_OP_ADD;
        attachments[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        attachments[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        attachments[0].alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkGraphicsPipelineCreateInfo info = *original;
    info.pColorBlendState = &blend;
    VkPipeline twin = VK_NULL_HANDLE;
    return r_vkCreateGraphicsPipelines(dev, cache, 1, &info, NULL, &twin) == VK_SUCCESS ? twin : VK_NULL_HANDLE;
}

// Makes the twins a new pipeline needs and remembers them.
static void note_twins(VkDevice dev, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *info,
                       VkPipeline pipeline, const Src *vertex_shader, const Src *pixel_shader) {
    // Vulkan may give a new pipeline the handle of one that is gone: forget what was known about that one.
    if (mget(&twins_of, (uint64_t)pipeline)) mput(&twins_of, (uint64_t)pipeline, NULL);

    const VkPipelineColorBlendStateCreateInfo *blend = info->pColorBlendState;
    if (!pixel_shader || !blend || !blend->attachmentCount || blend->attachmentCount > MAX_ATTACHMENTS) return;
    Twins twins = {0};
    if (blend->pAttachments[0].blendEnable) {
        bool in_scene = info->pDepthStencilState && info->pDepthStencilState->depthTestEnable;
        bool changes_mark = blend->pAttachments[0].colorWriteMask & VK_COLOR_COMPONENT_A_BIT;
        if (in_scene && changes_mark) twins.character = make_twin(dev, cache, info, KEEP_MARK);
    } else {
        if (is_plant(info, vertex_shader, pixel_shader)) twins.plant = make_twin(dev, cache, info, WRITE_MARK);
        if (is_character(info, vertex_shader)) twins.character = make_twin(dev, cache, info, WRITE_MARK);
    }
    if (!twins.plant && !twins.character) return;
    Twins *kept = malloc(sizeof *kept);
    if (!kept) return;
    *kept = twins;
    mput(&twins_of, (uint64_t)pipeline, kept);
}

// What to bind instead of a pipeline while marks are wanted: often the pipeline itself.
static VkPipeline twin_or_itself(VkPipeline pipeline) {
    const Twins *twins = mget(&twins_of, (uint64_t)pipeline);
    if (!twins) return pipeline;
    VkPipeline twin = C.cel_target == CEL_CHARACTERS ? twins->character : twins->plant;
    return twin ? twin : pipeline;
}

// Bytes per vertex if the pipeline draws ground-like meshes in a format the grass can use, else 0.
static uint32_t ground_stride(const VkGraphicsPipelineCreateInfo *info, const Src *vertex_shader) {
    const VkPipelineVertexInputStateCreateInfo *vertex = info->pVertexInputState;
    if (!vertex || !is_ground_like(info, vertex_shader)) return 0;
    if (!vertex->vertexAttributeDescriptionCount || vertex->vertexAttributeDescriptionCount > MAX_ATTRIBUTES) return 0;
    if (info->pRasterizationState->rasterizerDiscardEnable) return 0;
    if (info->pInputAssemblyState->topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) return 0;

    // All attributes from one buffer. (One that the mesh does not have comes from another binding: not for us.)
    for (uint32_t i = 0; i < vertex->vertexAttributeDescriptionCount; i++) {
        if (vertex->pVertexAttributeDescriptions[i].binding != 0) return 0;
    }
    uint32_t stride = 0;
    for (uint32_t i = 0; i < vertex->vertexBindingDescriptionCount; i++) {
        if (vertex->pVertexBindingDescriptions[i].binding == 0) stride = vertex->pVertexBindingDescriptions[i].stride;
    }
    return stride < 20 ? 0 : stride;
}

static void note_relief(PipeInfo *p, const VkGraphicsPipelineCreateInfo *info);  // (relief.c.inc)
static PipeInfo *copy_pipe_info(const VkGraphicsPipelineCreateInfo *info, Src *vertex_shader, Src *pixel_shader,
                                uint32_t stride) {
    PipeInfo *p = calloc(1, sizeof *p);
    p->vertex_shader = vertex_shader;
    p->pixel_shader = pixel_shader;
    p->layout = info->layout;
    p->render_pass = info->renderPass;
    p->stride = stride;
    p->attribute_count = info->pVertexInputState->vertexAttributeDescriptionCount;
    memcpy(p->attributes, info->pVertexInputState->pVertexAttributeDescriptions,
           p->attribute_count * sizeof *p->attributes);

    // Pointers into the port's memory are cleared: they are not valid for long.
    p->viewport = *info->pViewportState;
    p->viewport.pNext = NULL;
    p->viewport.pViewports = NULL;
    p->viewport.pScissors = NULL;
    p->raster = *info->pRasterizationState;
    p->raster.pNext = NULL;
    p->multisample = *info->pMultisampleState;
    p->multisample.pNext = NULL;
    p->multisample.pSampleMask = NULL;
    if (info->pDepthStencilState) {
        p->depth_stencil = *info->pDepthStencilState;
        p->depth_stencil.pNext = NULL;
    }
    if (info->pColorBlendState && info->pColorBlendState->attachmentCount) {
        p->attachment_count = info->pColorBlendState->attachmentCount;
        memcpy(p->attachments, info->pColorBlendState->pAttachments, p->attachment_count * sizeof *p->attachments);
    }
    if (info->pDynamicState && info->pDynamicState->dynamicStateCount) {
        p->dynamic_count = info->pDynamicState->dynamicStateCount;
        if (p->dynamic_count > MAX_DYNAMIC_STATES) p->dynamic_count = MAX_DYNAMIC_STATES;
        memcpy(p->dynamic_states, info->pDynamicState->pDynamicStates, p->dynamic_count * sizeof *p->dynamic_states);
    }
    return p;
}

static VkResult VKAPI_CALL h_vkCreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t count,
                                                       const VkGraphicsPipelineCreateInfo *infos,
                                                       const VkAllocationCallbacks *allocator, VkPipeline *out) {
    VkResult result = r_vkCreateGraphicsPipelines(dev, cache, count, infos, allocator, out);
    if (result != VK_SUCCESS) return result;
    for (uint32_t i = 0; i < count; i++) {
        const VkGraphicsPipelineCreateInfo *info = &infos[i];
        Src *vertex_shader = NULL;
        Src *pixel_shader = NULL;
        for (uint32_t k = 0; k < info->stageCount; k++) {
            Src *src = mget(&src_by_module, (uint64_t)info->pStages[k].module);
            if (info->pStages[k].stage == VK_SHADER_STAGE_VERTEX_BIT) vertex_shader = src;
            else pixel_shader = src;
        }
        note_twins(dev, cache, info, out[i], vertex_shader, pixel_shader);
        uint32_t stride = ground_stride(info, vertex_shader);
        if (stride) {
            PipeInfo *p = copy_pipe_info(info, vertex_shader, pixel_shader, stride);
            note_relief(p, info);
            mput(&pipe_info, (uint64_t)out[i], p);
        }
    }
    return result;
}

// ======================================== the grass shaders
// The grass is drawn with the ground's own shaders, so light, shadow, fog and colour are the map's. The vertex shader
// is given a blade's corner instead of the ground's vertex; the pixel shader's result is made into a blade's colour.
//
// With distance the grass gets simpler. Distances in units, at a picture height of 1440 and GrassDetail 1:
#define LOD_A 500   // from A to B a blade straightens from three triangles into one
#define LOD_B 1000
#define LOD_C 1000  // from C to D 4 of 10 tufts shrink away and the others get wider
#define LOD_D 2400
#define GRASS_BYTES 8  // what a tuft adds to the ground's vertex: grass_tuft and grass_ground
#define AS_TEXT_(x) #x
#define AS_TEXT(x) AS_TEXT_(x)

// The values the grass shaders get. The layout must match GRASS_CONSTANTS.
static struct {
    float cam[4];      // the camera's place, time in seconds
    float wind[4];     // direction x and z, strength, colour (packed_tint)
    float blade[4];    // height, width, how far the grass reaches, blades per tuft (not used by the shader)
    float field[4];    // density, brightness at the root, at the tip, detail
    float body[4][4];  // the nearest hunters and monsters: place, radius (0 = none)
} PC;
#define GRASS_CONSTANTS \
    "layout(push_constant) uniform GrassConstants {\n" \
    "  vec4 cam;\n" \
    "  vec4 wind;\n" \
    "  vec4 blade;\n" \
    "  vec4 field;\n" \
    "  vec4 body[4];\n" \
    "} gp;\n"

// The three colour settings in one number, 8 bits each, 128 = 1. (The constants are at 128 bytes, the most that every
// graphics card takes.)
static float packed_tint(void) {
    uint32_t bits = 0;
    for (int i = 0; i < 3; i++) {
        float value = fminf(fmaxf(C.tint[i], 0), 1.99f);
        bits |= (uint32_t)(value * 128 + .5f) << (8 * i);
    }
    float packed;
    memcpy(&packed, &bits, sizeof packed);
    return packed;
}

// Added to the ground's vertex shader (so all names start with "grass" or "gp"). grass_blade does the work.
static const char *GRASS_VS =
    "const float LOD_A = " AS_TEXT(LOD_A) ".0;\n"
    "const float LOD_B = " AS_TEXT(LOD_B) ".0;\n"
    "const float LOD_C = " AS_TEXT(LOD_C) ".0;\n"
    "const float LOD_D = " AS_TEXT(LOD_D) ".0;\n"
    "layout(location = 14) in vec4 grass_tuft;\n"    // seed, height, second seed, rank in its cell (all 0 to 1)
    "layout(location = 15) in vec4 grass_ground;\n"  // x, y: the ground's normal x, z
    "layout(location = 14) out vec4 grass_look;\n"   // for the pixel shader, see grass_blade
    GRASS_CONSTANTS
    "\n"
    "float grass_random(float seed) {\n"
    "  return fract(sin(seed * 12.9898) * 43758.5453);\n"
    "}\n"
    "\n"
    // How far the wind bends a blade: gusts, that is waves that travel over the field, and each blade's own flutter.
    "float grass_wind(vec3 root, float random1, float random2, out float gust) {\n"
    "  gust = 0.0;\n"
    "  float bend = 0.0;\n"
    "  vec2 direction = gp.wind.xy;\n"
    "  float time = gp.cam.w;\n"
    "  float along = dot(root.xz, direction);\n"
    "  float side = dot(root.xz, vec2(-direction.y, direction.x));\n"
    "  if (gp.wind.z > 0.0) {\n"
    "    gust = sin(along * 0.0052 - time * 1.9 + 1.3 * sin(side * 0.0031 + time * 0.35)) * 0.5 + 0.5;\n"
    "    gust = gust * gust * (0.65 + 0.35 * sin(along * 0.0131 - time * 3.1 + side * 0.004));\n"
    "    float flutter = sin(time * (5.0 + 3.0 * random2) + random1 * 40.0 + along * 0.02) * 0.09;\n"
    "    bend = (0.10 + 0.75 * gust + flutter * (0.5 + gust)) * gp.wind.z;\n"
    "  }\n"
    "  return bend;\n"
    "}\n"
    "\n"
    // Hunters and monsters push the blades aside (added to lean) and down (the result: 0 not at all, 1 right under
    // them).
    "float grass_pressed(vec3 root, inout vec2 lean) {\n"
    "  float pressed = 0.0;\n"
    "  for (int i = 0; i < 4; i++) {\n"
    "    vec4 body = gp.body[i];\n"
    "    if (body.w <= 0.0) continue;\n"
    "    vec2 away = root.xz - body.xz;\n"
    "    float dist = length(away);\n"
    "    float strength = clamp(1.0 - dist / body.w, 0.0, 1.0)\n"
    "        * (1.0 - smoothstep(60.0, 200.0, abs(root.y - body.y)));\n"  // (not from a ledge above or below)
    "    lean += away / max(dist, 1.0) * strength * 1.6;\n"
    "    pressed = max(pressed, strength);\n"
    "  }\n"
    "  return pressed;\n"
    "}\n"
    "\n"
    // Where this corner of a blade is. root: the tuft's place. look: height on the blade (0 root to 1 tip), a random
    // number, the gust, how far away (0 to 1).
    "vec3 grass_blade(vec3 root, out vec4 look) {\n"
    "  int blade = gl_VertexIndex >> 3;\n"
    "  int corner = gl_VertexIndex & 7;\n"  // 0 to 4: a blade of three triangles, 5 to 7: of one (fill_blade_indices)
    "  const vec2 CORNERS[8] = vec2[8](\n"  // x: left edge -1 to right edge 1, y: root 0 to tip 1
    "      vec2(-1, 0), vec2(1, 0), vec2(-.72, .5), vec2(.72, .5), vec2(0, 1),\n"
    "      vec2(-1, 0), vec2(1, 0), vec2(0, 1));\n"
    "  vec2 place = CORNERS[corner];\n"
    "  float seed = grass_tuft.x * 255.0 + grass_tuft.z * 71.0 + float(blade) * 17.13;\n"
    "  float random1 = grass_random(seed);\n"
    "  float random2 = grass_random(seed + 3.7);\n"
    "  float random3 = grass_random(seed + 9.1);\n"
    "  float random4 = grass_random(seed + 21.3);\n"
    "\n"
    // Further away the blade first straightens into one triangle. That is complete where draw_cells changes to the
    // simple blades, so nothing jumps. Then 4 of 10 tufts shrink away and the others widen. (What costs time is the
    // number of triangles that reach the screen, not their size.)
    "  float dist = distance(root, gp.cam.xyz);\n"
    "  float far = clamp(dist / gp.blade.z, 0.0, 1.0);\n"
    "  float lod_dist = dist / gp.field.w;\n"
    "  float straight = smoothstep(LOD_A, LOD_B, lod_dist);\n"
    "  float few = smoothstep(LOD_C, LOD_D, lod_dist);\n"
    "  place.x = mix(place.x, 1.22 * (1.0 - place.y) * sign(place.x), straight);\n"
    "\n"
    // The blade's own root: somewhere within 17 units of the tuft's middle, on the slope of the ground.
    "  float root_angle = random1 * 6.2832;\n"
    "  float root_radius = sqrt(random2) * 17.0;\n"
    "  vec3 normal = vec3(grass_ground.x, 0.0, grass_ground.y);\n"
    "  normal.y = sqrt(max(0.05, 1.0 - normal.x * normal.x - normal.z * normal.z));\n"
    "  vec3 offset = vec3(cos(root_angle) * root_radius, 0.0, sin(root_angle) * root_radius);\n"
    "  offset.y = -(normal.x * offset.x + normal.z * offset.z) / normal.y;\n"
    "  root += offset;\n"
    "\n"
    // Size. shown: 1, or on the way to 0 for a tuft that is left out further away (tufts_to_draw has the same formula).
    "  float shown = pow(1.0 - far, 1.2) * gp.field.x * (1.0 - 0.4 * few) * 1.0625;\n"
    "  shown = clamp((shown - grass_tuft.w) * 16.0, 0.0, 1.0);\n"
    "  float height = gp.blade.x * grass_tuft.y * 1.6 * (0.6 + 0.7 * random3) * shown;\n"
    "  float width = gp.blade.y * (0.55 + 0.45 * random4) * (1.0 + 2.6 * far);\n"
    "  width *= 1.0 + 0.6 * few;\n"
    "\n"
    // How the blade leans (as a part of its height): its own way, the wind, and what stands on it.
    "  float gust;\n"
    "  float bend = grass_wind(root, random1, random2, gust);\n"
    "  float lean_angle = random4 * 6.2832;\n"
    "  vec2 lean = vec2(cos(lean_angle), sin(lean_angle)) * (0.16 + 0.34 * random3);\n"
    "  lean += gp.wind.xy * bend;\n"
    "  float pressed = grass_pressed(root, lean);\n"
    "  float leaning = length(lean);\n"
    "  if (leaning > 1.25) lean *= 1.25 / leaning;\n"
    "  leaning = min(leaning, 1.25);\n"
    "\n"
    // A near blade is a curve (more lean towards the tip), a straightened one a line. Leaning makes it less high.
    "  float up = place.y;\n"
    "  float curve = mix(up, 1.0, straight);\n"
    "  vec3 position = root + vec3(lean.x, 0.0, lean.y) * height * up * curve;\n"
    "  position.y += height * up * (1.0 - 0.33 * leaning * leaning * curve) * (1.0 - 0.55 * pressed);\n"
    "\n"
    // A blade seen on edge turns towards the camera, so the field does not thin out.
    "  float facing_angle = random2 * 6.2832;\n"
    "  vec2 across = vec2(cos(facing_angle), sin(facing_angle));\n"
    "  vec2 to_camera = normalize(gp.cam.xz - root.xz + vec2(0.01));\n"
    "  vec2 screen_side = vec2(-to_camera.y, to_camera.x);\n"
    "  across = normalize(mix(across, screen_side * (dot(across, screen_side) < 0.0 ? -1.0 : 1.0), 0.55));\n"
    "  position.xz += across * place.x * width * (height > 0.0 ? 1.0 : 0.0) * 0.5;\n"
    "  position.y -= 1.5 * (1.0 - up);\n"  // (the root a little in the ground)
    "  look = vec4(up, random3, gust * gp.wind.z, far);\n"
    "  return position;\n"
    "}\n"
    "\n"
    // From the world to the screen. "precise": the depth pass and the scene must get exactly the same depth.
    "void grass_to_screen(vec3 position) {\n"
    "  precise vec4 world = vec4(position, 1.0);\n"
    "  precise vec4 screen = uintBitsToFloat(cb4[0]) * world.x + uintBitsToFloat(cb4[1]) * world.y\n"
    "      + uintBitsToFloat(cb4[2]) * world.z + uintBitsToFloat(cb4[3]);\n"
    "  gl_Position = screen;\n"
    "}\n";

// The grass marks its pixels in the picture's fourth channel (left-over texture data otherwise), so that the filters
// know it: no lines on it. The screen stage puts 1 back. (is_grass in post.h looks for the 1234.)
#define GRASS_MARK "(1234.0 / 65535.0)"

// Added to the ground's pixel shader: its result c0 becomes the colour of a blade.
static const char *GRASS_FS =
    "layout(location = 14) in vec4 grass_look;\n"
    GRASS_CONSTANTS
    "void main() {\n"
    "  ground_main();\n"
    "  float up = grass_look.x;\n"
    "  float gust = grass_look.z;\n"
    "  float far = grass_look.w;\n"
    // Dark at the root, bright at the tip; far away as bright as the ground.
    "  float light = mix(gp.field.y, gp.field.z, up);\n"
    "  light = mix(light, 1.0, far * far);\n"
    "  light *= 0.90 + 0.20 * grass_look.y;\n"  // (a little different from blade to blade)
    "  light += 0.13 * gust * up * (1.0 - far);\n"
    "  vec3 colour = c0.rgb * light;\n"
    "  float grey = dot(colour, vec3(.3, .59, .11));\n"
    "  colour = mix(colour, vec3(grey) * vec3(1.02, 1.12, .62), 0.22 * up);\n"  // (tips towards a fresh yellow green)
    "  uint tint = floatBitsToUint(gp.wind.w);\n"  // (packed_tint)
    "  colour *= vec3(uvec3(tint, tint >> 8, tint >> 16) & 255u) / 128.0;\n"
    "  c0 = vec4(colour, " GRASS_MARK ");\n"
    "}\n";

// ---- small helpers for changing a shader's text. They take over the text they are given (it is freed or moved).
static char *replace_all(char *text, const char *from, const char *to) {
    size_t from_length = strlen(from);
    size_t to_length = strlen(to);
    size_t count = 0;
    for (char *found = text; (found = strstr(found, from)); found += from_length) count++;

    char *result = malloc(strlen(text) + count * (to_length + 1) + 1);
    char *write = result;
    const char *read = text;
    const char *found;
    while ((found = strstr(read, from))) {
        size_t before = (size_t)(found - read);
        memcpy(write, read, before);
        write += before;
        memcpy(write, to, to_length);
        write += to_length;
        read = found + from_length;
    }
    strcpy(write, read);
    free(text);
    return result;
}
static char *append(char *text, const char *more) {
    text = realloc(text, strlen(text) + strlen(more) + 1);
    strcat(text, more);
    return text;
}

// The grass vertex shader for one of the game's ground shaders. Its inputs a0 to a4 become ordinary variables: they are
// filled from the real inputs, then a0 (the position) is replaced by the blade's corner before the ground's code runs.
// (depth_only makes no difference at present.)
static char *make_vs(const char *ground_text, bool depth_only) {
    (void)depth_only;
    char *text = _strdup(ground_text);
    char new_main[1200] = "void main() {\n";
    for (int i = 0; i < 5; i++) {
        char input[64];
        char replacement[96];
        char copy_line[32];
        snprintf(input, sizeof input, "layout(location = %d) in vec4 a%d;", i, i);
        if (!strstr(text, input)) continue;
        snprintf(replacement, sizeof replacement, "layout(location = %d) in vec4 ia%d; vec4 a%d;", i, i, i);
        text = replace_all(text, input, replacement);
        snprintf(copy_line, sizeof copy_line, "  a%d = ia%d;\n", i, i);
        strcat(new_main, copy_line);
    }
    strcat(new_main,
           "  vec4 look;\n"
           "  vec3 position = grass_blade(ia0.xyz, look);\n"
           "  a0.xyz = position;\n"
           "  ground_main();\n"
           "  grass_look = look;\n"
           "  grass_to_screen(position);\n"
           "}\n");
    text = replace_all(text, "void main() {", "void ground_main() {");
    text = append(text, GRASS_VS);
    return append(text, new_main);
}

// "call" is a "texture(t2, vec2(as_f(r8), as_f(r9)))" in "text": does it read the light map? The shader with a light map
// has the place in it in v7[0] and v7[1]; r8 was last set from there then.
static bool reads_light_map(const char *text, const char *call) {
    char set[24];
    int number;
    if (sscanf(call, "texture(t%*d, vec2(as_f(r%d)", &number) != 1) return false;
    int length = snprintf(set, sizeof set, "r%d = ", number);
    for (const char *p = call; p > text; p--) {
        if (strncmp(p, set, (size_t)length) || p[-1] != ' ') continue;
        return !strncmp(p + length, "as_u(v7[0]", strlen("as_u(v7[0]"));
    }
    return false;
}

// Every "texture(t.., place)" becomes "textureLod(t.., place, 4.0)": the ground's texture at the blade's root, a few
// levels down. That gives one colour per blade and no sparkle. The light map is read as it is: it is so small that its
// shadows would be gone.
static char *read_textures_blurred(char *text, bool lit) {
    char *result = malloc(strlen(text) * 2 + 64);
    char *write = result;
    const char *read = text;
    const char *found;
    while ((found = strstr(read, "texture(t"))) {
        size_t before = (size_t)(found - read);
        memcpy(write, read, before);
        write += before;
        write += sprintf(write, "textureLod(");
        const char *level = lit && reads_light_map(text, found) ? ", 0.0)" : ", 4.0)";
        const char *p = found + strlen("texture(");
        int depth = 1;  // open brackets
        while (*p && depth) {
            if (*p == '(') depth++;
            if (*p == ')') depth--;
            if (depth) *write++ = *p;
            p++;
        }
        write += sprintf(write, "%s", level);
        read = p;
    }
    strcpy(write, read);
    free(text);
    return result;
}

// The grass pixel shader for one of the game's ground shaders.
static char *make_fs(const char *ground_text, bool lit) {
    char *text = _strdup(ground_text);
    if (!strstr(text, "in vec4 v6;")) return text;  // (no texture on it: the pass that gathers the shadows on screen)
    text = replace_all(text, "gl_FrontFacing", "true");
    text = replace_all(text, "void main() {", "void ground_main() {");
    text = read_textures_blurred(text, lit);
    return append(text, GRASS_FS);
}

// ---- the grass pipeline: a copy of the ground's with those shaders
// (Debug = 1) Writes a shader's text into the module's folder.
static void write_debug_file(const char *file_name, const char *text) {
    char path[PATH_SIZE + 48];
    snprintf(path, sizeof path, "%s/%s", mod_dir, file_name);
    FILE *file = fopen(path, "w");
    if (!file) return;
    fputs(text, file);
    fclose(file);
}

static bool create_grass_pipeline(PipeInfo *p, const LayoutSets *ground_layout, VkShaderModule vertex_module,
                                  VkShaderModule pixel_module) {
    VkPushConstantRange constants = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof PC};
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = ground_layout->count,
        .pSetLayouts = ground_layout->sets,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &constants,
    };
    r_vkCreatePipelineLayout(g_vk->dev, &layout_info, NULL, &p->grass_layout);

    VkPipelineShaderStageCreateInfo stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex_module,
            .pName = "main",
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = pixel_module,
            .pName = "main",
        },
    };

    // One "vertex" per tuft: a vertex in the ground's format plus GRASS_BYTES. All corners of a tuft share it.
    VkVertexInputBindingDescription binding = {0, p->stride + GRASS_BYTES, VK_VERTEX_INPUT_RATE_INSTANCE};
    VkVertexInputAttributeDescription attributes[MAX_ATTRIBUTES + 2];
    memcpy(attributes, p->attributes, p->attribute_count * sizeof *attributes);
    attributes[p->attribute_count] = (VkVertexInputAttributeDescription){
        .location = 14,  // grass_tuft
        .binding = 0,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .offset = p->stride,
    };
    attributes[p->attribute_count + 1] = (VkVertexInputAttributeDescription){
        .location = 15,  // grass_ground
        .binding = 0,
        .format = VK_FORMAT_R8G8B8A8_SNORM,
        .offset = p->stride + 4,
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = p->attribute_count + 2,
        .pVertexAttributeDescriptions = attributes,
    };
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };

    // Blades are seen from both sides, and are solid even where the ground is blended.
    p->raster.cullMode = VK_CULL_MODE_NONE;
    p->depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    p->depth_stencil.depthTestEnable = VK_TRUE;
    p->depth_stencil.depthWriteEnable = VK_TRUE;
    for (uint32_t i = 0; i < p->attachment_count; i++) p->attachments[i].blendEnable = VK_FALSE;
    VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = p->attachment_count,
        .pAttachments = p->attachments,
    };
    VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = p->dynamic_count,
        .pDynamicStates = p->dynamic_states,
    };
    VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = p->attachment_count ? 2 : 1,  // (no pixel shader in a depth pass)
        .pStages = stages,
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &assembly,
        .pViewportState = &p->viewport,
        .pRasterizationState = &p->raster,
        .pMultisampleState = &p->multisample,
        .pDepthStencilState = &p->depth_stencil,
        .pColorBlendState = &blend,
        .pDynamicState = &dynamic,
        .layout = p->grass_layout,
        .renderPass = p->render_pass,
    };
    return r_vkCreateGraphicsPipelines(g_vk->dev, VK_NULL_HANDLE, 1, &info, NULL, &p->grass_pipeline) == VK_SUCCESS;
}

// Makes the grass pipeline of a ground pipeline (PipeInfo). Runs on a thread of its own: compiling takes a while.
static void build_grass(void *argument) {
    PipeInfo *p = argument;
    bool draws_picture = p->attachment_count > 0;
    if (C.debug && p->pixel_shader && !p->pixel_shader->textured) {
        char file_name[48];
        snprintf(file_name, sizeof file_name, "plain_%p.glsl", (void *)p->pixel_shader);
        write_debug_file(file_name, p->pixel_shader->text);
    }

    char *vertex_text = make_vs(p->vertex_shader->text, !draws_picture);
    char *pixel_text = draws_picture && p->pixel_shader ? make_fs(p->pixel_shader->text, p->vertex_shader->lit) : NULL;
    VkShaderModule vertex_module = p_compile(vertex_text, 0, "visuals grass vs");
    VkShaderModule pixel_module = pixel_text ? p_compile(pixel_text, 1, "visuals grass fs") : VK_NULL_HANDLE;
    if (C.debug && (!vertex_module || (pixel_text && !pixel_module))) {
        write_debug_file("failed_vs.glsl", vertex_text);
        write_debug_file("failed_fs.glsl", pixel_text ? pixel_text : "");
    }
    free(vertex_text);
    free(pixel_text);

    LayoutSets *layout = mget(&layout_sets, (uint64_t)p->layout);
    if (!vertex_module || (draws_picture && !pixel_module) || !layout) {
        LOG("grass shader failed (vs %d fs %d layout %d)\n", !!vertex_module, !!pixel_module, !!layout);
        atomic_store(&p->state, FAILED);
        return;
    }
    bool ok = create_grass_pipeline(p, layout, vertex_module, pixel_module);
    LOG("grass pipeline (%s, %u-byte vertices%s): %s\n", draws_picture ? "picture" : "depth", p->stride,
        p->vertex_shader->lit ? " with a light map" : "",
        ok ? "ready" : "failed");
    atomic_store(&p->state, ok ? READY : FAILED);
}

// ======================================== the constants of a draw (the port's matrices)
// The port writes a draw's constants into memory it has mapped. To read them back, the module notes where each memory
// is mapped, which memory each buffer has, and which buffer each descriptor set names.
typedef struct {
    VkDeviceMemory memory;
    VkDeviceSize offset;
} BufferPlace;
static Map mem_ptr;  // VkDeviceMemory -> where it is mapped
static Map buf_ptr;  // VkBuffer -> BufferPlace

static VkResult VKAPI_CALL h_vkMapMemory(VkDevice dev, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
                                         VkMemoryMapFlags flags, void **out) {
    VkResult result = r_vkMapMemory(dev, memory, offset, size, flags, out);
    if (result == VK_SUCCESS) mput(&mem_ptr, (uint64_t)memory, (uint8_t *)*out - offset);
    return result;
}

static void note_buffer(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) {
    BufferPlace *place = malloc(sizeof *place);
    *place = (BufferPlace){memory, offset};
    mput(&buf_ptr, (uint64_t)buffer, place);
}
static VkResult VKAPI_CALL h_vkBindBufferMemory(VkDevice dev, VkBuffer buffer, VkDeviceMemory memory,
                                                VkDeviceSize offset) {
    note_buffer(buffer, memory, offset);
    return r_vkBindBufferMemory(dev, buffer, memory, offset);
}
static VkResult VKAPI_CALL h_vkBindBufferMemory2(VkDevice dev, uint32_t count, const VkBindBufferMemoryInfo *infos) {
    for (uint32_t i = 0; i < count; i++) note_buffer(infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
    return r_vkBindBufferMemory2(dev, count, infos);
}

static const float *host_ptr(VkBuffer buffer, VkDeviceSize offset) {
    BufferPlace *place = mget(&buf_ptr, (uint64_t)buffer);
    uint8_t *memory = place ? mget(&mem_ptr, (uint64_t)place->memory) : NULL;
    return memory ? (const float *)(memory + place->offset + offset) : NULL;
}

// The buffers of constants a descriptor set names. A fixed table without a lock, because this is looked up for every
// ground draw; if two sets fall on the same place, the later one wins (hence the check of "set" when reading).
#define SET_SLOTS 16384
typedef struct {
    VkDescriptorSet set;
    VkBuffer buffer;
    VkDeviceSize offset;
} SetConstants;
static SetConstants set_cb3[SET_SLOTS];  // cb3: the world matrix (where the mesh stands)
static SetConstants set_cb4[SET_SLOTS];  // cb4: view * projection

static uint32_t set_slot(VkDescriptorSet set) {
    return (uint32_t)(((uint64_t)set * 0x9E3779B97F4A7C15ull) >> 40) & (SET_SLOTS - 1);
}
static void note_picture(const VkWriteDescriptorSet *write);  // (heights.c.inc)
static void VKAPI_CALL h_vkUpdateDescriptorSets(VkDevice dev, uint32_t write_count, const VkWriteDescriptorSet *writes,
                                                uint32_t copy_count, const VkCopyDescriptorSet *copies) {
    for (uint32_t i = 0; i < write_count; i++) {
        const VkWriteDescriptorSet *write = &writes[i];
        if (C.surface_depth > 0 && write->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) note_picture(write);
        if (write->dstBinding != 3 && write->dstBinding != 4) continue;
        if (write->descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) continue;
        SetConstants *table = write->dstBinding == 4 ? set_cb4 : set_cb3;
        table[set_slot(write->dstSet)] = (SetConstants){
            .set = write->dstSet,
            .buffer = write->pBufferInfo->buffer,
            .offset = write->pBufferInfo->offset,
        };
    }
    r_vkUpdateDescriptorSets(dev, write_count, writes, copy_count, copies);
}

// ======================================== the pictures the port draws into, the frame's state
typedef struct {
    uint32_t width, height;
    VkFormat fmt;
    VkImageUsageFlags usage;
    VkSampleCountFlagBits samples;
} ImgInfo;
typedef struct {
    VkImage image;
    VkFormat fmt;
} ViewInfo;
#define MAX_TARGETS 9  // 8 pictures and depth
typedef struct {       // a framebuffer: the pictures one pass draws into
    uint32_t width, height;
    uint32_t count;
    VkImageView views[MAX_TARGETS];
    ViewInfo *view_infos[MAX_TARGETS];
    int depth_index;  // which of them is the depth picture, or -1
} FbInfo;
static Map img_info;  // VkImage -> ImgInfo (pictures that can be drawn into)
static Map view_img;  // VkImageView -> ViewInfo
static Map fb_info;   // VkFramebuffer -> FbInfo

// F: what is known about the frame that is being recorded.
static struct {
    // the clock
    uint64_t frame;
    double time;  // seconds since the first frame
    // the command buffer the game's frame is recorded into, and the thread that records it
    VkCommandBuffer command_buffer;
    ThreadId thread;
    bool thread_known;
    // what the port has bound: read by the module, and put back after its own draws
    PipeInfo *ground;  // about the bound pipeline, NULL if it does not draw ground-like meshes
    VkPipeline pipeline;
    struct Relief *relief;  // the bound pipeline is the one with depth that belongs to this
    VkDescriptorSet sets[MAX_SETS];
    VkBuffer vertex_buffer;
    VkDeviceSize vertex_offset;
    VkBuffer index_buffer;
    VkDeviceSize index_offset;
    VkIndexType index_type;
    VkViewport viewport;
    VkRect2D scissor;
    bool have_viewport;
    // the pass being recorded
    FbInfo *target;  // NULL between passes
    int draws;       // draws in it so far
    uint32_t pass;   // counts passes, over all frames
    // the 3D scene
    VkImage scene_depth;       // this frame's depth picture ..
    VkImage last_scene_depth;  // .. and the last frame's
    uint32_t scene_width, scene_height;
    FbInfo *scene;             // set when the scene's pass has ended: the screen stage runs before the next pass
    bool screen_stage_done;    // .. and has run this frame
    VkImage stage_depth;      // the scene's depth picture if the screen stage drew this frame ..
    VkImage last_stage_depth; // .. and in the last one (0: it did not)
    PipeInfo *scene_pipeline;  // any pipeline of the scene (the screen stage copies its dynamic states)
    // the camera
    float cam[3];  // its place
    float vp[16];  // the scene's view * projection matrix
    bool have_vp;
    uint32_t tufts;  // tufts drawn in this frame (for the log)
} F;
// The port records a game frame into one command buffer on one thread, and shows pictures from another (with frame
// generation several per game frame, also in the middle of a recording). So what has to stay the same during a frame
// (clock, settings, depth picture ..) changes in new_frame only, and only what the recording thread binds is noted
// (MINE).
#define MINE (!F.thread_known || this_thread() == F.thread)
static void new_frame(void);

#define FRAMES_UNUSED 20000  // what was not used for so many frames (some minutes) is freed

static bool is_depth(VkFormat format) {
    return format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_X8_D24_UNORM_PACK32;
}

static VkResult VKAPI_CALL h_vkCreateImage(VkDevice dev, const VkImageCreateInfo *info,
                                           const VkAllocationCallbacks *allocator, VkImage *out) {
    VkResult result = r_vkCreateImage(dev, info, allocator, out);
    const VkImageUsageFlags drawn_into =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (result == VK_SUCCESS && (info->usage & drawn_into)) {
        ImgInfo *image = malloc(sizeof *image);
        *image = (ImgInfo){
            .width = info->extent.width,
            .height = info->extent.height,
            .fmt = info->format,
            .usage = info->usage,
            .samples = info->samples,
        };
        mput(&img_info, (uint64_t)*out, image);
    } else if (result == VK_SUCCESS && mget(&img_info, (uint64_t)*out)) {
        mput(&img_info, (uint64_t)*out, NULL);  // (the handle of a destroyed picture came back for a texture)
    }
    return result;
}
static void note_surface_view(const VkImageViewCreateInfo *info, VkImageView view);  // (heights.c.inc)
static void log_depth(void);
static void note_drawable_view(void);
static VkResult VKAPI_CALL h_vkCreateImageView(VkDevice dev, const VkImageViewCreateInfo *info,
                                               const VkAllocationCallbacks *allocator, VkImageView *out) {
    VkResult result = r_vkCreateImageView(dev, info, allocator, out);
    if (result != VK_SUCCESS) return result;
    if (!mget(&img_info, (uint64_t)info->image)) {
        note_surface_view(info, *out);
    } else {
        note_drawable_view();
        ViewInfo *view = malloc(sizeof *view);
        *view = (ViewInfo){info->image, info->format};
        mput(&view_img, (uint64_t)*out, view);
    }
    return result;
}
static VkResult VKAPI_CALL h_vkCreateFramebuffer(VkDevice dev, const VkFramebufferCreateInfo *info,
                                                 const VkAllocationCallbacks *allocator, VkFramebuffer *out) {
    VkResult result = r_vkCreateFramebuffer(dev, info, allocator, out);
    if (result == VK_SUCCESS && info->attachmentCount <= MAX_TARGETS) {
        FbInfo *target = calloc(1, sizeof *target);
        target->width = info->width;
        target->height = info->height;
        target->count = info->attachmentCount;
        target->depth_index = -1;
        for (uint32_t i = 0; i < target->count; i++) {
            target->views[i] = info->pAttachments[i];
            target->view_infos[i] = mget(&view_img, (uint64_t)info->pAttachments[i]);
            if (target->view_infos[i] && is_depth(target->view_infos[i]->fmt)) target->depth_index = (int)i;
        }
        mput(&fb_info, (uint64_t)*out, target);
    }
    return result;
}

// The constants of the draw that is being recorded, from one of the two tables. NULL: not known.
static const float *draw_constants(const SetConstants *table) {
    const SetConstants *found = &table[set_slot(F.sets[0])];
    return found->set == F.sets[0] ? host_ptr(found->buffer, found->offset) : NULL;
}

// This draw's view * projection matrix.
static const float *draw_vp(void) {
    return draw_constants(set_cb4);
}

// Whether this draw stands where the map file puts it: its world matrix is "stay where you are". (A prop with the same
// index count is moved somewhere.)
static bool draw_at_origin(void) {
    const float *world = draw_constants(set_cb3);
    if (!world) return true;
    for (int i = 0; i < 12; i++) {
        float expected = i % 5 == 0 ? 1.0f : 0.0f;
        if (fabsf(world[i] - expected) > 1e-3f) return false;
    }
    return true;
}

// ======================================== the grass of a map area (planted by plant.c.inc)
typedef struct {  // a square of ground: drawn or left out as a whole
    float lo[3], hi[3];
    uint32_t first, count;  // its tufts
} Cell;
typedef struct {  // the grass on one mesh of the ground
    // how a draw of the ground mesh is recognised (draws_mesh)
    uint32_t index_count;
    uint32_t middle_index;  // the index halfway through them
    uint32_t stride;       // bytes per tuft: a vertex of the ground mesh and GRASS_BYTES more
    uint32_t uv;           // where the texture place is in the ground's vertex
    bool lit;              // the ground mesh has a light map
    uint32_t cell_count;
    uint32_t tuft_count;
    Cell *cells;
    uint32_t offset;     // where its tufts start in the area's data
    uint32_t last_pass;  // F.pass when it was last drawn: once a pass is enough
    uint32_t reported;   // (Debug = 1) the log already says why it is not drawn
    // Its grass is drawn in all of a frame's passes or in none (is_shown).
    uint64_t noted;      // the frame the next two are about
    bool in_picture;     // it was drawn into a picture
    bool waiting;        // a grass pipeline was not ready
    bool shown;          // all of them are
    bool was_late;       // it had to wait for one ..
    double shown_since;  // .. until then (F.time)
} GrassMesh;

typedef struct {
    char name[32];           // like m01a00d: map 1, area 0, day (n = night)
    _Atomic uint32_t model;  // the ground's model in the game's memory
    uint32_t mesh_count;
    GrassMesh *meshes;
    uint8_t *data;  // the tufts, until they are on the GPU
    uint32_t size;
    VkBuffer buf;   // the tufts, then the blades' indices (index_at)
    VkDeviceMemory mem;
    _Atomic int state;  // NOT_STARTED (free) to FAILED
    uint64_t used;      // the last frame it was on screen
} Area;
#define AREA_COUNT 32  // more than a map has
static Area areas[AREA_COUNT];
static Area *cur;  // the area on screen, if its grass is ready
static double cur_since;  // F.time when it was

#include "plant.c.inc"

// ---- the grass on the GPU
// The number of a memory type. bits: which types are allowed. It must have the properties "want", and "nice" too if
// there is one.
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags nice) {
    VkPhysicalDeviceMemoryProperties memory;
    p_memprops(g_vk->phys, &memory);
    for (int attempt = 0; attempt < 2; attempt++) {  // the second time without "nice"
        for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
            VkMemoryPropertyFlags has = memory.memoryTypes[i].propertyFlags;
            bool allowed = bits >> i & 1;
            if (allowed && (has & want) == want && (attempt == 1 || (has & nice) == nice)) return i;
        }
    }
    return 0;
}

// A blade's corners are shared through indices. Each blade has 8 corners (CORNERS in GRASS_VS): 0 to 4 for the near
// form of three triangles, 5 to 7 for the far form of one. First come MAXBLADE near blades, then MAXBLADE far ones.
#define BLADE_CORNERS 8
#define NEAR_INDICES 9  // per blade
#define FAR_INDICES 3
#define FIRST_FAR_INDEX (MAXBLADE * NEAR_INDICES)
#define BLADE_INDEX_COUNT (MAXBLADE * (NEAR_INDICES + FAR_INDICES))
static void fill_blade_indices(uint16_t *indices) {
    static const uint16_t near_corners[NEAR_INDICES] = {0, 1, 2, 2, 1, 3, 2, 3, 4};
    static const uint16_t far_corners[FAR_INDICES] = {5, 6, 7};
    for (int blade = 0; blade < MAXBLADE; blade++) {
        uint16_t *near_blade = indices + blade * NEAR_INDICES;
        uint16_t *far_blade = indices + FIRST_FAR_INDEX + blade * FAR_INDICES;
        for (int i = 0; i < NEAR_INDICES; i++) near_blade[i] = (uint16_t)(blade * BLADE_CORNERS + near_corners[i]);
        for (int i = 0; i < FAR_INDICES; i++) far_blade[i] = (uint16_t)(blade * BLADE_CORNERS + far_corners[i]);
    }
}
// Where the blades' indices are in the area's buffer: behind the tufts, at a multiple of 4.
static uint32_t index_at(const Area *area) {
    return (area->size + 3) & ~3u;
}

static bool area_upload(Area *area) {
    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = index_at(area) + BLADE_INDEX_COUNT * sizeof(uint16_t),
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
    };
    if (d_vkCreateBuffer(g_vk->dev, &buffer_info, NULL, &area->buf) != VK_SUCCESS) {
        area->buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements needs;
    d_vkGetBufferMemoryRequirements(g_vk->dev, area->buf, &needs);
    const VkMemoryPropertyFlags writable = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = needs.size,
        .memoryTypeIndex = mem_type(needs.memoryTypeBits, writable, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    void *mapped;
    if (d_vkAllocateMemory(g_vk->dev, &allocate, NULL, &area->mem) != VK_SUCCESS ||
        r_vkBindBufferMemory(g_vk->dev, area->buf, area->mem, 0) != VK_SUCCESS ||
        r_vkMapMemory(g_vk->dev, area->mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
        LOG("no memory for the grass of %s\n", area->name);
        return false;
    }
    memcpy(mapped, area->data, area->size);
    fill_blade_indices((uint16_t *)((uint8_t *)mapped + index_at(area)));
    return true;
}
static void area_free(Area *area) {
    if (area->buf) d_vkDestroyBuffer(g_vk->dev, area->buf, NULL);
    if (area->mem) d_vkFreeMemory(g_vk->dev, area->mem, NULL);
    for (uint32_t i = 0; i < area->mesh_count; i++) free(area->meshes[i].cells);
    free(area->meshes);
    free(area->data);
    area->buf = VK_NULL_HANDLE;
    area->mem = VK_NULL_HANDLE;
    area->meshes = NULL;
    area->mesh_count = 0;
    area->data = NULL;
    area->size = 0;
    atomic_store(&area->state, NOT_STARTED);
}

// ---- which area is on screen
static bool is_done(Area *area) {  // (planted, or failed: then it has no meshes)
    return atomic_load(&area->state) >= READY;
}

static char wanted[2][PLACE_SIZE];  // the places whose ground is to be planted, the more urgent one first
static bool no_hurry;               // nobody waits for them
static _Atomic int planting;        // the background thread is at work
static atomic_bool still_loading;   // the ground of wanted[1] was not there yet
// Finds a place's ground in the game's memory and plants it, unless that was done before.
static void find_and_plant(const char *place) {
    char name[sizeof areas->name];
    uint32_t model = find_area_model(place, name);
    atomic_store(&still_loading, !model);
    Area *area = NULL;
    for (int i = 0; model && i < AREA_COUNT; i++) {
        if (is_done(&areas[i]) && !strcmp(areas[i].name, name)) {  // the game has loaded it once more
            atomic_store(&areas[i].model, model);
            model = 0;
        } else if (!area && atomic_load(&areas[i].state) == NOT_STARTED) {
            area = &areas[i];
        }
    }
    if (model && area) {
        uint64_t start = milliseconds_now();
        strcpy(area->name, name);
        atomic_store(&area->model, model);
        atomic_store(&area->state, IN_PROGRESS);
        if (!plant_area(area)) {
            area_free(area);  // not all of it is loaded yet: again in a moment
            atomic_store(&still_loading, true);
        } else {
            uint32_t tufts = 0;
            for (uint32_t i = 0; i < area->mesh_count; i++) tufts += area->meshes[i].tuft_count;
            bool ok = !area->mesh_count || area_upload(area);
            free(area->data);
            area->data = NULL;
            if (!ok) area_free(area);
            area->used = F.frame;
            atomic_store(&area->state, ok ? READY : FAILED);
            LOG("area %s: %u tufts of grass on %u meshes, planted in %u ms\n", name, tufts, area->mesh_count,
                (unsigned)(milliseconds_now() - start));
        }
    }
}
static void plant_wanted(void *unused) {  // in the background
    (void)unused;
    if (no_hurry) step_back();
    for (int i = 0; i < 2; i++) {
        if (wanted[i][0]) find_and_plant(wanted[i]);
    }
    atomic_store(&planting, 0);
}

// The place on screen, for the menu. Empty: neither a village nor a hunt.
static char here[PLACE_SIZE];
static bool nothing_grows_here;

// The game says it in sGameControl: +0x4C the village (0xFF on a hunt), +0x48 the map, +0x49 the area.
// +0x4A is the area the hunter is on the way to: the game loads it, and makes it +0x49 when all of it is there, a few
// frames before the picture comes back. 0xFF: nowhere.
static void where_we_are(char place[PLACE_SIZE], char next[PLACE_SIZE]) {
    enum { VILLAGES = 8, ON_A_HUNT = 0xFF };
    uint32_t game_control = read_game_u32(MAIN_BASE + 0x188CA48u);
    uint8_t now[5];  // from +0x48 on
    place[0] = next[0] = 0;
    if (!game_control || !read_game(game_control + 0x48, now, sizeof now)) return;
    if (now[4] < VILLAGES) snprintf(place, PLACE_SIZE, "v%02u", now[4]);
    if (now[4] != ON_A_HUNT || now[0] >= 100) return;
    if (now[1] < 100) snprintf(place, PLACE_SIZE, "m%02ua%02u", now[0], now[1]);
    if (now[2] < 100 && now[2] != now[1]) snprintf(next, PLACE_SIZE, "m%02ua%02u", now[0], now[2]);
}

// The planted area of a place whose ground is loaded. NULL: there is none (yet).
static Area *area_of(const char *place) {
    for (int i = 0; place[0] && i < AREA_COUNT; i++) {
        Area *area = &areas[i];
        if (!is_done(area) || strncmp(area->name, place, strlen(place))) continue;
        if (is_loaded(atomic_load(&area->model), area->name)) return area;
    }
    return NULL;
}

// F.time when the hunter came to the place on screen. Where a hunt starts and in villages the game says the place before
// it loads it: then, when its ground was there.
static double arrived;

// Every frame: which area is on screen, and is there one to plant?
// The next area is planted while the hunter is still on the way, so that its grass is there when the picture comes back.
static void area_pick(void) {
    static const double LOADING = 20;  // so long after a change its ground is looked for often, then only now and then
    char place[PLACE_SIZE], next[PLACE_SIZE];
    where_we_are(place, next);

    static char heading[PLACE_SIZE];  // the last "next"
    static double left, came;         // F.time when the hunter set out for it; when "place" changed
    static bool told;                 // the log has this visit
    if (strcmp(here, place)) {
        strcpy(here, place);
        arrived = came = F.time;
        atomic_store(&still_loading, false);
        told = false;
    }
    if (strcmp(heading, next)) {
        strcpy(heading, next);
        left = F.time;
    }

    Area *found = area_of(place), *ahead = area_of(next);
    if (found) found->used = F.frame;
    if (ahead) ahead->used = F.frame;
    for (int i = 0; i < AREA_COUNT; i++) {  // what was left some minutes ago
        if (is_done(&areas[i]) && F.frame > areas[i].used + FRAMES_UNUSED && !atomic_load(&planting)) area_free(&areas[i]);
    }
    bool ignore = ignored_index(place) >= 0;
    Area *before = cur;
    cur = ignore ? NULL : found;
    if (cur != before) cur_since = F.time;
    nothing_grows_here = found && !found->mesh_count;
    if (cur && cur->mesh_count && !told) {
        told = true;
        LOG("area %s: grass ready %u ms after arriving\n", cur->name, (unsigned)((F.time - arrived) * 1000));
    }

    bool on_the_way = next[0] && !ahead && ignored_index(next) < 0 && F.time < left + LOADING;
    bool missing = place[0] && !found && !ignore;
    bool just_arrived = F.time < came + LOADING;
    if (missing && atomic_load(&still_loading)) arrived = F.time;
    static double last_try;
    double pause = on_the_way || just_arrived ? .03 : .5;
    if ((!on_the_way && !missing) || F.time < last_try + pause || atomic_load(&planting)) return;
    last_try = F.time;
    strcpy(wanted[0], on_the_way ? next : "");
    strcpy(wanted[1], missing ? place : "");
    no_hurry = !on_the_way && !just_arrived;
    atomic_store(&planting, 1);
    run_in_background(plant_wanted, NULL);
}

// ======================================== drawing the grass
// The camera's place, from the view * projection matrix: the point whose screen x, y and w are all 0. That is three
// equations with three unknowns, solved by elimination. {0, 0, 0} if there is no such point.
static void eye_of(const float *vp, float *eye) {
    static const int columns[3] = {0, 1, 3};  // x, y, w
    float equations[3][4];                    // factors of x, y, z, and the right side
    for (int row = 0; row < 3; row++) {
        for (int i = 0; i < 3; i++) equations[row][i] = vp[i * 4 + columns[row]];
        equations[row][3] = -vp[12 + columns[row]];
    }
    for (int i = 0; i < 3; i++) {
        int pivot = i;  // the row with the largest factor, for accuracy
        for (int row = i + 1; row < 3; row++) {
            if (fabsf(equations[row][i]) > fabsf(equations[pivot][i])) pivot = row;
        }
        for (int c = 0; c < 4; c++) {
            float swap = equations[i][c];
            equations[i][c] = equations[pivot][c];
            equations[pivot][c] = swap;
        }
        if (fabsf(equations[i][i]) < 1e-12f) {
            eye[0] = eye[1] = eye[2] = 0;
            return;
        }
        for (int row = 0; row < 3; row++) {
            if (row == i) continue;
            float factor = equations[row][i] / equations[i][i];
            for (int c = i; c < 4; c++) equations[row][c] -= factor * equations[i][c];
        }
    }
    for (int i = 0; i < 3; i++) eye[i] = equations[i][3] / equations[i][i];
}

// How far a point is on the inner side of one border of the picture (0 left, 1 right, 2 bottom, 3 top, 4 behind the
// camera); negative = outside.
static float inside_border(const float *vp, const float *point, int border) {
#define SCREEN(column) \
    (point[0] * vp[column] + point[1] * vp[4 + (column)] + point[2] * vp[8 + (column)] + vp[12 + (column)])
    float w = SCREEN(3);
    switch (border) {
    case 0: return w + SCREEN(0);
    case 1: return w - SCREEN(0);
    case 2: return w + SCREEN(1);
    case 3: return w - SCREEN(1);
    default: return w;
    }
#undef SCREEN
}
// Whether a cell can be in the picture: not if all 8 corners of its box are outside the same border. margin: how far
// blades may stand out of the cell (units).
static bool cell_visible(const Cell *cell, const float *vp, float margin) {
    for (int border = 0; border < 5; border++) {
        float best = -1e30f;
        for (int corner = 0; corner < 8; corner++) {
            float point[3] = {
                corner & 1 ? cell->hi[0] + margin : cell->lo[0] - margin,
                corner & 2 ? cell->hi[1] + 2 * margin : cell->lo[1] - margin,
                corner & 4 ? cell->hi[2] + margin : cell->lo[2] - margin,
            };
            float inside = inside_border(vp, point, border);
            if (inside > best) best = inside;
        }
        if (best < 0) return false;
    }
    return true;
}
#define CELL_MARGIN 60

// ---- hunters and monsters, who press the grass down
#define MAX_HUNTERS 4
#define MAX_MONSTERS 16
#define HUNTER_RADIUS 85
#define LARGE_MONSTER_RADIUS 330
#define SMALL_MONSTER_RADIUS 120
#define MIN_OBJECT_ADDRESS 0x04000000u  // the game's objects are above this; anything below is not a pointer to one

// Puts the 4 of them that are nearest to the camera into the shader's constants.
static void find_bodies(void) {
    struct {
        float place[4];  // x, y, z, radius
        float distance_squared;
    } bodies[MAX_HUNTERS + MAX_MONSTERS];
    int count = 0;

    // The hunters: sPlayer = **(main+0x1838D80), pointers from +0x1C, place at +0x40.
    uint32_t player_list = read_game_u32(read_game_u32(MAIN_BASE + 0x1838D80u));
    uint32_t hunters[MAX_HUNTERS] = {0};
    if (player_list) read_game(player_list + 0x1C, hunters, sizeof hunters);
    for (int i = 0; i < MAX_HUNTERS; i++) {
        if (hunters[i] < MIN_OBJECT_ADDRESS || !read_game(hunters[i] + 0x40, bodies[count].place, 12)) continue;
        bodies[count++].place[3] = HUNTER_RADIUS;
    }

    // The monsters: sEnemy = **(main+0x1838BC0), pointers from +0x1C; place and kind in the object at +0x1428.
    uint32_t enemy_list = read_game_u32(read_game_u32(MAIN_BASE + 0x1838BC0u));
    uint32_t monsters[MAX_MONSTERS] = {0};
    if (enemy_list) read_game(enemy_list + 0x1C, monsters, sizeof monsters);
    for (int i = 0; i < MAX_MONSTERS; i++) {
        uint32_t object = monsters[i] < MIN_OBJECT_ADDRESS ? 0 : read_game_u32(monsters[i] + 0x1428);
        if (object < MIN_OBJECT_ADDRESS || !read_game(object + 0x40, bodies[count].place, 12)) continue;
        uint32_t kind = read_game_u32(object + 0x1B4) >> 16;
        bodies[count++].place[3] = kind < 10000 ? LARGE_MONSTER_RADIUS : SMALL_MONSTER_RADIUS;
    }

    const float taken = 1e30f;
    for (int i = 0; i < count; i++) {
        float x = bodies[i].place[0] - F.cam[0];
        float y = bodies[i].place[1] - F.cam[1];
        float z = bodies[i].place[2] - F.cam[2];
        bodies[i].distance_squared = x * x + y * y + z * z;
        if (!(bodies[i].distance_squared < 1e9f)) bodies[i].distance_squared = taken;  // (too far, or not a number)
    }
    memset(PC.body, 0, sizeof PC.body);
    for (int k = 0; k < 4; k++) {
        int nearest = -1;
        for (int i = 0; i < count; i++) {
            if (bodies[i].distance_squared >= 1e29f) continue;
            if (nearest < 0 || bodies[i].distance_squared < bodies[nearest].distance_squared) nearest = i;
        }
        if (nearest < 0) break;
        memcpy(PC.body[k], bodies[nearest].place, sizeof PC.body[k]);
        bodies[nearest].distance_squared = taken;
    }
}

// ---- one ground mesh's grass
// Grass that was not ready when the hunter arrived grows out of the ground instead of popping up. 0 to 1: its height.
static float grown(const GrassMesh *mesh) {
    const double DARK = .25, GROWING = .8;  // seconds: the picture is still dark after arriving; from nothing to full height
    double since = mesh->was_late ? fmax(cur_since, mesh->shown_since) : cur_since;
    if (since <= arrived + DARK) return 1;
    float t = (float)fmin((F.time - since) / GROWING, 1);
    return t * t * (3 - 2 * t);
}

static void set_grass_constants(const float *eye, float detail, float height) {
    float wind_angle = C.wind_direction * 0.0174533f;  // degrees to radians
    memcpy(PC.cam, eye, 3 * sizeof(float));
    PC.cam[3] = (float)fmod(F.time, 10000.0);
    PC.wind[0] = cosf(wind_angle);
    PC.wind[1] = sinf(wind_angle);
    PC.wind[2] = C.wind;
    PC.wind[3] = packed_tint();
    PC.blade[0] = C.height * height;
    PC.blade[1] = C.width;
    PC.blade[2] = C.distance;
    PC.blade[3] = (float)C.blades;
    PC.field[0] = C.density;
    PC.field[1] = C.root_brightness;
    PC.field[2] = C.tip_brightness;
    PC.field[3] = detail;
}

// From the camera to the nearest point of a cell (0 inside it).
static float distance_to_cell(const Cell *cell, const float *eye) {
    float x = fmaxf(fmaxf(cell->lo[0] - eye[0], eye[0] - cell->hi[0]), 0);
    float y = fmaxf(fmaxf(cell->lo[1] - eye[1], eye[1] - cell->hi[1]), 0);
    float z = fmaxf(fmaxf(cell->lo[2] - eye[2], eye[2] - cell->hi[2]), 0);
    return sqrtf(x * x + y * y + z * z);
}

// How many of a cell's tufts are drawn at this distance. The vertex shader has the same formula ("shown") and lets the
// others shrink away before they are left out here.
static uint32_t tufts_to_draw(const Cell *cell, float distance, float detail) {
    float t = fminf(fmaxf((distance / detail - LOD_C) / (LOD_D - LOD_C), 0), 1);
    float few = t * t * (3 - 2 * t);  // (GLSL's smoothstep)
    float shown = powf(1 - distance / C.distance, 1.2f) * C.density * (1 - .4f * few) * 1.0625f + .01f;
    uint32_t count = shown >= 1 ? cell->count : (uint32_t)((float)cell->count * shown) + 1;
    return count > cell->count ? cell->count : count;
}

static void draw_cells(VkCommandBuffer cb, const GrassMesh *mesh, const float *vp, const float *eye, float detail) {
    for (uint32_t i = 0; i < mesh->cell_count; i++) {
        const Cell *cell = &mesh->cells[i];
        // (the nearest point of the cell counts: every tuft in it is past it)
        float distance = distance_to_cell(cell, eye);
        if (distance >= C.distance || !cell_visible(cell, vp, CELL_MARGIN)) continue;
        uint32_t tufts = tufts_to_draw(cell, distance, detail);
        bool simple_blades = distance >= LOD_B * detail;
        uint32_t indices = (uint32_t)C.blades * (simple_blades ? FAR_INDICES : NEAR_INDICES);
        r_vkCmdDrawIndexed(cb, indices, tufts, simple_blades ? FIRST_FAR_INDEX : 0, 0, cell->first);
        F.tufts += tufts;
    }
}

static bool same_vertices(const PipeInfo *ground, const GrassMesh *mesh) {
    if (mesh->stride != ground->stride + GRASS_BYTES || mesh->lit != ground->vertex_shader->lit) return false;
    for (uint32_t i = 0; i < ground->attribute_count; i++) {
        VkFormat format = ground->attributes[i].format;
        bool texture_place = format == VK_FORMAT_R16G16_SFLOAT || format == VK_FORMAT_R16G16B16A16_SFLOAT;
        if (texture_place && ground->attributes[i].offset == mesh->uv) return true;
    }
    return false;
}

// Is the grass pipeline of a ground pipeline ready? If nobody has asked before, it is made now, in the background.
static bool can_draw_grass(PipeInfo *ground) {
    int state = atomic_load(&ground->state);
    if (state == NOT_STARTED) {
        atomic_store(&ground->state, IN_PROGRESS);
        run_in_background(build_grass, ground);
    }
    return state == READY;
}

// May the mesh's grass be drawn in this frame? The game draws a frame's depth first and then only what is not behind it:
// grass that is in the depth picture but not yet in the scene hides the ground and leaves it black. So it waits until a
// whole frame's pipelines are ready.
static bool is_shown(GrassMesh *mesh) {
    if (mesh->noted != F.frame) {  // its first draw in this frame: what did the last one say?
        if (mesh->waiting) {
            mesh->shown = false;
            mesh->was_late = true;
        } else if (mesh->in_picture && !mesh->shown) {
            mesh->shown = true;
            mesh->shown_since = F.time;
        }
        mesh->noted = F.frame;
        mesh->waiting = false;
        mesh->in_picture = false;
    }
    return mesh->shown;
}

// Draws a mesh's grass, right after the port has drawn the mesh with the pipeline "ground". false: not possible.
static bool draw_grass(VkCommandBuffer cb, PipeInfo *ground, const GrassMesh *mesh) {
    const float *mapped_vp = draw_vp();
    if (!mapped_vp) return false;
    float vp[16];  // (a copy: it is read again for every cell)
    memcpy(vp, mapped_vp, sizeof vp);
    float eye[3];
    eye_of(vp, eye);
    memcpy(F.cam, eye, sizeof F.cam);

    // What matters is how many pixels a blade covers: with fewer lines the simpler blades start nearer.
    float detail = C.detail * fminf(fmaxf((float)F.target->height / 1440, .5f), 1.5f);
    set_grass_constants(eye, detail, grown(mesh));

    const VkPipelineBindPoint graphics = VK_PIPELINE_BIND_POINT_GRAPHICS;
    const VkShaderStageFlags both_shaders = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    const LayoutSets *layout = mget(&layout_sets, (uint64_t)ground->layout);
    VkDeviceSize tufts_offset = mesh->offset;
    r_vkCmdBindPipeline(cb, graphics, ground->grass_pipeline);
    r_vkCmdBindDescriptorSets(cb, graphics, ground->grass_layout, 0, layout->count, F.sets, 0, NULL);
    d_vkCmdPushConstants(cb, ground->grass_layout, both_shaders, 0, sizeof PC, &PC);
    r_vkCmdBindVertexBuffers(cb, 0, 1, &cur->buf, &tufts_offset);
    r_vkCmdBindIndexBuffer(cb, cur->buf, index_at(cur), VK_INDEX_TYPE_UINT16);
    draw_cells(cb, mesh, vp, eye, detail);

    // Back to the port's own state: it does not bind again what it believes is still bound.
    r_vkCmdBindPipeline(cb, graphics, F.pipeline);
    r_vkCmdBindVertexBuffers(cb, 0, 1, &F.vertex_buffer, &F.vertex_offset);
    if (F.index_buffer) r_vkCmdBindIndexBuffer(cb, F.index_buffer, F.index_offset, F.index_type);
    r_vkCmdBindDescriptorSets(cb, graphics, ground->layout, 0, layout->count, F.sets, 0, NULL);
    return true;
}

// ======================================== the screen stage
#include "post.h"
#include "post.c.inc"

// ======================================== depth on the map's surfaces
// Is this draw the one of a certain mesh of the map? Meshes of one map can have the same number of indices (grass and
// crystals in the Jurassic Frontier, area 3), and the grass would take the other one's texture. So the index halfway is
// compared too: it differs between all such meshes. If the port's indices cannot be read, the number has to do.
static bool draws_indices(uint32_t mesh_index_count, uint32_t mesh_middle_index, uint32_t first_index, uint32_t index_count) {
    if (mesh_index_count != index_count) return false;
    const void *indices = host_ptr(F.index_buffer, F.index_offset);
    if (!indices) return true;
    uint32_t middle = first_index + index_count / 2;
    return mesh_middle_index == (F.index_type == VK_INDEX_TYPE_UINT16 ? ((const uint16_t *)indices)[middle]
                                                                      : ((const uint32_t *)indices)[middle]);
}

#include "stones.c.inc"
#include "paths.c.inc"
#include "heights.c.inc"
#include "relief.c.inc"

static void VKAPI_CALL h_vkDestroyImage(VkDevice dev, VkImage image, const VkAllocationCallbacks *allocator) {
    // The port changes its resolution: what the screen stage has for this picture is of no more use.
    lock_maps();
    for (int i = 0; i < nposts; i++) {
        if (image && (posts[i].colour == image || posts[i].depth == image)) posts[i].dead = true;
    }
    unlock_maps();
    surface_changed(image);
    r_vkDestroyImage(dev, image, allocator);
}

// ======================================== hooks while the port records a frame
// These run thousands of times a frame, so they must stay cheap: add no locks, look-ups or allocations.

// Should the draws that follow write marks for the cel shading? Only into a picture that had the screen stage in the
// last frame too: that stage turns the marks back into what the game expects. Elsewhere (the hunter in the game's
// menus) they would stay in the picture, and the hunter could come out see-through.
static bool marks_wanted(void) {
    if (C.filter != FILTER_CEL || C.cel_target == CEL_EVERYTHING) return false;
    if (!F.target || F.target->depth_index < 0 || F.screen_stage_done) return false;
    return F.last_stage_depth && F.target->view_infos[F.target->depth_index]->image == F.last_stage_depth;
}

// ---- what the port binds is noted, so that it can be put back after the module's own draws
static void VKAPI_CALL h_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipeline pipeline) {
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS && MINE) {
        F.ground = mget(&pipe_info, (uint64_t)pipeline);
        F.relief = NULL;
        if (marks_wanted()) pipeline = twin_or_itself(pipeline);
        if (C.surface_depth > 0 && F.ground && F.target && F.target->depth_index >= 0) {
            pipeline = relief_or_itself(F.ground, pipeline, &F.relief);
        }
        F.pipeline = pipeline;
    }
    r_vkCmdBindPipeline(cb, point, pipeline);
}
static void VKAPI_CALL h_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout,
                                                 uint32_t first, uint32_t count, const VkDescriptorSet *sets,
                                                 uint32_t dynamic_count, const uint32_t *dynamic_offsets) {
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS && MINE) {
        for (uint32_t i = 0; i < count; i++) {
            if (first + i < MAX_SETS) F.sets[first + i] = sets[i];
        }
    }
    r_vkCmdBindDescriptorSets(cb, point, layout, first, count, sets, dynamic_count, dynamic_offsets);
}
static void VKAPI_CALL h_vkCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t count,
                                                const VkBuffer *buffers, const VkDeviceSize *offsets) {
    if (first == 0 && count && MINE) {
        F.vertex_buffer = buffers[0];
        F.vertex_offset = offsets[0];
    }
    r_vkCmdBindVertexBuffers(cb, first, count, buffers, offsets);
}
static void VKAPI_CALL h_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset,
                                              VkIndexType type) {
    if (MINE) {
        F.index_buffer = buffer;
        F.index_offset = offset;
        F.index_type = type;
    }
    r_vkCmdBindIndexBuffer(cb, buffer, offset, type);
}
static void VKAPI_CALL h_vkCmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count,
                                          const VkViewport *viewports) {
    if (first == 0 && count && MINE) {
        F.viewport = viewports[0];
        F.have_viewport = true;
    }
    r_vkCmdSetViewport(cb, first, count, viewports);
}
static void VKAPI_CALL h_vkCmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D *scissors) {
    if (first == 0 && count && MINE) F.scissor = scissors[0];
    r_vkCmdSetScissor(cb, first, count, scissors);
}

// ---- draws
static void VKAPI_CALL h_vkCmdDraw(VkCommandBuffer cb, uint32_t vertices, uint32_t instances, uint32_t first_vertex,
                                   uint32_t first_instance) {
    if (cb == F.command_buffer) {
        F.draws++;
        if (F.relief) bind_heights(cb, F.relief, false);
    }
    r_vkCmdDraw(cb, vertices, instances, first_vertex, first_instance);
}

// Does this draw draw the ground mesh the grass stands on?
static bool draws_mesh(const GrassMesh *mesh, uint32_t first_index, uint32_t index_count) {
    return draws_indices(mesh->index_count, mesh->middle_index, first_index, index_count);
}

// (Debug = 1) Which of the area's grass meshes cannot be drawn, and why: once for each in the log.
static void log_why_no_grass(uint32_t first_index, uint32_t index_count) {
    const PipeInfo *ground = F.ground;
    for (uint32_t i = 0; i < cur->mesh_count; i++) {
        GrassMesh *mesh = &cur->meshes[i];
        if (mesh->reported || !draws_mesh(mesh, first_index, index_count)) continue;
        const char *why = NULL;
        if (!ground) why = "its shader is not known";
        else if (!same_vertices(ground, mesh)) why = "another vertex format";
        else if (!draw_at_origin()) why = "not at the origin";
        if (!why) continue;
        mesh->reported = 1;
        LOG("%s, %u indices, %u tufts: %s (%u / %u)\n", cur->name, index_count, mesh->tuft_count, why, mesh->stride,
            ground ? ground->stride : 0);
    }
}

// Draws the grass of the ground mesh that was just drawn, if it has any.
static void draw_grass_on_mesh(VkCommandBuffer cb, PipeInfo *ground, uint32_t first_index, uint32_t index_count) {
    for (uint32_t i = 0; i < cur->mesh_count; i++) {
        GrassMesh *mesh = &cur->meshes[i];
        if (mesh->last_pass == F.pass || !draws_mesh(mesh, first_index, index_count)) continue;
        if (!same_vertices(ground, mesh) || !draw_at_origin()) continue;
        bool shown = is_shown(mesh), ready = can_draw_grass(ground);
        if (!ready) mesh->waiting = true;
        if (ground->attachment_count) mesh->in_picture = true;
        if (shown && ready && draw_grass(cb, ground, mesh)) mesh->last_pass = F.pass;
        return;
    }
}

static void VKAPI_CALL h_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t index_count, uint32_t instances,
                                          uint32_t first_index, int32_t vertex_offset, uint32_t first_instance) {
    if (cb == F.command_buffer && F.relief) {
        bind_heights(cb, F.relief, F.relief->doubtful && is_earth_layer(first_index, index_count));
    }
    r_vkCmdDrawIndexed(cb, index_count, instances, first_index, vertex_offset, first_instance);
    if (cb != F.command_buffer) return;
    F.draws++;
    if (C.debug && cur && F.target && F.target->count > 1) log_why_no_grass(first_index, index_count);

    PipeInfo *ground = F.ground;
    if (!ground || !F.target || F.target->depth_index < 0) return;
    VkImage depth = F.target->view_infos[F.target->depth_index]->image;
    bool scene = F.target->count > 1 && ground->attachment_count;
    if (!scene && depth != F.last_scene_depth) return;  // (a depth-only pass that is not the scene's: the shadow map)
    if (scene) {
        F.scene_pipeline = ground;
        if (!F.have_vp && screen_stage_wanted()) {
            const float *vp = draw_vp();
            if (vp) {
                memcpy(F.vp, vp, sizeof F.vp);
                F.have_vp = true;
            }
        }
    }
    if (C.grass && cur) draw_grass_on_mesh(cb, ground, first_index, index_count);
}

// ---- passes
static void VKAPI_CALL h_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *info,
                                              VkSubpassContents contents) {
    FbInfo *target = mget(&fb_info, (uint64_t)info->framebuffer);
#ifndef VISUALS_BENCH
    // The first pass with depth in a new command buffer: the game's next frame starts.
    if (target && target->depth_index >= 0 && cb != F.command_buffer) {
        F.command_buffer = cb;
        F.thread = this_thread();
        F.thread_known = true;
        new_frame();
    }
#else
    F.command_buffer = cb;  // (VISUALS_BENCH: a test program that plays the port; it starts its frames with vkQueuePresentKHR)
#endif
    if (cb == F.command_buffer) {
        // The 3D scene is the last pass with a picture and depth. What follows has no depth of its own (particles,
        // bloom).
        bool scene_is_finished = F.scene && (!target || target->depth_index < 0);
        if (scene_is_finished && !F.screen_stage_done) {
            F.screen_stage_done = true;
            post(cb, F.scene);
        }
        if (C.surface_depth > 0) heights_step(cb);
        F.target = target;
        F.draws = 0;
        F.pass++;
    }
    r_vkCmdBeginRenderPass(cb, info, contents);
}
static void VKAPI_CALL h_vkCmdEndRenderPass(VkCommandBuffer cb) {
    r_vkCmdEndRenderPass(cb);
    if (cb != F.command_buffer) return;
    // Was this the scene? A pass with picture and depth, some draws, and not much smaller than the last one that was.
    FbInfo *target = F.target;
    if (!F.screen_stage_done && target && target->count > 1 && target->depth_index >= 0 && F.draws >= 16) {
        uint64_t pixels = (uint64_t)target->width * target->height;
        uint64_t scene_pixels = (uint64_t)F.scene_width * F.scene_height;
        if (pixels > scene_pixels / 2) {
            F.scene_depth = target->view_infos[target->depth_index]->image;
            F.scene_width = target->width;
            F.scene_height = target->height;
            F.scene = target;
        }
    }
    F.target = NULL;
}

// ---- once a frame
static void new_frame(void) {
    static double start;
    if (!start) start = seconds_now();
    F.time = seconds_now() - start;

    F.last_scene_depth = F.scene_depth;
    F.last_stage_depth = F.stage_depth;
    F.stage_depth = VK_NULL_HANDLE;
    F.scene_width = 0;
    F.scene_height = 0;
    F.scene = NULL;
    F.screen_stage_done = false;
    F.have_vp = false;

    check_filter_key();
    static double last_ini_look;
    if (F.time > last_ini_look + .3) {
        last_ini_look = F.time;
        sync_ini();
    }
    if (dev_ready()) area_pick();
    if (C.surface_depth > 0 && atomic_load(&heights.state) == READY) pick_paths();
    if (C.debug && F.frame % 300 == 0) {
        LOG("frame %llu: %u tufts, camera %.0f %.0f %.0f\n", (unsigned long long)F.frame, F.tufts,
            F.cam[0], F.cam[1], F.cam[2]);
        if (C.surface_depth > 0) log_depth();
    }
    F.tufts = 0;
    if (C.grass && cur) find_bodies();
    F.frame++;
}
static VkResult VKAPI_CALL h_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info) {
#ifdef VISUALS_BENCH
    new_frame();
#endif
    return r_vkQueuePresentKHR(queue, info);
}

// ======================================== start: putting the hooks in place
#include "menu.c.inc"

MHGU_ENGINE_MODULE_EXPORT const uint32_t mhgu_engine_module_api = MHGU_ENGINE_MODULE_API;

// The port calls this once, before its renderer exists. false: the module cannot run and has changed nothing.
MHGU_ENGINE_MODULE_EXPORT bool mhgu_engine_module_entry(const MhguHost *host, MhguEngineModule *out) {
    H = host;
    snprintf(mod_dir, sizeof mod_dir, "%s", host->module_dir);

    g_vk = port_export("g_vk");
    p_spirv_ex = port_export("vk_glsl_to_spirv_stage_ex");
    p_compile = port_export("vk_compile_glsl");
    void *glsl_to_spirv = port_export("vk_glsl_to_spirv");
    p_gdpa = vulkan_function("vkGetDeviceProcAddr");
    p_memprops = vulkan_function("vkGetPhysicalDeviceMemoryProperties");
    p_fmtprops = vulkan_function("vkGetPhysicalDeviceFormatProperties");
    if (!g_vk || !p_spirv_ex || !p_compile || !glsl_to_spirv || !p_gdpa || !p_memprops || !p_fmtprops) {
        LOG("this build of the port (%s) is not known: not loaded\n", host->port_version);
        return false;
    }

#define X(name) \
    if (!hook_import(#name, (void *)h_##name, (void **)&r_##name)) { \
        LOG("the port does not import " #name ": not loaded\n"); \
        undo_imports(); \
        return false; \
    }
    HOOKS(X)
#undef X
    uint32_t test = 0, copy = 0;  // (some sandboxes forbid it; nothing works without)
    if (!read_memory(&copy, &test, sizeof test)) {
        LOG("the system does not let the module read the game's memory: not loaded\n");
        undo_imports();
        return false;
    }
    if (!redirect(glsl_to_spirv, (void *)my_glsl_to_spirv)) {
        undo_imports();
        return false;
    }
    snprintf(ini_path, sizeof ini_path, "%s/visuals.ini", mod_dir);
    C = defaults;
    read_ini();
    keys_start();
    menu_start();
    out->name = "Visuals (grass, depth, contact shadows, filters)";
    LOG("loaded\n");
    return true;
}
