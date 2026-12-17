#include "bridge.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

/* i386 glibc, _FILE_OFFSET_BITS=64 and the default 32-bit time_t. */
typedef struct {
    int32_t seconds, nanoseconds;
} GuestTimespec;

typedef struct __attribute__((packed, aligned(4))) {
    uint64_t device;
    uint32_t padding1, old_inode, mode, links, uid, gid;
    uint64_t rdevice;
    uint32_t padding2;
    int64_t size;
    int32_t block_size;
    int64_t blocks;
    GuestTimespec accessed, modified, changed;
    uint64_t inode;
} GuestStat64;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t block_size, fragment_size;
    uint64_t blocks, free_blocks, available_blocks;
    uint64_t files, free_files, available_files;
    uint32_t filesystem_id, unused, flags, name_max;
    int32_t spare[6];
} GuestStatvfs64;


_Static_assert(sizeof(GuestTimespec) == 8, "i386 timespec size");
_Static_assert(sizeof(GuestStat64) == 96, "i386 stat64 size");
_Static_assert(offsetof(GuestStat64, size) == 44, "i386 stat64 size offset");
_Static_assert(offsetof(GuestStat64, accessed) == 64, "i386 stat64 time offset");
_Static_assert(offsetof(GuestStat64, inode) == 88, "i386 stat64 inode offset");
_Static_assert(sizeof(GuestStatvfs64) == 96, "i386 statvfs64 size");
_Static_assert(offsetof(GuestStatvfs64, flags) == 64, "i386 statvfs64 flags offset");
_Static_assert(sizeof(struct pollfd) == 8 && offsetof(struct pollfd, revents) == 6,
               "shared Linux pollfd layout");
_Static_assert(sizeof(struct statx) == 256 && offsetof(struct statx, stx_atime) == 64,
               "shared Linux statx layout");
_Static_assert(offsetof(struct dirent64, d_ino) == 0 &&
               offsetof(struct dirent64, d_off) == 8 &&
               offsetof(struct dirent64, d_reclen) == 16 &&
               offsetof(struct dirent64, d_type) == 18 &&
               offsetof(struct dirent64, d_name) == 19, "shared Linux dirent64 layout");

static uint64_t error_result(int error)
{
    errno = error;
    return UINT32_MAX;
}

static bool fits_signed_word(int64_t value)
{
    return value >= INT32_MIN && value <= INT32_MAX;
}

static uint64_t copy_stat(uint32_t destination, const struct stat *source)
{
    if (!destination) return error_result(EFAULT);
    if (source->st_nlink > UINT32_MAX || !fits_signed_word(source->st_blksize) ||
        !fits_signed_word(source->st_atim.tv_sec) ||
        !fits_signed_word(source->st_mtim.tv_sec) ||
        !fits_signed_word(source->st_ctim.tv_sec)) return error_result(EOVERFLOW);
    GuestStat64 result = {
        .device = (uint64_t)source->st_dev,
        .old_inode = (uint32_t)source->st_ino,
        .mode = (uint32_t)source->st_mode,
        .links = (uint32_t)source->st_nlink,
        .uid = (uint32_t)source->st_uid,
        .gid = (uint32_t)source->st_gid,
        .rdevice = (uint64_t)source->st_rdev,
        .size = (int64_t)source->st_size,
        .block_size = (int32_t)source->st_blksize,
        .blocks = (int64_t)source->st_blocks,
        .accessed = {(int32_t)source->st_atim.tv_sec, (int32_t)source->st_atim.tv_nsec},
        .modified = {(int32_t)source->st_mtim.tv_sec, (int32_t)source->st_mtim.tv_nsec},
        .changed = {(int32_t)source->st_ctim.tv_sec, (int32_t)source->st_ctim.tv_nsec},
        .inode = (uint64_t)source->st_ino
    };
    memcpy(ptr(destination), &result, sizeof(result));
    return 0;
}

uint64_t gate_fstat64(const uint32_t *a)
{
    struct stat result;
    if (fstat((int)(int32_t)a[0], &result)) return UINT32_MAX;
    return copy_stat(a[1], &result);
}

uint64_t gate_fstatat64(const uint32_t *a)
{
    struct stat result;
    if (fstatat((int)(int32_t)a[0], ptr(a[1]), &result, (int)(int32_t)a[3]))
        return UINT32_MAX;
    return copy_stat(a[2], &result);
}

uint64_t gate_statx(const uint32_t *a)
{
    return (uint32_t)statx((int)(int32_t)a[0], ptr(a[1]), (int)(int32_t)a[2],
                           (unsigned int)a[3], ptr(a[4]));
}

static uint64_t copy_statvfs(uint32_t destination, const struct statvfs *source)
{
    if (!destination) return error_result(EFAULT);
    if (source->f_bsize > UINT32_MAX || source->f_frsize > UINT32_MAX ||
        source->f_flag > UINT32_MAX || source->f_namemax > UINT32_MAX)
        return error_result(EOVERFLOW);
    GuestStatvfs64 result = {
        .block_size = (uint32_t)source->f_bsize,
        .fragment_size = (uint32_t)source->f_frsize,
        .blocks = (uint64_t)source->f_blocks,
        .free_blocks = (uint64_t)source->f_bfree,
        .available_blocks = (uint64_t)source->f_bavail,
        .files = (uint64_t)source->f_files,
        .free_files = (uint64_t)source->f_ffree,
        .available_files = (uint64_t)source->f_favail,
        .filesystem_id = (uint32_t)source->f_fsid,
        .flags = (uint32_t)source->f_flag,
        .name_max = (uint32_t)source->f_namemax
    };
    memcpy(ptr(destination), &result, sizeof(result));
    return 0;
}

uint64_t gate_fstatvfs64(const uint32_t *a)
{
    struct statvfs result;
    if (fstatvfs((int)(int32_t)a[0], &result)) return UINT32_MAX;
    return copy_statvfs(a[1], &result);
}

static bool open_needs_mode(int flags)
{
    return (flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE;
}

uint64_t gate_open64(const uint32_t *a)
{
    int flags = (int)(int32_t)a[1];
    mode_t mode = open_needs_mode(flags) ? (mode_t)a[2] : 0;
    return (uint32_t)open(ptr(a[0]), flags, mode);
}

uint64_t gate_openat64(const uint32_t *a)
{
    int flags = (int)(int32_t)a[2];
    mode_t mode = open_needs_mode(flags) ? (mode_t)a[3] : 0;
    return (uint32_t)openat((int)(int32_t)a[0], ptr(a[1]), flags, mode);
}

/* The overlay duplicates descriptors. Never pass pointer-valued fcntl
 * commands through without translating their architecture-specific ABI. */
uint64_t gate_fcntl64(const uint32_t *a)
{
    if (a[1] != F_DUPFD_CLOEXEC) return error_result(EINVAL);
    return (uint32_t)fcntl((int)a[0], F_DUPFD_CLOEXEC, (int)a[2]);
}

uint64_t gate_close(const uint32_t *a)
{
    return (uint32_t)close((int)(int32_t)a[0]);
}

uint64_t gate_read(const uint32_t *a)
{
    return (uint32_t)read((int)(int32_t)a[0], ptr(a[1]), (size_t)a[2]);
}

uint64_t gate_write(const uint32_t *a)
{
    return (uint32_t)write((int)(int32_t)a[0], ptr(a[1]), (size_t)a[2]);
}

uint64_t gate_pread64(const uint32_t *a)
{
    return (uint32_t)pread((int)(int32_t)a[0], ptr(a[1]), (size_t)a[2],
                           (off_t)(int64_t)wide(a + 3));
}

uint64_t gate_lseek64(const uint32_t *a)
{
    return (uint64_t)lseek((int)(int32_t)a[0], (off_t)(int64_t)wide(a + 1),
                           (int)(int32_t)a[3]);
}

uint64_t gate_ftruncate64(const uint32_t *a)
{
    return (uint32_t)ftruncate((int)(int32_t)a[0], (off_t)(int64_t)wide(a + 1));
}

uint64_t gate_fsync(const uint32_t *a)
{
    return (uint32_t)fsync((int)(int32_t)a[0]);
}

uint64_t gate_fchmod(const uint32_t *a)
{
    return (uint32_t)fchmod((int)(int32_t)a[0], (mode_t)a[1]);
}

uint64_t gate_mkdirat(const uint32_t *a)
{
    return (uint32_t)mkdirat((int)(int32_t)a[0], ptr(a[1]), (mode_t)a[2]);
}

uint64_t gate_unlinkat(const uint32_t *a)
{
    return (uint32_t)unlinkat((int)(int32_t)a[0], ptr(a[1]), (int)(int32_t)a[2]);
}

uint64_t gate_futimens(const uint32_t *a)
{
    struct timespec times[2];
    if (a[1]) {
        const GuestTimespec *guest = ptr(a[1]);
        for (size_t i = 0; i < 2; ++i)
            times[i] = (struct timespec){.tv_sec = (time_t)guest[i].seconds,
                                       .tv_nsec = (long)guest[i].nanoseconds};
    }
    return (uint32_t)futimens((int)(int32_t)a[0], a[1] ? times : NULL);
}

uint64_t gate_poll(const uint32_t *a)
{
    return (uint32_t)poll(ptr(a[0]), (nfds_t)a[1], (int)(int32_t)a[2]);
}

uint64_t gate_sysconf(const uint32_t *a)
{
    int name = (int)(int32_t)a[0];
    if (name == _SC_LONG_BIT || name == _SC_WORD_BIT) return 32;
    long result = sysconf(name);
    if (!fits_signed_word((int64_t)result)) return error_result(EOVERFLOW);
    return (uint32_t)(int32_t)result;
}

uint64_t gate_syscall(const uint32_t *a)
{
    /* Never pass an i386 syscall number or its untyped arguments to amd64. */
    switch (a[0]) {
    case 356: /* i386 __NR_memfd_create */
        return (uint32_t)syscall(SYS_memfd_create, ptr(a[1]), (unsigned int)a[2]);
    default:
        return error_result(ENOSYS);
    }
}

uint64_t gate_mmap64(const uint32_t *a)
{
    int flags = (int)(int32_t)a[3];
    if (!a[0]) flags |= MAP_32BIT;
    void *result = mmap(ptr(a[0]), (size_t)a[1], (int)(int32_t)a[2], flags,
                        (int)(int32_t)a[4], (off_t)(int64_t)wide(a + 5));
    if (result == MAP_FAILED) return UINT32_MAX;
    if ((uintptr_t)result > UINT32_MAX ||
        (uint64_t)(uintptr_t)result + (uint64_t)a[1] > UINT64_C(0x100000000)) {
        munmap(result, (size_t)a[1]);
        return error_result(ENOMEM);
    }
    return word(result);
}

typedef struct {
    DIR *native;
    void *entry;
    size_t capacity;
} Directory;

uint64_t gate_fdopendir(const uint32_t *a)
{
    Directory *directory = low_alloc(sizeof(*directory));
    if (!directory) return 0;
    DIR *native = fdopendir((int)a[0]);
    if (!native) {
        int error = errno;
        low_free(directory);
        errno = error;
        return 0;
    }
    *directory = (Directory){.native = native};
    return word(directory);
}

uint64_t gate_readdir64(const uint32_t *a)
{
    Directory *directory = ptr(a[0]);
    struct dirent64 *entry = readdir64(directory->native);
    if (!entry) return 0;
    int error = errno;
    /* getdents64 records have identical field offsets and record alignment
     * on both architectures; their trailing names may exceed d_name[256]. */
    size_t length = (size_t)entry->d_reclen;
    if (directory->capacity < length) {
        size_t capacity = length > sizeof(*entry) ? length : sizeof(*entry);
        void *larger = low_realloc(directory->entry, capacity);
        if (!larger) { errno = ENOMEM; return 0; }
        directory->entry = larger;
        directory->capacity = capacity;
    }
    memcpy(directory->entry, entry, length);
    errno = error;
    return word(directory->entry);
}

uint64_t gate_closedir(const uint32_t *a)
{
    Directory *directory = ptr(a[0]);
    int result = closedir(directory->native), error = errno;
    low_free(directory->entry);
    low_free(directory);
    errno = error;
    return (uint32_t)result;
}

typedef struct {
    FILE *native;
    bool bridge_error;
} File;

static uint64_t open_file(const uint32_t *a, bool descriptor)
{
    File *file = low_alloc(sizeof(*file));
    if (!file) return 0;
    FILE *native = descriptor ? fdopen((int)(int32_t)a[0], ptr(a[1])) :
                                fopen(ptr(a[0]), ptr(a[1]));
    if (!native) {
        int error = errno;
        low_free(file);
        errno = error;
        return 0;
    }
    *file = (File){.native = native};
    return word(file);
}


uint64_t gate_fopen64(const uint32_t *a)
{
    return open_file(a, false);
}

uint64_t gate_fdopen(const uint32_t *a)
{
    return open_file(a, true);
}

uint64_t gate_fread(const uint32_t *a)
{
    File *file = ptr(a[3]);
    return (uint32_t)fread(ptr(a[0]), (size_t)a[1], (size_t)a[2], file->native);
}

uint64_t gate_fclose(const uint32_t *a)
{
    File *file = ptr(a[0]);
    int result = fclose(file->native), error = errno;
    low_free(file);
    errno = error;
    return (uint32_t)result;
}

uint64_t gate_ferror(const uint32_t *a)
{
    File *file = ptr(a[0]);
    flockfile(file->native);
    bool error = file->bridge_error || ferror_unlocked(file->native);
    funlockfile(file->native);
    return error;
}

static uint64_t read_delimited(uint32_t line_address, uint32_t capacity_address,
                               int delimiter, uint32_t file_address)
{
    File *file = ptr(file_address);
    if (!line_address || !capacity_address) return error_result(EINVAL);
    uint32_t *line_word = ptr(line_address), *capacity_word = ptr(capacity_address);
    char *line = ptr(*line_word);
    size_t capacity = (size_t)*capacity_word, length = 0;
    int failure = 0;
    flockfile(file->native);
    if (file->bridge_error || ferror_unlocked(file->native)) {
        funlockfile(file->native);
        return UINT32_MAX;
    }
    if (!line || !capacity) {
        capacity = 120;
        char *allocated = low_realloc(line, capacity);
        if (!allocated) { failure = ENOMEM; goto failed; }
        line = allocated;
        *line_word = word(line);
        *capacity_word = (uint32_t)capacity;
    }
    for (;;) {
        int next = getc_unlocked(file->native);
        if (next == EOF) {
            if (ferror_unlocked(file->native) || !length) {
                if (length) line[length] = 0;
                funlockfile(file->native);
                return UINT32_MAX;
            }
            break;
        }
        if (length == INT32_MAX) {
            ungetc(next, file->native);
            failure = EOVERFLOW;
            goto failed;
        }
        if (length + 2 > capacity) {
            size_t larger_capacity = capacity * 2;
            if (larger_capacity > (size_t)INT32_MAX + 1)
                larger_capacity = (size_t)INT32_MAX + 1;
            char *larger = low_realloc(line, larger_capacity);
            if (!larger) {
                ungetc(next, file->native);
                failure = ENOMEM;
                goto failed;
            }
            line = larger;
            capacity = larger_capacity;
            *line_word = word(line);
            *capacity_word = (uint32_t)capacity;
        }
        line[length++] = (char)next;
        if ((unsigned char)next == (unsigned char)delimiter) break;
    }
    line[length] = 0;
    funlockfile(file->native);
    return (uint32_t)length;
failed:
    if (line && length < (size_t)*capacity_word) line[length] = 0;
    file->bridge_error = true;
    funlockfile(file->native);
    return error_result(failure);
}

uint64_t gate_getline(const uint32_t *a)
{
    return read_delimited(a[0], a[1], '\n', a[2]);
}


uint64_t gate___getdelim(const uint32_t *a)
{
    return read_delimited(a[0], a[1], (int)(int32_t)a[2], a[3]);
}

static int compare_guest(const void *left, const void *right, void *context)
{
    uint32_t arguments[2] = {word(left), word(right)};
    return (int)(int32_t)guest_call(*(const uint32_t *)context, arguments, 2);
}

uint64_t gate_qsort(const uint32_t *a)
{
    uint32_t comparator = a[3];
    qsort_r(ptr(a[0]), (size_t)a[1], (size_t)a[2], compare_guest, &comparator);
    return 0;
}
