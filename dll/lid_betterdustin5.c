/*
 * lid-betterdustin5.dll for Let It Die - a plugin for the LiD Plugin Loader,
 * for the Better Dustin5 mod. It changes game code in memory only.
 *
 * The game's built-in offline server answers Dustin5 (the DustShooter) and
 * the Rewards Box. The plugin makes these changes:
 *
 *   - Items a send. A paid Dustin5 ("CHARGE") refuses more than 5 items in
 *     one send: `cmp r8d,5` in its handler. The plugin puts
 *     master_const_int LID_DUSTIN_ITEMS there instead, when the mod has
 *     written it. A free Dustin5 has no such check. (The menu's own limit is
 *     BrgUIMenu_DustShooter.mCheckMax, which the mod sets in the game's UI
 *     settings file.)
 *   - Item names in the Rewards Box (0.1.4). Its rows say where a present came
 *     from ("Expedition Rwds", "Login bonus") but never what it is. While the
 *     box is open the plugin writes each row's item name (masters.db) on its
 *     second line - display only, the presents are not changed.
 *   - Rewards Box to the Storage Box. Taking a present runs the server's
 *     receive function with no storage named, which means the Death Bag; the
 *     same function takes "coin_locker", the Storage Box, as well. The mod's
 *     change to the Rewards Box marks the presents to send to storage with an
 *     "@" before their id. The plugin takes the one call to the receive
 *     function: for a marked present it passes the id without the "@" and
 *     "coin_locker"; every other present goes through as it always did.
 *   - A full Storage Box (0.1.5). The menus count its free slots in a copy that
 *     is only refreshed by opening the Storage Box, so after one Store All the
 *     next could send more than fits; the server refused, and the game closed
 *     with a server error. The menus' count now never says more than the
 *     server's own slot list, and a marked present that finds no free slot is
 *     left in the Rewards Box.
 *
 * Safety rules:
 *   - Each piece of game code is found by its exact bytes, exactly once, or
 *     that part changes nothing (the log says which).
 *   - Changed in the game: one byte (the 5), one 5-byte call and a 12-byte
 *     stub in a page of its own; for the names the frame loop's
 *     GetForegroundWindow import (to run once a frame); for the free slots one
 *     entry of the user data's function table.
 *   - masters.db is opened read-only. No network, no registry. It writes only
 *     lid-betterdustin5.log next to itself.
 *   - Delete lid-betterdustin5.dll and the game is stock again (the mod's
 *     Rewards Box change needs it for storage, so the two go together).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "sqlite3.h"
#include "version.h"

/* ------------------------------------------------------------------ log */

static wchar_t g_log_path[MAX_PATH];
static int g_log_started;

static void log_line(const char *fmt, ...)
{
    char msg[1024];
    SYSTEMTIME t;
    va_list ap;
    int n;
    HANDLE f;
    DWORD written;

    if (!g_log_path[0])
        return;
    GetLocalTime(&t);
    n = snprintf(msg, sizeof msg, "%02u:%02u:%02u  ", t.wHour, t.wMinute, t.wSecond);
    va_start(ap, fmt);
    n += vsnprintf(msg + n, sizeof msg - n - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof msg - 3)
        n = (int)sizeof msg - 3;
    msg[n++] = '\r';
    msg[n++] = '\n';

    /* a fresh log each time the game starts */
    f = CreateFileW(g_log_path, g_log_started ? FILE_APPEND_DATA : GENERIC_WRITE,
                    FILE_SHARE_READ, NULL, g_log_started ? OPEN_ALWAYS : CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;
    g_log_started = 1;
    WriteFile(f, msg, (DWORD)n, &written, NULL);
    CloseHandle(f);
}

/* ------------------------------------------------------------ helpers */

struct span {
    unsigned char *start;
    size_t size;
};

static int section(unsigned char *base, const char *name, struct span *out)
{
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS64 *nt;
    IMAGE_SECTION_HEADER *sec;
    WORD i;

    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    nt = (IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;
    sec = IMAGE_FIRST_SECTION(nt);
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (strncmp((const char *)sec->Name, name, IMAGE_SIZEOF_SHORT_NAME) == 0) {
            out->start = base + sec->VirtualAddress;
            out->size = sec->Misc.VirtualSize;
            return 1;
        }
    }
    return 0;
}

/* Memory that can be read (committed, not a guard page). */
static int readable(const void *p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    const unsigned char *a = p, *end = a + n;

    if ((ULONG_PTR)a < 0x10000 || n == 0 || end < a)
        return 0;
    while (a < end) {
        if (!VirtualQuery(a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || !mbi.Protect ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return 0;
        a = (const unsigned char *)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

static int32_t rd32(const unsigned char *p)
{
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}

static unsigned char *call_target(unsigned char *call)
{
    return call + 5 + rd32(call + 1);
}

/* A byte pattern like "48 8B 0D ?? ?? ?? ?? E8", found exactly once in `s`. */
static unsigned char *find_once(struct span s, const char *pattern)
{
    unsigned char bytes[160], mask[160];
    int n = 0, first = -1, k;
    const char *c = pattern;
    unsigned char *p, *end, *hit = NULL;

    while (*c && n < (int)sizeof bytes) {
        while (*c == ' ')
            c++;
        if (!*c)
            break;
        if (c[0] == '?') {
            mask[n] = 0;
            bytes[n] = 0;
        } else {
            unsigned v = 0;
            sscanf(c, "%2x", &v);
            mask[n] = 1;
            bytes[n] = (unsigned char)v;
            if (first < 0)
                first = n;
        }
        n++;
        c += 2;
    }
    if (first < 0 || (size_t)n > s.size)
        return NULL;
    end = s.start + s.size - n;
    for (p = s.start + first; p <= end + first; p++) {
        p = memchr(p, bytes[first], (size_t)(end + first - p) + 1);
        if (!p)
            break;
        for (k = 0; k < n; k++)
            if (mask[k] && p[k - first] != bytes[k])
                break;
        if (k == n) {
            if (hit)
                return NULL;        /* twice: not the code we know */
            hit = p - first;
        }
    }
    return hit;
}

/* The first match at or after `from`, or NULL. */
static unsigned char *find_next(struct span s, unsigned char *from, const char *pattern)
{
    unsigned char bytes[160], mask[160];
    int n = 0, k;
    const char *c;

    for (c = pattern; *c && n < (int)sizeof bytes; n++) {
        unsigned v = 0;
        mask[n] = c[0] != '?';
        if (mask[n])
            sscanf(c, "%2x", &v);
        bytes[n] = (unsigned char)v;
        c += 2;
        while (*c == ' ')
            c++;
    }
    for (; from + n <= s.start + s.size; from++) {      /* (a pattern here starts with a plain byte) */
        from = memchr(from, bytes[0], (size_t)(s.start + s.size - n - from) + 1);
        if (!from)
            return NULL;
        for (k = 1; k < n && (!mask[k] || from[k] == bytes[k]); k++)
            ;
        if (k == n)
            return from;
    }
    return NULL;
}

static int write_code(unsigned char *at, const void *bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old))
        return 0;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return 1;
}

/* --------------------------------------------------------- the pieces */

/* The paid Dustin5's item check in the server's DustShooter handler (after
 * "dustshooter invalid type"): mov r8d,[r13+8] (the items sent) / cmp r8d,5 /
 * jle ok / lea rdx,"dustshooter capacity over: %d". */
static const char CAP_PATTERN[] = "45 8B 45 08 41 83 F8 05 7E 3D 48 8D 15";
#define CAP_AT 7            /* the 5 */
#define STOCK_CAP 5

/* The Rewards Box handler's call for a "receive": lea rdx,"" (when the id is
 * empty) / xor r8d,r8d (no storage named: the Death Bag) / lea rcx,server /
 * call receive / jmp next / mov eax,[rbx+8] / test eax,eax ("remove" next). */
static const char RECEIVE_PATTERN[] =
    "48 8D 15 ?? ?? ?? ?? 45 33 C0 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? E9 8E 00 00 00 8B 43 08 85 C0";
#define RECEIVE_CALL_AT 17

/* The Storage Box's free slots (0.1.5).
 * The menus' count: BrgUserData.GetCoinLockerSpaceSlotCount, reached through the user data's
 * function table only. */
static const char SPACE_PATTERN[] =
    "48 89 74 24 20 41 56 48 83 EC 20 48 8B 01 48 8B F1 45 33 F6 FF 90 80 02 00 00 85 C0 75 0C 48 8B 74 24 48 48 83 C4 "
    "20 41 5E C3 48 89 5C 24 30 48 89 7C 24 40 48 8B 7E 74 41 8B DE 39 9F 40 06 00 00 0F 8E";
/* The server's look for a free slot: mov edx,[count] / mov r8,[slots] / nop / test ecx,ecx / js ... /
 * cmp ecx,edx / jge ... / movsxd rbx,ecx / shl rbx,5 / add rbx,r8 / cmp [rbx+0Ch],-1 / je / mov eax,[rbx+18h].
 * The same loop is there once for each kind of thing, always over the same list. */
static const char SLOTS_PATTERN[] =
    "8B 15 ?? ?? ?? ?? 4C 8B 05 ?? ?? ?? ?? 66 0F 1F 44 00 00 85 C9 0F 88 ?? ?? ?? ?? 3B CA 0F 8D ?? ?? ?? ?? "
    "48 63 D9 48 C1 E3 05 49 03 D8 83 7B 0C FF 74 ?? 8B 43 18";
#define SLOT_SIZE 0x20
#define SLOT_TYPE 0x0C      /* -1: empty */
#define SLOT_EID  0x18      /* how long its thing's id is (0 or 1: none) */

struct pieces {
    unsigned char *base;
    struct span text;
    unsigned char *cap;             /* the 5 */
    unsigned char *receive_site;    /* the call */
    unsigned char *receive_fn;      /* what it calls */
    int receive_calls;              /* calls to that function in the game (needs 1) */
    unsigned char *space_fn;        /* the menus' count of the free slots (0.1.5) */
    void **space_slot;              /* ... its one entry in a function table */
    unsigned char **slots;          /* the server's Storage Box: its slots */
    int32_t *slots_n;               /* ... how many */
    int slots_loops;                /* how many loops over it were found, all agreeing (0: none) */

    /* the engine, for the Rewards Box names (0.1.4) */
    void **gworld;                  /* the engine's current world */
    void *fname;                    /* FName::FName */
    unsigned char *frame_call;      /* the main loop's GetForegroundWindow call */
    void **frame_import;            /* ... and its import slot */
    void *names;                    /* the engine's list of names */
    void *realloc_fn;               /* the engine's realloc (text the engine frees later) */
};

static struct pieces g_pc;

/* Find everything, without changing anything. `base` is the game's exe in
 * memory (the tests pass a mapped copy instead). */
static void find_pieces(unsigned char *base, struct pieces *pc)
{
    unsigned char *p;
    struct span rdata;
    size_t i;

    memset(pc, 0, sizeof *pc);
    pc->base = base;
    if (!section(base, ".text", &pc->text))
        return;
    p = find_once(pc->text, CAP_PATTERN);
    if (p && p[CAP_AT] == STOCK_CAP)
        pc->cap = p + CAP_AT;
    p = find_once(pc->text, RECEIVE_PATTERN);
    if (p) {
        pc->receive_fn = call_target(p + RECEIVE_CALL_AT);
        for (i = 0; i + 5 <= pc->text.size; i++) {
            unsigned char *c = pc->text.start + i;
            if (c[0] == 0xE8 && call_target(c) == pc->receive_fn)
                pc->receive_calls++;
        }
        if (pc->receive_calls == 1)
            pc->receive_site = p + RECEIVE_CALL_AT;
        else
            pc->receive_fn = NULL;
    }
    /* the free slots: the function, and its entry in the tables (what the entry holds is the exe's own
     * address plus the function's place; the header keeps up with where the exe really is) */
    p = find_once(pc->text, SPACE_PATTERN);
    if (p && section(base, ".rdata", &rdata)) {
        IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
        uint64_t want = nt->OptionalHeader.ImageBase + (uint64_t)(p - base), got;
        int hits = 0;
        for (i = 0; i + 8 <= rdata.size; i += 8) {
            memcpy(&got, rdata.start + i, 8);
            if (got == want) {
                pc->space_slot = (void **)(rdata.start + i);
                hits++;
            }
        }
        if (hits == 1)
            pc->space_fn = p;
        else
            pc->space_slot = NULL;
    }
    for (p = pc->text.start; (p = find_next(pc->text, p, SLOTS_PATTERN)) != NULL; p++) {
        int32_t *n = (int32_t *)(p + 6 + rd32(p + 2));
        unsigned char **d = (unsigned char **)(p + 13 + rd32(p + 9));
        if (pc->slots_loops && (n != pc->slots_n || d != pc->slots)) {
            pc->slots_loops = 0;        /* two lists: not the code we know */
            pc->slots = NULL;
            pc->slots_n = NULL;
            break;
        }
        pc->slots_n = n;
        pc->slots = d;
        pc->slots_loops++;
    }
    /* the engine, as the other LiD plugins find it */
    p = find_once(pc->text, "48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 49 89 86 40 02 00 00 4C 89 B0 7C 02 00 00 49 8B");
    if (p)
        pc->gworld = (void **)(p + 7 + rd32(p + 3));
    pc->fname = find_once(pc->text, "40 53 48 83 EC 30 45 8B C8 45 33 C0 48 8B D9 C7 44 24 20 01 00 00 00 E8 ?? ?? ?? ??");
    p = find_once(pc->text, "FF 15 ?? ?? ?? ?? 48 8B C8 48 8D 94 24 A8 00 00 00 FF 15 ?? ?? ?? ??");
    if (p) {
        pc->frame_call = p;
        pc->frame_import = (void **)(p + 6 + rd32(p + 2));
    }
    p = find_once(pc->text, "48 8B 05 ?? ?? ?? ?? 48 8B 14 F8 48 83");
    if (p)
        pc->names = p + 7 + rd32(p + 3);
    /* FMemory::Realloc(p, size, align): push rbx/rsi/rdi, rsi = p, rcx = GMalloc, ... */
    pc->realloc_fn = find_once(pc->text, "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 8B 0D ?? ?? ?? ?? "
                                         "41 8B D8 8B FA 48 85 C9 75 0C E8");
}

static int engine_ok(const struct pieces *pc)
{
    return pc->gworld && pc->fname && pc->frame_import && pc->names && pc->realloc_fn;
}

/* ------------------------------------------------------- the settings */

static char g_db_path[MAX_PATH * 3];

/* masters.db, two folders above the exe (Binaries\Win64). */
static int db_path(void)
{
    wchar_t exe[MAX_PATH], path[MAX_PATH], *slash;
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);

    if (n == 0 || n >= MAX_PATH)
        return 0;
    slash = wcsrchr(exe, L'\\');
    if (!slash || (size_t)(slash - exe) + 40 >= MAX_PATH)
        return 0;
    wcscpy(slash + 1, L"..\\..\\BrgGame\\Content\\masters.db");
    if (!GetFullPathNameW(exe, MAX_PATH, path, NULL))
        return 0;
    return WideCharToMultiByte(CP_UTF8, 0, path, -1, g_db_path, sizeof g_db_path, NULL, NULL) > 0;
}

/* A master_const_int value, or `fallback` when it is not there. */
static int read_const(const char *id, int fallback)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int v = fallback;

    if ((!g_db_path[0] && !db_path()) || sqlite3_open_v2(g_db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return fallback;
    }
    sqlite3_busy_timeout(db, 2000);
    if (sqlite3_prepare_v2(db, "SELECT value FROM master_const_int WHERE id = ?1", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW)
            v = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return v;
}

/* master_const_int LID_DUSTIN_ITEMS, 1 to 127, or 0 when it is not there. */
static int read_items(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int items = 0;

    if (!g_db_path[0] && !db_path()) {
        log_line("could not work out where masters.db is");
        return 0;
    }
    if (sqlite3_open_v2(g_db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        log_line("could not open %s (%s)", g_db_path, db ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return 0;
    }
    sqlite3_busy_timeout(db, 2000);
    if (sqlite3_prepare_v2(db, "SELECT value FROM master_const_int WHERE id = 'LID_DUSTIN_ITEMS'",
                           -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW)
            items = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    if (items < 0)
        items = 0;
    if (items > 127)        /* the check holds a signed byte */
        items = 127;
    return items;
}

/* ------------------------------------------------- the storage stub */

/* The free slots of the Storage Box in the server's own list; -1 when it was not found. A slot is
 * free as the server's own look for one says. */
static int server_free(void)
{
    unsigned char *slots;
    int32_t n, i, type, eid;
    int free = 0;

    if (!g_pc.slots || !g_pc.slots_n)
        return -1;
    slots = *g_pc.slots;
    n = *g_pc.slots_n;
    if (n <= 0 || n > 100000 || !slots || !readable(slots, (size_t)n * SLOT_SIZE))
        return -1;
    for (i = 0; i < n; i++) {
        memcpy(&type, slots + (size_t)i * SLOT_SIZE + SLOT_TYPE, 4);
        memcpy(&eid, slots + (size_t)i * SLOT_SIZE + SLOT_EID, 4);
        free += type == -1 || eid == 0 || eid == 1;
    }
    return free;
}

/* The menus' count of the free slots, never more than there are. */
typedef int (*space_fn)(void *user_data);
static space_fn g_space;
static int space_hook(void *user_data)
{
    static int last = -1;
    int menu = g_space(user_data), real = server_free();

    if (real < 0 || real >= menu)
        return menu;
    if (real != last)
        log_line("storage: %d free slots, not the %d the menus counted", real, menu);
    last = real;
    return real;
}

typedef uint64_t (*receive_fn)(void *server, const wchar_t *pid, const wchar_t *storage);
static receive_fn g_receive;

/* A present marked for the Storage Box: its id with an "@" in front. Each
 * one is logged with how it went (the first STORAGE_LOGGED of them), so a
 * test shows what Triangle and L1 really sent. */
#define STORAGE_LOGGED 300
static uint64_t receive_hook(void *server, const wchar_t *pid, const wchar_t *storage)
{
    static int sent, failed;
    uint64_t r;

    if (!pid || pid[0] != L'@')
        return g_receive(server, pid, storage);
    if (server_free() == 0) {
        /* a refusal would fail the whole send and close the game: leave this one where it is */
        log_line("storage: full - present %ls stays in the Rewards Box", pid + 1);
        return 1;
    }
    r = g_receive(server, pid + 1, L"coin_locker");
    sent++;
    if (!(char)r)
        failed++;
    if (sent <= STORAGE_LOGGED)
        log_line("storage: present %ls %s (%d sent there so far, %d refused)", pid + 1,
                 (char)r ? "is in the Storage Box" : "was REFUSED by the game", sent, failed);
    return r;
}

/* One page within 2 GB of the game code, for the stub. */
static unsigned char *page_near(unsigned char *code)
{
    const ULONG_PTR step = 0x10000;
    ULONG_PTR origin = (ULONG_PTR)code & ~(step - 1);
    ULONG_PTR d;

    for (d = step; d < 0x70000000; d += step) {
        void *p = VirtualAlloc((void *)(origin - d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!p)
            p = VirtualAlloc((void *)(origin + d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (p)
            return p;
    }
    return NULL;
}

static int hook_receive(void)
{
    unsigned char stub[12], call[5] = {0xE8}, *page;
    void *target = (void *)receive_hook;
    intptr_t d;
    int32_t r;

    page = page_near(g_pc.receive_site);
    if (!page)
        return 0;
    d = page - (g_pc.receive_site + 5);
    if (d != (int32_t)d) {
        VirtualFree(page, 0, MEM_RELEASE);
        return 0;
    }
    stub[0] = 0x48; stub[1] = 0xB8; memcpy(stub + 2, &target, 8);   /* mov rax,receive_hook */
    stub[10] = 0xFF; stub[11] = 0xE0;                               /* jmp rax */
    memcpy(page, stub, sizeof stub);
    FlushInstructionCache(GetCurrentProcess(), page, sizeof stub);
    g_receive = (receive_fn)g_pc.receive_fn;
    r = (int32_t)d;
    memcpy(call + 1, &r, 4);
    if (!write_code(g_pc.receive_site, call, sizeof call)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return 0;
    }
    return 1;
}

static void start_names(void);

static void patch_game(void)
{
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    int items;

    find_pieces(base, &g_pc);

    if (!g_pc.cap) {
        log_line("the paid Dustin5's item check was not found exactly once - nothing changed there. "
                 "A game update may have moved it.");
    } else if ((items = read_items()) == 0) {
        log_line("no LID_DUSTIN_ITEMS in masters.db - a paid Dustin5 takes 5 items, as the game has it");
    } else {
        unsigned char v = (unsigned char)items;
        if (v != STOCK_CAP && !write_code(g_pc.cap, &v, 1))
            log_line("could not change the paid Dustin5's item check");
        else
            log_line("items: ready - a paid Dustin5 takes up to %d items a send (game+0x%llX)", items,
                     (unsigned long long)(g_pc.cap - base));
    }

    if (!g_pc.receive_site) {
        log_line("the Rewards Box's receive call was not found exactly once (call %d, calls to it %d) - "
                 "nothing changed there, so presents cannot go to the Storage Box. A game update may have "
                 "moved it.", g_pc.receive_fn != NULL || g_pc.receive_calls > 0, g_pc.receive_calls);
    } else if (!hook_receive()) {
        log_line("could not change the Rewards Box's receive call - nothing changed there");
    } else {
        log_line("storage: ready - presents marked for the Storage Box go there (game+0x%llX)",
                 (unsigned long long)(g_pc.receive_site - base));
        if (!g_pc.slots) {
            log_line("storage: the slot list was not found as expected - do not store more than fits");
        } else if (!g_pc.space_slot) {
            log_line("storage: the menus' count of the free slots was not found - what does not fit stays in the box");
        } else {
            void *hook = (void *)space_hook;
            g_space = (space_fn)g_pc.space_fn;
            if (write_code((unsigned char *)g_pc.space_slot, &hook, sizeof hook))
                log_line("storage: the menus see the real free slots (game+0x%llX)",
                         (unsigned long long)(g_pc.space_fn - base));
            else
                log_line("storage: could not correct the menus' count - what does not fit stays in the box");
        }
    }
    start_names();
}

/* ------------------------------------------------- the Rewards Box names (0.1.4) */

/* The Rewards Box lists each present by where it came from ("Expedition Rwds", "Login bonus",
 * "From Captain Yotsuyama") and, on a second line, a detail the present carries; the item itself
 * is never named. While the box is open the plugin writes the item's name (from masters.db) on that
 * line of each row: "<item>" or "<item> - <the detail it had>". Display only: the presents are not
 * changed. It needs the engine: the world, objects' fields by name, and one call a frame (the
 * game's main loop calls GetForegroundWindow once a frame; the plugin stands in for it). */

/* Unreal Engine 3 object layout in this game (64-bit). */
#define OBJ_NAME        0x48    /* UObject: name (FName index, then its number) */
#define OBJ_CLASS       0x50    /* UObject: class */
#define FIELD_NEXT      0x60    /* UField: next field of the same struct */
#define STRUCT_SUPER    0x78    /* UStruct: parent */
#define STRUCT_FIELDS   0x80    /* UStruct: first field */
#define PROP_OFFSET     0x94    /* UProperty: offset in the object */
#define PROP_ELEMENT_SIZE 0x6C  /* UProperty: the size of one element */
#define PROP_INNER      0xB0    /* UStructProperty: its struct; UArrayProperty: its element property */
#define NAME_TEXT       0x14    /* a name's entry: its text */
#define NAME_WIDE       0x08    /* ... its flags: bit 1 = the text is UTF-16 */

typedef void (*fname_fn)(uint64_t *self, const wchar_t *name, int find);
typedef void *(*realloc_fn)(void *p, uint32_t size, uint32_t align);
typedef HWND (WINAPI *foreground_fn)(void);

struct ptr_array {
    void **data;
    int32_t count, max;
};

static int g_names_on = 1;          /* LID_DUSTIN_NAMES: 1 name the items in the Rewards Box */

static uint32_t name_index(const wchar_t *name)
{
    static struct { const wchar_t *name; uint32_t index; } cache[32];
    static int n;
    uint64_t out = 0;
    int i;

    for (i = 0; i < n; i++)
        if (cache[i].name == name)
            return cache[i].index;
    ((fname_fn)g_pc.fname)(&out, name, 0);  /* find only: never adds a name */
    if (out && n < (int)(sizeof cache / sizeof cache[0])) {
        cache[n].name = name;
        cache[n].index = (uint32_t)out;
        n++;
    }
    return (uint32_t)out;
}

/* The engine's name list is the one we know: name 0 is "None". */
static int check_names(void)
{
    struct ptr_array *names = g_pc.names;
    unsigned char *e;

    if (!readable(names, 16) || !names->data || names->count < 1000 || !readable(names->data, 8))
        return 0;
    e = names->data[0];
    if (!e || !readable(e, NAME_TEXT + 10))
        return 0;
    return (e[NAME_WIDE] & 1) ? wcscmp((const wchar_t *)(e + NAME_TEXT), L"None") == 0
                              : strcmp((const char *)(e + NAME_TEXT), "None") == 0;
}

static unsigned char *class_of(void *obj)
{
    return obj && readable(obj, 0x60) ? *(unsigned char **)((unsigned char *)obj + OBJ_CLASS) : NULL;
}

/* A field of a struct or class (or of its parents), by name (looked up once each). */
static unsigned char *field_of(unsigned char *strct, const wchar_t *name)
{
    static struct { unsigned char *strct; uint32_t name; unsigned char *field; } cache[64];
    static int n;
    uint32_t idx;
    unsigned char *s, *f = NULL;
    int i;

    if (!strct || !(idx = name_index(name)))
        return NULL;
    for (i = 0; i < n; i++)
        if (cache[i].strct == strct && cache[i].name == idx)
            return cache[i].field;
    for (s = strct; s && readable(s, 0x100); s = *(unsigned char **)(s + STRUCT_SUPER)) {
        for (f = *(unsigned char **)(s + STRUCT_FIELDS); f && readable(f, 0xB8);
             f = *(unsigned char **)(f + FIELD_NEXT))
            if (*(uint32_t *)(f + OBJ_NAME) == idx)
                goto found;
        f = NULL;
    }
found:
    if (n < (int)(sizeof cache / sizeof cache[0])) {
        cache[n].strct = strct;
        cache[n].name = idx;
        cache[n].field = f;
        n++;
    }
    return f;
}

static uint32_t offset_of(unsigned char *field)
{
    return *(uint32_t *)(field + PROP_OFFSET);
}

static int field_offset(unsigned char *strct, const wchar_t *name)
{
    unsigned char *f = field_of(strct, name);
    return f ? (int)offset_of(f) : -1;
}

/* An object property's value: another object, or NULL. */
static void *object_at(void *obj, const wchar_t *name)
{
    unsigned char *f = field_of(class_of(obj), name);
    void **p, *o;

    if (!f)
        return NULL;
    p = (void **)((unsigned char *)obj + offset_of(f));
    if (!readable(p, 8))
        return NULL;
    o = *p;
    return o && readable(o, 0x60) ? o : NULL;
}

/* The struct a struct property holds, or the struct of an array-of-structs property's elements. */
static unsigned char *struct_of(unsigned char *prop, int is_array)
{
    unsigned char *inner;

    if (!prop || !readable(prop, PROP_INNER + 8))
        return NULL;
    inner = *(unsigned char **)(prop + PROP_INNER);
    if (is_array) {
        if (!inner || !readable(inner, PROP_INNER + 8))
            return NULL;
        inner = *(unsigned char **)(inner + PROP_INNER);
    }
    return inner && readable(inner, 0x100) ? inner : NULL;
}

static uint32_t element_size(unsigned char *prop)
{
    if (!prop || !readable(prop, PROP_INNER + 8))
        return 0;
    prop = *(unsigned char **)(prop + PROP_INNER);
    if (!prop || !readable(prop, PROP_ELEMENT_SIZE + 4))
        return 0;
    return *(uint32_t *)(prop + PROP_ELEMENT_SIZE);
}

static void *world_info(void)
{
    unsigned char *world, *level;
    void **actors;

    if (!readable(g_pc.gworld, 8) || !(world = *g_pc.gworld) || !readable(world, 0x100))
        return NULL;
    level = *(unsigned char **)(world + 0x80);
    if (!level || !readable(level, 0x68))
        return NULL;
    actors = *(void ***)(level + 0x60);
    if (!actors || !readable(actors, 8) || !actors[0] || !readable(actors[0], 0x60))
        return NULL;
    return actors[0];       /* actor 0 is the WorldInfo */
}

static int read_fstring(const unsigned char *at, wchar_t *out, int size)
{
    const wchar_t *data;
    int32_t count;

    out[0] = 0;
    if (!readable(at, 16))
        return 0;
    memcpy(&data, at, 8);
    memcpy(&count, at + 8, 4);
    if (count == 0)
        return 1;           /* an empty text */
    if (count < 1 || count > size || !readable(data, (size_t)count * 2) || data[count - 1] != 0)
        return 0;
    memcpy(out, data, (size_t)count * 2);
    return 1;
}

/* Put `text` in an FString, in memory from the engine's own allocator. */
static int set_fstring(unsigned char *at, const wchar_t *text)
{
    void *data;
    int32_t n = (int32_t)wcslen(text) + 1;

    if (!g_pc.realloc_fn || !readable(at, 16))
        return 0;
    memcpy(&data, at, 8);
    data = ((realloc_fn)g_pc.realloc_fn)(data, (uint32_t)n * 2, 8);
    if (!data)
        return 0;
    memcpy(data, text, (size_t)n * 2);
    memcpy(at, &data, 8);
    memcpy(at + 8, &n, 4);
    memcpy(at + 12, &n, 4);
    return 1;
}

/* --- the names */

struct name_entry {
    char id[32];
    wchar_t name[64];
};
static struct name_entry *g_names;
static int g_names_n;

static int by_id(const void *a, const void *b)
{
    return strcmp(((const struct name_entry *)a)->id, ((const struct name_entry *)b)->id);
}

/* Parts, items (materials, blueprints, ...), mushrooms, beasts and decals -> the game's names. */
static int load_names(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int max = 0;

    if ((!g_db_path[0] && !db_path()) || sqlite3_open_v2(g_db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return 0;
    }
    sqlite3_busy_timeout(db, 2000);
    if (sqlite3_prepare_v2(db,
                           "SELECT x.id, (SELECT t.txt FROM master_text t WHERE t.lang = 'int' AND "
                           "t.sct = substr(x.n, 1, instr(x.n, '.') - 1) AND t.id = substr(x.n, instr(x.n, '.') + 1)) "
                           "FROM (SELECT id, name AS n FROM master_part UNION ALL SELECT itemid, name FROM master_item "
                           "UNION ALL SELECT id, c_name FROM master_mushroom UNION ALL SELECT id, name FROM master_beast "
                           "UNION ALL SELECT id, name FROM master_skill) x",
                           -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *id = (const char *)sqlite3_column_text(st, 0), *txt = (const char *)sqlite3_column_text(st, 1);
            struct name_entry *e;
            wchar_t *c;
            if (!id || !txt || !txt[0] || strlen(id) >= sizeof g_names[0].id)
                continue;
            if (g_names_n == max) {
                struct name_entry *more = realloc(g_names, (size_t)(max ? max * 2 : 4096) * sizeof *more);
                if (!more)
                    break;
                g_names = more;
                max = max ? max * 2 : 4096;
            }
            e = &g_names[g_names_n++];
            strcpy(e->id, id);
            MultiByteToWideChar(CP_UTF8, 0, txt, -1, e->name, 64);
            e->name[63] = 0;
            for (c = e->name; *c; c++)          /* the game's names can hold line breaks */
                if (*c == L'\n' || *c == L'\r')
                    *c = L' ';
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    if (g_names_n)
        qsort(g_names, (size_t)g_names_n, sizeof *g_names, by_id);
    return g_names_n;
}

/* The game's name for an item id ("Blueprint: <part>" for a blueprint), or 0. */
static int name_of(const wchar_t *id, wchar_t *out, int size)
{
    struct name_entry key, *e;
    int i;

    out[0] = 0;
    if (!id || !id[0])
        return 0;
    for (i = 0; i < (int)sizeof key.id - 1 && id[i]; i++) {
        if (id[i] > 127)
            return 0;
        key.id[i] = (char)id[i];
    }
    if (id[i])
        return 0;
    key.id[i] = 0;
    if (strncmp(key.id, "ITMP_", 5) == 0) {     /* a blueprint is named after its part */
        wchar_t part[40], pn[64];
        swprintf(part, 40, L"PT_%ls", id + 5);
        if (name_of(part, pn, 64)) {
            swprintf(out, size, L"Blueprint: %ls", pn);
            return 1;
        }
    }
    e = g_names_n ? bsearch(&key, g_names, (size_t)g_names_n, sizeof *g_names, by_id) : NULL;
    if (!e)
        return 0;
    wcsncpy(out, e->name, (size_t)size - 1);
    out[size - 1] = 0;
    return 1;
}

/* --- labelling the rows */

/* Each row of the open Rewards Box (BrgUIMenu_PresentBox_ItemList.mItemList, the rows it draws):
 * its second line names the item. How many rows were changed this time. */
static int label_rows(void *list)
{
    static unsigned char *cached;
    static int off_kind_id, off_kind_type, off_detail, off_level;
    unsigned char *prop, *item, *data;
    int32_t count;
    uint32_t size;
    int i, done = 0;

    prop = field_of(class_of(list), L"mItemList");
    if (!prop || !(item = struct_of(prop, 1)) || !(size = element_size(prop)))
        return 0;
    if (item != cached) {
        unsigned char *kind = struct_of(field_of(item, L"mKind"), 0), *from = struct_of(field_of(item, L"mFrom"), 0);
        int ok = field_offset(item, L"mKind"), of = field_offset(item, L"mFrom");
        if (!kind || !from || ok < 0 || of < 0 || field_offset(kind, L"Mid") < 0 || field_offset(kind, L"mType") < 0 ||
            field_offset(from, L"mDetailString") < 0 || field_offset(item, L"mLevel") < 0)
            return 0;
        off_kind_id = ok + field_offset(kind, L"Mid");
        off_kind_type = ok + field_offset(kind, L"mType");
        off_detail = of + field_offset(from, L"mDetailString");
        off_level = field_offset(item, L"mLevel");
        cached = item;
    }
    if (!readable((unsigned char *)list + offset_of(prop), 16))
        return 0;
    memcpy(&data, (unsigned char *)list + offset_of(prop), 8);
    memcpy(&count, (unsigned char *)list + offset_of(prop) + 8, 4);
    if (count < 1 || count > 2000 || !readable(data, (size_t)count * size))
        return 0;
    for (i = 0; i < count; i++) {
        unsigned char *row = data + (size_t)i * size;
        wchar_t id[48], name[64], want[200], now[200];
        int32_t level;
        unsigned char type = row[off_kind_type];

        if (!read_fstring(row + off_kind_id, id, 48) || !name_of(id, name, 64))
            continue;
        memcpy(&level, row + off_level, 4);
        if (type <= 3 && level > 0)         /* a part (head, body, legs, arm) */
            swprintf(want, 200, L"%ls Lv%d", name, level);
        else
            wcscpy(want, name);
        if (!read_fstring(row + off_detail, now, 200))
            continue;
        if (wcsncmp(now, want, wcslen(want)) == 0)
            continue;                       /* named already */
        if (now[0]) {
            wchar_t both[200];
            swprintf(both, 200, L"%ls - %ls", want, now);
            wcscpy(want, both);
        }
        if (set_fstring(row + off_detail, want))
            done++;
    }
    return done;
}

static foreground_fn g_real_foreground;

static void on_frame(void)
{
    static int ready, logged;
    void *ui, *menu, *list;
    int n;

    if (!ready) {
        ready = check_names() ? 1 : -1;
        if (ready < 0)
            log_line("names: the engine's name list does not look as expected - the Rewards Box keeps its own text");
    }
    if (ready < 0)
        return;
    ui = object_at(object_at(world_info(), L"Game"), L"mUIManager");
    menu = ui ? object_at(ui, L"mPresentBoxMenu") : NULL;
    list = menu ? object_at(menu, L"mPresentBoxItemList") : NULL;
    if (!list)
        return;
    n = label_rows(list);
    if (n && logged < 5) {
        logged++;
        log_line("names: %d Rewards Box rows named", n);
    }
}

/* Stands in for GetForegroundWindow. The game's main loop calls it once a frame; that call - and
 * only that one - also runs the plugin's frame work (through any other plugins' hooks of it). */
#define FRAME_SEARCH 2048

static HWND WINAPI foreground_hook(void)
{
    static int logged;
    HWND h = g_real_foreground();
    void **sp = __builtin_frame_address(0);
    void *want = g_pc.frame_call + 6;
    int i;

    if (__builtin_return_address(0) == want) {
        if (!logged++)
            log_line("names: frame loop reached (called by the game itself)");
        on_frame();
        return h;
    }
    for (i = 0; i < FRAME_SEARCH; i++) {
        if ((i & 511) == 0 && !readable(sp + i, 512 * sizeof *sp))
            break;
        if (sp[i] == want) {
            if (!logged++)
                log_line("names: frame loop reached (through other plugins' hooks, %d stack slots up)", i);
            on_frame();
            break;
        }
    }
    return h;
}

static void start_names(void)
{
    DWORD old;
    int n;

    if (!(g_names_on = read_const("LID_DUSTIN_NAMES", 1) != 0)) {
        log_line("names: off (LID_DUSTIN_NAMES 0) - the Rewards Box keeps its own text");
        return;
    }
    if (!engine_ok(&g_pc)) {
        log_line("names: the engine code was not found (world %d, names %d, frame %d, name list %d, realloc %d) - "
                 "the Rewards Box keeps its own text", g_pc.gworld != NULL, g_pc.fname != NULL,
                 g_pc.frame_import != NULL, g_pc.names != NULL, g_pc.realloc_fn != NULL);
        return;
    }
    if ((n = load_names()) == 0) {
        log_line("names: masters.db gave no item names - the Rewards Box keeps its own text");
        return;
    }
    if (!readable(g_pc.frame_import, 8) || !*g_pc.frame_import ||
        !VirtualProtect(g_pc.frame_import, 8, PAGE_READWRITE, &old)) {
        log_line("names: could not hook the frame loop - the Rewards Box keeps its own text");
        return;
    }
    g_real_foreground = (foreground_fn)*g_pc.frame_import;
    *g_pc.frame_import = (void *)foreground_hook;
    VirtualProtect(g_pc.frame_import, 8, old, &old);
    log_line("names: ready - %d item names; the Rewards Box rows name their items", n);
}

/* ---------------------------------------------------------------- start */

static int running_in_the_game(void)
{
    wchar_t exe[MAX_PATH];
    const wchar_t *name;
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);

    if (n == 0 || n >= MAX_PATH)
        return 0;
    name = wcsrchr(exe, L'\\');
    name = name ? name + 1 : exe;
    return _wcsicmp(name, L"BrgGame-Steam.exe") == 0;
}

static void own_paths(HINSTANCE inst)
{
    wchar_t *slash;
    DWORD n = GetModuleFileNameW(inst, g_log_path, MAX_PATH);

    slash = (n && n < MAX_PATH - 24) ? wcsrchr(g_log_path, L'\\') : NULL;
    if (!slash) {
        g_log_path[0] = 0;
        return;
    }
    wcscpy(slash + 1, L"lid-betterdustin5.log");
}

#ifndef LID_BETTERDUSTIN5_NO_DLLMAIN
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        own_paths(inst);
        if (!running_in_the_game())
            return TRUE;    /* some other program - change nothing */
        log_line("LiD Better Dustin5 lid-betterdustin5.dll " LID_DLL_VERSION " loaded");
        patch_game();
    }
    return TRUE;
}
#endif
