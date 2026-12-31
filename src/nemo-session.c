/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <config.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include "nemo-session.h"
#include "nemo-window-private.h"
#include <libnemo-private/nemo-file-utilities.h>

/* Version, windows in creation order. Each window contains the split axis,
 * divider in pixels, active pane and ordered (active tab, URI list) pairs. */
#define SESSION_VERSION 1
#define WINDOWS_TYPE "a(biia(ias))"

/* Only the browser application registers windows. GtkApplication's own
 * list is reordered whenever focus changes. */
static GList *windows;
static guint save_id;
static guint session_subscription;
static gboolean ending_session;
static char *last_saved;

static char *
session_path (void)
{
	g_autofree char *directory = nemo_get_user_directory ();
	return g_build_filename (directory, "last-session", NULL);
}

static gboolean
private_session_file (const char *path)
{
	GStatBuf st;

	return g_lstat (path, &st) == 0 && S_ISREG (st.st_mode) &&
	       st.st_uid == geteuid () && (st.st_mode & 0777) == 0600;
}

/* GLib 2.86+ gives the new file the old one's mode, so fix that before writing. */
static gboolean
prepare_session_file (const char *path, GError **error)
{
	GStatBuf st;
	int result;

	if (g_lstat (path, &st) != 0) {
		return TRUE;
	}
	if (S_ISREG (st.st_mode) && st.st_uid == geteuid ()) {
		result = g_chmod (path, 0600);
	} else {
		result = g_unlink (path);
	}
	if (result != 0) {
		int saved_errno = errno;
		g_set_error_literal (error, G_FILE_ERROR, g_file_error_from_errno (saved_errno),
		                     g_strerror (saved_errno));
	}
	return result == 0;
}

static gboolean
save_session (gpointer data)
{
	GVariantBuilder builder;
	g_autoptr (GVariant) state = NULL;
	g_autofree char *text = NULL;
	g_autofree char *path = NULL;
	g_autoptr (GError) error = NULL;
	gboolean saved;
	gboolean have_record = FALSE;

	save_id = 0;
	g_variant_builder_init (&builder, G_VARIANT_TYPE (WINDOWS_TYPE));
	for (GList *l = windows; l != NULL; l = l->next) {
		NemoWindow *window = l->data;
		NemoWindowDetails *details = window->details;
		GVariant *record = nemo_window_collect_session (window);

		if (record != NULL) {
			g_clear_pointer (&details->session_record, g_variant_unref);
			details->session_record = g_variant_ref_sink (record);
			details->restoring_session = FALSE;
		} else if (details->restoring_session) {
			/* Keep the original file intact until the restore completes. */
			g_variant_builder_clear (&builder);
			return G_SOURCE_REMOVE;
		}

		/* An ordinary pending tab must not block saves for other windows. */
		if (details->session_record != NULL) {
			g_variant_builder_add_value (&builder, details->session_record);
			have_record = TRUE;
		}
	}

	state = g_variant_ref_sink (g_variant_new ("(i@" WINDOWS_TYPE ")", SESSION_VERSION,
	                                           g_variant_builder_end (&builder)));
	/* Protect a previous run during initial loading, but still record
	 * intentional closes if only uncommitted windows remain. */
	if (windows != NULL && !have_record && last_saved == NULL) {
		return G_SOURCE_REMOVE;
	}
	text = g_variant_print (state, FALSE);
	path = session_path ();
	if (g_strcmp0 (text, last_saved) == 0 && private_session_file (path)) {
		return G_SOURCE_REMOVE;
	}

#if GLIB_CHECK_VERSION (2, 66, 0)
	saved = prepare_session_file (path, &error) &&
	        g_file_set_contents_full (path, text, -1,
	                                  G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
	                                  0600, &error);
#else
	g_autoptr (GFile) file = g_file_new_for_path (path);
	saved = g_file_replace_contents (file, text, strlen (text), NULL, FALSE,
	                                 G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION,
	                                 NULL, NULL, &error);
#endif
	if (saved) {
		g_free (last_saved);
		last_saved = g_steal_pointer (&text);
	} else {
		g_warning ("Could not save browser session: %s", error->message);
	}
	return G_SOURCE_REMOVE;
}

void
nemo_session_queue_save (void)
{
	if (!ending_session && save_id == 0 && (windows != NULL || last_saved != NULL)) {
		save_id = g_timeout_add (250, save_session, NULL);
	}
}

static void
window_destroyed (NemoWindow *window)
{
	/* Queue before removing the last intentionally closed window. */
	nemo_session_queue_save ();
	windows = g_list_remove (windows, window);
}

void
nemo_session_add_window (NemoWindow *window)
{
	GtkWidget *paned = window->details->content_paned;

	windows = g_list_append (windows, window);
	g_signal_connect (window, "destroy", G_CALLBACK (window_destroyed), NULL);
	g_signal_connect (window, "show", G_CALLBACK (nemo_session_queue_save), NULL);
	g_signal_connect (paned, "notify::position", G_CALLBACK (nemo_session_queue_save), NULL);
	g_signal_connect (paned, "notify::orientation", G_CALLBACK (nemo_session_queue_save), NULL);
}

static void
nemo_session_flush (void)
{
	if (!ending_session && (save_id != 0 || windows != NULL)) {
		g_clear_handle_id (&save_id, g_source_remove);
		save_session (NULL);
	}
}

void
nemo_session_stop (void)
{
	nemo_session_flush ();
	g_clear_pointer (&windows, g_list_free);
	g_clear_pointer (&last_saved, g_free);
}

/* GtkApplication emits query-end, but has no corresponding cancellation
 * signal. Follow the same session manager client signals as GTK. */
static void
session_signal (GDBusConnection *connection, const char *sender, const char *path,
                const char *interface, const char *signal, GVariant *parameters,
                gpointer user_data)
{
	if (g_str_equal (signal, "QueryEndSession")) {
		nemo_session_flush ();
		ending_session = TRUE;
	} else if (ending_session && g_str_equal (signal, "CancelEndSession")) {
		ending_session = FALSE;
		nemo_session_queue_save ();
	}
}

static void
session_shutdown (GApplication *app)
{
	if (session_subscription != 0) {
		g_dbus_connection_signal_unsubscribe (g_application_get_dbus_connection (app),
		                                      session_subscription);
		session_subscription = 0;
	}
	nemo_session_stop ();
}

void
nemo_session_init (GApplication *app)
{
	GDBusConnection *bus = g_application_get_dbus_connection (app);

	if (bus != NULL) {
		/* Observe only signals already delivered to GTK's registered client. */
		session_subscription = g_dbus_connection_signal_subscribe (
			bus, "org.gnome.SessionManager", "org.gnome.SessionManager.ClientPrivate",
			NULL, NULL, NULL, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE, session_signal, NULL, NULL);
	}
#if GTK_CHECK_VERSION (3, 24, 8)
	g_signal_connect (app, "query-end", G_CALLBACK (nemo_session_flush), NULL);
#endif
	g_signal_connect (app, "shutdown", G_CALLBACK (session_shutdown), NULL);
}

static gboolean
valid_window (GVariant *window)
{
	g_autoptr (GVariant) panes = NULL;
	gboolean vertical;
	int position, active_pane, active_tab;
	GVariantIter iter;
	const char **uris;

	g_variant_get (window, "(bii@a(ias))", &vertical, &position, &active_pane, &panes);
	if (position < 0 || active_pane < 0 || (gsize) active_pane >= g_variant_n_children (panes) ||
	    g_variant_n_children (panes) > 2) {
		return FALSE;
	}

	g_variant_iter_init (&iter, panes);
	while (g_variant_iter_next (&iter, "(i^a&s)", &active_tab, &uris)) {
		g_autofree const char **tabs = uris;
		int i;

		for (i = 0; tabs[i] != NULL; i++) {
			g_autofree char *scheme = g_uri_parse_scheme (tabs[i]);
			g_autofree char *unescaped = g_uri_unescape_string (tabs[i], NULL);

			if (!scheme || !unescaped || strpbrk (tabs[i], " \t\r\n")) {
				return FALSE;
			}
		}
		if (active_tab < 0 || active_tab >= i) {
			return FALSE;
		}
	}
	return TRUE;
}

gboolean
nemo_session_restore (NemoApplication *application)
{
	g_autofree char *path = NULL;
	g_autofree char *text = NULL;
	g_autoptr (GVariant) state = NULL;
	g_autoptr (GVariant) records = NULL;
	gsize length;
	int version;

	if (ending_session || windows != NULL) {
		return TRUE;
	}

	nemo_session_flush ();
	path = session_path ();
	if (!g_file_get_contents (path, &text, &length, NULL) ||
	    !g_utf8_validate (text, length, NULL)) {
		return FALSE;
	}

	state = g_variant_parse (G_VARIANT_TYPE ("(i" WINDOWS_TYPE ")"), text, NULL, NULL, NULL);
	if (state == NULL) {
		return FALSE;
	}
	g_variant_get (state, "(i@" WINDOWS_TYPE ")", &version, &records);
	if (version != SESSION_VERSION || g_variant_n_children (records) == 0) {
		return FALSE;
	}

	/* Check the entire file before opening even the first window. */
	for (gsize i = 0; i < g_variant_n_children (records); i++) {
		g_autoptr (GVariant) record = g_variant_get_child_value (records, i);
		if (!valid_window (record)) {
			return FALSE;
		}
	}

	g_free (last_saved);
	last_saved = g_steal_pointer (&text);
	for (gsize i = 0; i < g_variant_n_children (records); i++) {
		g_autoptr (GVariant) record = g_variant_get_child_value (records, i);
		NemoWindow *window = nemo_application_create_window (application, gdk_screen_get_default ());
		window->details->restoring_session = TRUE;
		nemo_window_restore_session (window, record);
	}
	return TRUE;
}
