#ifndef REFRESH_CONFIG_H
#define REFRESH_CONFIG_H

#include "../Linux/settings.h"
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const DisplayMode display_modes[] = {
    {640,480,32}, {800,600,32}, {1024,768,32}, {1280,960,32}, {1600,1200,32},
    {1280,720,32}, {1600,900,32}, {1920,1080,32},
    {640,480,16}, {800,600,16}, {1024,768,16}, {1280,960,16}, {1600,1200,16}
};

#ifndef REFRESH_GUEST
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

static void config_defaults(Settings *s)
{
    *s = (Settings){.mode = 2, .texture = 32, .detail = 2, .windowed = 1,
                    .hardware_mixing = 1, .fog = 1, .multitexture = 1, .halos = 1};
}

/* Takes ownership of file. Preserve unrecognized retail settings on save. */
static int config_parse(FILE *file, Settings *s, FILE *preserve)
{
    DisplayMode mode = display_modes[s->mode];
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

static void config_print(FILE *out, const Settings *s, bool first)
{
    if (first) {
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
}
#endif
#endif
