#define _POSIX_C_SOURCE 200809L
#include "settings.h"
#include "launcher.h"
#include <SDL.h>
#include <errno.h>
#include <unistd.h>

/* Both retail settings dialogs use the same classic controls. */
static const char css[] =
    "#config { background: #f5f5f5; }"
    "#config * { color: #101010; font: 12px 'Liberation Sans', sans-serif; text-shadow: none; }"
    "#config *:disabled { color: #858585; }"
    "#config #notice { font-size: 11px; }"
    "#config #ok { outline: 1px dotted black; outline-offset: -4px; }"
    "#config frame > border { border: 1px solid #a6a6a6; border-radius: 0; }"
    "#config frame > label { padding: 0 4px; margin-left: 6px; }"
    "#config checkbutton, #config radiobutton { min-height: 18px; padding: 0; margin: 0; }"
    "#config radio, #config check { min-height: 12px; min-width: 12px; margin-right: 6px;"
    "  border: 1px solid #777; background: white; box-shadow: inset 1px 1px #ddd; }"
    "#config radio:checked { background: radial-gradient(circle, #151515 0%, #151515 34%, white 40%);"
    "  -gtk-icon-source: none; }"
    "#config check:checked { color: #111; }"
    "#config check { border-radius: 0; }"
    "#config radio:disabled, #config check:disabled { background: #eee; border-color: #bbb; }"
    "#config button { min-height: 0; min-width: 0; padding: 1px 4px; border-radius: 0;"
    "  background: #f5f5f5; border: 1px solid; border-color: white #6a6a6a #6a6a6a white;"
    "  box-shadow: inset 1px 1px #e3e3e3, inset -1px -1px #aaa; }"
    "#config button:active { border-color: #666 white white #666; background: #e6e6e6; }"
    "#config combobox button { background: white; border-color: #888 #ddd #ddd #888; box-shadow: none; }"
    "#config combobox button:disabled { background: #eee; }"
    "#config combobox arrow { min-width: 14px; min-height: 14px; }"
    /* GTK paints the open list in a popup, not the combo's button. */
    "#config menu { background: white; padding: 0; }"
    "#config menuitem { background: white; min-height: 18px; padding: 1px 4px;"
    "  border: solid #888; border-width: 0 1px; border-radius: 0; }"
    "#config menuitem:first-child { border-top-width: 1px; }"
    "#config menuitem:last-child { border-bottom-width: 1px; }"
    "#config menuitem:hover { background: #0064b5; color: white; }"
    "#config menuitem:hover * { color: white; }";

static GtkWidget *put(GtkFixed *area, GtkWidget *widget, int x, int y, int w, int h)
{
    gtk_widget_set_size_request(widget, w, h);
    gtk_fixed_put(area, widget, x, y);
    return widget;
}

static GtkWidget *radio(GtkFixed *area, GtkWidget *group, const char *text, int x, int y, gboolean selected)
{
    GtkWidget *widget = gtk_radio_button_new_with_label_from_widget(group ? GTK_RADIO_BUTTON(group) : NULL, text);
    if (selected) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(widget), TRUE);
    return put(area, widget, x, y, -1, 20);
}

static GtkComboBoxText *combo(GtkFixed *area, int x, int y, int width)
{
    GtkWidget *widget = put(area, gtk_combo_box_text_new(), x, y, width, 22);
    GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(widget));
    g_object_set(cells->data, "ellipsize", PANGO_ELLIPSIZE_END, "width-chars", 8, NULL);
    g_list_free(cells);
    return GTK_COMBO_BOX_TEXT(widget);
}

static gboolean checked(GtkWidget *widget)
{
    return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget));
}

static void select_renderer(GtkToggleButton *software, GtkComboBox *device)
{
    gtk_combo_box_set_active(device, gtk_toggle_button_get_active(software));
    g_autofree char *name = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(device));
    gtk_widget_set_tooltip_text(GTK_WIDGET(device), name);
}

static void mute_changed(GtkToggleButton *mute, GtkWidget *outputs)
{
    gtk_widget_set_sensitive(outputs, !gtk_toggle_button_get_active(mute));
}

static void done(GtkButton *button, GtkDialog *dialog)
{
    (void)button;
    gtk_dialog_response(dialog, GTK_RESPONSE_ACCEPT);
}

static GtkWidget *accept_button(GtkFixed *area, GtkWidget *dialog, const char *text, int x, int y, int w, int h)
{
    GtkWidget *button = put(area, gtk_button_new_with_label(text), x, y, w, h);
    gtk_widget_set_can_default(button, TRUE);
    gtk_window_set_default(GTK_WINDOW(dialog), button);
    g_signal_connect(button, "clicked", G_CALLBACK(done), dialog);
    return button;
}

static void edit_configuration(GtkWidget *dialog, GtkFixed *area, int fd, Settings *s)
{
    gtk_widget_set_size_request(GTK_WIDGET(area), 420, 390);

    put(area, gtk_frame_new("Renderer"), 11, 9, 238, 171);
    put(area, gtk_frame_new("Texture Bit Depth"), 255, 9, 154, 68);
    put(area, gtk_frame_new("Texture Detail"), 255, 80, 154, 100);
    put(area, gtk_frame_new("Sound"), 11, 185, 398, 76);
    put(area, gtk_frame_new("Network Adaptor"), 11, 269, 398, 66);

    GtkWidget *gl = radio(area, NULL, "OpenGL", 91, 48, !s->software);
    GtkWidget *vulkan = radio(area, gl, "Vulkan", 91, 27, FALSE);
    gtk_widget_set_sensitive(vulkan, FALSE);
    GtkWidget *software = radio(area, gl, "Software", 91, 69, s->software);
    put(area, gtk_label_new("Device"), 20, 92, -1, 16);
    GtkComboBoxText *device = combo(area, 20, 108, 220);
    g_autofree char *gpu = probe_renderer(NULL);
    gtk_combo_box_text_append_text(device, gpu ? gpu : "System default (OpenGL)");
    gtk_combo_box_text_append_text(device, "CPU (Mesa software)");
    /* The native D3D adapter exposes one device for the selected renderer. */
    gtk_widget_set_sensitive(GTK_WIDGET(device), FALSE);
    g_signal_connect(software, "toggled", G_CALLBACK(select_renderer), device);
    select_renderer(GTK_TOGGLE_BUTTON(software), GTK_COMBO_BOX(device));
    put(area, gtk_label_new("Screen Resolution"), 20, 133, -1, 16);
    GtkComboBoxText *resolution = combo(area, 20, 149, 220);
    for (size_t i = 0; i < G_N_ELEMENTS(display_modes); ++i) {
        const DisplayMode *m = &display_modes[i];
        char text[32];
        g_snprintf(text, sizeof text, "%d X %d X %d%s", m->width, m->height, m->depth,
                   m->width * 9 == m->height * 16 ? " (16:9)" : "");
        gtk_combo_box_text_append_text(resolution, text);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(resolution), s->mode);

    GtkWidget *sixteen = radio(area, NULL, "16 Bit", 304, 27, s->texture == 16);
    radio(area, sixteen, "32 Bit", 304, 48, s->texture == 32);
    GtkWidget *low = radio(area, NULL, "Low", 304, 100, s->detail == 0);
    GtkWidget *medium = radio(area, low, "Medium", 304, 124, s->detail == 1);
    radio(area, low, "High", 304, 148, s->detail == 2);

    put(area, gtk_label_new("Device"), 20, 207, -1, 16);
    GtkComboBoxText *outputs = combo(area, 20, 224, 220);
    gtk_combo_box_text_append_text(outputs, "Primary Sound Driver");
    int selected = 0, index = 0;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        int count = SDL_GetNumAudioDevices(0);
        for (int i = 0; i < count; ++i) {
            const char *name = SDL_GetAudioDeviceName(i, 0);
            if (!name || strlen(name) >= sizeof s->audio) continue;
            gtk_combo_box_text_append_text(outputs, name);
            ++index;
            if (!strcmp(name, s->audio)) selected = index;
        }
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(outputs), selected);
    GtkWidget *mute = put(area, gtk_check_button_new_with_label("No Sound"), 263, 205, -1, 21);
    GtkWidget *music = put(area, gtk_check_button_new_with_label("No Music"), 263, 231, -1, 21);
    g_signal_connect(mute, "toggled", G_CALLBACK(mute_changed), outputs);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mute), s->mute);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(music), s->no_music);
    GtkComboBoxText *network = combo(area, 20, 295, 380);
    gtk_combo_box_text_append_text(network, "Multiplayer unavailable");
    gtk_combo_box_set_active(GTK_COMBO_BOX(network), 0);
    gtk_widget_set_sensitive(GTK_WIDGET(network), FALSE);

    accept_button(area, dialog, "Done", 167, 349, 86, 26);
    gtk_widget_show_all(dialog);
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        s->mode = gtk_combo_box_get_active(GTK_COMBO_BOX(resolution));
        s->software = checked(software);
        s->texture = checked(sixteen) ? 16 : 32;
        s->detail = checked(low) ? 0 : checked(medium) ? 1 : 2;
        s->mute = checked(mute);
        s->no_music = checked(music);
        g_autofree char *name = gtk_combo_box_text_get_active_text(outputs);
        g_strlcpy(s->audio, gtk_combo_box_get_active(GTK_COMBO_BOX(outputs)) > 0 ? name : "", sizeof s->audio);
        if (!settings_save(fd, s)) break;
        show_error(GTK_WINDOW(dialog), g_strerror(errno));
    }
}

static GtkWidget *checkbox(GtkFixed *area, const char *text, int x, int y, int value)
{
    GtkWidget *widget = put(area, gtk_check_button_new_with_label(text), x, y, -1, 20);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(widget), value);
    return widget;
}

/* Dialog 141. Four of the checkboxes turn off an enabled retail feature. */
static void edit_advanced(GtkWidget *dialog, GtkFixed *area, int fd, Settings *s)
{
    gtk_widget_set_size_request(GTK_WIDGET(area), 481, 271);
    GtkWidget *note = gtk_label_new("These options are provided in case you are experiencing difficulties in launching or running\n"
                                    "Monopoly Tycoon.");
    gtk_widget_set_name(note, "notice");
    gtk_label_set_justify(GTK_LABEL(note), GTK_JUSTIFY_CENTER);
    put(area, note, 4, 7, 473, 32);
    put(area, gtk_frame_new("Miscellaneous"), 9, 46, 220, 70);
    put(area, gtk_frame_new("Sound"), 243, 46, 229, 70);
    put(area, gtk_frame_new("Video"), 9, 125, 220, 88);
    put(area, gtk_frame_new("Gameplay"), 243, 125, 229, 88);

    GtkWidget *movie = checkbox(area, "Disable intro movie", 21, 63, s->no_movie);
    GtkWidget *window = checkbox(area, "Windowed mode", 21, 88, s->windowed);
    GtkWidget *mixing = checkbox(area, "Disable hardware mixing", 255, 63, !s->hardware_mixing);
    gtk_widget_set_tooltip_text(mixing, "Prevent the game from requesting hardware mixing. Linux mixes audio in software.");
    GtkWidget *sound = checkbox(area, "Disable 3D sound", 255, 88, s->no_3d);
    GtkWidget *fog = checkbox(area, "Disable fog", 21, 140, !s->fog);
    GtkWidget *multi = checkbox(area, "Disable multi-texturing", 21, 163, !s->multitexture);
    GtkWidget *billboards = checkbox(area, "Disable 2D billboards", 21, 186, !s->halos);
    GtkWidget *clean_play = checkbox(area, "Clean Play: fix known exploits", 255, 140, s->clean_play);
    gtk_widget_set_tooltip_text(clean_play, "Resume saved auctions with the standing bid and computer opponents' bidding decisions restored.");
    GtkWidget *ok = accept_button(area, dialog, "OK", 203, 239, 75, 23);
    gtk_widget_set_name(ok, "ok");
    gtk_widget_grab_focus(ok);
    gtk_widget_show_all(dialog);
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        s->no_movie = checked(movie);
        s->windowed = checked(window);
        s->hardware_mixing = !checked(mixing);
        s->no_3d = checked(sound);
        s->fog = !checked(fog);
        s->multitexture = !checked(multi);
        s->halos = !checked(billboards);
        s->clean_play = checked(clean_play);
        if (!settings_save(fd, s)) break;
        show_error(GTK_WINDOW(dialog), g_strerror(errno));
    }
}

static void open_settings(GtkButton *button, const char *directory,
                          void (*edit)(GtkWidget *, GtkFixed *, int, Settings *))
{
    GtkWindow *parent = GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(button)));
    char path[PATH_MAX], message[512];
    int fd = settings_open(directory, path, message, sizeof message);
    if (fd < 0) { show_error(parent, message); return; }
    Settings settings;
    if (settings_read(fd, &settings) < 0) {
        show_error(parent, g_strerror(errno));
        close(fd);
        return;
    }
    g_autoptr(GtkCssProvider) provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(provider, css, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    GtkWidget *dialog = gtk_dialog_new();
    gtk_window_set_title(GTK_WINDOW(dialog), gtk_button_get_label(button));
    gtk_window_set_transient_for(GTK_WINDOW(dialog), parent);
    gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);
    gtk_window_set_position(GTK_WINDOW(dialog), GTK_WIN_POS_CENTER_ON_PARENT);
    gtk_widget_set_name(dialog, "config");
    GtkFixed *area = GTK_FIXED(gtk_fixed_new());
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), GTK_WIDGET(area));
    edit(dialog, area, fd, &settings);
    gtk_widget_destroy(dialog);
    gtk_style_context_remove_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider));
    close(fd);
}

void configuration(GtkButton *button, gpointer directory)
{
    open_settings(button, directory, edit_configuration);
}

void advanced_options(GtkButton *button, gpointer directory)
{
    open_settings(button, directory, edit_advanced);
}
