#ifndef TYCOON_LAUNCHER_H
#define TYCOON_LAUNCHER_H

#include <gtk/gtk.h>

void show_error(GtkWindow *parent, const char *message);
void configuration(GtkButton *button, gpointer directory);
void advanced_options(GtkButton *button, gpointer directory);
char *probe_renderer(GString *report);
void diagnostic_report(GtkButton *button, gpointer directory);

#endif
