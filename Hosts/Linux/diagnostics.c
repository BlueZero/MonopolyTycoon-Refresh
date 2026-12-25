#define _POSIX_C_SOURCE 200809L
#include "launcher.h"
#include "identity.h"
#include "settings.h"
#include <SDL.h>
#include <SDL_opengl.h>
#include <errno.h>
#include <fcntl.h>
#include <gnu/libc-version.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

/* Only single-line hardware and version labels, never arbitrary diagnostics,
 * environment values, device names from settings or driver error messages. */
static const char *label(const char *value)
{
    if (!value || !*value || strlen(value) > 160) return "unavailable";
    for (const char *p = value; *p; ++p)
        if (!g_ascii_isalnum(*p) && !strchr(" ._+-(),[]", *p)) return "unavailable";
    return value;
}

/* Configuration and diagnostics probe the same default device. This is not
 * necessarily the device the player will use when Software is selected. */
char *probe_renderer(GString *report)
{
    if (SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        if (report) g_string_append(report, "SDL video and default OpenGL: unavailable\n");
        return NULL;
    }
    SDL_Window *window = SDL_CreateWindow("", 0, 0, 1, 1, SDL_WINDOW_HIDDEN | SDL_WINDOW_OPENGL);
    SDL_GLContext gl = window ? SDL_GL_CreateContext(window) : NULL;
    char *name = gl ? g_strdup((const char *)glGetString(GL_RENDERER)) : NULL;
    if (report) {
        SDL_DisplayMode desktop;
        g_string_append_printf(report, "SDL video: %s\n", label(SDL_GetCurrentVideoDriver()));
        if (!SDL_GetDesktopDisplayMode(0, &desktop)) {
            g_string_append_printf(report, "Primary desktop: %dx%d", desktop.w, desktop.h);
            if (desktop.refresh_rate > 0) g_string_append_printf(report, " at %d Hz", desktop.refresh_rate);
            g_string_append_c(report, '\n');
        }
        /* NVIDIA appends transport and CPU feature tags after the model. */
        g_autofree char *model = name ? g_strndup(name, strcspn(name, "/")) : NULL;
        const char *version = gl ? (const char *)glGetString(GL_VERSION) : NULL;
        g_string_append_printf(report, "Default GL renderer: %s\nOpenGL / driver: %s\n",
                               label(model), label(version));
    }
    if (gl) SDL_GL_DeleteContext(gl);
    if (window) SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return name;
}

/* Identify mixed launcher/player builds without relying on Git or a timestamp.
 * Only report a match status for the user's retail executable. */
static char *checksum(const char *directory, const char *file)
{
    g_autofree char *path = g_build_filename(directory, file, NULL);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    char *result = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 32 * 1024 * 1024) {
        g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
        guchar buffer[16384];
        ssize_t n;
        while ((n = read(fd, buffer, sizeof buffer))) {
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            g_checksum_update(sum, buffer, n);
        }
        if (!n) result = g_strdup(g_checksum_get_string(sum));
    }
    close(fd);
    return result;
}

static const char *on_off(int value) { return value ? "on" : "off"; }

static void append_settings(GString *text, int fd)
{
    Settings s;
    int status = fd < 0 ? -1 : settings_read(fd, &s);
    if (status < 0) {
        g_string_append(text, "\nSettings: unavailable (locked or unreadable)\n");
        return;
    }
    const DisplayMode *mode = &display_modes[s.mode];
    static const char *const details[] = {"low", "medium", "high"};
    g_string_append_printf(text, "\n%s settings\nDisplay: %dx%dx%d %s, %s\nTextures: %d-bit, %s\n"
                           "Fog: %s | Multi-texturing: %s | Billboards: %s\n"
                           "Sound: %s | Music: %s | 3D sound: %s\nIntro: %s | Clean Play: %s\n",
                           status ? "Default" : "Saved", mode->width, mode->height, mode->depth,
                           s.windowed ? "windowed" : "fullscreen", s.software ? "Software" : "OpenGL",
                           s.texture, details[s.detail], on_off(s.fog), on_off(s.multitexture), on_off(s.halos),
                           on_off(!s.mute), on_off(!s.no_music), on_off(!s.no_3d), on_off(!s.no_movie), on_off(s.clean_play));
}

static GString *collect(const char *directory)
{
    GString *text = g_string_new("MonopolyTycoon-Refresh " REFRESH_VERSION " | " REFRESH_PLATFORM "\n");
    g_autofree char *launcher = checksum(directory, "monopoly-tycoon-launcher");
    g_autofree char *player = checksum(directory, "monopoly-tycoon-linux");
    g_autofree char *game = checksum(directory, "mc.exe");
    g_string_append_printf(text, "Build IDs (SHA-256): launcher %.12s | player %.12s\nRetail: %s\n",
                           launcher ? launcher : "unavailable", player ? player : "unavailable",
                           !game ? "missing or unreadable" : !strcmp(game, RETAIL_SHA256) ? "1.4 #543 verified" : "unsupported mc.exe");
    g_autofree char *os = g_get_os_info(G_OS_INFO_KEY_ID);
    g_autofree char *version = g_get_os_info(G_OS_INFO_KEY_VERSION_ID);
#ifdef REFRESH_LIBAV
    const char *decoder = "embedded FFmpeg 9.1 (LGPL 2.1 or later)";
#else
    g_autofree char *ffmpeg = g_find_program_in_path("ffmpeg");
    const char *decoder = ffmpeg ? "found" : "not found";
#endif
    struct utsname system;
    SDL_version sdl;
    SDL_GetVersion(&sdl);
    g_string_append_printf(text, "\nLinux: %s%s%s | CPU architecture: %s\n"
                           "glibc %s | SDL %u.%u.%u | GTK %u.%u.%u\nFFmpeg: %s\n",
                           label(os), version ? " " : "", version ? label(version) : "",
                           uname(&system) ? "unavailable" : label(system.machine), gnu_get_libc_version(),
                           sdl.major, sdl.minor, sdl.patch, gtk_get_major_version(), gtk_get_minor_version(),
                           gtk_get_micro_version(), decoder);
    g_free(probe_renderer(text));
    return text;
}

void diagnostic_report(GtkButton *button, gpointer directory)
{
    GtkWindow *parent = GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(button)));
    g_autoptr(GString) text = collect(directory);
    char path[PATH_MAX], message[512];
    int fd = settings_open(directory, path, message, sizeof message);
    append_settings(text, fd);
    gboolean saved = FALSE;
    if (fd >= 0) {
        /* The directory lock excludes another writer after an interrupted save. */
        unlinkat(fd, ".diagnostics.tmp", 0);
        saved = write_report(fd, ".diagnostics.tmp", "diagnostics.txt", text->str, text->len);
        close(fd);
    }

    enum { OPEN_FOLDER = 1 };
    GtkWidget *dialog = gtk_dialog_new_with_buttons("Diagnostic Report", parent, GTK_DIALOG_MODAL,
                                                  "_Copy Report", GTK_RESPONSE_APPLY, NULL);
    if (saved) gtk_dialog_add_button(GTK_DIALOG(dialog), "_Open Report Folder", OPEN_FOLDER);
    gtk_dialog_add_button(GTK_DIALOG(dialog), "C_lose", GTK_RESPONSE_CLOSE);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CLOSE);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_box_set_spacing(box, 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *note = gtk_label_new(saved ? "Saved diagnostics.txt locally. Review before sharing. Nothing was uploaded."
                                          : "Could not save diagnostics.txt. You can still copy the report. Nothing was uploaded.");
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_label_set_xalign(GTK_LABEL(note), 0);
    gtk_box_pack_start(box, note, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_size_request(scroll, 540, 335);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroll), GTK_SHADOW_IN);
    GtkWidget *view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
    gtk_widget_set_name(view, "diagnostics");
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 6);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), text->str, text->len);
    gtk_container_add(GTK_CONTAINER(scroll), view);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    gtk_widget_show_all(dialog);
    for (;;) {
        int response = gtk_dialog_run(GTK_DIALOG(dialog));
        if (response == GTK_RESPONSE_APPLY) {
            GtkClipboard *clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
            gtk_clipboard_set_text(clipboard, text->str, text->len);
            gtk_clipboard_store(clipboard);
            gtk_label_set_text(GTK_LABEL(note), "Copied to the clipboard. Review before sharing. Nothing was uploaded.");
        } else if (response == OPEN_FOLDER) {
            g_autofree char *uri = g_filename_to_uri(path, NULL, NULL);
            if (!uri || !gtk_show_uri_on_window(GTK_WINDOW(dialog), uri, GDK_CURRENT_TIME, NULL))
                show_error(GTK_WINDOW(dialog), "Cannot open the report folder. Use Copy Report instead.");
        } else break;
    }
    gtk_widget_destroy(dialog);
}
