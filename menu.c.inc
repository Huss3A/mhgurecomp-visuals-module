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
typedef enum { ITEM_SECTION, ITEM_SWITCH, ITEM_CHOICE, ITEM_WHOLE, ITEM_SLIDER } ItemKind;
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
    {ITEM_SLIDER, "Steps of light", &C.bands, 2, 6, "%.0f",
     "Fewer look more like a cartoon. Near the camera it only shows with Texture detail below 1", WITH_CEL},
    {ITEM_SLIDER, "Texture detail", &C.texture_detail, 0, 1, "%.2f", "1 keeps all of it, 0 paints it flat", WITH_CEL},

    {ITEM_SECTION, "Grass", NULL, 0, 0, NULL, NULL, ANY_FILTER},
    {ITEM_SWITCH, "Grass on", &C.grass, 0, 0, NULL, NULL, ANY_FILTER},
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
    int choice = C.filter_key >= VK_F1 && C.filter_key <= VK_F12 ? C.filter_key - VK_F1 + 1 : 0;
    if (!ImGui.Combo("Key for the next filter", &choice, entries, -1)) return false;
    C.filter_key = choice ? VK_F1 + choice - 1 : 0;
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

// Length of the x64 instruction at p, only for those a function starts with and that may run at another address
// (push, sub rsp, register to register). 0: any other.
static int movable_instruction(const uint8_t *p) {
    int prefix = (*p & 0xF0) == 0x40;  // REX
    const uint8_t *op = p + prefix;
    if ((*op & 0xF8) == 0x50) return prefix + 1;                                // push register
    if (op[0] == 0x83 && op[1] == 0xEC) return prefix + 3;                      // sub rsp, number
    if ((op[0] == 0x89 || op[0] == 0x8B) && op[1] >= 0xC0) return prefix + 2;   // mov register, register
    return 0;
}
// Puts a jump to `to` at the start of fn. Returns a function that does what fn did; NULL: fn starts in a way not known.
static void *hook_function(uint8_t *fn, void *to) {
    int moved = 0;
    while (moved < JUMP_SIZE) {
        int length = movable_instruction(fn + moved);
        if (!length) return NULL;
        moved += length;
    }
    uint8_t *original = VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!original) return NULL;
    memcpy(original, fn, (size_t)moved);
    write_jump(original + moved, fn + moved);
    FlushInstructionCache(GetCurrentProcess(), original, 64);
    return redirect(fn, to) ? original : NULL;
}

// ------------------------------------------------------------------ the exe's symbol table
typedef struct {
    const uint8_t *file;     // the exe, mapped into memory
    const uint8_t *symbols;  // count entries of IMAGE_SIZEOF_SYMBOL bytes
    const char *strings;     // names longer than 8 letters
    uint32_t count;
    const IMAGE_NT_HEADERS64 *nt;
} SymbolTable;
static bool symbols_open(SymbolTable *t) {
    char path[MAX_PATH * 2];
    if (!GetModuleFileNameA(NULL, path, sizeof path)) return false;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {0};
    GetFileSizeEx(f, &size);
    HANDLE mapping = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
    t->file = mapping ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (mapping) CloseHandle(mapping);
    CloseHandle(f);
    if (!t->file) return false;
    t->nt = (void *)(t->file + ((const IMAGE_DOS_HEADER *)t->file)->e_lfanew);
    // the file must be the exe that runs, not one an update has just put in its place
    const IMAGE_NT_HEADERS64 *running = (void *)((uint8_t *)exe + ((IMAGE_DOS_HEADER *)exe)->e_lfanew);
    uint32_t at = t->nt->FileHeader.PointerToSymbolTable;
    t->count = t->nt->FileHeader.NumberOfSymbols;
    if (t->nt->FileHeader.TimeDateStamp != running->FileHeader.TimeDateStamp ||
        t->nt->OptionalHeader.SizeOfImage != running->OptionalHeader.SizeOfImage || !at || !t->count ||
        at + (uint64_t)t->count * IMAGE_SIZEOF_SYMBOL + 4 > (uint64_t)size.QuadPart) {
        UnmapViewOfFile(t->file);
        return false;
    }
    t->symbols = t->file + at;
    t->strings = (const char *)t->symbols + (size_t)t->count * IMAGE_SIZEOF_SYMBOL;
    return true;
}
static void *symbol_address(const SymbolTable *t, const char *name) {  // (for names over 8 letters: all of ours)
    for (uint32_t i = 0; i < t->count; i++) {
        IMAGE_SYMBOL s;
        memcpy(&s, t->symbols + (size_t)i * IMAGE_SIZEOF_SYMBOL, IMAGE_SIZEOF_SYMBOL);
        bool in_section = s.SectionNumber > 0 && s.SectionNumber <= t->nt->FileHeader.NumberOfSections;
        if (in_section && !s.N.Name.Short && !strcmp(t->strings + s.N.Name.Long, name))
            return (uint8_t *)exe + IMAGE_FIRST_SECTION(t->nt)[s.SectionNumber - 1].VirtualAddress + s.Value;
        i += s.NumberOfAuxSymbols;
    }
    return NULL;
}

static void menu_start(void) {
    SymbolTable table;
    uint8_t *run = (uint8_t *)GetProcAddress(exe, "forge_imgui_run");
    bool found = run && symbols_open(&table);
    if (found) {
        for (int i = 0; i < IMGUI_SYMBOLS; i++) {
            void *address = symbol_address(&table, imgui_symbols[i].symbol);
            if (!address) LOG("menu: this build of the port has no %s\n", imgui_symbols[i].symbol);
            found &= address != NULL;
            *(void **)imgui_symbols[i].function = address;
        }
        UnmapViewOfFile(table.file);
    }
    if (found) port_imgui_run = hook_function(run, (void *)my_imgui_run);
    if (port_imgui_run) LOG("menu: Forge menu > Plugin UI > Visuals\n");
    else LOG("menu: not possible with this build of the port. Use visuals.ini\n");
}
