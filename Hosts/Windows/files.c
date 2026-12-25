#include "host.h"
#include "platform.h"
#include <winternl.h>
#include <stdlib.h>
#include <wchar.h>

/* Only pathname services are replaced. File, mapping and standard handles are
 * real Windows handles, so the guest uses the OS for all handle-based I/O.
 * NtCreateFile's relative root and OBJ_DONT_REPARSE avoid the check/open race
 * inherent in walking a path with GetFileAttributes/CreateFileW. */
#define VOLUME L"C:\\Tycoon"
#define JOURNAL L".host-whiteouts"
#define SEEDED L".host-seeded"
#define DIRECTORY_BUFFER 16384
#define NT_OPEN 1
#define NT_CREATE 2
#define NT_OPEN_IF 3
#define NT_DIRECTORY 0x00000001UL
#define NT_WRITE_THROUGH 0x00000002UL
#define NT_SEQUENTIAL 0x00000004UL
#define NT_NO_BUFFERING 0x00000008UL
#define NT_SYNCHRONOUS 0x00000020UL
#define NT_NON_DIRECTORY 0x00000040UL
#define NT_RANDOM 0x00000800UL
#define NT_BACKUP 0x00004000UL
#define NT_NO_REPARSE 0x00200000UL
#define OBJECT_NO_REPARSE 0x00001000UL

static NTSTATUS (NTAPI *native_create)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
static ULONG (WINAPI *native_error)(NTSTATUS);
static SRWLOCK files_lock = SRWLOCK_INIT;
static HANDLE game_directory, state_directory, journal;
static WCHAR game_final[WIN_PATH_CAP], state_final[WIN_PATH_CAP];
static WCHAR current_directory[WIN_PATH_CAP];
static bool initialized;

typedef struct Whiteout { struct Whiteout *next; WCHAR name[]; } Whiteout;
static Whiteout *whiteouts;
typedef struct {
    HANDLE handle;
    bool upper;
    BY_HANDLE_FILE_INFORMATION info;
} Resolved;
typedef struct {
    WIN32_FIND_DATAA data;
    WCHAR name[256];
    bool upper;
} FindEntry;
typedef struct Find {
    struct Find *next;
    HANDLE handle;
    FindEntry *entries;
    size_t count, position;
} Find;
static Find *finds;

static bool error(DWORD code) { SetLastError(code); return false; }
static bool missing(void)
{
    DWORD code = GetLastError();
    return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
}
static bool equal(const WCHAR *a, const WCHAR *b)
{
    return CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}
static bool starts(const WCHAR *a, const WCHAR *b)
{
    size_t n = wcslen(b);
    return wcslen(a) >= n && CompareStringOrdinal(a, (int)n, b, (int)n, TRUE) == CSTR_EQUAL;
}
static bool slash(WCHAR c) { return c == L'/' || c == L'\\'; }
static bool internal_name(const WCHAR *name) { return starts(name, L".host-"); }
static bool reserved_name(const WCHAR *name)
{
    size_t n = wcscspn(name, L".");
    while (n && name[n - 1] == L' ') --n;
    WCHAR base[9];
    if (n >= sizeof(base) / sizeof(*base)) return false;
    memcpy(base, name, n * sizeof(*base)); base[n] = 0;
    if (equal(base, L"CON") || equal(base, L"PRN") || equal(base, L"AUX") ||
        equal(base, L"NUL") || equal(base, L"CLOCK$") || equal(base, L"CONIN$") || equal(base, L"CONOUT$")) return true;
    if (n != 4 || (!starts(base, L"COM") && !starts(base, L"LPT"))) return false;
    return (base[3] >= L'1' && base[3] <= L'9') || base[3] == 0xb9 || base[3] == 0xb2 || base[3] == 0xb3;
}
static bool component_ok(const WCHAR *name, bool wildcards)
{
    size_t n = wcslen(name);
    if (!n || n > 255) return error(n ? ERROR_FILENAME_EXCED_RANGE : ERROR_INVALID_NAME);
    if (internal_name(name) || reserved_name(name)) return error(ERROR_ACCESS_DENIED);
    for (size_t i = 0; i < n; ++i)
        if (name[i] < 32 || wcschr(L":\"<>|", name[i]) || (!wildcards && wcschr(L"*?", name[i])))
            return error(ERROR_INVALID_NAME);
    return true;
}
static bool append(WCHAR *path, const WCHAR *name)
{
    size_t n = wcslen(path), m = wcslen(name);
    if (n + (n != 0) + m >= WIN_PATH_CAP) return error(ERROR_FILENAME_EXCED_RANGE);
    if (n) path[n++] = L'\\';
    memcpy(path + n, name, (m + 1) * sizeof(*name));
    return true;
}

/* Guest ANSI names are interpreted in the real Windows ANSI codepage, then
 * normalized in UTF-16. No host absolute, UNC, device or stream name survives.
 * A rooted name means the virtual root; C:foo is relative to our virtual cwd. */
static bool normalize_wide(const WCHAR *guest, WCHAR *out, bool wildcards)
{
    if (!guest || !*guest) return error(ERROR_FILE_NOT_FOUND);
    const WCHAR *p = guest;
    bool absolute = false;
    if (p[1] == L':') {
        if (p[0] != L'C' && p[0] != L'c') return error(ERROR_ACCESS_DENIED);
        p += 2;
        if (slash(*p)) {
            absolute = true;
            if (slash(p[1])) return error(ERROR_ACCESS_DENIED);
            ++p;
            if (wcslen(p) < 6 || CompareStringOrdinal(p, 6, L"Tycoon", 6, TRUE) != CSTR_EQUAL ||
                (p[6] && !slash(p[6]))) return error(ERROR_ACCESS_DENIED);
            p += 6;
        }
    } else if (slash(*p)) {
        if (slash(p[1])) return error(ERROR_ACCESS_DENIED);
        absolute = true; ++p;
    }
    if (absolute) out[0] = 0; else wcscpy(out, current_directory);
    while (*p) {
        while (slash(*p)) ++p;
        if (!*p) break;
        const WCHAR *first = p;
        while (*p && !slash(*p)) ++p;
        size_t n = (size_t)(p - first);
        if (n == 1 && first[0] == L'.') continue;
        if (n == 2 && first[0] == L'.' && first[1] == L'.') {
            WCHAR *last = wcsrchr(out, L'\\');
            if (last) *last = 0;
            else if (*out) *out = 0;
            else return error(ERROR_ACCESS_DENIED);
            continue;
        }
        while (n && (first[n - 1] == L' ' || first[n - 1] == L'.')) --n;
        if (n > 255) return error(ERROR_FILENAME_EXCED_RANGE);
        WCHAR part[256];
        memcpy(part, first, n * sizeof(*part)); part[n] = 0;
        if (!component_ok(part, wildcards) || !append(out, part)) return false;
    }
    return true;
}
static bool normalize(const char *guest, WCHAR *out, bool wildcards)
{
    if (!guest || !*guest) return error(ERROR_FILE_NOT_FOUND);
    WCHAR input[WIN_PATH_CAP];
    if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, guest, -1, input, WIN_PATH_CAP)) return false;
    return normalize_wide(input, out, wildcards);
}
static bool private_name(const WCHAR *name)
{
    return equal(name, L"config.cfg") ||
        (starts(name, L"saves") && (!name[5] || name[5] == L'\\')) ||
        (starts(name, L"profiles") && (!name[8] || name[8] == L'\\'));
}
static bool hidden_lower(const WCHAR *name)
{
    if (private_name(name)) return true;
    for (Whiteout *w = whiteouts; w; w = w->next) {
        size_t n = wcslen(w->name);
        if (starts(name, w->name) && (!name[n] || name[n] == L'\\')) return true;
    }
    return false;
}
static bool inspect(HANDLE handle, bool mutating, BY_HANDLE_FILE_INFORMATION *info)
{
    BY_HANDLE_FILE_INFORMATION local;
    if (!info) info = &local;
    if (!GetFileInformationByHandle(handle, info)) return false;
    if (GetFileType(handle) != FILE_TYPE_DISK || (info->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        (mutating && !(info->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && info->nNumberOfLinks != 1))
        return error(ERROR_ACCESS_DENIED);
    return true;
}
/* Expand short aliases before accepting an opened object. Otherwise an 8.3
 * alias could bypass the reserved .host- metadata namespace. */
static bool check_namespace(HANDLE handle, HANDLE root, const WCHAR *requested)
{
    WCHAR path[WIN_PATH_CAP];
    DWORD length = GetFinalPathNameByHandleW(handle, path, WIN_PATH_CAP, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!length) return false;
    if (length >= WIN_PATH_CAP) return error(ERROR_FILENAME_EXCED_RANGE);
    const WCHAR *base = root == state_directory ? state_final : game_final;
    size_t n = wcslen(base);
    if (!starts(path, base) || (path[n] && path[n] != L'\\')) return error(ERROR_ACCESS_DENIED);
    /* Host-owned metadata calls use their literal private names. */
    if (internal_name(requested)) return true;
    WCHAR *part = path + n;
    while (*part) {
        while (*part == L'\\') ++part;
        if (!*part) break;
        WCHAR *end = wcschr(part, L'\\');
        if (end) *end = 0;
        if (internal_name(part)) return error(ERROR_ACCESS_DENIED);
        if (!end) break;
        part = end + 1;
    }
    return true;
}
static HANDLE open_relative(HANDLE root, const WCHAR *name, DWORD access, DWORD share,
                            ULONG disposition, DWORD attributes, ULONG options, bool inherit,
                            bool mutating, bool *created)
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    if (!*name) {
        if (mutating || disposition != NT_OPEN) { error(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
        if (!DuplicateHandle(GetCurrentProcess(), root, GetCurrentProcess(), &handle, 0, inherit, DUPLICATE_SAME_ACCESS))
            return INVALID_HANDLE_VALUE;
        if (created) *created = false;
        return handle;
    }
    size_t length = wcslen(name);
    if (length > 32766) { error(ERROR_FILENAME_EXCED_RANGE); return INVALID_HANDLE_VALUE; }
    UNICODE_STRING text = {(USHORT)(length * sizeof(WCHAR)), (USHORT)(length * sizeof(WCHAR)), (PWSTR)name};
    OBJECT_ATTRIBUTES object = {sizeof(object), root, &text,
        OBJ_CASE_INSENSITIVE | OBJECT_NO_REPARSE | (inherit ? OBJ_INHERIT : 0), NULL, NULL};
    IO_STATUS_BLOCK status;
    NTSTATUS result = native_create(&handle, access, &object, &status, NULL,
        attributes, share, disposition, options | NT_NO_REPARSE, NULL, 0);
    if (result < 0) {
        /* STATUS_REPARSE_POINT_ENCOUNTERED must not turn into a lower lookup. */
        SetLastError((ULONG)result == 0xc000050bUL ? ERROR_ACCESS_DENIED : native_error(result));
        return INVALID_HANDLE_VALUE;
    }
    if (!inspect(handle, mutating, NULL) || !check_namespace(handle, root, name)) {
        DWORD code = GetLastError(); CloseHandle(handle); SetLastError(code); return INVALID_HANDLE_VALUE;
    }
    if (created) *created = status.Information == 2; /* FILE_CREATED */
    return handle;
}
static HANDLE open_read(HANDLE root, const WCHAR *name, DWORD access, bool directory)
{
    return open_relative(root, name, access | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NT_OPEN, 0,
        NT_SYNCHRONOUS | NT_BACKUP | (directory ? NT_DIRECTORY : 0), false, false, NULL);
}
static bool resolve(const WCHAR *name, Resolved *r)
{
    r->upper = true;
    r->handle = open_read(state_directory, name, FILE_READ_ATTRIBUTES, false);
    if (r->handle == INVALID_HANDLE_VALUE) {
        if (!missing() || hidden_lower(name)) return false;
        r->upper = false;
        r->handle = open_read(game_directory, name, FILE_READ_ATTRIBUTES, false);
        if (r->handle == INVALID_HANDLE_VALUE) return false;
    }
    if (GetFileInformationByHandle(r->handle, &r->info)) return true;
    DWORD code = GetLastError(); CloseHandle(r->handle); SetLastError(code); return false;
}
static void close_resolved(Resolved *r) { CloseHandle(r->handle); }
static bool make_directory(const WCHAR *name)
{
    HANDLE h = open_relative(state_directory, name, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NT_OPEN_IF, FILE_ATTRIBUTE_DIRECTORY,
        NT_DIRECTORY | NT_SYNCHRONOUS, false, true, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h); return true;
}

/* Only existing virtual parents are materialized. A guest still has to use
 * CreateDirectory to introduce directories that are absent from both layers. */
static bool ensure_parents(const WCHAR *name)
{
    WCHAR parent[WIN_PATH_CAP]; wcscpy(parent, name);
    for (WCHAR *p = parent; *p; ++p) {
        if (*p != L'\\') continue;
        *p = 0;
        HANDLE h = open_read(state_directory, parent, FILE_READ_ATTRIBUTES, true);
        if (h == INVALID_HANDLE_VALUE) {
            if (!missing() || hidden_lower(parent)) return false;
            h = open_read(game_directory, parent, FILE_READ_ATTRIBUTES, true);
            if (h == INVALID_HANDLE_VALUE) return false;
            CloseHandle(h);
            if (!make_directory(parent)) return false;
        } else CloseHandle(h);
        *p = L'\\';
    }
    return true;
}
static bool copy_file(const WCHAR *name)
{
    HANDLE source = open_read(game_directory, name, GENERIC_READ | FILE_READ_ATTRIBUTES, false);
    if (source == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(source, &info)) {
        DWORD code = GetLastError(); CloseHandle(source); return error(code);
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        CloseHandle(source); return error(ERROR_ACCESS_DENIED);
    }
    HANDLE target = open_relative(state_directory, name,
        GENERIC_WRITE | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE, 0, NT_CREATE,
        info.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE),
        NT_NON_DIRECTORY | NT_SYNCHRONOUS, false, true, NULL);
    if (target == INVALID_HANDLE_VALUE) {
        DWORD code = GetLastError(); CloseHandle(source);
        if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) return true;
        return error(code);
    }
    char buffer[65536]; bool ok = true;
    for (;;) {
        DWORD got, wrote;
        if (!ReadFile(source, buffer, sizeof(buffer), &got, NULL)) { ok = false; break; }
        if (!got) break;
        DWORD offset = 0;
        while (offset < got) {
            if (!WriteFile(target, buffer + offset, got - offset, &wrote, NULL) || !wrote) {
                if (!GetLastError()) SetLastError(ERROR_WRITE_FAULT);
                ok = false; break;
            }
            offset += wrote;
        }
        if (!ok) break;
    }
    if (ok) ok = SetFileTime(target, &info.ftCreationTime, &info.ftLastAccessTime, &info.ftLastWriteTime) && FlushFileBuffers(target);
    DWORD code = GetLastError();
    if (!ok) { FILE_DISPOSITION_INFO remove = {TRUE}; SetFileInformationByHandle(target, FileDispositionInfo, &remove, sizeof(remove)); }
    CloseHandle(target); CloseHandle(source); SetLastError(code); return ok;
}
static bool promote(const WCHAR *name, bool preserve)
{
    if (!*name) return error(ERROR_ACCESS_DENIED);
    Resolved old;
    bool exists = resolve(name, &old);
    if (!exists && !missing()) return false;
    if (exists && old.upper) {
        bool ok = inspect(old.handle, true, NULL);
        DWORD code = GetLastError(); close_resolved(&old); SetLastError(code); return ok;
    }
    bool directory = exists && (old.info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    if (exists) close_resolved(&old);
    if (!ensure_parents(name)) return false;
    if (!exists || !preserve) return true;
    return directory ? make_directory(name) : copy_file(name);
}
static bool remember_whiteout(const WCHAR *name)
{
    size_t n = wcslen(name);
    Whiteout *w = malloc(sizeof(*w) + (n + 1) * sizeof(WCHAR));
    if (!w) return error(ERROR_NOT_ENOUGH_MEMORY);
    memcpy(w->name, name, (n + 1) * sizeof(WCHAR)); w->next = whiteouts; whiteouts = w;
    return true;
}
static bool add_whiteout(const WCHAR *name)
{
    if (hidden_lower(name)) return true;
    size_t n = wcslen(name);
    Whiteout *w = malloc(sizeof(*w) + (n + 1) * sizeof(WCHAR));
    if (!w) return error(ERROR_NOT_ENOUGH_MEMORY);
    memcpy(w->name, name, (n + 1) * sizeof(WCHAR));
    DWORD size = (DWORD)((n + 1) * sizeof(WCHAR)), wrote;
    LARGE_INTEGER end;
    if (!GetFileSizeEx(journal, &end) || !SetFilePointerEx(journal, end, NULL, FILE_BEGIN)) {
        DWORD code = GetLastError(); free(w); return error(code);
    }
    if (!WriteFile(journal, &size, sizeof(size), &wrote, NULL) || wrote != sizeof(size) ||
        !WriteFile(journal, name, size, &wrote, NULL) || wrote != size || !FlushFileBuffers(journal)) {
        DWORD code = GetLastError();
        SetFilePointerEx(journal, end, NULL, FILE_BEGIN); SetEndOfFile(journal);
        free(w); return error(code ? code : ERROR_WRITE_FAULT);
    }
    w->next = whiteouts; whiteouts = w; return true;
}

static bool wildcard(const WCHAR *pattern, const WCHAR *name)
{
    if (equal(pattern, L"*.*")) pattern = L"*";
    const WCHAR *star = NULL, *retry = NULL;
    while (*name) {
        if (*pattern == L'*') { star = pattern++; retry = name; }
        else if (*pattern == L'?' || (*pattern && CompareStringOrdinal(pattern, 1, name, 1, TRUE) == CSTR_EQUAL)) { ++pattern; ++name; }
        else if (star) { pattern = star + 1; name = ++retry; }
        else return false;
    }
    while (*pattern == L'*') ++pattern;
    return !*pattern || !wcscmp(pattern, L".") || !wcscmp(pattern, L".*");
}
static bool ansi_name(const WCHAR *name, char *out, int capacity)
{
    BOOL substituted = FALSE;
    UINT page = GetACP();
    int result = WideCharToMultiByte(page, page == CP_UTF8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS,
        name, -1, out, capacity, NULL, page == CP_UTF8 ? NULL : &substituted);
    return result != 0 && !substituted;
}
typedef bool (*DirectoryEntry)(const FILE_ID_BOTH_DIR_INFO *, void *);
static bool enumerate(HANDLE directory, DirectoryEntry entry, void *context)
{
    /* Seeding recurses while retaining the parent's enumeration page. Keep
     * these pages off the Windows thread's small default stack. */
    void *buffer = malloc(DIRECTORY_BUFFER);
    if (!buffer) return error(ERROR_NOT_ENOUGH_MEMORY);
    FILE_INFO_BY_HANDLE_CLASS kind = FileIdBothDirectoryRestartInfo;
    bool ok;
    for (;;) {
        if (!GetFileInformationByHandleEx(directory, kind, buffer, DIRECTORY_BUFFER)) {
            ok = GetLastError() == ERROR_NO_MORE_FILES; break;
        }
        kind = FileIdBothDirectoryInfo;
        FILE_ID_BOTH_DIR_INFO *item = buffer;
        ok = true;
        for (;;) {
            if (!entry(item, context)) { ok = false; break; }
            if (!item->NextEntryOffset) break;
            item = (void *)((char *)item + item->NextEntryOffset);
        }
        if (!ok) break;
    }
    DWORD code = GetLastError(); free(buffer); SetLastError(code); return ok;
}
static bool entry_name(const FILE_ID_BOTH_DIR_INFO *entry, WCHAR *name)
{
    size_t n = entry->FileNameLength / sizeof(WCHAR);
    if (!n || n > 255) return false;
    memcpy(name, entry->FileName, n * sizeof(WCHAR)); name[n] = 0;
    return wcscmp(name, L".") && wcscmp(name, L"..") && !internal_name(name);
}
typedef struct {
    const WCHAR *directory, *pattern;
    bool upper;
    FindEntry *entries;
    size_t count, capacity;
} Collect;
static bool collect_entry(const FILE_ID_BOTH_DIR_INFO *item, void *context)
{
    Collect *c = context;
    WCHAR name[256];
    if (!entry_name(item, name) || (item->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !wildcard(c->pattern, name)) return true;
    if (!c->upper) {
        WCHAR path[WIN_PATH_CAP]; wcscpy(path, c->directory);
        if (!append(path, name)) return false;
        if (hidden_lower(path)) return true;
        HANDLE shadow = open_read(state_directory, path, FILE_READ_ATTRIBUTES, false);
        if (shadow != INVALID_HANDLE_VALUE) { CloseHandle(shadow); return true; }
        if (!missing()) return true; /* An unsafe upper entry still masks lower. */
    }
    FindEntry next = {0}; wcscpy(next.name, name); next.upper = c->upper;
    if (!ansi_name(name, next.data.cFileName, sizeof(next.data.cFileName))) return true;
    if (item->ShortNameLength > 0 && (size_t)item->ShortNameLength / sizeof(WCHAR) <= 12) {
        WCHAR short_name[13];
        size_t length = (size_t)item->ShortNameLength / sizeof(WCHAR);
        memcpy(short_name, item->ShortName, length * sizeof(WCHAR)); short_name[length] = 0;
        if (!ansi_name(short_name, next.data.cAlternateFileName, sizeof(next.data.cAlternateFileName))) next.data.cAlternateFileName[0] = 0;
    }
    next.data.dwFileAttributes = item->FileAttributes & ~(c->upper ? 0 : FILE_ATTRIBUTE_READONLY);
    next.data.ftCreationTime.dwLowDateTime = item->CreationTime.LowPart;
    next.data.ftCreationTime.dwHighDateTime = item->CreationTime.HighPart;
    next.data.ftLastAccessTime.dwLowDateTime = item->LastAccessTime.LowPart;
    next.data.ftLastAccessTime.dwHighDateTime = item->LastAccessTime.HighPart;
    next.data.ftLastWriteTime.dwLowDateTime = item->LastWriteTime.LowPart;
    next.data.ftLastWriteTime.dwHighDateTime = item->LastWriteTime.HighPart;
    if (!(item->FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        next.data.nFileSizeLow = item->EndOfFile.LowPart;
        next.data.nFileSizeHigh = item->EndOfFile.HighPart;
    }
    if (c->count == c->capacity) {
        size_t capacity = c->capacity ? c->capacity * 2 : 16;
        if (capacity > SIZE_MAX / sizeof(*c->entries)) return error(ERROR_NOT_ENOUGH_MEMORY);
        FindEntry *larger = realloc(c->entries, capacity * sizeof(*larger));
        if (!larger) return error(ERROR_NOT_ENOUGH_MEMORY);
        c->entries = larger; c->capacity = capacity;
    }
    c->entries[c->count++] = next; return true;
}
static int compare_entries(const void *a, const void *b)
{
    const FindEntry *x = a, *y = b;
    int order = CompareStringOrdinal(x->name, -1, y->name, -1, TRUE) - CSTR_EQUAL;
    return order ? order : (int)y->upper - (int)x->upper;
}
static bool collect(const WCHAR *name, const WCHAR *pattern, Collect *c, HANDLE *retained)
{
    memset(c, 0, sizeof(*c)); c->directory = name; c->pattern = pattern;
    *retained = INVALID_HANDLE_VALUE;
    for (unsigned layer = 0; layer < 2; ++layer) {
        if (layer && hidden_lower(name)) continue;
        HANDLE h = open_read(layer ? game_directory : state_directory, name, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, true);
        if (h == INVALID_HANDLE_VALUE) {
            if (missing() || (layer && *retained != INVALID_HANDLE_VALUE &&
                (GetLastError() == ERROR_DIRECTORY || GetLastError() == ERROR_ACCESS_DENIED))) continue;
            goto fail;
        }
        c->upper = !layer;
        bool ok = enumerate(h, collect_entry, c);
        DWORD code = GetLastError();
        if (*retained == INVALID_HANDLE_VALUE && ok) *retained = h; else CloseHandle(h);
        if (!ok) { SetLastError(code); goto fail; }
    }
    if (*retained == INVALID_HANDLE_VALUE) { SetLastError(ERROR_PATH_NOT_FOUND); goto fail; }
    if (c->count > 1) qsort(c->entries, c->count, sizeof(*c->entries), compare_entries);
    size_t used = 0;
    for (size_t i = 0; i < c->count; ++i)
        if (!used || !equal(c->entries[used - 1].name, c->entries[i].name)) c->entries[used++] = c->entries[i];
    c->count = used; return true;
fail: {
    DWORD code = GetLastError();
    if (*retained != INVALID_HANDLE_VALUE) CloseHandle(*retained);
    free(c->entries); c->entries = NULL; SetLastError(code); return false;
}
}

typedef struct { WCHAR *path; unsigned depth; } Seed;
static bool seed_directory(Seed *seed);
static bool seed_entry(const FILE_ID_BOTH_DIR_INFO *entry, void *context)
{
    Seed *seed = context;
    WCHAR name[256];
    if (!entry_name(entry, name)) return true;
    if ((entry->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !component_ok(name, false)) return error(ERROR_ACCESS_DENIED);
    size_t end = wcslen(seed->path);
    if (!append(seed->path, name)) return false;
    bool ok;
    HANDLE existing = open_read(state_directory, seed->path, FILE_READ_ATTRIBUTES, false);
    if (existing != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info;
        ok = inspect(existing, true, &info);
        if (ok && !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != !!(entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ok = error(ERROR_ACCESS_DENIED);
        CloseHandle(existing);
    } else ok = missing();
    if (ok && (entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        if (++seed->depth > 128) ok = error(ERROR_FILENAME_EXCED_RANGE);
        else ok = make_directory(seed->path) && seed_directory(seed);
        --seed->depth;
    } else if (ok && existing == INVALID_HANDLE_VALUE) ok = copy_file(seed->path);
    DWORD code = GetLastError(); seed->path[end] = 0; SetLastError(code); return ok;
}
static bool seed_directory(Seed *seed)
{
    HANDLE source = open_read(game_directory, seed->path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, true);
    if (source == INVALID_HANDLE_VALUE) return missing();
    bool ok = enumerate(source, seed_entry, seed);
    DWORD code = GetLastError(); CloseHandle(source); SetLastError(code); return ok;
}

void host_files_init(void)
{
    AcquireSRWLockExclusive(&files_lock);
    if (initialized) { ReleaseSRWLockExclusive(&files_lock); return; }
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    native_create = (void *)GetProcAddress(ntdll, "NtCreateFile");
    native_error = (void *)GetProcAddress(ntdll, "RtlNtStatusToDosError");
    if (!native_create || !native_error) host_fail("Cannot initialize Windows file services");
    game_directory = CreateFileW(game_root, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    state_directory = CreateFileW(state_root, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (game_directory == INVALID_HANDLE_VALUE || state_directory == INVALID_HANDLE_VALUE ||
        !inspect(game_directory, false, NULL) || !inspect(state_directory, false, NULL))
        host_fail("Cannot open isolated file roots (%lu)", (unsigned long)GetLastError());
    DWORD game_length = GetFinalPathNameByHandleW(game_directory, game_final, WIN_PATH_CAP, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    DWORD state_length = GetFinalPathNameByHandleW(state_directory, state_final, WIN_PATH_CAP, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!game_length || game_length >= WIN_PATH_CAP || !state_length || state_length >= WIN_PATH_CAP)
        host_fail("Cannot resolve isolated file roots (%lu)", (unsigned long)GetLastError());
    journal = open_relative(state_directory, JOURNAL,
        GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, FILE_SHARE_READ, NT_OPEN_IF,
        FILE_ATTRIBUTE_HIDDEN, NT_NON_DIRECTORY | NT_SYNCHRONOUS | NT_WRITE_THROUGH, false, true, NULL);
    if (journal == INVALID_HANDLE_VALUE) host_fail("Cannot open file overlay metadata (%lu)", (unsigned long)GetLastError());
    for (;;) {
        DWORD size, got;
        if (!ReadFile(journal, &size, sizeof(size), &got, NULL)) host_fail("Cannot read file overlay metadata");
        if (!got) break;
        if (got != sizeof(size) || size < 2 * sizeof(WCHAR) || size > WIN_PATH_CAP * sizeof(WCHAR) || size % sizeof(WCHAR))
            host_fail("Invalid file overlay metadata");
        WCHAR name[WIN_PATH_CAP], normalized[WIN_PATH_CAP];
        if (!ReadFile(journal, name, size, &got, NULL) || got != size || name[size / sizeof(WCHAR) - 1] ||
            wcslen(name) + 1 != size / sizeof(WCHAR) || !normalize_wide(name, normalized, false) || wcscmp(name, normalized) ||
            !remember_whiteout(name)) host_fail("Invalid file overlay metadata");
    }
    HANDLE marker = open_read(state_directory, SEEDED, FILE_READ_ATTRIBUTES, false);
    if (marker == INVALID_HANDLE_VALUE) {
        if (!missing()) host_fail("Cannot inspect private file seed (%lu)", (unsigned long)GetLastError());
        WCHAR path[WIN_PATH_CAP]; Seed seed = {path, 0};
        wcscpy(path, L"saves");
        if (!make_directory(path) || !seed_directory(&seed)) host_fail("Cannot seed private saves (%lu)", (unsigned long)GetLastError());
        wcscpy(path, L"profiles");
        if (!make_directory(path) || !seed_directory(&seed)) host_fail("Cannot seed private profiles (%lu)", (unsigned long)GetLastError());
        marker = open_relative(state_directory, SEEDED, GENERIC_WRITE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
            FILE_SHARE_READ, NT_CREATE, FILE_ATTRIBUTE_HIDDEN, NT_NON_DIRECTORY | NT_SYNCHRONOUS | NT_WRITE_THROUGH, false, true, NULL);
        if (marker == INVALID_HANDLE_VALUE || !FlushFileBuffers(marker)) host_fail("Cannot finish private file seed (%lu)", (unsigned long)GetLastError());
    } else if (!inspect(marker, true, NULL)) host_fail("Invalid private file seed");
    CloseHandle(marker);
    initialized = true;
    ReleaseSRWLockExclusive(&files_lock);
}

bool host_path(const char *guest, char *output, size_t capacity, bool writing)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP], path[WIN_PATH_CAP]; Resolved r;
    bool ok = output && capacity && normalize(guest, name, false);
    if (!output || !capacity) SetLastError(ERROR_INVALID_PARAMETER);
    if (ok && writing) ok = promote(name, true);
    if (ok) {
        bool exists = resolve(name, &r);
        if (!exists && (!writing || !missing())) ok = false;
        else {
            bool upper = writing || r.upper;
            if (exists) {
                if (writing) ok = inspect(r.handle, true, NULL);
                DWORD code = GetLastError(); close_resolved(&r); SetLastError(code);
            }
            if (ok) ok = win_path(path, upper ? state_root : game_root, name);
            if (ok) {
                int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, NULL, 0, NULL, NULL);
                if (!needed) ok = false;
                else if ((size_t)needed > capacity) ok = error(ERROR_INSUFFICIENT_BUFFER);
                else ok = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, output, needed, NULL, NULL) != 0;
            }
        }
    }
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}

static HANDLE WINAPI host_CreateFileA(LPCSTR guest, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                                      DWORD disposition, DWORD flags, HANDLE template_file)
{
    const DWORD allowed_access = GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL |
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_READ_EA | FILE_WRITE_EA | FILE_EXECUTE |
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE | READ_CONTROL | DELETE;
    const DWORD allowed_flags = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
        FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OVERLAPPED |
        FILE_FLAG_NO_BUFFERING | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_BACKUP_SEMANTICS |
        FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT;
    if ((access & ~allowed_access) || (flags & ~allowed_flags) ||
        (share & ~(FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)) ||
        (security && security->lpSecurityDescriptor) || template_file) {
        error(ERROR_NOT_SUPPORTED); return INVALID_HANDLE_VALUE;
    }
    if (disposition < CREATE_NEW || disposition > TRUNCATE_EXISTING) { error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
    bool mutating = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE)) ||
        disposition != OPEN_EXISTING || (flags & FILE_FLAG_DELETE_ON_CLOSE);
    if ((flags & FILE_FLAG_DELETE_ON_CLOSE) && !(access & (DELETE | GENERIC_ALL))) { error(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
    if ((disposition == CREATE_ALWAYS || disposition == TRUNCATE_EXISTING) && !(access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA))) {
        error(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE;
    }
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; Resolved old;
    HANDLE result = INVALID_HANDLE_VALUE;
    if (!normalize(guest, name, false)) goto done;
    bool exists = resolve(name, &old);
    if (!exists && !missing()) goto done;
    bool upper = exists && old.upper;
    bool directory = exists && (old.info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    if (exists) close_resolved(&old);
    if (exists && disposition == CREATE_NEW) { SetLastError(ERROR_FILE_EXISTS); goto done; }
    if (!exists && (disposition == OPEN_EXISTING || disposition == TRUNCATE_EXISTING)) { SetLastError(ERROR_FILE_NOT_FOUND); goto done; }
    if (directory && (!(flags & FILE_FLAG_BACKUP_SEMANTICS) || disposition != OPEN_EXISTING || mutating)) {
        SetLastError(ERROR_ACCESS_DENIED); goto done;
    }
    if (mutating) {
        if (!promote(name, disposition != CREATE_ALWAYS && disposition != TRUNCATE_EXISTING)) goto done;
        upper = true;
    }
    ULONG options = NT_BACKUP;
    if (!(flags & FILE_FLAG_OVERLAPPED)) { options |= NT_SYNCHRONOUS; access |= SYNCHRONIZE; }
    if (!(flags & FILE_FLAG_BACKUP_SEMANTICS)) options |= NT_NON_DIRECTORY;
    if (flags & FILE_FLAG_WRITE_THROUGH) options |= NT_WRITE_THROUGH;
    if (flags & FILE_FLAG_NO_BUFFERING) options |= NT_NO_BUFFERING;
    if (flags & FILE_FLAG_RANDOM_ACCESS) options |= NT_RANDOM;
    if (flags & FILE_FLAG_SEQUENTIAL_SCAN) options |= NT_SEQUENTIAL;
    bool created = false;
    ULONG create = disposition == CREATE_NEW ? NT_CREATE :
        disposition == OPEN_ALWAYS || disposition == CREATE_ALWAYS ? NT_OPEN_IF : NT_OPEN;
    /* A lower-only CREATE_ALWAYS deliberately did not copy its old contents. */
    if (mutating && exists && disposition == TRUNCATE_EXISTING) create = NT_OPEN_IF;
    result = open_relative(upper ? state_directory : game_directory, name, access, share, create,
        flags & 0xffff, options, security && security->bInheritHandle, mutating, &created);
    if (result == INVALID_HANDLE_VALUE) goto done;
    if ((disposition == CREATE_ALWAYS || disposition == TRUNCATE_EXISTING) && !created) {
        LARGE_INTEGER zero = {0};
        if (!SetFilePointerEx(result, zero, NULL, FILE_BEGIN) || !SetEndOfFile(result)) goto close_failure;
    }
    if (flags & FILE_FLAG_DELETE_ON_CLOSE) {
        if (!add_whiteout(name)) goto close_failure;
        FILE_DISPOSITION_INFO remove = {TRUE};
        if (!SetFileInformationByHandle(result, FileDispositionInfo, &remove, sizeof(remove))) goto close_failure;
    }
    SetLastError(exists && (disposition == CREATE_ALWAYS || disposition == OPEN_ALWAYS) ? ERROR_ALREADY_EXISTS : ERROR_SUCCESS);
    goto done;
close_failure: {
    DWORD code = GetLastError(); CloseHandle(result); result = INVALID_HANDLE_VALUE; SetLastError(code);
}
done: {
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return result;
}
}
static DWORD WINAPI host_GetFileAttributesA(LPCSTR guest)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; Resolved r; DWORD result = INVALID_FILE_ATTRIBUTES;
    if (normalize(guest, name, false) && resolve(name, &r)) {
        result = r.info.dwFileAttributes & ~(r.upper ? 0 : FILE_ATTRIBUTE_READONLY); close_resolved(&r);
    }
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return result;
}
static BOOL WINAPI host_SetFileAttributesA(LPCSTR guest, DWORD attributes)
{
    const DWORD supported = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
        FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_DIRECTORY;
    if (attributes & ~supported) return error(ERROR_NOT_SUPPORTED);
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; Resolved r; BOOL ok = FALSE;
    if (!normalize(guest, name, false) || !resolve(name, &r)) goto done;
    close_resolved(&r);
    if (!promote(name, true)) goto done;
    HANDLE h = open_relative(state_directory, name, FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NT_OPEN, 0, NT_BACKUP | NT_SYNCHRONOUS, false, true, NULL);
    if (h == INVALID_HANDLE_VALUE) goto done;
    FILE_BASIC_INFO basic = {0};
    basic.FileAttributes = attributes & ~FILE_ATTRIBUTE_DIRECTORY;
    if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    ok = SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof(basic));
    { DWORD code = GetLastError(); CloseHandle(h); SetLastError(code); }
done: {
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
}
static HANDLE WINAPI host_FindFirstFileA(LPCSTR guest, LPWIN32_FIND_DATAA data)
{
    if (!data) { error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP], pattern[256]; HANDLE result = INVALID_HANDLE_VALUE;
    if (!normalize(guest, name, true)) goto done;
    WCHAR *last = wcsrchr(name, L'\\');
    const WCHAR *base = last ? last + 1 : name;
    if (!*base || wcslen(base) > 255) { SetLastError(ERROR_INVALID_NAME); goto done; }
    wcscpy(pattern, base);
    if (last) *last = 0; else *name = 0;
    if (wcspbrk(name, L"*?")) { SetLastError(ERROR_INVALID_NAME); goto done; }
    Collect c; HANDLE handle;
    if (!collect(name, pattern, &c, &handle)) goto done;
    if (!c.count) { CloseHandle(handle); free(c.entries); SetLastError(ERROR_FILE_NOT_FOUND); goto done; }
    Find *find = malloc(sizeof(*find));
    if (!find) { CloseHandle(handle); free(c.entries); SetLastError(ERROR_NOT_ENOUGH_MEMORY); goto done; }
    find->handle = handle; find->entries = c.entries; find->count = c.count; find->position = 1;
    find->next = finds; finds = find; *data = c.entries[0].data; result = handle;
done: {
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return result;
}
}
static BOOL WINAPI host_FindNextFileA(HANDLE handle, LPWIN32_FIND_DATAA data)
{
    if (!data) return error(ERROR_INVALID_PARAMETER);
    AcquireSRWLockExclusive(&files_lock);
    Find *find = finds; while (find && find->handle != handle) find = find->next;
    BOOL ok = FALSE;
    if (!find) SetLastError(ERROR_INVALID_HANDLE);
    else if (find->position == find->count) SetLastError(ERROR_NO_MORE_FILES);
    else { *data = find->entries[find->position++].data; ok = TRUE; }
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
static BOOL WINAPI host_FindClose(HANDLE handle)
{
    AcquireSRWLockExclusive(&files_lock);
    Find **slot = &finds; while (*slot && (*slot)->handle != handle) slot = &(*slot)->next;
    BOOL ok = FALSE;
    if (!*slot) SetLastError(ERROR_INVALID_HANDLE);
    else {
        Find *find = *slot; *slot = find->next;
        ok = CloseHandle(handle); free(find->entries); free(find);
    }
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
static bool delete_name(const WCHAR *name, bool directory)
{
    if (!*name) return error(ERROR_ACCESS_DENIED);
    Resolved r;
    if (!resolve(name, &r)) return false;
    bool upper = r.upper;
    bool is_directory = (r.info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    DWORD attributes = r.info.dwFileAttributes;
    close_resolved(&r);
    if (directory != is_directory) return error(directory ? ERROR_DIRECTORY : ERROR_ACCESS_DENIED);
    if (!directory && upper && (attributes & FILE_ATTRIBUTE_READONLY)) return error(ERROR_ACCESS_DENIED);
    if (directory) {
        Collect c; HANDLE h;
        if (!collect(name, L"*", &c, &h)) return false;
        CloseHandle(h); size_t count = c.count; free(c.entries);
        if (count) return error(ERROR_DIR_NOT_EMPTY);
    }
    if (!upper) return add_whiteout(name);
    HANDLE h = open_relative(state_directory, name, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NT_OPEN, 0,
        NT_BACKUP | NT_SYNCHRONOUS | (directory ? NT_DIRECTORY : NT_NON_DIRECTORY), false, true, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = add_whiteout(name);
    if (ok) { FILE_DISPOSITION_INFO remove = {TRUE}; ok = SetFileInformationByHandle(h, FileDispositionInfo, &remove, sizeof(remove)); }
    DWORD code = GetLastError(); CloseHandle(h); SetLastError(code); return ok;
}
static BOOL WINAPI host_DeleteFileA(LPCSTR guest)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; BOOL ok = normalize(guest, name, false) && delete_name(name, false);
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
static BOOL WINAPI host_RemoveDirectoryA(LPCSTR guest)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; BOOL ok = normalize(guest, name, false) && delete_name(name, true);
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
static BOOL WINAPI host_CreateDirectoryA(LPCSTR guest, LPSECURITY_ATTRIBUTES security)
{
    if (security && security->lpSecurityDescriptor) return error(ERROR_NOT_SUPPORTED);
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; Resolved r; BOOL ok = FALSE;
    if (!normalize(guest, name, false)) goto done;
    if (resolve(name, &r)) { close_resolved(&r); SetLastError(ERROR_ALREADY_EXISTS); goto done; }
    if (!missing() || !ensure_parents(name)) goto done;
    HANDLE h = open_relative(state_directory, name, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NT_CREATE, FILE_ATTRIBUTE_DIRECTORY,
        NT_DIRECTORY | NT_SYNCHRONOUS, security && security->bInheritHandle, true, NULL);
    if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); ok = TRUE; }
done: {
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
}

static DWORD guest_path(const WCHAR *name, DWORD capacity, char *output, char **part)
{
    WCHAR path[WIN_PATH_CAP]; wcscpy(path, VOLUME);
    if (*name && !append(path, name)) return 0;
    int needed = WideCharToMultiByte(CP_ACP, 0, path, -1, NULL, 0, NULL, NULL);
    if (!needed) return 0;
    if ((DWORD)needed > capacity) return (DWORD)needed;
    if (!output) { error(ERROR_INVALID_PARAMETER); return 0; }
    if (!WideCharToMultiByte(CP_ACP, 0, path, -1, output, needed, NULL, NULL)) return 0;
    if (part) *part = *name ? strrchr(output, '\\') + 1 : NULL;
    return (DWORD)needed - 1;
}
static DWORD WINAPI host_GetCurrentDirectoryA(DWORD capacity, LPSTR output)
{
    AcquireSRWLockExclusive(&files_lock);
    DWORD result = guest_path(current_directory, capacity, output, NULL);
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return result;
}
static BOOL WINAPI host_SetCurrentDirectoryA(LPCSTR guest)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; Resolved r; BOOL ok = FALSE;
    if (normalize(guest, name, false) && resolve(name, &r)) {
        if (!(r.info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) SetLastError(ERROR_DIRECTORY);
        else { wcscpy(current_directory, name); ok = TRUE; }
        close_resolved(&r);
    }
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
static DWORD WINAPI host_GetFullPathNameA(LPCSTR guest, DWORD capacity, LPSTR output, LPSTR *part)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR name[WIN_PATH_CAP]; DWORD result = normalize(guest, name, false) ? guest_path(name, capacity, output, part) : 0;
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return result;
}
static HFILE WINAPI host_OpenFile(LPCSTR guest, LPOFSTRUCT info, UINT style)
{
    if (!info) { error(ERROR_INVALID_PARAMETER); return HFILE_ERROR; }
    char reopened[sizeof(info->szPathName)];
    if (style & OF_REOPEN) { memcpy(reopened, info->szPathName, sizeof(reopened)); reopened[sizeof(reopened) - 1] = 0; guest = reopened; }
    memset(info, 0, sizeof(*info)); info->cBytes = sizeof(*info); info->fFixedDisk = TRUE;
    if (style & (OF_VERIFY | OF_PROMPT | OF_CANCEL)) { error(ERROR_NOT_SUPPORTED); goto fail; }
    DWORD length = host_GetFullPathNameA(guest, sizeof(info->szPathName), info->szPathName, NULL);
    if (!length || length >= sizeof(info->szPathName)) { if (length) SetLastError(ERROR_FILENAME_EXCED_RANGE); goto fail; }
    if (style & OF_PARSE) return 0;
    if (style & OF_DELETE) { if (host_DeleteFileA(guest)) return 1; goto fail; }
    DWORD access = (style & 3) == OF_WRITE ? GENERIC_WRITE : (style & 3) == OF_READWRITE ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    switch (style & 0x70) {
    case OF_SHARE_EXCLUSIVE: share = 0; break;
    case OF_SHARE_DENY_WRITE: share = FILE_SHARE_READ; break;
    case OF_SHARE_DENY_READ: share = FILE_SHARE_WRITE; break;
    }
    HANDLE handle = host_CreateFileA(guest, access, share, NULL, style & OF_CREATE ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) goto fail;
    HFILE result = (HFILE)(intptr_t)handle;
    if (style & OF_EXIST) CloseHandle(handle);
    return result;
fail:
    info->nErrCode = (WORD)GetLastError(); return HFILE_ERROR;
}
static bool volume_root(const char *root)
{
    if (!root || !*root) return true;
    if ((root[0] == 'C' || root[0] == 'c') && root[1] == ':' && (!root[2] || (slash(root[2]) && !root[3]))) return true;
    WCHAR name[WIN_PATH_CAP];
    return normalize(root, name, false) && !*name;
}
static UINT WINAPI host_GetDriveTypeA(LPCSTR root)
{
    AcquireSRWLockExclusive(&files_lock);
    UINT result = volume_root(root) ? DRIVE_FIXED : DRIVE_NO_ROOT_DIR;
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return result;
}
static DWORD WINAPI host_GetLogicalDriveStringsA(DWORD capacity, LPSTR output)
{
    static const char drives[] = "C:\\\0";
    if (capacity < sizeof(drives)) return sizeof(drives);
    if (!output) { error(ERROR_INVALID_PARAMETER); return 0; }
    memcpy(output, drives, sizeof(drives)); return sizeof(drives) - 1;
}
static bool physical_volume(WCHAR *path)
{
    return GetVolumePathNameW(state_root, path, WIN_PATH_CAP) != FALSE;
}
static BOOL WINAPI host_GetVolumeInformationA(LPCSTR root, LPSTR label, DWORD label_capacity, LPDWORD serial,
                                             LPDWORD max_component, LPDWORD flags, LPSTR fsname, DWORD fs_capacity)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR path[WIN_PATH_CAP]; BOOL ok;
    if (!volume_root(root)) ok = error(ERROR_PATH_NOT_FOUND);
    else ok = physical_volume(path) && GetVolumeInformationW(path, NULL, 0, serial, max_component, flags, NULL, 0);
    if (ok && ((label && label_capacity < sizeof("Tycoon")) || (fsname && fs_capacity < sizeof("HOSTFS")))) ok = error(ERROR_MORE_DATA);
    if (ok) {
        if (label) memcpy(label, "Tycoon", sizeof("Tycoon"));
        if (fsname) memcpy(fsname, "HOSTFS", sizeof("HOSTFS"));
        if (flags) *flags &= ~(FILE_READ_ONLY_VOLUME | FILE_SUPPORTS_REPARSE_POINTS | FILE_SUPPORTS_HARD_LINKS);
    }
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
static BOOL WINAPI host_GetDiskFreeSpaceA(LPCSTR root, LPDWORD sectors, LPDWORD bytes, LPDWORD free_clusters, LPDWORD clusters)
{
    AcquireSRWLockExclusive(&files_lock);
    WCHAR path[WIN_PATH_CAP]; BOOL ok;
    if (!volume_root(root)) ok = error(ERROR_PATH_NOT_FOUND);
    else ok = physical_volume(path) && GetDiskFreeSpaceW(path, sectors, bytes, free_clusters, clusters);
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}
static BOOL WINAPI host_GetDiskFreeSpaceExA(LPCSTR root, PULARGE_INTEGER available, PULARGE_INTEGER total, PULARGE_INTEGER free_bytes)
{
    AcquireSRWLockExclusive(&files_lock);
    BOOL ok = volume_root(root) ? GetDiskFreeSpaceExW(state_root, available, total, free_bytes) : error(ERROR_PATH_NOT_FOUND);
    DWORD code = GetLastError(); ReleaseSRWLockExclusive(&files_lock); SetLastError(code); return ok;
}

const HostImport file_imports[] = {
    HOST_IMPORT(CreateFileA), HOST_IMPORT(OpenFile),
    HOST_IMPORT(GetFileAttributesA), HOST_IMPORT(SetFileAttributesA),
    HOST_IMPORT(DeleteFileA), HOST_IMPORT(CreateDirectoryA), HOST_IMPORT(RemoveDirectoryA),
    HOST_IMPORT(FindFirstFileA), HOST_IMPORT(FindNextFileA), HOST_IMPORT(FindClose),
    HOST_IMPORT(GetCurrentDirectoryA), HOST_IMPORT(SetCurrentDirectoryA), HOST_IMPORT(GetFullPathNameA),
    HOST_IMPORT(GetDriveTypeA), HOST_IMPORT(GetLogicalDriveStringsA), HOST_IMPORT(GetVolumeInformationA),
    HOST_IMPORT(GetDiskFreeSpaceA), HOST_IMPORT(GetDiskFreeSpaceExA), HOST_END
};
