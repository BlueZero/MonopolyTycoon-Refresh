#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "settings.h"
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../Common/config.h"

#ifndef REFRESH_GUEST
static bool inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    return !strncmp(path, dir, n) && (!path[n] || path[n] == '/');
}

int settings_open(const char *game, char *directory, char *message, size_t size)
{
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    bool absolute = xdg && *xdg == '/';
    if (!absolute && (!home || *home != '/')) {
        snprintf(message, size, "Set HOME or XDG_DATA_HOME to an absolute path");
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s%s/monopoly-tycoon/retail", absolute ? xdg : home,
                 absolute ? "" : "/.local/share") >= (int)sizeof path) {
        snprintf(message, size, "Data path too long");
        return -1;
    }
    for (char *end = path + 1; ; ++end) {
        if (*end && *end != '/') continue;
        char sep = *end;
        *end = 0;
        if (inside(path, game)) {
            snprintf(message, size, "Data directory must be outside the game installation");
            return -1;
        }
        if (mkdir(path, 0700) && errno != EEXIST) {
            snprintf(message, size, "Cannot create the private data directory: %s", strerror(errno));
            return -1;
        }
        if (!realpath(path, directory) || inside(directory, game) || (!sep && inside(game, directory))) {
            snprintf(message, size, "Unsafe data directory: check HOME or XDG_DATA_HOME");
            return -1;
        }
        *end = sep;
        if (!sep) break;
    }
    int fd = open(directory, O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB)) {
        snprintf(message, size, "Cannot lock the private data directory; is the game already running?");
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

/* Also called from the crash signal handler. Use only async-signal-safe
 * operations and replace the directory entry, never a link's target. */
int write_report(int dir, const char *temporary, const char *name, const char *text, size_t left)
{
    int fd = openat(dir, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    while (left) {
        ssize_t n = write(fd, text, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        left -= n;
        text += n;
    }
    if (!close(fd) && !left && !renameat(dir, temporary, dir, name)) return 1;
    unlinkat(dir, temporary, 0);
    return 0;
}


/* During a save, pass unrelated lines through unchanged. Return 1 on first use. */
static int read_config(int dir, Settings *s, FILE *preserve)
{
    config_defaults(s);
    int fd = openat(dir, "config.cfg", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 1 : -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    FILE *file = fdopen(fd, "r");
    if (!file) { close(fd); return -1; }
    return config_parse(file, s, preserve);
}

int settings_read(int dir, Settings *s) { return read_config(dir, s, NULL); }

int settings_save(int dir, const Settings *s)
{
    const char *temp = ".config.cfg.new";
    /* The exclusive directory lock also owns any interrupted write. */
    if (unlinkat(dir, temp, 0) && errno != ENOENT) return -1;
    int fd = openat(dir, temp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    FILE *out = fdopen(fd, "w");
    if (!out) { close(fd); goto fail; }
    Settings previous;
    int rc = read_config(dir, &previous, out);
    if (rc < 0) { fclose(out); goto fail; }
    config_print(out, s, rc == 1);
    bool failed = ferror(out) || fflush(out) || fsync(fd);
    if (fclose(out) || failed || renameat(dir, temp, dir, "config.cfg")) goto fail;
    return 0;
fail: {
    int error = errno;
    unlinkat(dir, temp, 0);
    errno = error;
    return -1;
}
}
#endif
