// menu.c.inc: the module's own section in the Forge menu (Insert > Plugin UI > Visuals). Included by visuals.c.
//
// The port draws that menu with Dear ImGui and has no way for a module to add to it. So the module hooks the port's
// forge_imgui_run, which draws the plugins' sections, and draws its own right after them, with the port's own ImGui.
// Those functions are not exported; they are found by name in the exe's symbol table. When one is missing (another
// build of the port), there is no menu section and everything else works as before, from visuals.ini.
//
// The menu changes the settings (C) directly. The file is written half a second after the last change.

// ------------------------------------------------------------------ what the menu shows
// Sections that fold, each with its state in the title. What only matters with a feature on is shown only then.
enum { WITH_CEL = 1 << 1, WITH_LINES = 1 << 1 | 1 << 2 | 1 << 3, NO_FILTER = 1 << 0 };
typedef enum {
    ITEM_SECTION, ITEM_GROUP, ITEM_SWITCH, ITEM_CHOICE, ITEM_WHOLE, ITEM_SLIDER,
    ITEM_FILTER_KEY, ITEM_HERE, ITEM_IGNORED, ITEM_LOOKS, ITEM_RESET,
} ItemKind;
typedef enum { ALWAYS, DEPTH_ON, SHADOWS_ON, GRASS_ON } Condition;
typedef struct {
    ItemKind kind;
    const char *label;
    void *value;          // int for switches, choices and whole numbers, float for sliders
    float low, high;
    const char *format;   // how a slider shows its number; for a choice: its entries, each ended by \0
    const char *help;     // shown when the mouse rests on it
    Condition condition;  // shown only then,
    int filters;          // and only with these filters (a bit for each; 0: with any)
} MenuItem;

static const MenuItem menu_items[] = {
    {ITEM_SECTION, "Filter", &C.filter, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_CHOICE, "Filter", &C.filter, 0, 0, "Off\0Cel shading\0Painting\0Ink\0Vivid\0Film\0Old photograph\0Night\0",
     NULL, ALWAYS, 0},
    {ITEM_FILTER_KEY, "Key for the next filter", NULL, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_CHOICE, "Cel shade", &C.cel_target, 0, 0,
     "Everything\0Everything, no lines on plants\0Only hunters and monsters\0",
     "Hunters and monsters: everything that moves with bones, so also Palicoes and small monsters", ALWAYS, WITH_CEL},
    {ITEM_SLIDER, "Line thickness", &C.outline, 0, 4, "%.2f", "0 = no lines", ALWAYS, WITH_LINES},
    {ITEM_SWITCH, "Lines get thinner with distance", &C.outline_scales, 0, 0, NULL,
     "Off: the same width at any distance", ALWAYS, WITH_CEL},
    {ITEM_SLIDER, "Steps of light", &C.bands, 2, 6, "%.0f",
     "Fewer look more like a cartoon. Near the camera it only shows with Texture detail below 1", ALWAYS, WITH_CEL},
    {ITEM_SLIDER, "Texture detail", &C.texture_detail, 0, 1, "%.2f", "1 keeps all of it, 0 paints it flat", ALWAYS,
     WITH_CEL},
    {ITEM_SLIDER, "Detail far away", &C.far_detail, 0, 1, "%.2f",
     "1 keeps distant textures as sharp as near ones, 0 paints them over", ALWAYS, WITH_CEL},

    {ITEM_SECTION, "Colours", NULL, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_SLIDER, "Saturation", &C.saturation, 0, 2, "%.2f", NULL, ALWAYS, 0},
    {ITEM_SLIDER, "Contrast", &C.contrast, 0.5f, 1.5f, "%.2f", NULL, ALWAYS, 0},
    {ITEM_SLIDER, "Warmth", &C.warmth, -1, 1, "%.2f", "Below 0 is colder", ALWAYS, 0},
    {ITEM_SLIDER, "Dark corners", &C.vignette, 0, 1, "%.2f", NULL, ALWAYS, 0},
    {ITEM_SLIDER, "Sharpen", &C.sharpen, 0, 1, "%.2f", "Works with the filter off", ALWAYS, NO_FILTER},

    {ITEM_SECTION, "Ground and rocks", &C.surface_depth, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_SLIDER, "Depth", &C.surface_depth, 0, 2, "%.2f",
     "How far rocks stand out. 0 = off, 1 = as meant. A change shows after half a second", ALWAYS, 0},
    {ITEM_SLIDER, "Flatten rocks on paths", &C.path_wear, 0, 1, "%.2f",
     "On dirt paths people have trodden the rocks in. 0 = not at all, 1 = flat in the middle", DEPTH_ON, 0},
    {ITEM_SLIDER, "Distance from the path", &C.path_reach, 0, MAX_PATH_REACH, "%.0f",
     "So far beside a path rocks have their full height again. 100 = 1 metre", DEPTH_ON, 0},

    {ITEM_SECTION, "Contact shadows", &C.ao, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_SWITCH, "Contact shadows on", &C.ao, 0, 0, NULL, "Soft shade in corners and where things touch", ALWAYS, 0},
    {ITEM_SLIDER, "Strength", &C.ao_strength, 0, 2, "%.2f", NULL, SHADOWS_ON, 0},
    {ITEM_SLIDER, "Reach", &C.ao_radius, 10, 200, "%.0f", "100 = 1 metre", SHADOWS_ON, 0},

    {ITEM_SECTION, "Grass", &C.grass, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_SWITCH, "Grass on", &C.grass, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_HERE, "No grass in this area", NULL, 0, 0, NULL,
     "No grass where you are now, by day or by night. Click again to bring it back", GRASS_ON, 0},
    {ITEM_GROUP, "Blades", NULL, 0, 0, NULL, NULL, GRASS_ON, 0},
    {ITEM_SLIDER, "Height", &C.height, 5, 100, "%.0f", "100 = 1 metre", GRASS_ON, 0},
    {ITEM_SLIDER, "Width", &C.width, 0.5f, 10, "%.1f", NULL, GRASS_ON, 0},
    {ITEM_WHOLE, "Blades in a tuft", &C.blades, 1, MAXBLADE, "%d", "More blades cost FPS", GRASS_ON, 0},
    {ITEM_GROUP, "Amount (more costs FPS)", NULL, 0, 0, NULL, NULL, GRASS_ON, 0},
    {ITEM_SLIDER, "Density", &C.density, 0.2f, 1, "%.2f", NULL, GRASS_ON, 0},
    {ITEM_SLIDER, "View distance", &C.distance, 1000, 15000, "%.0f", "How far away grass is drawn. 100 = 1 metre", GRASS_ON, 0},
    {ITEM_SLIDER, "Distant detail", &C.detail, 0.25f, 3, "%.2f", "Higher keeps distant blades finer", GRASS_ON, 0},
    {ITEM_GROUP, "Wind", NULL, 0, 0, NULL, NULL, GRASS_ON, 0},
    {ITEM_SLIDER, "Wind strength", &C.wind, 0, 3, "%.2f", "0 = still", GRASS_ON, 0},
    {ITEM_SLIDER, "Wind direction", &C.wind_direction, 0, 360, "%.0f", "Degrees", GRASS_ON, 0},
    {ITEM_GROUP, "Colour", NULL, 0, 0, NULL, NULL, GRASS_ON, 0},
    {ITEM_SLIDER, "Brightness at the root", &C.root_brightness, 0, 2, "%.2f", NULL, GRASS_ON, 0},
    {ITEM_SLIDER, "Brightness at the tip", &C.tip_brightness, 0, 2, "%.2f", NULL, GRASS_ON, 0},
    {ITEM_SLIDER, "Red", &C.tint[0], 0, 1.99f, "%.2f", "1 = as the ground under it", GRASS_ON, 0},
    {ITEM_SLIDER, "Green", &C.tint[1], 0, 1.99f, "%.2f", "1 = as the ground under it", GRASS_ON, 0},
    {ITEM_SLIDER, "Blue", &C.tint[2], 0, 1.99f, "%.2f", "1 = as the ground under it", GRASS_ON, 0},
    {ITEM_IGNORED, "Areas without grass", NULL, 0, 0, NULL, NULL, GRASS_ON, 0},

    {ITEM_SECTION, "Share and reset", NULL, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_LOOKS, "Share your look", NULL, 0, 0, NULL, NULL, ALWAYS, 0},
    {ITEM_RESET, "Reset everything to the defaults", NULL, 0, 0, NULL, "The list of areas without grass stays as it is",
     ALWAYS, 0},
    {ITEM_SWITCH, "Write details to log.txt", &C.debug, 0, 0, NULL, "Only for finding faults", ALWAYS, 0},
};
#define MENU_ITEMS ((int)(sizeof menu_items / sizeof *menu_items))

// Keeps a setting from somebody else's look inside what the menu allows.
static float in_menu_range(const void *setting, float value) {
    for (int i = 0; i < MENU_ITEMS; i++) {
        const MenuItem *item = &menu_items[i];
        if (item->value != setting) continue;
        if (item->kind == ITEM_SWITCH) return value != 0;
        if (item->kind == ITEM_SLIDER || item->kind == ITEM_WHOLE) return fminf(fmaxf(value, item->low), item->high);
    }
    return fminf(fmaxf(value, -1000), 1000);  // (a choice: keep_in_range knows how many there are)
}

// ------------------------------------------------------------------ the port's ImGui, and the clipboard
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
static struct {  // SDL's. (ImGui's own clipboard does not reach other programs on Linux.) NULL: no buttons for looks
    char *(*get)(void);
    bool (*set)(const char *text);
    void (*free)(void *text);
    void (*same_line)(float x, float gap);  // ImGui's
} clipboard;
static const struct { void *function; const char *symbol; } clipboard_symbols[] = {
    {&clipboard.get, "SDL_GetClipboardText"},
    {&clipboard.set, "SDL_SetClipboardText"},
    {&clipboard.free, "SDL_free"},
    {&clipboard.same_line, "_ZN5ImGui8SameLineEff"},
};
#define CLIPBOARD_SYMBOLS ((int)(sizeof clipboard_symbols / sizeof *clipboard_symbols))
static struct {  // NULL: this build of the port has none, and the sections are not set in
    void (*in)(float width);
    void (*out)(float width);
} menu_indent;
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
    if (ignored_count) {
        ImGui.SeparatorText(item->label);
        ImGui.TextWrapped("Untick one to bring its grass back:");
    }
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
// The filter key as a choice: none, F1 to F12.
static bool menu_filter_key(const MenuItem *item) {
    static const char entries[] = "None\0F1\0F2\0F3\0F4\0F5\0F6\0F7\0F8\0F9\0F10\0F11\0F12\0";
    int choice = C.filter_key >= KEY_F1 && C.filter_key <= KEY_F12 ? C.filter_key - KEY_F1 + 1 : 0;
    if (!ImGui.Combo(item->label, &choice, entries, -1)) return false;
    C.filter_key = choice ? KEY_F1 + choice - 1 : 0;
    return true;
}
// Copying and pasting a look (visuals.c, "looks").
static bool menu_looks(void) {
    static char message[160];
    static Settings before;  // the settings before the last paste
    static bool can_undo;
    static const ImVec2 fit = {0, 0};
    if (!clipboard.get) return false;
    bool all = ImGui.Button("Copy my look", &fit);
    ImGui.SetItemTooltip("Puts your settings on the clipboard as one line of text, for a chat or a friend");
    clipboard.same_line(0, -1);
    bool no_grass = ImGui.Button("Copy without the grass", &fit);
    ImGui.SetItemTooltip("Only the filter and the colours. Who pastes it keeps their own grass");
    clipboard.same_line(0, -1);
    bool paste = ImGui.Button("Paste a look", &fit);
    ImGui.SetItemTooltip("Copy somebody's line first. The filter key and the areas without grass stay as they are");
    if (all || no_grass) {
        char look[LOOK_SIZE];
        write_look(look, all);
        snprintf(message, sizeof message, "%s", clipboard.set(look) ? "Copied: paste it wherever you like"
                                                                    : "The clipboard cannot be used");
    }
    if (paste) {
        Settings now = C;
        char *text = clipboard.get();
        int unknown = 0, count = text ? apply_look(text, &unknown) : 0;
        if (text) clipboard.free(text);
        if (count) {
            before = now;
            can_undo = true;
            snprintf(message, sizeof message, unknown ? "Applied. %d of its settings are not in this version" : "Applied",
                     unknown);
        } else {
            snprintf(message, sizeof message, "There is no look on the clipboard. It starts with " LOOK_MARK);
        }
        paste = count > 0;
    }
    bool undo = can_undo && ImGui.Button("Undo the last paste", &fit);
    if (undo) {
        C = before;
        can_undo = false;
        snprintf(message, sizeof message, "Your own settings are back");
    }
    if (message[0]) ImGui.TextWrapped("%s", message);
    return paste || undo;
}
static bool menu_item(const MenuItem *item) {  // true: the player changed it
    bool changed = false;
    switch (item->kind) {
    case ITEM_SECTION: return false;  // (menu_draw)
    case ITEM_GROUP: ImGui.SeparatorText(item->label); return false;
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
    case ITEM_FILTER_KEY: changed = menu_filter_key(item); break;
    case ITEM_LOOKS: changed = menu_looks(); break;
    case ITEM_RESET:
        changed = ImGui.Button(item->label, &(ImVec2){0, 0});
        if (changed) C = defaults;
        break;
    case ITEM_SLIDER:
        changed = ImGui.SliderFloat(item->label, item->value, item->low, item->high, item->format,
                                    SLIDER_STAYS_IN_RANGE);
        break;
    }
    if (item->help) ImGui.SetItemTooltip("%s", item->help);
    return changed;
}
static bool is_wanted(const MenuItem *item) {
    if (item->filters && !(item->filters >> C.filter & 1)) return false;
    switch (item->condition) {
    case ALWAYS: break;
    case DEPTH_ON: return C.surface_depth > 0;
    case SHADOWS_ON: return C.ao != 0;
    case GRASS_ON: return C.grass != 0;
    }
    return true;
}
// A section's title says what is on, so that a folded menu shows it too. true: it is unfolded.
static bool menu_section(const MenuItem *item) {
    char title[96];
    const char *state = NULL;
    if (item->value == &C.filter) state = filter_name[C.filter];
    else if (item->value == &C.surface_depth) state = C.surface_depth > 0 ? "on" : "off";
    else if (item->value) state = *(const int *)item->value ? "on" : "off";
    // (ImGui knows the section by what follows ###, whatever its title says. Not by its label alone: since ImGui 1.92.6
    // "###Filter" is the same ID as the choice "Filter" inside it, and two of one ID make ImGui show an error.)
    snprintf(title, sizeof title, "%s%s%s###section %s", item->label, state ? ": " : "", state ? state : "", item->label);
    return ImGui.CollapsingHeader(title, 0);
}
static void menu_draw(void) {
    if (!ImGui.CollapsingHeader("Visuals (grass, depth, contact shadows, filters)", 0)) return;
    ImGui.PushID("visuals module");  // (plugins may use the same labels)
    if (menu_indent.in) menu_indent.in(0);
    bool changed = false, unfolded = false;
    for (int i = 0; i < MENU_ITEMS; i++) {
        const MenuItem *item = &menu_items[i];
        if (item->kind == ITEM_SECTION) unfolded = menu_section(item);
        else if (unfolded && is_wanted(item)) changed |= menu_item(item);
    }
    if (menu_indent.out) menu_indent.out(0);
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
        *(void **)&menu_indent.in = symbol_address("_ZN5ImGui6IndentEf");
        *(void **)&menu_indent.out = symbol_address("_ZN5ImGui8UnindentEf");
        if (!menu_indent.in || !menu_indent.out) menu_indent.in = menu_indent.out = NULL;
        bool can_share = true;
        for (int i = 0; i < CLIPBOARD_SYMBOLS; i++) {
            void *address = sdl_function(clipboard_symbols[i].symbol);
            if (!address) address = symbol_address(clipboard_symbols[i].symbol);  // (SDL can be a part of the port)
            can_share &= address != NULL;
            *(void **)clipboard_symbols[i].function = address;
        }
        if (!can_share) {
            clipboard.get = NULL;
            LOG("menu: no clipboard with this build of the port. A look can be pasted into visuals.ini\n");
        }
        symbols_close();
    }
    if (found) port_imgui_run = hook_function(run, (void *)my_imgui_run);
    if (port_imgui_run) LOG("menu: Forge menu > Plugin UI > Visuals\n");
    else LOG("menu: not possible with this build of the port. Use visuals.ini\n");
}
