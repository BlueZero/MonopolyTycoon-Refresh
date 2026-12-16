#define _FILE_OFFSET_BITS 64
#include "host.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

/* All guest names live in this virtual volume. Lower descriptors are never
 * opened for writing. Whiteouts make deletion survive subsequent launches. */
#define VOLUME "C:\\Tycoon"
#define WHITEOUT_FILE ".host-whiteouts"
/* Encode requested access in the same bit positions as the sharing mask. */
#define ACCESS_READ FILE_SHARE_READ
#define ACCESS_WRITE FILE_SHARE_WRITE
#define ACCESS_DELETE FILE_SHARE_DELETE

typedef struct Whiteout { struct Whiteout *next; char name[]; } Whiteout;
typedef struct { WIN32_FIND_DATAA data; bool upper; } FindEntry;
typedef enum { HANDLE_FILE, HANDLE_MAPPING, HANDLE_FIND } HandleKind;
typedef struct FileHandle FileHandle;
struct FileHandle {
    FileHandle *next;
    HandleKind kind;
    int fd;
    unsigned access;
    DWORD share;
    bool mutable, append, delete_on_close;
    char *name;
    uint64_t map_size;
    DWORD protection;
    FindEntry *entries;
    size_t count, position;
};
typedef struct View { struct View *next; void *address; size_t size; bool shared; } View;
typedef struct {
    int upper, lower;
    char upper_path[PATH_MAX], lower_path[PATH_MAX];
} Parents;
typedef struct {
    int parent;
    char name[NAME_MAX + 1], path[PATH_MAX];
    bool upper, exists;
    struct stat st;
} Resolved;

static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
static int game_fd = -1, state_fd = -1, whiteout_fd = -1;
static Whiteout *whiteouts;
static FileHandle *handles;
static View *views;
static HANDLE standard_handles[3];
static char current_directory[PATH_MAX];

static unsigned char fold(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
static int namecmp(const char *a, const char *b)
{
    while (*a && fold((unsigned char)*a) == fold((unsigned char)*b)) { ++a; ++b; }
    return (int)fold((unsigned char)*a) - (int)fold((unsigned char)*b);
}
static bool prefix(const char *s, const char *p)
{
    while (*p) if (fold((unsigned char)*s++) != fold((unsigned char)*p++)) return false;
    return true;
}
static bool internal_name(const char *s) { return prefix(s, ".host-"); }
static bool slash(char c) { return c == '/' || c == '\\'; }
static bool reserved_name(const char *s)
{
    char base[9]; size_t n = strcspn(s, ".");
    if (n >= sizeof(base)) return false;
    memcpy(base, s, n); base[n] = 0;
    return !namecmp(base, "CON") || !namecmp(base, "PRN") || !namecmp(base, "AUX") ||
           !namecmp(base, "NUL") || (n == 4 && (!prefix(base, "COM") || !prefix(base, "LPT")) == false && base[3] >= '1' && base[3] <= '9');
}
static DWORD win_error(int e)
{
    switch (e) {
    case 0: return ERROR_SUCCESS;
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case ELOOP: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    case ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case EMFILE: case ENFILE: return ERROR_TOO_MANY_OPEN_FILES;
    case ENOSPC: case EDQUOT: return ERROR_DISK_FULL;
    case EROFS: return ERROR_WRITE_PROTECT;
    case EBADF: return ERROR_INVALID_HANDLE;
    case ENAMETOOLONG: return ERROR_FILENAME_EXCED_RANGE;
    case EINVAL: return ERROR_INVALID_PARAMETER;
    case EFBIG: case EOVERFLOW: return ERROR_FILE_TOO_LARGE;
    case EISDIR: return ERROR_ACCESS_DENIED;
    case ESPIPE: return ERROR_SEEK;
    case ENOSYS: case ENOTSUP: return ERROR_NOT_SUPPORTED;
    default: return ERROR_GEN_FAILURE;
    }
}
static BOOL failed(int e) { host_error = win_error(e); return FALSE; }
static BOOL unsupported(const char *call)
{
    host_log("%s: unsupported file operation", call);
    host_error = ERROR_NOT_SUPPORTED;
    return FALSE;
}
static int duplicate_fd(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 3); }
static bool append_path(char *path, size_t capacity, const char *name)
{
    size_t n = strlen(path), m = strlen(name);
    if (n + (n != 0) + m >= capacity) { errno = ENAMETOOLONG; return false; }
    if (n) path[n++] = '/';
    memcpy(path + n, name, m + 1);
    return true;
}

/* Normalize before filesystem access; '..' may move within, never above, the
 * virtual root. Windows device/UNC/alternate-stream namespaces are excluded. */
static bool normalize_locked(const char *guest, char *out, bool wildcards)
{
    if (!guest || !*guest) { errno = ENOENT; return false; }
    const char *p = guest;
    bool absolute = false;
    if (p[0] && p[1] == ':') {
        if (fold((unsigned char)p[0]) != 'c') { errno = EACCES; return false; }
        p += 2;
        if (slash(*p)) {
            absolute = true;
            while (slash(*p)) ++p;
            if (!prefix(p, "Tycoon") || (p[6] && !slash(p[6]))) { errno = EACCES; return false; }
            p += 6;
        }
    } else if (slash(*p)) {
        if (slash(p[1])) { errno = EACCES; return false; }
        absolute = true;
    }
    if (absolute) out[0] = 0; else memcpy(out, current_directory, strlen(current_directory) + 1);
    while (*p) {
        while (slash(*p)) ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && !slash(*p)) ++p;
        size_t n = (size_t)(p - start);
        if (n == 1 && start[0] == '.') continue;
        if (n == 2 && start[0] == '.' && start[1] == '.') {
            char *last = strrchr(out, '/');
            if (last) *last = 0;
            else if (*out) *out = 0;
            else { errno = EACCES; return false; }
            continue;
        }
        while (n && (start[n - 1] == ' ' || start[n - 1] == '.')) --n;
        if (!n || n > NAME_MAX) { errno = n ? ENAMETOOLONG : EINVAL; return false; }
        char component[NAME_MAX + 1];
        memcpy(component, start, n); component[n] = 0;
        if (internal_name(component) || reserved_name(component)) { errno = EACCES; return false; }
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = (unsigned char)component[i];
            if (c < 32 || strchr(":\"<>|", c) || (!wildcards && (c == '*' || c == '?'))) { errno = EINVAL; return false; }
        }
        if (!append_path(out, PATH_MAX, component)) return false;
    }
    return true;
}
static bool hidden_lower(const char *name)
{
    for (Whiteout *w = whiteouts; w; w = w->next) {
        size_t n = strlen(w->name);
        if (prefix(name, w->name) && (!name[n] || name[n] == '/')) return true;
    }
    return false;
}
static bool full_write(int fd, const void *bytes, size_t size)
{
    const char *p = bytes;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (!n) errno = EIO; return false; }
        p += n; size -= (size_t)n;
    }
    return true;
}
static bool add_whiteout(const char *name)
{
    if (hidden_lower(name)) return true;
    size_t n = strlen(name);
    Whiteout *w = malloc(sizeof(*w) + n + 2);
    if (!w) { errno = ENOMEM; return false; }
    for (size_t i = 0; i < n; ++i) w->name[i] = (char)fold((unsigned char)name[i]);
    w->name[n] = '\n'; w->name[n + 1] = 0;
    off_t end = lseek(whiteout_fd, 0, SEEK_END);
    if (end < 0 || !full_write(whiteout_fd, w->name, n + 1) || fsync(whiteout_fd) < 0) {
        int e = errno;
        if (end >= 0) ftruncate(whiteout_fd, end);
        free(w); errno = e; return false;
    }
    w->name[n] = 0; w->next = whiteouts; whiteouts = w;
    return true;
}

/* Exact spelling is the fast path; fallback scans only the current directory.
 * Every traversal/open uses an anchored descriptor and O_NOFOLLOW. */
static int lookup(int parent, const char *name, char *actual, struct stat *st)
{
    if (parent < 0) return 0;
    if (!fstatat(parent, name, st, AT_SYMLINK_NOFOLLOW)) {
        strcpy(actual, name); return 1;
    }
    if (errno != ENOENT) return -1;
    int fd = openat(parent, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { int e = errno; close(fd); errno = e; return -1; }
    int result = 0, e = 0;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(dir))) {
        if (namecmp(entry->d_name, name)) continue;
        strcpy(actual, entry->d_name);
        if (fstatat(parent, actual, st, AT_SYMLINK_NOFOLLOW)) { result = -1; e = errno; }
        else result = 1;
        break;
    }
    if (!result && errno) { result = -1; e = errno; }
    closedir(dir);
    if (result < 0) errno = e;
    return result;
}
static bool safe_type(const struct stat *st)
{
    if (S_ISREG(st->st_mode) || S_ISDIR(st->st_mode)) return true;
    errno = EACCES; return false;
}
static void close_parents(Parents *p)
{
    if (p->upper >= 0) close(p->upper);
    if (p->lower >= 0) close(p->lower);
    p->upper = p->lower = -1;
}
static bool parents_locked(const char *name, bool writing, Parents *p)
{
    memset(p, 0, sizeof(*p));
    p->upper = duplicate_fd(state_fd); p->lower = duplicate_fd(game_fd);
    if (p->upper < 0 || p->lower < 0) goto fail;
    char prefix_path[PATH_MAX] = "";
    const char *next = name, *end;
    while ((end = strchr(next, '/'))) {
        char part[NAME_MAX + 1], upper_name[NAME_MAX + 1], lower_name[NAME_MAX + 1];
        size_t n = (size_t)(end - next);
        memcpy(part, next, n); part[n] = 0;
        if (!append_path(prefix_path, sizeof(prefix_path), part)) goto fail;
        struct stat us, ls;
        int u = lookup(p->upper, part, upper_name, &us);
        if (u < 0) goto fail;
        int l = hidden_lower(prefix_path) ? 0 : lookup(p->lower, part, lower_name, &ls);
        if (l < 0) goto fail;
        if (u && !S_ISDIR(us.st_mode)) { errno = S_ISLNK(us.st_mode) ? EACCES : ENOTDIR; goto fail; }
        if (!u && (!l || !S_ISDIR(ls.st_mode))) { errno = l && S_ISLNK(ls.st_mode) ? EACCES : ENOTDIR; goto fail; }
        if (writing && !u) {
            strcpy(upper_name, lower_name);
            if (mkdirat(p->upper, upper_name, 0700)) goto fail;
            u = 1;
        }
        int uf = u ? openat(p->upper, upper_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW) : -1;
        if (u && uf < 0) goto fail;
        int lf = l && S_ISDIR(ls.st_mode) ? openat(p->lower, lower_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW) : -1;
        if (l && S_ISDIR(ls.st_mode) && lf < 0) { int e = errno; if (uf >= 0) close(uf); errno = e; goto fail; }
        if (u && !append_path(p->upper_path, sizeof(p->upper_path), upper_name)) { if (uf >= 0) close(uf); if (lf >= 0) close(lf); goto fail; }
        if (lf >= 0 && !append_path(p->lower_path, sizeof(p->lower_path), lower_name)) { if (uf >= 0) close(uf); close(lf); goto fail; }
        if (p->upper >= 0) close(p->upper);
        if (p->lower >= 0) close(p->lower);
        p->upper = uf; p->lower = lf;
        next = end + 1;
    }
    return true;
fail: {
    int e = errno; close_parents(p); errno = e; return false;
}
}
static bool resolve_locked(const char *name, Resolved *r)
{
    memset(r, 0, sizeof(*r)); r->parent = -1;
    if (!*name) {
        r->parent = duplicate_fd(state_fd); r->upper = r->exists = true;
        strcpy(r->name, ".");
        return r->parent >= 0 && !fstat(r->parent, &r->st);
    }
    Parents p;
    if (!parents_locked(name, false, &p)) return false;
    const char *base = strrchr(name, '/'); base = base ? base + 1 : name;
    int u = lookup(p.upper, base, r->name, &r->st);
    if (u < 0) goto fail;
    int l = !u && !hidden_lower(name) ? lookup(p.lower, base, r->name, &r->st) : 0;
    if (l < 0) goto fail;
    if (!u && !l) { errno = ENOENT; goto fail; }
    if (!safe_type(&r->st)) goto fail;
    r->upper = u != 0; r->exists = true;
    strcpy(r->path, u ? p.upper_path : p.lower_path);
    if (!append_path(r->path, sizeof(r->path), r->name)) goto fail;
    r->parent = u ? p.upper : p.lower;
    if (u) p.upper = -1; else p.lower = -1;
    close_parents(&p);
    return true;
fail: {
    int e = errno; close_parents(&p); errno = e; return false;
}
}
static bool copy_lower(const Resolved *old, int parent, const char *name)
{
    int src = openat(old->parent, old->name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (src < 0) return false;
    struct stat st;
    if (fstat(src, &st) || !S_ISREG(st.st_mode)) { int e = errno ? errno : EACCES; close(src); errno = e; return false; }
    int dst = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (dst < 0) { int e = errno; close(src); errno = e; return false; }
    bool ok = true;
    char buffer[65536];
    for (;;) {
        ssize_t n = read(src, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { ok = false; break; }
        if (!n) break;
        if (!full_write(dst, buffer, (size_t)n)) { ok = false; break; }
    }
    int e = errno;
    if (ok) {
        struct timespec times[2] = {st.st_atim, st.st_mtim};
        if (futimens(dst, times)) { ok = false; e = errno; }
    }
    close(src);
    if (close(dst) && ok) { ok = false; e = errno; }
    if (!ok) unlinkat(parent, name, 0);
    errno = e;
    return ok;
}
/* Materialize lower parents, and optionally the lower leaf. Absent guest
 * parents are never invented: CreateDirectory retains Windows semantics. */
static bool upper_locked(const char *name, bool preserve, Resolved *r)
{
    if (!*name) { errno = EACCES; return false; }
    Resolved old;
    bool exists = resolve_locked(name, &old);
    if (!exists && errno != ENOENT) return false;
    Parents p;
    if (!parents_locked(name, true, &p)) { if (exists) close(old.parent); return false; }
    memset(r, 0, sizeof(*r)); r->parent = -1; r->upper = true;
    const char *base = strrchr(name, '/'); base = base ? base + 1 : name;
    int u = lookup(p.upper, base, r->name, &r->st);
    if (u < 0) goto fail;
    if (u && !safe_type(&r->st)) goto fail;
    if (!u) {
        strcpy(r->name, exists ? old.name : base);
        if (exists && preserve) {
            if (S_ISDIR(old.st.st_mode)) {
                if (mkdirat(p.upper, r->name, 0700)) goto fail;
            } else if (!copy_lower(&old, p.upper, r->name)) goto fail;
            if (fstatat(p.upper, r->name, &r->st, AT_SYMLINK_NOFOLLOW)) goto fail;
            u = 1;
        }
    }
    if (u && S_ISREG(r->st.st_mode) && r->st.st_nlink != 1) { errno = EACCES; goto fail; }
    r->exists = u != 0;
    strcpy(r->path, p.upper_path);
    if (!append_path(r->path, sizeof(r->path), r->name)) goto fail;
    r->parent = p.upper; p.upper = -1;
    close_parents(&p);
    if (exists) close(old.parent);
    return true;
fail: {
    int e = errno; close_parents(&p); if (exists) close(old.parent); errno = e; return false;
}
}

bool host_path(const char *guest, char *output, size_t capacity, bool writing)
{
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; Resolved r;
    bool ok = normalize_locked(guest, name, false) &&
              (writing ? upper_locked(name, true, &r) : resolve_locked(name, &r));
    if (ok) {
        const char *root = r.upper ? host_state : host_game;
        size_t n = strlen(root), m = strlen(r.path);
        if (n + (m != 0) + m + 1 > capacity) { errno = ENAMETOOLONG; ok = false; }
        else {
            memcpy(output, root, n);
            if (m) output[n++] = '/';
            memcpy(output + n, r.path, m + 1);
        }
        close(r.parent);
    }
    if (!ok) host_error = win_error(errno);
    pthread_mutex_unlock(&files_lock);
    return ok;
}

static FileHandle *find_handle(HANDLE value, HandleKind kind)
{
    for (FileHandle *h = handles; h; h = h->next) if ((HANDLE)h == value && h->kind == kind) return h;
    host_error = ERROR_INVALID_HANDLE;
    return NULL;
}
static FileHandle *new_handle(HandleKind kind, int fd)
{
    FileHandle *h = calloc(1, sizeof(*h));
    if (!h) { host_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    h->kind = kind; h->fd = fd; h->next = handles; handles = h;
    return h;
}
static unsigned requested_access(DWORD access)
{
    unsigned result = 0;
    if (access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA | FILE_EXECUTE)) result |= ACCESS_READ;
    if (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) result |= ACCESS_WRITE;
    if (access & DELETE) result |= ACCESS_DELETE;
    return result;
}
static bool sharing_allowed(const char *name, unsigned access, DWORD share, const FileHandle *skip)
{
    for (FileHandle *h = handles; h; h = h->next) {
        if (h == skip || h->kind != HANDLE_FILE || !h->name || namecmp(h->name, name)) continue;
        if ((access & ~h->share) || (h->access & ~share)) {
            host_error = ERROR_SHARING_VIOLATION; return false;
        }
    }
    return true;
}
static bool delete_locked(const char *name, bool directory, FileHandle *skip);
static void dispose_handle(FileHandle *h)
{
    FileHandle **slot = &handles;
    while (*slot != h) slot = &(*slot)->next;
    *slot = h->next;
    if (h->delete_on_close && h->name && !delete_locked(h->name, false, h))
        host_log("CloseHandle: deferred file deletion failed (%lu)", (unsigned long)host_error);
    if (h->fd >= 0) close(h->fd);
    free(h->name); free(h->entries); free(h);
}
bool host_file_close(HANDLE value)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *h;
    for (h = handles; h && (HANDLE)h != value; h = h->next) {}
    if (h) dispose_handle(h);
    pthread_mutex_unlock(&files_lock);
    return h != NULL;
}

void host_files_init(void)
{
    pthread_mutex_lock(&files_lock);
    if (game_fd >= 0) { pthread_mutex_unlock(&files_lock); return; }
    if (!host_game || !host_state || host_game[0] != '/' || host_state[0] != '/' ||
        (prefix(host_state, host_game) && (!host_state[strlen(host_game)] || host_state[strlen(host_game)] == '/')) ||
        (prefix(host_game, host_state) && (!host_game[strlen(host_state)] || host_game[strlen(host_state)] == '/')))
        host_fail("File roots must be separate absolute directories");
    game_fd = open(host_game, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    state_fd = open(host_state, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    struct stat gs, ss;
    if (game_fd < 0 || state_fd < 0 || fstat(game_fd, &gs) || fstat(state_fd, &ss) ||
        (gs.st_dev == ss.st_dev && gs.st_ino == ss.st_ino)) host_fail("Cannot open isolated file roots");
    whiteout_fd = openat(state_fd, WHITEOUT_FILE, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat st;
    if (whiteout_fd < 0 || fstat(whiteout_fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1)
        host_fail("Cannot open file overlay metadata");
    int input = duplicate_fd(whiteout_fd);
    FILE *stream = input >= 0 ? fdopen(input, "r") : NULL;
    if (!stream) host_fail("Cannot read file overlay metadata");
    char *line = NULL; size_t capacity = 0; ssize_t length;
    while ((length = getline(&line, &capacity, stream)) >= 0) {
        if (!length || line[length - 1] != '\n') host_fail("Incomplete file overlay metadata");
        line[--length] = 0;
        char normalized[PATH_MAX];
        if (!length || !normalize_locked(line, normalized, false) || namecmp(line, normalized)) host_fail("Invalid file overlay metadata");
        Whiteout *w = malloc(sizeof(*w) + (size_t)length + 1);
        if (!w) host_fail("Cannot allocate file overlay metadata");
        memcpy(w->name, line, (size_t)length + 1); w->next = whiteouts; whiteouts = w;
    }
    if (ferror(stream)) host_fail("Cannot read file overlay metadata");
    free(line); fclose(stream);
    for (int i = 0; i < 3; ++i) {
        int fd = duplicate_fd(i);
        if (fd < 0) { standard_handles[i] = INVALID_HANDLE_VALUE; continue; }
        FileHandle *h = new_handle(HANDLE_FILE, fd);
        if (!h) host_fail("Cannot allocate standard file handles");
        h->access = i ? ACCESS_WRITE : ACCESS_READ;
        h->share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        standard_handles[i] = (HANDLE)h;
    }
    pthread_mutex_unlock(&files_lock);
}

static HANDLE WINAPI host_CreateFileA(LPCSTR guest, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                                      DWORD disposition, DWORD flags, HANDLE template_file)
{
    const DWORD allowed_access = GENERIC_READ | GENERIC_WRITE | GENERIC_ALL | FILE_READ_DATA | FILE_WRITE_DATA |
        FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_EXECUTE | SYNCHRONIZE | READ_CONTROL | DELETE;
    const DWORD allowed_flags = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_TEMPORARY |
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_SEQUENTIAL_SCAN;
    if ((access & ~allowed_access) || (flags & ~allowed_flags) || (share & ~(FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)) ||
        (security && security->lpSecurityDescriptor) || template_file) { unsupported("CreateFileA"); return INVALID_HANDLE_VALUE; }
    if (disposition < CREATE_NEW || disposition > TRUNCATE_EXISTING) { host_error = ERROR_INVALID_PARAMETER; return INVALID_HANDLE_VALUE; }
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; Resolved old, target;
    HANDLE result = INVALID_HANDLE_VALUE;
    if (!normalize_locked(guest, name, false)) { failed(errno); goto done; }
    unsigned requested = requested_access(access);
    bool mutable = (requested & ACCESS_WRITE) || (access & FILE_WRITE_ATTRIBUTES) || disposition != OPEN_EXISTING;
    if ((flags & FILE_FLAG_DELETE_ON_CLOSE) && !(requested & ACCESS_DELETE)) { host_error = ERROR_ACCESS_DENIED; goto done; }
    if (!sharing_allowed(name, requested, share, NULL)) goto done;
    bool exists = resolve_locked(name, &old);
    if (!exists && errno != ENOENT) { failed(errno); goto done; }
    if (exists && disposition == CREATE_NEW) { close(old.parent); host_error = ERROR_FILE_EXISTS; goto done; }
    if (!exists && (disposition == OPEN_EXISTING || disposition == TRUNCATE_EXISTING)) { host_error = ERROR_FILE_NOT_FOUND; goto done; }
    if ((disposition == CREATE_ALWAYS || disposition == TRUNCATE_EXISTING) && !(requested & ACCESS_WRITE)) {
        if (exists) close(old.parent);
        host_error = ERROR_ACCESS_DENIED; goto done;
    }
    if (exists && old.upper && mutable && !(old.st.st_mode & S_IWUSR)) { close(old.parent); host_error = ERROR_ACCESS_DENIED; goto done; }
    bool directory = exists && S_ISDIR(old.st.st_mode);
    if (directory && (!(flags & FILE_FLAG_BACKUP_SEMANTICS) || disposition != OPEN_EXISTING || (requested & ACCESS_WRITE))) {
        close(old.parent); host_error = ERROR_ACCESS_DENIED; goto done;
    }
    if (exists) close(old.parent);
    if (!(mutable ? upper_locked(name, disposition != CREATE_ALWAYS && disposition != TRUNCATE_EXISTING, &target) : resolve_locked(name, &target))) {
        failed(errno); goto done;
    }
    int open_flags = O_CLOEXEC | O_NOFOLLOW;
    if (directory) open_flags |= O_RDONLY | O_DIRECTORY;
    else if (requested & ACCESS_WRITE) open_flags |= (requested & ACCESS_READ) ? O_RDWR : O_WRONLY;
    else open_flags |= O_RDONLY;
    /* Replacing a lower-only file creates an empty upper leaf. The guest
     * existence check above already enforced the requested disposition. */
    if (!target.exists) open_flags |= O_CREAT | O_EXCL;
    if (disposition == CREATE_ALWAYS || disposition == TRUNCATE_EXISTING) open_flags |= O_TRUNC;
    bool append = (access & FILE_APPEND_DATA) && !(access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA));
    if (append) open_flags |= O_APPEND;
    if (flags & FILE_FLAG_WRITE_THROUGH) open_flags |= O_SYNC;
    /* Check link count before O_TRUNC, and again after opening without truncation.
     * Private state files must not be hardlinks into the retail tree. */
    bool truncate = open_flags & O_TRUNC; open_flags &= ~O_TRUNC;
    int fd = openat(target.parent, target.name, open_flags, 0600);
    int e = errno;
    close(target.parent);
    if (fd < 0) { failed(e); goto done; }
    struct stat st;
    if (fstat(fd, &st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) ||
        (mutable && S_ISREG(st.st_mode) && st.st_nlink != 1)) {
        e = errno ? errno : EACCES; close(fd); failed(e); goto done;
    }
    if (truncate && ftruncate(fd, 0)) { e = errno; close(fd); failed(e); goto done; }
    FileHandle *h = new_handle(HANDLE_FILE, fd);
    if (!h) { close(fd); goto done; }
    h->name = strdup(name);
    if (!h->name) { dispose_handle(h); host_error = ERROR_NOT_ENOUGH_MEMORY; goto done; }
    h->access = requested; h->share = share; h->mutable = mutable; h->append = append;
    h->delete_on_close = (flags & FILE_FLAG_DELETE_ON_CLOSE) != 0;
    if ((flags & FILE_ATTRIBUTE_READONLY) && mutable && fchmod(fd, 0400)) { e = errno; dispose_handle(h); failed(e); goto done; }
    result = (HANDLE)h;
    host_error = exists && (disposition == CREATE_ALWAYS || disposition == OPEN_ALWAYS) ? ERROR_ALREADY_EXISTS : ERROR_SUCCESS;
done:
    if (access & GENERIC_WRITE)
        host_log("File: write access disposition=%lu error=%lu\n", disposition, host_error);
    pthread_mutex_unlock(&files_lock);
    return result;
}

static BOOL WINAPI host_ReadFile(HANDLE value, LPVOID data, DWORD size, LPDWORD read_count, LPOVERLAPPED overlapped)
{
    if (read_count) *read_count = 0;
    if (overlapped) return unsupported("ReadFile(overlapped)");
    if (!data && size) { host_error = ERROR_INVALID_PARAMETER; return FALSE; }
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    BOOL result = FALSE;
    if (h && !(h->access & ACCESS_READ)) host_error = ERROR_ACCESS_DENIED;
    else if (h) {
        ssize_t n;
        do n = read(h->fd, data, size); while (n < 0 && errno == EINTR);
        if (n < 0) failed(errno);
        else { if (read_count) *read_count = (DWORD)n; result = TRUE; }
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_WriteFile(HANDLE value, LPCVOID data, DWORD size, LPDWORD write_count, LPOVERLAPPED overlapped)
{
    if (write_count) *write_count = 0;
    if (overlapped) return unsupported("WriteFile(overlapped)");
    if (!data && size) { host_error = ERROR_INVALID_PARAMETER; return FALSE; }
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    BOOL result = FALSE;
    if (h && !(h->access & ACCESS_WRITE)) host_error = ERROR_ACCESS_DENIED;
    else if (h) {
        ssize_t n;
        do n = write(h->fd, data, size); while (n < 0 && errno == EINTR);
        if (h->name && n >= 0) host_log("Write: %zd bytes\n", n);
        if (n < 0) failed(errno);
        else { if (write_count) *write_count = (DWORD)n; result = TRUE; }
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static DWORD WINAPI host_SetFilePointer(HANDLE value, LONG low, PLONG high, DWORD method)
{
    if (method > FILE_END) { host_error = ERROR_INVALID_PARAMETER; return INVALID_SET_FILE_POINTER; }
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    DWORD result = INVALID_SET_FILE_POINTER;
    if (h) {
        int64_t distance = high ? (int64_t)(((uint64_t)(uint32_t)*high << 32) | (uint32_t)low) : low;
        off_t position = lseek(h->fd, distance, method == FILE_BEGIN ? SEEK_SET : method == FILE_CURRENT ? SEEK_CUR : SEEK_END);
        /* MSVCRT 0x511bb5 probes the last byte of a w+ stream, even when
         * empty. Only ERROR_NEGATIVE_SEEK means it can continue opening. */
        if (position < 0 && errno == EINVAL && distance < 0) host_error = ERROR_NEGATIVE_SEEK;
        else if (position < 0) failed(errno);
        else { result = (DWORD)position; if (high) *high = (LONG)((uint64_t)position >> 32); host_error = ERROR_SUCCESS; }
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_SetFilePointerEx(HANDLE value, LARGE_INTEGER distance, PLARGE_INTEGER position, DWORD method)
{
    LONG high = distance.HighPart;
    DWORD low = host_SetFilePointer(value, distance.LowPart, &high, method);
    if (low == INVALID_SET_FILE_POINTER && host_error) return FALSE;
    if (position) { position->LowPart = low; position->HighPart = high; }
    return TRUE;
}
static BOOL WINAPI host_SetEndOfFile(HANDLE value)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    BOOL result = FALSE;
    if (h && (!(h->access & ACCESS_WRITE) || !h->mutable)) host_error = ERROR_ACCESS_DENIED;
    else if (h) {
        off_t position = lseek(h->fd, 0, SEEK_CUR);
        if (position < 0 || ftruncate(h->fd, position)) failed(errno); else result = TRUE;
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_FlushFileBuffers(HANDLE value)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    BOOL result = h ? (fsync(h->fd) ? failed(errno) : TRUE) : FALSE;
    pthread_mutex_unlock(&files_lock);
    return result;
}
static DWORD WINAPI host_GetFileType(HANDLE value)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    DWORD result = FILE_TYPE_UNKNOWN;
    struct stat st;
    if (h && fstat(h->fd, &st)) failed(errno);
    else if (h) {
        if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISBLK(st.st_mode)) result = FILE_TYPE_DISK;
        else if (S_ISCHR(st.st_mode)) result = FILE_TYPE_CHAR;
        else if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) result = FILE_TYPE_PIPE;
        host_error = ERROR_SUCCESS;
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static DWORD WINAPI host_GetFileSize(HANDLE value, LPDWORD high)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    struct stat st; DWORD result = INVALID_FILE_SIZE;
    if (h && fstat(h->fd, &st)) failed(errno);
    else if (h) { result = (DWORD)st.st_size; if (high) *high = (DWORD)((uint64_t)st.st_size >> 32); host_error = ERROR_SUCCESS; }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_GetFileSizeEx(HANDLE value, PLARGE_INTEGER size)
{
    if (!size) { host_error = ERROR_INVALID_PARAMETER; return FALSE; }
    DWORD high; DWORD low = host_GetFileSize(value, &high);
    if (low == INVALID_FILE_SIZE && host_error) return FALSE;
    size->LowPart = low; size->HighPart = (LONG)high;
    return TRUE;
}
static FILETIME filetime(struct timespec time)
{
    int64_t ticks = ((int64_t)time.tv_sec + INT64_C(11644473600)) * INT64_C(10000000) + time.tv_nsec / 100;
    FILETIME result = {(DWORD)ticks, (DWORD)((uint64_t)ticks >> 32)};
    return result;
}
static DWORD attributes(const struct stat *st, bool upper)
{
    /* Only the private layer carries the game's read-only attribute. The
     * installation itself may be on entirely read-only media. */
    DWORD result = S_ISDIR(st->st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    if (upper && !(st->st_mode & S_IWUSR)) result |= FILE_ATTRIBUTE_READONLY;
    return result;
}
static BOOL WINAPI host_GetFileTime(HANDLE value, LPFILETIME creation, LPFILETIME access, LPFILETIME write_time)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FILE);
    struct stat st; BOOL result = FALSE;
    if (h && fstat(h->fd, &st)) failed(errno);
    else if (h) {
        if (creation) *creation = filetime(st.st_ctim);
        if (access) *access = filetime(st.st_atim);
        if (write_time) *write_time = filetime(st.st_mtim);
        result = TRUE;
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static DWORD WINAPI host_GetFileAttributesA(LPCSTR guest)
{
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; Resolved r;
    DWORD result = INVALID_FILE_ATTRIBUTES;
    if (!normalize_locked(guest, name, false) || !resolve_locked(name, &r)) failed(errno);
    else { result = attributes(&r.st, r.upper); close(r.parent); }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_SetFileAttributesA(LPCSTR guest, DWORD flags)
{
    if (flags & ~(FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_DIRECTORY)) return unsupported("SetFileAttributesA");
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; Resolved r;
    BOOL result = FALSE;
    if (!normalize_locked(guest, name, false) || !resolve_locked(name, &r)) { failed(errno); goto done; }
    close(r.parent);
    if (!upper_locked(name, true, &r)) { failed(errno); goto done; }
    int fd = openat(r.parent, r.name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int e = errno; close(r.parent);
    if (fd < 0) { failed(e); goto done; }
    struct stat st;
    if (fstat(fd, &st)) failed(errno);
    else if (S_ISREG(st.st_mode) && st.st_nlink != 1) host_error = ERROR_ACCESS_DENIED;
    else if (fchmod(fd, (S_ISDIR(st.st_mode) ? 0500 : 0400) | ((flags & FILE_ATTRIBUTE_READONLY) ? 0 : 0200))) failed(errno);
    else result = TRUE;
    close(fd);
done:
    pthread_mutex_unlock(&files_lock);
    return result;
}

static bool wildcard(const char *pattern, const char *name)
{
    if (!namecmp(pattern, "*.*")) pattern = "*";
    const char *star = NULL, *retry = NULL;
    while (*name) {
        if (*pattern == '*') { star = pattern++; retry = name; }
        else if (*pattern == '?' || fold((unsigned char)*pattern) == fold((unsigned char)*name)) { ++pattern; ++name; }
        else if (star) { pattern = star + 1; name = ++retry; }
        else return false;
    }
    while (*pattern == '*') ++pattern;
    /* DOS treats a terminal dot (or .*) as an optional empty extension. */
    return !*pattern || !strcmp(pattern, ".") || !strcmp(pattern, ".*");
}
static void find_data(WIN32_FIND_DATAA *data, const char *name, const struct stat *st, int parent, bool upper)
{
    memset(data, 0, sizeof(*data));
    data->dwFileAttributes = attributes(st, upper);
    data->ftCreationTime = filetime(st->st_ctim);
#ifdef STATX_BTIME
    struct statx sx;
    if (!statx(parent, name, AT_SYMLINK_NOFOLLOW, STATX_BTIME, &sx) && (sx.stx_mask & STATX_BTIME)) {
        struct timespec birth = {(time_t)sx.stx_btime.tv_sec, sx.stx_btime.tv_nsec};
        data->ftCreationTime = filetime(birth);
    }
#endif
    data->ftLastAccessTime = filetime(st->st_atim); data->ftLastWriteTime = filetime(st->st_mtim);
    if (S_ISREG(st->st_mode)) { data->nFileSizeLow = (DWORD)st->st_size; data->nFileSizeHigh = (DWORD)((uint64_t)st->st_size >> 32); }
    strncpy(data->cFileName, name, sizeof(data->cFileName) - 1);
}
static int compare_entries(const void *a, const void *b)
{
    const FindEntry *x = a, *y = b;
    int n = namecmp(x->data.cFileName, y->data.cFileName);
    return n ? n : (int)y->upper - (int)x->upper;
}
static bool collect_entries(const char *directory, const char *pattern, FindEntry **output, size_t *count)
{
    char probe[PATH_MAX]; strcpy(probe, directory);
    if (!append_path(probe, sizeof(probe), "unused")) return false;
    Parents p;
    if (!parents_locked(probe, false, &p)) return false;
    FindEntry *entries = NULL; size_t used = 0, capacity = 0;
    for (int layer = 0; layer < 2; ++layer) {
        int parent = layer ? p.lower : p.upper;
        if (parent < 0) continue;
        int fd = openat(parent, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) goto fail;
        DIR *dir = fdopendir(fd);
        if (!dir) { int e = errno; close(fd); errno = e; goto fail; }
        struct dirent *entry; int e = 0;
        for (;;) {
            errno = 0; entry = readdir(dir);
            if (!entry) { e = errno; break; }
            if (internal_name(entry->d_name) || !strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") || !wildcard(pattern, entry->d_name)) continue;
            if (strlen(entry->d_name) >= sizeof(entries[0].data.cFileName)) continue;
            char path[PATH_MAX]; strcpy(path, directory);
            if (!append_path(path, sizeof(path), entry->d_name)) { e = errno; break; }
            if (layer && hidden_lower(path)) continue;
            struct stat st;
            if (fstatat(parent, entry->d_name, &st, AT_SYMLINK_NOFOLLOW)) { if (errno == ENOENT) continue; e = errno; break; }
            if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) continue;
            if (!output) { /* RemoveDirectory only needs the first visible entry. */
                closedir(dir);
                close_parents(&p);
                *count = 1;
                return true;
            }
            if (used == capacity) {
                size_t next = capacity ? capacity * 2 : 8;
                FindEntry *larger = reallocarray(entries, next, sizeof(*entries));
                if (!larger) { e = ENOMEM; break; }
                entries = larger; capacity = next;
            }
            find_data(&entries[used].data, entry->d_name, &st, parent, !layer);
            entries[used++].upper = !layer;
        }
        closedir(dir);
        if (e) { errno = e; goto fail; }
    }
    close_parents(&p);
    if (used > 1) qsort(entries, used, sizeof(*entries), compare_entries);
    if (output) *output = entries;
    *count = used;
    return true;
fail: {
    int e = errno; close_parents(&p); free(entries); errno = e; return false;
}
}
static HANDLE WINAPI host_FindFirstFileA(LPCSTR guest, LPWIN32_FIND_DATAA data)
{
    if (!data) { host_error = ERROR_INVALID_PARAMETER; return INVALID_HANDLE_VALUE; }
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; HANDLE result = INVALID_HANDLE_VALUE;
    if (!normalize_locked(guest, name, true)) { failed(errno); goto done; }
    char *last = strrchr(name, '/');
    char pattern[NAME_MAX + 1];
    strcpy(pattern, last ? last + 1 : name);
    if (last) *last = 0; else name[0] = 0;
    if (strpbrk(name, "*?")) { host_error = ERROR_INVALID_NAME; goto done; }
    FindEntry *entries; size_t count;
    if (!collect_entries(name, pattern, &entries, &count)) { failed(errno); goto done; }
    if (!count) { free(entries); host_error = ERROR_FILE_NOT_FOUND; goto done; }
    FileHandle *h = new_handle(HANDLE_FIND, -1);
    if (!h) { free(entries); goto done; }
    h->entries = entries;
    h->count = count; h->position = 1; *data = entries[0].data; result = (HANDLE)h;
done:
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_FindNextFileA(HANDLE value, LPWIN32_FIND_DATAA data)
{
    if (!data) { host_error = ERROR_INVALID_PARAMETER; return FALSE; }
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FIND); BOOL result = FALSE;
    if (h) {
        /* The private copy sorts before all retail names it shadows. */
        const char *previous = h->entries[h->position - 1].data.cFileName;
        while (h->position < h->count && !namecmp(previous, h->entries[h->position].data.cFileName))
            ++h->position;
        if (h->position == h->count) host_error = ERROR_NO_MORE_FILES;
        else { *data = h->entries[h->position++].data; result = TRUE; }
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_FindClose(HANDLE value)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *h = find_handle(value, HANDLE_FIND); BOOL result = h != NULL;
    if (h) dispose_handle(h);
    pthread_mutex_unlock(&files_lock);
    return result;
}
static bool delete_locked(const char *name, bool directory, FileHandle *skip)
{
    if (!*name) { host_error = ERROR_ACCESS_DENIED; return false; }
    Resolved r;
    if (!resolve_locked(name, &r)) { failed(errno); return false; }
    if (S_ISDIR(r.st.st_mode) != directory) { close(r.parent); host_error = directory ? ERROR_DIRECTORY : ERROR_ACCESS_DENIED; return false; }
    if (!directory && r.upper && !(r.st.st_mode & S_IWUSR)) { close(r.parent); host_error = ERROR_ACCESS_DENIED; return false; }
    if (!sharing_allowed(name, ACCESS_DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, skip)) { close(r.parent); return false; }
    if (directory) {
        size_t count;
        if (!collect_entries(name, "*", NULL, &count)) { int e = errno; close(r.parent); failed(e); return false; }
        if (count) { close(r.parent); host_error = ERROR_DIR_NOT_EMPTY; return false; }
    }
    /* Persist first. A crash cannot resurrect a retail save after deletion. */
    if (!add_whiteout(name)) { int e = errno; close(r.parent); failed(e); return false; }
    if (r.upper && unlinkat(r.parent, r.name, directory ? AT_REMOVEDIR : 0)) { int e = errno; close(r.parent); failed(e); return false; }
    close(r.parent);
    return true;
}
static BOOL WINAPI host_DeleteFileA(LPCSTR guest)
{
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; BOOL result;
    if (!normalize_locked(guest, name, false)) result = failed(errno); else result = delete_locked(name, false, NULL);
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_CreateDirectoryA(LPCSTR guest, LPSECURITY_ATTRIBUTES security)
{
    if (security && security->lpSecurityDescriptor) return unsupported("CreateDirectoryA(security)");
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; Resolved r; BOOL result = FALSE;
    if (!normalize_locked(guest, name, false)) { failed(errno); goto done; }
    if (resolve_locked(name, &r)) { close(r.parent); host_error = ERROR_ALREADY_EXISTS; goto done; }
    if (errno != ENOENT) { failed(errno); goto done; }
    if (!upper_locked(name, false, &r)) { failed(errno); goto done; }
    if (mkdirat(r.parent, r.name, 0700)) failed(errno); else result = TRUE;
    close(r.parent);
done:
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_RemoveDirectoryA(LPCSTR guest)
{
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; BOOL result;
    if (!normalize_locked(guest, name, false)) result = failed(errno); else result = delete_locked(name, true, NULL);
    pthread_mutex_unlock(&files_lock);
    return result;
}

static HANDLE WINAPI host_CreateFileMappingA(HANDLE value, LPSECURITY_ATTRIBUTES security, DWORD protection,
                                             DWORD high, DWORD low, LPCSTR name)
{
    if (name || (security && security->lpSecurityDescriptor) ||
        (protection != PAGE_READONLY && protection != PAGE_READWRITE && protection != PAGE_WRITECOPY)) {
        unsupported("CreateFileMappingA"); return NULL;
    }
    pthread_mutex_lock(&files_lock);
    uint64_t size = ((uint64_t)high << 32) | low;
    HANDLE result = NULL; int fd = -1;
    if (value == INVALID_HANDLE_VALUE) {
        if (!size || size > INT64_MAX) { host_error = ERROR_INVALID_PARAMETER; goto done; }
#ifdef SYS_memfd_create
        fd = (int)syscall(SYS_memfd_create, "tycoon-mapping", 1u);
#else
        errno = ENOSYS;
#endif
        if (fd < 0 || ftruncate(fd, (off_t)size)) { int e = errno; if (fd >= 0) close(fd); failed(e); goto done; }
    } else {
        FileHandle *file = find_handle(value, HANDLE_FILE);
        if (!file) goto done;
        if (!(file->access & ACCESS_READ) || (protection == PAGE_READWRITE && (!(file->access & ACCESS_WRITE) || !file->mutable))) {
            host_error = ERROR_ACCESS_DENIED; goto done;
        }
        struct stat st;
        if (fstat(file->fd, &st)) { failed(errno); goto done; }
        if (!S_ISREG(st.st_mode)) { host_error = ERROR_INVALID_HANDLE; goto done; }
        if (!size) size = (uint64_t)st.st_size;
        if (!size) { host_error = ERROR_FILE_INVALID; goto done; }
        if (size > INT64_MAX) { host_error = ERROR_FILE_TOO_LARGE; goto done; }
        if (size > (uint64_t)st.st_size) {
            if (protection != PAGE_READWRITE) { host_error = ERROR_ACCESS_DENIED; goto done; }
            if (ftruncate(file->fd, (off_t)size)) { failed(errno); goto done; }
        }
        fd = duplicate_fd(file->fd);
        if (fd < 0) { failed(errno); goto done; }
    }
    FileHandle *mapping = new_handle(HANDLE_MAPPING, fd);
    if (!mapping) { close(fd); goto done; }
    mapping->map_size = size; mapping->protection = protection; result = (HANDLE)mapping;
done:
    pthread_mutex_unlock(&files_lock);
    return result;
}
static LPVOID WINAPI host_MapViewOfFile(HANDLE value, DWORD access, DWORD high, DWORD low, SIZE_T bytes)
{
    pthread_mutex_lock(&files_lock);
    FileHandle *mapping = find_handle(value, HANDLE_MAPPING); void *result = NULL;
    if (!mapping) goto done;
    bool copy = (access & FILE_MAP_COPY) != 0;
    bool write_access = (access & FILE_MAP_WRITE) != 0;
    if (access == FILE_MAP_ALL_ACCESS) { write_access = true; copy = false; }
    else if (access & ~(FILE_MAP_READ | FILE_MAP_WRITE | FILE_MAP_COPY)) { unsupported("MapViewOfFile(access)"); goto done; }
    if ((copy && write_access) || (write_access && mapping->protection != PAGE_READWRITE) ||
        (copy && mapping->protection != PAGE_WRITECOPY && mapping->protection != PAGE_READWRITE)) { host_error = ERROR_ACCESS_DENIED; goto done; }
    uint64_t offset = ((uint64_t)high << 32) | low;
    if (offset & 65535) { host_error = ERROR_MAPPED_ALIGNMENT; goto done; }
    uint64_t size = bytes ? (uint64_t)bytes : (offset <= mapping->map_size ? mapping->map_size - offset : 0);
    if (!size || size > SIZE_MAX || offset > mapping->map_size || size > mapping->map_size - offset) { host_error = ERROR_INVALID_PARAMETER; goto done; }
    View *view = malloc(sizeof(*view));
    if (!view) { host_error = ERROR_NOT_ENOUGH_MEMORY; goto done; }
    int prot = PROT_READ | ((copy || write_access) ? PROT_WRITE : 0);
    void *address = mmap(NULL, (size_t)size, prot, copy ? MAP_PRIVATE : MAP_SHARED, mapping->fd, (off_t)offset);
    if (address == MAP_FAILED) { free(view); failed(errno); goto done; }
    view->address = address; view->size = (size_t)size; view->shared = !copy; view->next = views; views = view;
    result = address;
done:
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_UnmapViewOfFile(LPCVOID address)
{
    pthread_mutex_lock(&files_lock);
    View **slot = &views; while (*slot && (*slot)->address != address) slot = &(*slot)->next;
    BOOL result = FALSE;
    if (!*slot) host_error = ERROR_INVALID_ADDRESS;
    else {
        View *view = *slot;
        if (munmap(view->address, view->size)) failed(errno);
        else { *slot = view->next; free(view); result = TRUE; }
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_FlushViewOfFile(LPCVOID address, SIZE_T bytes)
{
    pthread_mutex_lock(&files_lock);
    View *view;
    for (view = views; view; view = view->next)
        if ((uintptr_t)address >= (uintptr_t)view->address && (uintptr_t)address - (uintptr_t)view->address < view->size) break;
    BOOL result = FALSE;
    if (!view) host_error = ERROR_INVALID_ADDRESS;
    else {
        size_t offset = (uintptr_t)address - (uintptr_t)view->address;
        size_t size = bytes ? bytes : view->size - offset;
        if (size > view->size - offset) host_error = ERROR_INVALID_PARAMETER;
        else if (!view->shared) result = TRUE; /* Copy-on-write never changes its backing file. */
        else {
            size_t page = (size_t)sysconf(_SC_PAGESIZE), start = offset & ~(page - 1);
            result = msync((char *)view->address + start, size + offset - start, MS_SYNC) ? failed(errno) : TRUE;
        }
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}

static HANDLE WINAPI host_GetStdHandle(DWORD which)
{
    unsigned index = which == STD_INPUT_HANDLE ? 0 : which == STD_OUTPUT_HANDLE ? 1 : which == STD_ERROR_HANDLE ? 2 : 3;
    if (index == 3) { host_error = ERROR_INVALID_PARAMETER; return INVALID_HANDLE_VALUE; }
    pthread_mutex_lock(&files_lock); HANDLE result = standard_handles[index]; pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_SetStdHandle(DWORD which, HANDLE value)
{
    unsigned index = which == STD_INPUT_HANDLE ? 0 : which == STD_OUTPUT_HANDLE ? 1 : which == STD_ERROR_HANDLE ? 2 : 3;
    if (index == 3) { host_error = ERROR_INVALID_PARAMETER; return FALSE; }
    pthread_mutex_lock(&files_lock);
    BOOL result = !value || value == INVALID_HANDLE_VALUE || find_handle(value, HANDLE_FILE);
    if (result) standard_handles[index] = value;
    pthread_mutex_unlock(&files_lock);
    return result;
}
static UINT WINAPI host_SetHandleCount(UINT count) { return count; } /* Win32's documented advisory-only API. */
static DWORD copy_guest_path(const char *relative, DWORD capacity, char *output, char **part)
{
    size_t root = strlen(VOLUME), n = strlen(relative), required = root + (n != 0) + n + 1;
    if (required > capacity) return (DWORD)required;
    if (!output) { host_error = ERROR_INVALID_PARAMETER; return 0; }
    memcpy(output, VOLUME, root);
    size_t offset = root;
    if (n) output[offset++] = '\\';
    for (size_t i = 0; i <= n; ++i) output[offset + i] = relative[i] == '/' ? '\\' : relative[i];
    if (part) { char *last = strrchr(output, '\\'); *part = n ? last + 1 : NULL; }
    return (DWORD)(required - 1);
}
static DWORD WINAPI host_GetCurrentDirectoryA(DWORD capacity, LPSTR output)
{
    pthread_mutex_lock(&files_lock);
    DWORD result = copy_guest_path(current_directory, capacity, output, NULL);
    pthread_mutex_unlock(&files_lock);
    return result;
}
static BOOL WINAPI host_SetCurrentDirectoryA(LPCSTR guest)
{
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; Resolved r; BOOL result = FALSE;
    if (!normalize_locked(guest, name, false) || !resolve_locked(name, &r)) failed(errno);
    else {
        if (!S_ISDIR(r.st.st_mode)) host_error = ERROR_DIRECTORY;
        else { strcpy(current_directory, name); result = TRUE; }
        close(r.parent);
    }
    pthread_mutex_unlock(&files_lock);
    return result;
}
static DWORD WINAPI host_GetFullPathNameA(LPCSTR guest, DWORD capacity, LPSTR output, LPSTR *part)
{
    pthread_mutex_lock(&files_lock);
    char name[PATH_MAX]; DWORD result = 0;
    if (!normalize_locked(guest, name, false)) failed(errno); else result = copy_guest_path(name, capacity, output, part);
    pthread_mutex_unlock(&files_lock);
    return result;
}
static HFILE WINAPI host_OpenFile(LPCSTR guest, LPOFSTRUCT info, UINT style)
{
    if (!info) { host_error = ERROR_INVALID_PARAMETER; return HFILE_ERROR; }
    char reopened[sizeof(info->szPathName)];
    if (style & OF_REOPEN) { memcpy(reopened, info->szPathName, sizeof(reopened)); reopened[sizeof(reopened) - 1] = 0; guest = reopened; }
    memset(info, 0, sizeof(*info)); info->cBytes = sizeof(*info); info->fFixedDisk = 1;
    if (style & (OF_VERIFY | OF_PROMPT | OF_CANCEL)) { unsupported("OpenFile(flags)"); info->nErrCode = (WORD)host_error; return HFILE_ERROR; }
    DWORD length = host_GetFullPathNameA(guest, sizeof(info->szPathName), info->szPathName, NULL);
    if (!length || length >= sizeof(info->szPathName)) { if (length) host_error = ERROR_FILENAME_EXCED_RANGE; info->nErrCode = (WORD)host_error; return HFILE_ERROR; }
    if (style & OF_PARSE) return 0;
    if (style & OF_DELETE) { BOOL ok = host_DeleteFileA(guest); info->nErrCode = ok ? 0 : (WORD)host_error; return ok ? 1 : HFILE_ERROR; }
    DWORD access = (style & 3) == OF_WRITE ? GENERIC_WRITE : (style & 3) == OF_READWRITE ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    switch (style & 0x70) {
    case OF_SHARE_EXCLUSIVE: share = 0; break;
    case OF_SHARE_DENY_WRITE: share = FILE_SHARE_READ; break;
    case OF_SHARE_DENY_READ: share = FILE_SHARE_WRITE; break;
    default: break;
    }
    HANDLE handle = host_CreateFileA(guest, access, share, NULL, style & OF_CREATE ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) { info->nErrCode = (WORD)host_error; return HFILE_ERROR; }
    HFILE result = (HFILE)(intptr_t)handle;
    if (style & OF_EXIST) host_file_close(handle);
    return result;
}
static UINT WINAPI host_GetDriveTypeA(LPCSTR root)
{
    if (!root || !*root || (fold((unsigned char)root[0]) == 'c' && root[1] == ':' && (!root[2] || slash(root[2])))) return DRIVE_FIXED;
    return DRIVE_NO_ROOT_DIR;
}
static DWORD WINAPI host_GetLogicalDriveStringsA(DWORD capacity, LPSTR output)
{
    static const char drives[] = "C:\\\0";
    if (capacity < sizeof(drives)) return sizeof(drives);
    if (!output) { host_error = ERROR_INVALID_PARAMETER; return 0; }
    memcpy(output, drives, sizeof(drives)); return sizeof(drives) - 1;
}
static BOOL WINAPI host_GetVolumeInformationA(LPCSTR root, LPSTR label, DWORD label_capacity, LPDWORD serial,
                                             LPDWORD max_component, LPDWORD flags, LPSTR fsname, DWORD fs_capacity)
{
    if (host_GetDriveTypeA(root) != DRIVE_FIXED) { host_error = ERROR_PATH_NOT_FOUND; return FALSE; }
    if ((label && label_capacity < sizeof("Tycoon")) || (fsname && fs_capacity < sizeof("HOSTFS"))) { host_error = ERROR_MORE_DATA; return FALSE; }
    struct stat st;
    if (fstat(state_fd, &st)) return failed(errno);
    if (label) memcpy(label, "Tycoon", sizeof("Tycoon"));
    if (fsname) memcpy(fsname, "HOSTFS", sizeof("HOSTFS"));
    if (serial) *serial = (DWORD)st.st_dev;
    if (max_component) *max_component = NAME_MAX;
    if (flags) *flags = FILE_CASE_PRESERVED_NAMES;
    return TRUE;
}
static BOOL WINAPI host_GetDiskFreeSpaceA(LPCSTR root, LPDWORD sectors, LPDWORD bytes, LPDWORD free_clusters, LPDWORD clusters)
{
    if (host_GetDriveTypeA(root) != DRIVE_FIXED) { host_error = ERROR_PATH_NOT_FOUND; return FALSE; }
    struct statvfs st;
    if (fstatvfs(state_fd, &st)) return failed(errno);
    uint64_t total = st.f_blocks, available = st.f_bavail;
    uint64_t scale = (total + UINT32_MAX - 1) / UINT32_MAX;
    if (!scale) scale = 1;
    uint64_t cluster_bytes = st.f_frsize * scale;
    if (sectors) *sectors = (DWORD)((cluster_bytes + 511) / 512);
    if (bytes) *bytes = 512;
    if (free_clusters) *free_clusters = (DWORD)(available / scale);
    if (clusters) *clusters = (DWORD)(total / scale);
    return TRUE;
}

const HostImport file_imports[] = {
    HOST_IMPORT(CreateFileA), HOST_IMPORT(ReadFile), HOST_IMPORT(WriteFile), HOST_IMPORT(OpenFile),
    HOST_IMPORT(FindFirstFileA), HOST_IMPORT(FindNextFileA), HOST_IMPORT(FindClose),
    HOST_IMPORT(DeleteFileA), HOST_IMPORT(CreateDirectoryA), HOST_IMPORT(RemoveDirectoryA),
    HOST_IMPORT(SetFilePointer), HOST_IMPORT(SetFilePointerEx), HOST_IMPORT(SetEndOfFile),
    HOST_IMPORT(GetFileType), HOST_IMPORT(GetFileSize), HOST_IMPORT(GetFileSizeEx), HOST_IMPORT(GetFileTime),
    HOST_IMPORT(GetFileAttributesA), HOST_IMPORT(SetFileAttributesA), HOST_IMPORT(FlushFileBuffers),
    HOST_IMPORT(CreateFileMappingA), HOST_IMPORT(MapViewOfFile), HOST_IMPORT(UnmapViewOfFile), HOST_IMPORT(FlushViewOfFile),
    HOST_IMPORT(GetStdHandle), HOST_IMPORT(SetStdHandle), HOST_IMPORT(SetHandleCount),
    HOST_IMPORT(GetCurrentDirectoryA), HOST_IMPORT(SetCurrentDirectoryA), HOST_IMPORT(GetFullPathNameA),
    HOST_IMPORT(GetLogicalDriveStringsA), HOST_IMPORT(GetDriveTypeA), HOST_IMPORT(GetVolumeInformationA),
    HOST_IMPORT(GetDiskFreeSpaceA), HOST_END
};
