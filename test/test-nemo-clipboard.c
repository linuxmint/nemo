#include <libnemo-private/nemo-clipboard.h>

#include <gtk/gtk.h>
#include <string.h>

static void
get_copied_files (GtkClipboard     *clipboard,
                  GtkSelectionData *selection,
                  guint             info,
                  gpointer          user_data)
{
    const char *data = "copy\nfile:///copied.txt";

    gtk_selection_data_set (selection, gtk_selection_data_get_target (selection),
                            8, (const guchar *) data, strlen (data));
}

static void
clipboard_cleared (GtkClipboard *clipboard,
                   gpointer      user_data)
{
    gboolean *cleared = user_data;

    *cleared = TRUE;
}

static void
test_clear_if_colliding_uris (void)
{
    GtkWidget *window = gtk_window_new (GTK_WINDOW_TOPLEVEL);
    GtkClipboard *clipboard = nemo_clipboard_get (window);
    const GtkTargetEntry target = { "x-special/gnome-copied-files", 0, 0 };
    GdkAtom copied_files_atom = gdk_atom_intern_static_string (target.target);
    GList unrelated = { .data = "file:///unrelated.txt" };
    GList matching = { .data = "file:///copied.txt", .prev = &unrelated };
    gboolean cleared = FALSE;

    g_assert_true (gtk_clipboard_set_with_data (clipboard, &target, 1,
                                              get_copied_files, clipboard_cleared, &cleared));

    nemo_clipboard_clear_if_colliding_uris (window, &unrelated, copied_files_atom);
    g_assert_false (cleared);

    unrelated.next = &matching;
    nemo_clipboard_clear_if_colliding_uris (window, &unrelated, copied_files_atom);
    g_assert_true (cleared);

    gtk_widget_destroy (window);
}

int
main (int argc, char **argv)
{
    gtk_test_init (&argc, &argv, NULL);
    g_test_add_func ("/clipboard/clear-if-colliding-uris", test_clear_if_colliding_uris);

    return g_test_run ();
}
