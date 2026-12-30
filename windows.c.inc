// windows.c.inc: everything the module asks of Windows itself. Included by visuals.c, which says what each function does;
// linux.c.inc has the same functions for Linux.
#include <windows.h>

enum { PATH_SIZE = MAX_PATH };

// ------------------------------------------------------------------ threads
typedef DWORD ThreadId;
static ThreadId this_thread(void) {
    return GetCurrentThreadId();
}

typedef struct {
    void (*function)(void *);
    void *argument;
} ThreadStart;
static DWORD WINAPI thread_main(void *argument) {
    ThreadStart start = *(ThreadStart *)argument;
    free(argument);
    start.function(start.argument);
    return 0;
}
static void run_in_background(void (*function)(void *), void *argument) {
    ThreadStart *start = malloc(sizeof *start);
    *start = (ThreadStart){function, argument};
    HANDLE thread = CreateThread(NULL, 1 << 20, thread_main, start, 0, NULL);
    if (thread) CloseHandle(thread);
}

static SRWLOCK map_lock = SRWLOCK_INIT;
static void lock_maps(void) {
    AcquireSRWLockExclusive(&map_lock);
}
static void unlock_maps(void) {
    ReleaseSRWLockExclusive(&map_lock);
}

// ------------------------------------------------------------------ memory, clock, files, keys
// (Never ask VirtualQuery first: it walks every page of the region, 1 ms for each 512 MB in use, and did so several
// times a frame. No measurable FPS difference in the game, though.)
static bool read_memory(const void *address, void *out, size_t size) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), address, out, size, &got) && got == size;
}

static double seconds_now(void) {
    static LARGE_INTEGER ticks_per_second;
    if (!ticks_per_second.QuadPart) QueryPerformanceFrequency(&ticks_per_second);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)ticks_per_second.QuadPart;
}
static uint64_t milliseconds_now(void) {
    return GetTickCount64();
}

static uint64_t file_time(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &info)) return 0;
    return (uint64_t)info.ftLastWriteTime.dwHighDateTime << 32 | info.ftLastWriteTime.dwLowDateTime;
}
static bool replace_file(const char *new_path, const char *path) {
    return MoveFileExA(new_path, path, MOVEFILE_REPLACE_EXISTING);
}
static void list_files(const char *folder, void (*found)(const char *file_name)) {
    char pattern[PATH_SIZE + 64];
    snprintf(pattern, sizeof pattern, "%s/*", folder);
    WIN32_FIND_DATAA file;
    HANDLE search = FindFirstFileA(pattern, &file);
    if (search == INVALID_HANDLE_VALUE) return;
    do found(file.cFileName);
    while (FindNextFileA(search, &file));
    FindClose(search);
}

static void keys_start(void) {}
static bool key_is_down(int key) {
    DWORD active_process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &active_process);
    return active_process == GetCurrentProcessId() && (GetAsyncKeyState(key) & 0x8000);
}

// ------------------------------------------------------------------ functions of the port and of Vulkan
static uint8_t *exe_base(void) {
    return (uint8_t *)GetModuleHandleA(NULL);
}
static void *port_export(const char *name) {
    return (void *)GetProcAddress(GetModuleHandleA(NULL), name);
}
static void *vulkan_function(const char *name) {
    HMODULE vulkan = GetModuleHandleA("vulkan-1.dll");
    return vulkan ? (void *)GetProcAddress(vulkan, name) : NULL;
}

// The names in the exe's symbol table. It is only in the file, not in memory.
static struct {
    const uint8_t *file;     // the exe, mapped into memory
    const uint8_t *symbols;  // count entries of IMAGE_SIZEOF_SYMBOL bytes
    const char *strings;     // names longer than 8 letters
    uint32_t count;
    const IMAGE_NT_HEADERS64 *nt;
} table;
static bool symbols_open(void) {
    char path[MAX_PATH * 2];
    if (!GetModuleFileNameA(NULL, path, sizeof path)) return false;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {0};
    GetFileSizeEx(f, &size);
    HANDLE mapping = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
    table.file = mapping ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (mapping) CloseHandle(mapping);
    CloseHandle(f);
    if (!table.file) return false;
    table.nt = (void *)(table.file + ((const IMAGE_DOS_HEADER *)table.file)->e_lfanew);
    // the file must be the exe that runs, not one an update has just put in its place
    const IMAGE_NT_HEADERS64 *running = (void *)(exe_base() + ((IMAGE_DOS_HEADER *)exe_base())->e_lfanew);
    uint32_t at = table.nt->FileHeader.PointerToSymbolTable;
    table.count = table.nt->FileHeader.NumberOfSymbols;
    if (table.nt->FileHeader.TimeDateStamp != running->FileHeader.TimeDateStamp ||
        table.nt->OptionalHeader.SizeOfImage != running->OptionalHeader.SizeOfImage || !at || !table.count ||
        at + (uint64_t)table.count * IMAGE_SIZEOF_SYMBOL + 4 > (uint64_t)size.QuadPart) {
        UnmapViewOfFile(table.file);
        return false;
    }
    table.symbols = table.file + at;
    table.strings = (const char *)table.symbols + (size_t)table.count * IMAGE_SIZEOF_SYMBOL;
    return true;
}
static void *symbol_address(const char *name) {  // (for names over 8 letters: all of ours)
    for (uint32_t i = 0; i < table.count; i++) {
        IMAGE_SYMBOL s;
        memcpy(&s, table.symbols + (size_t)i * IMAGE_SIZEOF_SYMBOL, IMAGE_SIZEOF_SYMBOL);
        bool in_section = s.SectionNumber > 0 && s.SectionNumber <= table.nt->FileHeader.NumberOfSections;
        if (in_section && !s.N.Name.Short && !strcmp(table.strings + s.N.Name.Long, name))
            return exe_base() + IMAGE_FIRST_SECTION(table.nt)[s.SectionNumber - 1].VirtualAddress + s.Value;
        i += s.NumberOfAuxSymbols;
    }
    return NULL;
}
static void symbols_close(void) {
    UnmapViewOfFile(table.file);
}

// ------------------------------------------------------------------ hooks
// The exe has a table of the Vulkan functions it imports; the port calls them through it. Changing an entry redirects
// the call. The changes are remembered, so that they can be undone if the module cannot run after all.
static struct {
    void **slot;
    void *original;
} changed_imports[64];
static int changed_import_count;

static bool hook_import(const char *function_name, void *replacement, void **original) {
    BYTE *base = exe_base();
    IMAGE_NT_HEADERS *headers = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY *imports = &headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!imports->VirtualAddress) return false;
    IMAGE_IMPORT_DESCRIPTOR *dll = (IMAGE_IMPORT_DESCRIPTOR *)(base + imports->VirtualAddress);
    for (; dll->Name; dll++) {
        if (_stricmp((const char *)(base + dll->Name), "vulkan-1.dll")) continue;
        // Two lists side by side: the functions' names, and their addresses (what the exe calls).
        DWORD names = dll->OriginalFirstThunk ? dll->OriginalFirstThunk : dll->FirstThunk;
        IMAGE_THUNK_DATA *name = (IMAGE_THUNK_DATA *)(base + names);
        IMAGE_THUNK_DATA *address = (IMAGE_THUNK_DATA *)(base + dll->FirstThunk);
        for (; name->u1.AddressOfData; name++, address++) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *import = (IMAGE_IMPORT_BY_NAME *)(base + name->u1.AddressOfData);
            if (strcmp(import->Name, function_name)) continue;
            void **slot = (void **)&address->u1.Function;
            DWORD old_protection;
            if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old_protection)) return false;
            *original = *slot;
            changed_imports[changed_import_count].slot = slot;
            changed_imports[changed_import_count].original = *original;
            changed_import_count++;
            *slot = replacement;
            VirtualProtect(slot, 8, old_protection, &old_protection);
            return true;
        }
    }
    return false;
}
static void undo_imports(void) {
    while (changed_import_count) {
        changed_import_count--;
        void **slot = changed_imports[changed_import_count].slot;
        DWORD old_protection;
        if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old_protection)) continue;
        *slot = changed_imports[changed_import_count].original;
        VirtualProtect(slot, 8, old_protection, &old_protection);
    }
}

#define JUMP_SIZE 14
static void write_jump(void *at, const void *to) {  // "jmp [rip+0]", followed by the address
    uint8_t jump[JUMP_SIZE] = {0xFF, 0x25};
    memcpy(jump + 6, &to, 8);
    memcpy(at, jump, sizeof jump);
}
static bool redirect(void *function, void *replacement) {
    DWORD old_protection;
    if (!VirtualProtect(function, JUMP_SIZE, PAGE_EXECUTE_READWRITE, &old_protection)) return false;
    write_jump(function, replacement);
    VirtualProtect(function, JUMP_SIZE, old_protection, &old_protection);
    FlushInstructionCache(GetCurrentProcess(), function, JUMP_SIZE);
    return true;
}
static void *hook_function(void *function, void *replacement) {
    int moved = movable_bytes(function, JUMP_SIZE);
    uint8_t *original = moved ? VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE) : NULL;
    if (!original) return NULL;
    memcpy(original, function, (size_t)moved);
    write_jump(original + moved, (uint8_t *)function + moved);
    FlushInstructionCache(GetCurrentProcess(), original, 64);
    return redirect(function, replacement) ? original : NULL;
}
