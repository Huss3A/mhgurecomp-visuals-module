// linux.c.inc: everything the module asks of Linux itself (x86-64, glibc). Included by visuals.c, which says what each
// function does; windows.c.inc has the same functions for Windows.
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum { PATH_SIZE = 1200 };  // (the port's own limit for a module's folder is 1100)
#define _strdup strdup
#define _stricmp strcasecmp
#define _strnicmp strncasecmp

// ------------------------------------------------------------------ threads
typedef pthread_t ThreadId;
static ThreadId this_thread(void) {
    return pthread_self();
}

typedef struct {
    void (*function)(void *);
    void *argument;
} ThreadStart;
static void *thread_main(void *argument) {
    ThreadStart start = *(ThreadStart *)argument;
    free(argument);
    start.function(start.argument);
    return NULL;
}
static void run_in_background(void (*function)(void *), void *argument) {
    ThreadStart *start = malloc(sizeof *start);
    *start = (ThreadStart){function, argument};
    pthread_t thread;
    if (pthread_create(&thread, NULL, thread_main, start)) free(start);
    else pthread_detach(thread);
}

static void step_back(void) {  // this thread only gets the time that others leave
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 15);
}

static pthread_mutex_t map_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock_maps(void) {
    pthread_mutex_lock(&map_lock);
}
static void unlock_maps(void) {
    pthread_mutex_unlock(&map_lock);
}

// ------------------------------------------------------------------ memory, clock, files, keys
static bool read_memory(const void *address, void *out, size_t size) {
    struct iovec to = {out, size};
    struct iovec from = {(void *)(uintptr_t)address, size};
    return process_vm_readv(getpid(), &to, 1, &from, 1, 0) == (ssize_t)size;
}

static double seconds_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}
static uint64_t milliseconds_now(void) {
    return (uint64_t)(seconds_now() * 1000);
}

static uint64_t file_time(const char *path) {
    struct stat info;
    if (stat(path, &info)) return 0;
    return (uint64_t)info.st_mtim.tv_sec * 1000000000u + (uint64_t)info.st_mtim.tv_nsec;
}
static bool replace_file(const char *new_path, const char *path) {
    return !rename(new_path, path);
}
static void make_folder(const char *path) {
    mkdir(path, 0755);
}

static const bool *(*sdl_keyboard_state)(int *count);  // the port's SDL3; NULL: not found, so no filter key
static bool key_is_down(int key) {
    enum { SDL_SCANCODE_F1 = 58 };  // F2 to F12 follow
    int f_key = key - KEY_F1;
    if (!sdl_keyboard_state || f_key < 0 || f_key > KEY_F12 - KEY_F1) return false;
    int count = 0;
    const bool *down = sdl_keyboard_state(&count);  // (SDL knows only the keys pressed in the game's window)
    return down && SDL_SCANCODE_F1 + f_key < count && down[SDL_SCANCODE_F1 + f_key];
}

// ------------------------------------------------------------------ functions of the port and of Vulkan
// Where the program itself is in memory, and what it tells the dynamic linker.
static struct {
    uintptr_t base;           // what is added to the file's addresses
    uintptr_t end;            // behind its last byte
    const ElfW(Dyn) *dynamic;
    uintptr_t relro, relro_end;  // the part that is read-only once the program runs
} program;
static int find_program(struct dl_phdr_info *info, size_t size, void *unused) {
    (void)size, (void)unused;
    program.base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *part = &info->dlpi_phdr[i];
        uintptr_t start = program.base + part->p_vaddr;
        uintptr_t end = start + part->p_memsz;
        if (part->p_type == PT_LOAD && end > program.end) program.end = end;
        if (part->p_type == PT_DYNAMIC) program.dynamic = (const void *)start;
        if (part->p_type == PT_GNU_RELRO) {
            program.relro = start;
            program.relro_end = end;
        }
    }
    return 1;  // (the program is the first in the list: no need to see the libraries)
}
static void need_program(void) {
    if (!program.end) dl_iterate_phdr(find_program, NULL);
}

static void *port_export(const char *name) {
    void *self = dlopen(NULL, RTLD_NOW);
    void *address = self ? dlsym(self, name) : NULL;
    if (self) dlclose(self);
    return address;
}
static void *vulkan_function(const char *name) {
    static void *vulkan;
    if (!vulkan) vulkan = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    return vulkan ? dlsym(vulkan, name) : NULL;
}

static void *sdl_function(const char *name) {
    void *sdl = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_NOLOAD);
    return sdl ? dlsym(sdl, name) : NULL;
}

// The names in the program's symbol table. It is only in the file, not in memory. /proc/self/exe is the file that runs,
// even if an update has just put another one in its place.
static struct {
    const uint8_t *file;
    size_t size;
    const ElfW(Sym) *symbols;
    size_t count;
    const char *strings;
    size_t strings_size;
} table;
static void symbols_close(void) {
    munmap((void *)(uintptr_t)table.file, table.size);
}
static bool symbols_find(void) {
    const ElfW(Ehdr) *header = (const void *)table.file;
    if (table.size < sizeof *header || memcmp(header->e_ident, ELFMAG, SELFMAG)) return false;
    if (header->e_shoff > table.size || table.size - header->e_shoff < header->e_shnum * sizeof(ElfW(Shdr))) return false;
    const ElfW(Shdr) *sections = (const void *)(table.file + header->e_shoff);
    for (int i = 0; i < header->e_shnum; i++) {
        if (sections[i].sh_type != SHT_SYMTAB || sections[i].sh_link >= header->e_shnum) continue;
        const ElfW(Shdr) *strings = &sections[sections[i].sh_link];
        if (sections[i].sh_offset + sections[i].sh_size > table.size) return false;
        if (strings->sh_offset + strings->sh_size > table.size || !strings->sh_size) return false;
        table.symbols = (const void *)(table.file + sections[i].sh_offset);
        table.count = sections[i].sh_size / sizeof *table.symbols;
        table.strings = (const char *)table.file + strings->sh_offset;
        table.strings_size = strings->sh_size;
        return !table.strings[table.strings_size - 1];
    }
    return false;
}
static bool symbols_open(void) {
    need_program();
    int file = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (file < 0) return false;
    struct stat info;
    void *mapped = MAP_FAILED;
    if (!fstat(file, &info)) mapped = mmap(NULL, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, file, 0);
    close(file);
    if (mapped == MAP_FAILED) return false;
    table.file = mapped;
    table.size = (size_t)info.st_size;
    if (symbols_find()) return true;
    symbols_close();
    return false;
}
static void *symbol_address(const char *name) {
    for (size_t i = 0; i < table.count; i++) {
        const ElfW(Sym) *symbol = &table.symbols[i];
        if (symbol->st_shndx == SHN_UNDEF || symbol->st_name >= table.strings_size) continue;
        if (!strcmp(table.strings + symbol->st_name, name)) return (void *)(program.base + symbol->st_value);
    }
    return NULL;
}

static void keys_start(void) {
    // SDL3 is usually inside the program; a build that uses the system's has it as a library.
    if (symbols_open()) {
        sdl_keyboard_state = symbol_address("SDL_GetKeyboardState");
        symbols_close();
    }
    void *sdl = sdl_keyboard_state ? NULL : dlopen("libSDL3.so.0", RTLD_NOW | RTLD_NOLOAD);
    if (sdl) sdl_keyboard_state = dlsym(sdl, "SDL_GetKeyboardState");
    if (!sdl_keyboard_state) LOG("no filter key: this build of the port has no SDL_GetKeyboardState\n");
}

// ------------------------------------------------------------------ hooks
static bool protect(uintptr_t start, size_t size, int protection) {  // whole pages
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t first = start & ~(page - 1);
    return !mprotect((void *)first, start + size - first, protection);
}

// The program calls Vulkan through a table of addresses (its GOT), one or two entries for each function. Changing them
// redirects the calls. The changes are remembered, so that they can be undone if the module cannot run after all.
static struct {
    void **slot;
    void *original;
} changed_imports[128];
static int changed_import_count;

static bool write_slot(void **slot, void *value) {
    uintptr_t at = (uintptr_t)slot;
    if (!protect(at, sizeof *slot, PROT_READ | PROT_WRITE)) return false;
    *slot = value;
    if (at >= program.relro && at < program.relro_end) protect(at, sizeof *slot, PROT_READ);
    return true;
}
static uintptr_t dynamic_value(int tag) {
    for (const ElfW(Dyn) *entry = program.dynamic; entry && entry->d_tag != DT_NULL; entry++)
        if (entry->d_tag == tag) return entry->d_un.d_val;
    return 0;
}
static uintptr_t dynamic_address(int tag) {  // (glibc has already added the base to these, other libraries have not)
    uintptr_t value = dynamic_value(tag);
    return value && value < program.base ? value + program.base : value;
}
// Changes the entries for a function that one of the program's two lists of such entries has. false: one could not be.
static bool hook_in_list(int list_tag, int size_tag, const char *function_name, void *replacement) {
    const ElfW(Rela) *entries = (const void *)dynamic_address(list_tag);
    const ElfW(Sym) *symbols = (const void *)dynamic_address(DT_SYMTAB);
    const char *strings = (const char *)dynamic_address(DT_STRTAB);
    size_t count = dynamic_value(size_tag) / sizeof *entries;
    if (!entries || !symbols || !strings) return true;
    for (size_t i = 0; i < count; i++) {
        uint32_t type = ELF64_R_TYPE(entries[i].r_info);
        if (type != R_X86_64_JUMP_SLOT && type != R_X86_64_GLOB_DAT && type != R_X86_64_64) continue;
        if (strcmp(strings + symbols[ELF64_R_SYM(entries[i].r_info)].st_name, function_name)) continue;
        if (changed_import_count == sizeof changed_imports / sizeof *changed_imports) return false;
        void **slot = (void **)(program.base + entries[i].r_offset);
        changed_imports[changed_import_count].slot = slot;
        changed_imports[changed_import_count].original = *slot;
        if (!write_slot(slot, replacement)) return false;
        changed_import_count++;
    }
    return true;
}
static bool hook_import(const char *function_name, void *replacement, void **original) {
    need_program();
    // (Not what the entry holds: before the first call that can be code that looks the function up and then writes the
    // entry anew, which would undo the hook.)
    *original = vulkan_function(function_name);
    int before = changed_import_count;
    return *original && hook_in_list(DT_JMPREL, DT_PLTRELSZ, function_name, replacement) &&
           hook_in_list(DT_RELA, DT_RELASZ, function_name, replacement) && changed_import_count > before;
}
static void undo_imports(void) {
    while (changed_import_count) {
        changed_import_count--;
        write_slot(changed_imports[changed_import_count].slot, changed_imports[changed_import_count].original);
    }
}

#define JUMP_SIZE 14
static void write_jump(void *at, const void *to) {  // "jmp [rip+0]", followed by the address
    uint8_t jump[JUMP_SIZE] = {0xFF, 0x25};
    memcpy(jump + 6, &to, 8);
    memcpy(at, jump, sizeof jump);
}
static bool write_code(void *at, const void *code, size_t size) {
    if (!protect((uintptr_t)at, size, PROT_READ | PROT_WRITE | PROT_EXEC)) return false;
    memcpy(at, code, size);
    protect((uintptr_t)at, size, PROT_READ | PROT_EXEC);
    return true;
}
static bool redirect(void *function, void *replacement) {
    uint8_t jump[JUMP_SIZE];
    write_jump(jump, replacement);
    return write_code(function, jump, sizeof jump);
}

// A page less than 2 GB from the program, so that a short jump gets there.
#define SHORT_JUMP_SIZE 5
static uint8_t *page_near_program(void) {
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    const uintptr_t step = 1 << 20;
    for (uintptr_t distance = step; distance < (uintptr_t)1 << 30; distance += step) {
        const uintptr_t places[2] = {(program.end + distance) & ~(step - 1), (program.base - distance) & ~(step - 1)};
        for (int i = 0; i < 2; i++) {
            if (i == 1 && program.base < distance + step) continue;
            void *page = mmap((void *)places[i], 4096, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (page == (void *)places[i]) return page;
            if (page != MAP_FAILED) munmap(page, 4096);  // (an old kernel: somewhere else)
        }
    }
    return NULL;
}
// The page gets the function's first instructions with a jump back behind them, and a jump to the replacement. Only a
// short jump to the latter is written into the function: compilers differ in how a function starts, and so fewer of its
// instructions have to be known.
static void *hook_function(void *function, void *replacement) {
    int moved = movable_bytes(function, SHORT_JUMP_SIZE);
    uint8_t *page = moved ? page_near_program() : NULL;
    if (!page) return NULL;
    uint8_t *to_replacement = page + 64;
    memcpy(page, function, (size_t)moved);
    write_jump(page + moved, (uint8_t *)function + moved);
    write_jump(to_replacement, replacement);
    int32_t distance = (int32_t)(to_replacement - ((uint8_t *)function + SHORT_JUMP_SIZE));
    uint8_t jump[SHORT_JUMP_SIZE] = {0xE9};
    memcpy(jump + 1, &distance, 4);
    if (mprotect(page, 4096, PROT_READ | PROT_EXEC) || !write_code(function, jump, sizeof jump)) {
        munmap(page, 4096);
        return NULL;
    }
    return page;
}
