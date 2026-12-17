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

const DisplayMode display_modes[] = {
    {640,480,32}, {800,600,32}, {1024,768,32}, {1280,960,32}, {1600,1200,32},
    {1280,720,32}, {1600,900,32}, {1920,1080,32},
    {640,480,16}, {800,600,16}, {1024,768,16}, {1280,960,16}, {1600,1200,16}
};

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

/* Keep native choices in // comments ignored by the retail command reader
 * (0x438978). Hex keeps UTF-8 device names out of its signed-byte lexer. */
static bool field(char *line, Settings *s, DisplayMode *mode)
{
    char group[16], key[32], value[480];
    if (sscanf(line, "%15s %31s %479s", group, key, value) != 3) return false;
    if (!strcmp(group, "//") && !strcmp(key, "LinuxAudio")) {
        size_t i = 0;
        for (; i + 1 < sizeof s->audio && value[2*i] && value[2*i+1]; ++i) {
            unsigned byte;
            if (sscanf(value + 2*i, "%2x", &byte) != 1) break;
            s->audio[i] = (char)byte;
        }
        s->audio[i] = 0;
        return true;
    }
    int n = strtol(value, NULL, 10);
    if (!strcmp(group, "//")) {
        if (!strcmp(key, "LinuxSoftware")) s->software = n != 0;
        else if (!strcmp(key, "LinuxMute")) s->mute = n != 0;
        else if (!strcmp(key, "LinuxCleanPlay")) s->clean_play = n != 0;
        else return false;
    } else if (!strcasecmp(group, "SysSetup")) {
        if (!strcasecmp(key, "width")) mode->width = n;
        else if (!strcasecmp(key, "height")) mode->height = n;
        else if (!strcasecmp(key, "bitdepth")) mode->depth = n;
        else if (!strcasecmp(key, "texbitdepth")) s->texture = n == 16 ? 16 : 32;
        else if (!strcasecmp(key, "Texdetail")) s->detail = n >= 0 && n <= 2 ? n : 2;
        else if (!strcasecmp(key, "music")) s->no_music = n != 0;
        else if (!strcasecmp(key, "NoMovie")) s->no_movie = n != 0;
        else if (!strcasecmp(key, "Window")) s->windowed = n != 0;
        else if (!strcasecmp(key, "shware")) s->hardware_mixing = n != 0;
        else if (!strcasecmp(key, "No3d")) s->no_3d = n != 0;
        else if (!strcasecmp(key, "Fog")) s->fog = n != 0;
        else if (!strcasecmp(key, "Multitexture")) s->multitexture = n != 0;
        else if (!strcasecmp(key, "Halos")) s->halos = n != 0;
        else return false;
    } else return false;
    return true;
}

/* During a save, pass unrelated lines through unchanged. Return 1 on first use. */
static int read_config(int dir, Settings *s, FILE *preserve)
{
    *s = (Settings){.mode = 2, .texture = 32, .detail = 2, .windowed = 1,
                    .hardware_mixing = 1, .fog = 1, .multitexture = 1, .halos = 1};
    DisplayMode mode = display_modes[s->mode];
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
    char line[512];
    while (fgets(line, sizeof line, file)) {
        if (!strchr(line, '\n') && !feof(file)) {
            fclose(file);
            errno = EOVERFLOW;
            return -1;
        }
        if (!field(line, s, &mode) && preserve) {
            fputs(line, preserve);
            if (!strchr(line, '\n')) fputs("\r\n", preserve);
        }
    }
    bool failed = ferror(file);
    if (fclose(file) || failed) return -1;
    for (size_t i = 0; i < sizeof display_modes / sizeof *display_modes; ++i) {
        const DisplayMode *m = &display_modes[i];
        if (m->width == mode.width && m->height == mode.height && m->depth == mode.depth) s->mode = i;
    }
    return 0;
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
    if (rc == 1) {
        fputs("SysSetup api D3D\r\nSysSetup device 0\r\nSysSetup sound 0\r\n"
              "SysSetup avail 0\r\nSysSetup NetAdap 0\r\n", out);
    }
    fprintf(out, "SysSetup NoMovie %d\r\nSysSetup Window %d\r\nSysSetup shware %d\r\n"
            "SysSetup No3d %d\r\nSysSetup Fog %d\r\nSysSetup Multitexture %d\r\nSysSetup Halos %d\r\n",
            s->no_movie, s->windowed, s->hardware_mixing, s->no_3d, s->fog, s->multitexture, s->halos);
    const DisplayMode *m = &display_modes[s->mode];
    fprintf(out, "SysSetup width %d\r\nSysSetup height %d\r\nSysSetup bitdepth %d\r\n"
            "SysSetup texbitdepth %d\r\nSysSetup Texdetail %d\r\nSysSetup music %d\r\n"
            "// LinuxSoftware %d\r\n// LinuxMute %d\r\n// LinuxCleanPlay %d\r\n",
            m->width, m->height, m->depth, s->texture, s->detail, s->no_music,
            s->software, s->mute, s->clean_play);
    if (*s->audio) {
        fputs("// LinuxAudio ", out);
        for (const unsigned char *c = (const unsigned char *)s->audio; *c; ++c) fprintf(out, "%02x", *c);
        fputs("\r\n", out);
    }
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
