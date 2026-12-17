/* Build 543, dialog 123. The original draws the top left of loading.bmp
 * at native size. Coordinates below are client pixels at the reference DPI. */
#include "launcher.h"
#include "settings.h"
#include <errno.h>
#include <unistd.h>

static const char style[] =
    "#diagnostics { font: 9pt monospace; }"
    "#home button, #version {"
    "  font: 11px 'Liberation Sans', sans-serif; color: black; text-shadow: none;"
    "  min-width: 0; min-height: 0; padding: 0; margin: 0; border-radius: 0;"
    "  background: #f5f5f5; border: 1px solid; border-color: #fff #6a6a6a #6a6a6a #fff;"
    "  box-shadow: inset 1px 1px #e3e3e3, inset -1px -1px #a6a6a6;"
    "  outline: 1px dotted black; outline-offset: -4px; transition: none;"
    "}"
    "#home button:active {"
    "  background: #e3e3e3; border-color: #6a6a6a #fff #fff #6a6a6a;"
    "  box-shadow: inset 1px 1px #a6a6a6; padding: 1px 0 0 1px;"
    "}"
    "#version { box-shadow: inset 0 0 0 2px #f5f5f5, inset 3px 3px #a6a6a6, inset -3px -3px white,"
    "                         inset 4px 4px #6a6a6a, inset -4px -4px #e3e3e3; }";

void show_error(GtkWindow *parent, const char *message)
{
    GtkWidget *dialog = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR,
                                               GTK_BUTTONS_CLOSE, "%s", message);
    gtk_window_set_title(GTK_WINDOW(dialog), "Monopoly Tycoon");
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

static void play(GtkButton *button, gpointer path)
{
    /* Replace this client rather than leaving a launcher process behind.
     * The player locates and verifies mc.exe beside its own ELF. */
    execl(path, "monopoly-tycoon-linux", (char *)NULL);
    g_autofree char *message = g_strdup_printf("Cannot start monopoly-tycoon-linux: %s", g_strerror(errno));
    show_error(GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(button))), message);
}

static GtkWidget *add_button(GtkFixed *home, const char *title, int y, int height, GCallback action, gpointer data)
{
    GtkWidget *button = gtk_button_new_with_label(title);
    gtk_widget_set_size_request(button, 363, height);
    gtk_fixed_put(home, button, 11, y);
    g_signal_connect(button, "clicked", action, data);
    return button;
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (!exe) {
        show_error(NULL, "Cannot locate the launcher directory.");
        return 1;
    }
    g_autofree char *directory = g_path_get_dirname(exe);
    g_autofree char *player = g_build_filename(directory, "monopoly-tycoon-linux", NULL);
    g_autofree char *art = g_build_filename(directory, "gamedata", "loading.bmp", NULL);
    g_autoptr(GdkPixbuf) bitmap = gdk_pixbuf_new_from_file(art, NULL);
    if (!bitmap || gdk_pixbuf_get_width(bitmap) < 384 || gdk_pixbuf_get_height(bitmap) < 400) {
        show_error(NULL, !bitmap ? "Cannot load gamedata/loading.bmp beside the launcher."
                                 : "The installed gamedata/loading.bmp is too small.");
        return 1;
    }
    g_autoptr(GdkPixbuf) crop = gdk_pixbuf_new_subpixbuf(bitmap, 0, 0, 384, 400);
    g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, style, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "Monopoly Tycoon");
    gtk_window_set_resizable(GTK_WINDOW(window), FALSE);
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    GtkFixed *home = GTK_FIXED(gtk_fixed_new());
    gtk_widget_set_name(GTK_WIDGET(home), "home");
    gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(home));
    gtk_fixed_put(home, gtk_image_new_from_pixbuf(crop), 0, 0);
    GtkWidget *first = add_button(home, "Play", 236, 23, G_CALLBACK(play), player);
    add_button(home, "Configuration", 259, 22, G_CALLBACK(configuration), directory);
    add_button(home, "Advanced Options", 281, 22, G_CALLBACK(advanced_options), directory);
    add_button(home, "Generate Diagnostic Report", 303, 21, G_CALLBACK(diagnostic_report), directory);
    add_button(home, "Exit", 324, 23, G_CALLBACK(gtk_main_quit), NULL);
    GtkWidget *version = gtk_label_new("Monopoly Tycoon v1.4 (#543)  |  Refresh " REFRESH_VERSION "  |  " REFRESH_PLATFORM);
    gtk_widget_set_name(version, "version");
    gtk_widget_set_size_request(version, 363, 24);
    gtk_fixed_put(home, version, 11, 362);
    gtk_widget_grab_focus(first);
    gtk_widget_show_all(window);
    gtk_main();
    return 0;
}
