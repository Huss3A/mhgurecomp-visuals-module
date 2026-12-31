// menu.c.inc: the module's own section in the Forge menu (Insert > Plugin UI > Visuals). Included by visuals.c.
//
// The port draws that menu with Dear ImGui and has no way for a module to add to it. So the module hooks the port's
// forge_imgui_run, which draws the plugins' sections, and draws its own right after them, with the port's own ImGui.
// Those functions are not exported; they are found by name in the exe's symbol table. When one is missing (another
// build of the port), there is no menu section and everything else works as before, from visuals.ini.
//
// The menu changes the settings (C) directly. The file is written half a second after the last change.

// ------------------------------------------------------------------ what the menu shows
enum { ANY_FILTER = 0xFF, WITH_CEL = 1 << 1, WITH_LINES = 1 << 1 | 1 << 2 | 1 << 3 };
typedef enum { ITEM_SECTION, ITEM_SWITCH, ITEM_CHOICE, ITEM_WHOLE, ITEM_SLIDER, ITEM_HERE, ITEM_IGNORED } ItemKind;
typedef struct {
    ItemKind kind;
    const char *label;
    void *value;          // int for switches, choices and whole numbers, float for sliders
    float low, high;
    const char *format;   // how a slider shows its number; for a choice: its entries, each ended by \0
    const char *help;     // shown when the mouse rests on it
    int filters;          // shown only with these filters (a bit for each)
} MenuItem;

static const MenuItem menu_items[] = {
    {ITEM_SECTION, "Filter", NULL, 0, 0, NULL, NULL, ANY_FILTER},
    {ITEM_CHOICE, "Filter", &C.filter, 0, 0, "Off\0Cel shading\0Painting\0Ink\0Vivid\0Film\0Old photograph\0Night\0",
     "The filter key takes the next one", ANY_FILTER},
    {ITEM_CHOICE, "Cel shade", &C.cel_target, 0, 0,
     "Everything\0Everything, no lines on plants\0Only hunters and monsters\0",
     "Hunters and monsters: everything that moves with bones, so also Palicoes and small monsters", WITH_CEL},
    {ITEM_SLIDER, "Line thickness", &C.outline, 0, 4, "%.2f", "0 = no lines", WITH_LINES},
    {ITEM_SWITCH, "Lines get thinner with distance", &C.outline_scales, 0, 0, NULL,
     "Off: the same width at any distance", WITH_CEL},
    {ITEM_SLIDER, "Steps of light", &C.bands, 2, 6, "%.0f",
     "Fewer look more like a cartoon. Near the camera it only shows with Texture detail below 1", WITH_CEL},
    {ITEM_SLIDER, "Texture detail", &C.texture_detail, 0, 1, "%.2f", "1 keeps all of it, 0 paints it flat", WITH_CEL},
    {ITEM_SLIDER, "Detail far away", &C.far_detail, 0, 1, "%.2f",
     "1 keeps distant textures as sharp as near ones, 0 paints them over", WITH_CEL},

    {ITEM_SECTION, "Grass", NULL, 0, 0, NULL, NULL, ANY_FILTER},
    {ITEM_SWITCH, "Grass on", &C.grass, 0, 0, NULL, NULL, ANY_FILTER},
    {ITEM_HERE, "Ignore grass for this area", NULL, 0, 0, NULL,
     "No grass where you are now, by day or by night. Click again to bring it back", ANY_FILTER},
    {ITEM_IGNORED, "Areas without grass (untick one to bring its grass back):", NULL, 0, 0, NULL, NULL, ANY_FILTER},
    {ITEM_SLIDER, "Blade height", &C.height, 5, 100, "%.0f", "100 = 1 metre", ANY_FILTER},
    {ITEM_SLIDER, "Blade width", &C.width, 0.5f, 10, "%.1f", NULL, ANY_FILTER},
    {ITEM_WHOLE, "Blades in a tuft", &C.blades, 1, MAXBLADE, "%d", "More blades cost FPS", ANY_FILTER},
    {ITEM_SLIDER, "Density", &C.density, 0.2f, 1, "%.2f", "Denser grass costs FPS", ANY_FILTER},
    {ITEM_SLIDER, "Distance", &C.distance, 1000, 15000, "%.0f",
     "How far away grass is drawn. Farther costs FPS", ANY_FILTER},
    {ITEM_SLIDER, "Distant detail", &C.detail, 0.25f, 3, "%.2f",
     "Higher keeps distant blades finer and costs FPS", ANY_FILTER},
    {ITEM_SLIDER, "Wind", &C.wind, 0, 3, "%.2f", "0 = still", ANY_FILTER},
    {ITEM_SLIDER, "Wind direction", &C.wind_direction, 0, 360, "%.0f", "Degrees", ANY_FILTER},
    {ITEM_SLIDER, "Brightness at the root", &C.root_brightness, 0, 2, "%.2f", NULL, ANY_FILTER},
    {ITEM_SLIDER, "Brightness at the tip", &C.tip_brightness, 0, 2, "%.2f", NULL, ANY_FILTER},
    {ITEM_SLIDER, "Red", &C.tint[0], 0, 1.99f, "%.2f", "Colour of the grass: 1 = as the ground under it", ANY_FILTER},
    {ITEM_SLIDER, "Green", &C.tint[1], 0, 1.99f, "%.2f", NULL, ANY_FILTER},
    {ITEM_SLIDER, "Blue", &C.tint[2], 0, 1.99f, "%.2f", NULL, ANY_FILTER},

    {ITEM_SECTION, "Colours of the whole picture", NULL, 0, 0, NULL, NULL, ANY_FILTER},
    {ITEM_SLIDER, "Saturation", &C.saturation, 0, 2, "%.2f", NULL, ANY_FILTER},
    {ITEM_SLIDER, "Contrast", &C.contrast, 0.5f, 1.5f, "%.2f", NULL, ANY_FILTER},
    {ITEM_SLIDER, "Warmth", &C.warmth, -1, 1, "%.2f", "Below 0 is colder", ANY_FILTER},
    {ITEM_SLIDER, "Dark corners", &C.vignette, 0, 1, "%.2f", NULL, ANY_FILTER},
    {ITEM_SLIDER, "Sharpen", &C.sharpen, 0, 1, "%.2f", "Works with the filter off", 1 << 0},

    {ITEM_SECTION, "Other", NULL, 0, 0, NULL, NULL, ANY_FILTER},
    {ITEM_SWITCH, "Write details to log.txt", &C.debug, 0, 0, NULL, "Only for finding faults", ANY_FILTER},
};
#define MENU_ITEMS ((int)(sizeof menu_items / sizeof *menu_items))

// ------------------------------------------------------------------ the port's ImGui
typedef struct { float x, y; } ImVec2;
static struct {
    bool (*CollapsingHeader)(const char *label, int flags);
    void (*SeparatorText)(const char *label);
    void (*TextWrapped)(const char *format, ...);
    bool (*Checkbox)(const char *label, bool *value);
    bool (*Combo)(const char *label, int *value, const char *entries, int max_height);
    bool (*SliderFloat)(const char *label, float *value, float low, float high, const char *format, int flags);
    bool (*SliderInt)(const char *label, int *value, int low, int high, const char *format, int flags);
    bool (*Button)(const char *label, const ImVec2 *size);
    void (*SetItemTooltip)(const char *format, ...);
    void (*PushID)(const char *id);
    void (*PopID)(void);
} ImGui;
static const struct { void *function; const char *symbol; } imgui_symbols[] = {
    {&ImGui.CollapsingHeader, "_ZN5ImGui16CollapsingHeaderEPKci"},
    {&ImGui.SeparatorText, "_ZN5ImGui13SeparatorTextEPKc"},
    {&ImGui.TextWrapped, "_ZN5ImGui11TextWrappedEPKcz"},
    {&ImGui.Checkbox, "_ZN5ImGui8CheckboxEPKcPb"},
    {&ImGui.Combo, "_ZN5ImGui5ComboEPKcPiS1_i"},
    {&ImGui.SliderFloat, "_ZN5ImGui11SliderFloatEPKcPfffS1_i"},
    {&ImGui.SliderInt, "_ZN5ImGui9SliderIntEPKcPiiiS1_i"},
    {&ImGui.Button, "_ZN5ImGui6ButtonEPKcRK6ImVec2"},
    {&ImGui.SetItemTooltip, "_ZN5ImGui14SetItemTooltipEPKcz"},
    {&ImGui.PushID, "_ZN5ImGui6PushIDEPKc"},
    {&ImGui.PopID, "_ZN5ImGui5PopIDEv"},
};
#define IMGUI_SYMBOLS ((int)(sizeof imgui_symbols / sizeof *imgui_symbols))
#define SLIDER_STAYS_IN_RANGE (1 << 9 | 1 << 10)  // ImGuiSliderFlags_AlwaysClamp: also for typed numbers (Ctrl + click)

// ------------------------------------------------------------------ drawing
static bool menu_switch(const MenuItem *item) {
    int *setting = item->value;
    bool on = *setting != 0;
    if (!ImGui.Checkbox(item->label, &on)) return false;
    *setting = on;
    return true;
}
// The game's name of a hunting map, in the game's language. NULL: not loaded.
static const char *map_name(unsigned map) {
    enum { ENTRY_OF_MAP = 0x1634F74, TEXTS = 0x1899220, QUEST_TEXTS = 2, MAPS = 28 };
    static char names[MAPS][48];
    if (map >= MAPS) return NULL;
    char *name = names[map];
    if (name[0]) return name;
    uint32_t entry = read_game_u32(MAIN_BASE + ENTRY_OF_MAP + map * 4);
    uint32_t files = read_game_u32(read_game_u32(read_game_u32(read_game_u32(MAIN_BASE + TEXTS) + 0x5C)));
    uint32_t file = read_game_u32(files + QUEST_TEXTS * 4);
    if (!file || entry >= read_game_u32(file + 0x88)) return NULL;
    uint32_t text = read_game_u32(read_game_u32(file + 0x98) + entry * 4);
    size_t length = 0;
    while (length + 1 < sizeof names[0] && read_game(text + (uint32_t)length, name + length, 1) && name[length]) length++;
    name[length] = 0;
    return length ? name : NULL;
}
static void place_name(const char *place, char *out, size_t size) {
    static const char *const villages[] = {"Hub", "Bherna", "Kokoto", "Pokke", "Yukumo", "Palico Ranch", "Soaratorium",
                                           "Hunters' Pub"};
    unsigned map = 0, area = 0;
    if (sscanf(place, "v%2u", &map) == 1 && map < sizeof villages / sizeof *villages) {
        snprintf(out, size, "%s", villages[map]);
    } else if (sscanf(place, "m%2ua%2u", &map, &area) == 2) {
        char number[16], where[16];
        snprintf(number, sizeof number, "Map %u", map);
        snprintf(where, sizeof where, area ? "area %u" : "camp", area);
        const char *name = map_name(map);
        snprintf(out, size, "%s, %s", name ? name : number, where);
    } else {
        snprintf(out, size, "%s", place);
    }
}
static bool menu_here(const MenuItem *item) {
    char place[PLACE_SIZE], name[80];
    memcpy(place, here, sizeof place);
    if (!place[0]) return false;
    place_name(place, name, sizeof name);
    ImGui.TextWrapped("You are here: %s%s", name, nothing_grows_here ? " (no green ground, so no grass)" : "");
    bool ignore = ignored_index(place) >= 0;
    bool changed = ImGui.Checkbox(item->label, &ignore);
    if (changed) set_ignored(place, ignore);
    return changed;
}
static bool menu_ignored(const MenuItem *item) {
    if (ignored_count) ImGui.TextWrapped("%s", item->label);
    for (int i = 0; i < ignored_count; i++) {
        char name[80], label[96];
        bool ignore = true;
        place_name(ignored[i], name, sizeof name);
        snprintf(label, sizeof label, "%.79s##%.7s", name, ignored[i]);  // (ImGui does not show what follows ##)
        if (!ImGui.Checkbox(label, &ignore)) continue;
        set_ignored(ignored[i], false);
        return true;
    }
    return false;
}
static bool menu_item(const MenuItem *item) {  // true: the player changed it
    bool changed = false;
    switch (item->kind) {
    case ITEM_SECTION: ImGui.SeparatorText(item->label); return false;
    case ITEM_SWITCH: changed = menu_switch(item); break;
    case ITEM_CHOICE: changed = ImGui.Combo(item->label, item->value, item->format, -1); break;
    case ITEM_WHOLE:
        changed = ImGui.SliderInt(item->label, item->value, (int)item->low, (int)item->high, item->format,
                                  SLIDER_STAYS_IN_RANGE);
        break;
    case ITEM_HERE:
        if (!here[0]) return false;
        changed = menu_here(item);
        break;
    case ITEM_IGNORED: changed = menu_ignored(item); break;
    case ITEM_SLIDER:
        changed = ImGui.SliderFloat(item->label, item->value, item->low, item->high, item->format,
                                    SLIDER_STAYS_IN_RANGE);
        break;
    }
    if (item->help) ImGui.SetItemTooltip("%s", item->help);
    return changed;
}
// The filter key as a choice: none, F1 to F12.
static bool menu_filter_key(void) {
    static const char entries[] = "None\0F1\0F2\0F3\0F4\0F5\0F6\0F7\0F8\0F9\0F10\0F11\0F12\0";
    int choice = C.filter_key >= KEY_F1 && C.filter_key <= KEY_F12 ? C.filter_key - KEY_F1 + 1 : 0;
    if (!ImGui.Combo("Key for the next filter", &choice, entries, -1)) return false;
    C.filter_key = choice ? KEY_F1 + choice - 1 : 0;
    return true;
}
static void menu_draw(void) {
    if (!ImGui.CollapsingHeader("Visuals (grass, filters)", 0)) return;
    ImGui.PushID("visuals module");  // (plugins may use the same labels)
    ImGui.TextWrapped("Changes show at once and are saved.");
    bool changed = false;
    for (int i = 0; i < MENU_ITEMS; i++)
        if (menu_items[i].filters >> C.filter & 1) changed |= menu_item(&menu_items[i]);
    changed |= menu_filter_key();
    if (ImGui.Button("Reset everything to the defaults", &(ImVec2){0, 0})) {
        C = defaults;
        changed = true;
    }
    ImGui.SetItemTooltip("The list of areas without grass stays as it is");
    if (changed) settings_changed();
    ImGui.PopID();
}

// ------------------------------------------------------------------ hooking forge_imgui_run
enum { FORGE_IMGUI_RENDER = 1 };  // runtime/forge.h: the call that draws the sections under "Plugin UI"
static void (*port_imgui_run)(void *cpu, int which);
static void my_imgui_run(void *cpu, int which) {
    port_imgui_run(cpu, which);
    if (which == FORGE_IMGUI_RENDER) menu_draw();
}

static void menu_start(void) {
    void *run = port_export("forge_imgui_run");
    bool found = run && symbols_open();
    if (found) {
        for (int i = 0; i < IMGUI_SYMBOLS; i++) {
            void *address = symbol_address(imgui_symbols[i].symbol);
            if (!address) LOG("menu: this build of the port has no %s\n", imgui_symbols[i].symbol);
            found &= address != NULL;
            *(void **)imgui_symbols[i].function = address;
        }
        symbols_close();
    }
    if (found) port_imgui_run = hook_function(run, (void *)my_imgui_run);
    if (port_imgui_run) LOG("menu: Forge menu > Plugin UI > Visuals\n");
    else LOG("menu: not possible with this build of the port. Use visuals.ini\n");
}
