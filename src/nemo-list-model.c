/* -*- Mode: C; indent-tabs-mode: t; c-basic-offset: 8; tab-width: 8 -*- */

/* fm-list-model.h - a GtkTreeModel for file lists.

   Copyright (C) 2001, 2002 Anders Carlsson
   Copyright (C) 2003, Soeren Sandmann
   Copyright (C) 2004, Novell, Inc.

   The Gnome Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Library General Public License as
   published by the Free Software Foundation; either version 2 of the
   License, or (at your option) any later version.

   The Gnome Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Library General Public License for more details.

   You should have received a copy of the GNU Library General Public
   License along with the Gnome Library; see the file COPYING.LIB.  If not,
   write to the Free Software Foundation, Inc., 51 Franklin Street - Suite 500,
   Boston, MA 02110-1335, USA.

   Authors: Anders Carlsson <andersca@gnu.org>, Soeren Sandmann (sandmann@daimi.au.dk), Dave Camp <dave@ximian.com>
*/

#include <config.h>

#include "nemo-list-model.h"

#include <string.h>
#include <glib.h>
#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <cairo-gobject.h>

#include <libegg/eggtreemultidnd.h>
#include <eel/eel-graphic-effects.h>
#include <libnemo-private/nemo-dnd.h>
#include <libnemo-private/nemo-file-utilities.h>

enum {
	SUBDIRECTORY_UNLOADED,
    GET_ICON_SCALE,
    GET_FILTER_MATCH,
	LAST_SIGNAL
};

static GQuark attribute_name_q,
	attribute_modification_date_q,
	attribute_date_modified_q,
    attribute_search_result_count_q;

/* msec delay after Loading... dummy row turns into (empty) */
#define LOADING_TO_EMPTY_DELAY 100

static guint list_model_signals[LAST_SIGNAL] = { 0 };

static int nemo_list_model_file_entry_compare_func (gconstpointer a,
							gconstpointer b,
							gpointer      user_data);
static void nemo_list_model_tree_model_init (GtkTreeModelIface *iface);
static void nemo_list_model_sortable_init (GtkTreeSortableIface *iface);
static void nemo_list_model_multi_drag_source_init (EggTreeMultiDragSourceIface *iface);

struct NemoListModelDetails {
	GSequence *files;
	GHashTable *directory_reverse_map; /* map from directory to GSequenceIter's */
	GHashTable *top_reverse_map;	   /* map from files in top dir to GSequenceIter's */

    NemoDirectory *view_dir;

	int stamp;

	GQuark sort_attribute;
	GtkSortType order;

	gboolean sort_directories_first;
	gboolean sort_favorites_first;

	GtkTreeView *drag_view;
	int drag_begin_x;
	int drag_begin_y;

	GPtrArray *columns;

	GList *highlight_files;
    gboolean temp_unsorted;
    gboolean expansion_enabled;

    gboolean filter_active;

    /* Fork addition: date grouping */
    gboolean group_by_date;
    GHashTable *collapsed_groups; /* bucket (direct pointer) -> TRUE */
    GArray *visible_iters;        /* GSequenceIter* per visible row, lazy cache */
    gboolean visible_cache_dirty;
};

typedef struct {
	NemoListModel *model;

	GList *path_list;
} DragDataGetInfo;

typedef struct FileEntry FileEntry;

struct FileEntry {
	NemoFile *file;
	gint date_bucket; /* cached bucket_for_time(mtime), -1 = dirty, fork addition */
	gint visible_index; /* cached visible row index, fork addition */
	GHashTable *reverse_map;	/* map from files to GSequenceIter's */
	NemoDirectory *subdirectory;
	FileEntry *parent;
	GSequence *files;
	GSequenceIter *ptr;
	guint loaded : 1;
    guint expanding : 1;
    guint ok_to_show_thumb : 1;
};

G_DEFINE_TYPE_WITH_CODE (NemoListModel, nemo_list_model, G_TYPE_OBJECT,
			 G_IMPLEMENT_INTERFACE (GTK_TYPE_TREE_MODEL,
						nemo_list_model_tree_model_init)
			 G_IMPLEMENT_INTERFACE (GTK_TYPE_TREE_SORTABLE,
						nemo_list_model_sortable_init)
			 G_IMPLEMENT_INTERFACE (EGG_TYPE_TREE_MULTI_DRAG_SOURCE,
						nemo_list_model_multi_drag_source_init));

static const GtkTargetEntry drag_types [] = {
	{ (char *)NEMO_ICON_DND_GNOME_ICON_LIST_TYPE, 0, NEMO_ICON_DND_GNOME_ICON_LIST },
	{ (char *)NEMO_ICON_DND_URI_LIST_TYPE, 0, NEMO_ICON_DND_URI_LIST },
};

static GtkTargetList *drag_target_list = NULL;

static void
file_entry_free (FileEntry *file_entry)
{
	nemo_file_unref (file_entry->file);
	if (file_entry->reverse_map) {
		g_hash_table_destroy (file_entry->reverse_map);
		file_entry->reverse_map = NULL;
	}
	if (file_entry->subdirectory != NULL) {
		nemo_directory_unref (file_entry->subdirectory);
	}
	if (file_entry->files != NULL) {
		g_sequence_free (file_entry->files);
	}
	g_free (file_entry);
}

static GtkTreeModelFlags
nemo_list_model_get_flags (GtkTreeModel *tree_model)
{
	return GTK_TREE_MODEL_ITERS_PERSIST;
}

static int
nemo_list_model_get_n_columns (GtkTreeModel *tree_model)
{
	return NEMO_LIST_MODEL_NUM_COLUMNS + NEMO_LIST_MODEL (tree_model)->details->columns->len;
}

static GType
nemo_list_model_get_column_type (GtkTreeModel *tree_model, int index)
{
	switch (index) {
	case NEMO_LIST_MODEL_FILE_COLUMN:
		return NEMO_TYPE_FILE;
	case NEMO_LIST_MODEL_SUBDIRECTORY_COLUMN:
		return NEMO_TYPE_DIRECTORY;
	case NEMO_LIST_MODEL_SMALLEST_ICON_COLUMN:
	case NEMO_LIST_MODEL_SMALLER_ICON_COLUMN:
	case NEMO_LIST_MODEL_SMALL_ICON_COLUMN:
	case NEMO_LIST_MODEL_STANDARD_ICON_COLUMN:
	case NEMO_LIST_MODEL_LARGE_ICON_COLUMN:
	case NEMO_LIST_MODEL_LARGER_ICON_COLUMN:
	case NEMO_LIST_MODEL_LARGEST_ICON_COLUMN:
		return CAIRO_GOBJECT_TYPE_SURFACE;
    case NEMO_LIST_MODEL_FILE_NAME_IS_EDITABLE_COLUMN:
		return G_TYPE_BOOLEAN;
    case NEMO_LIST_MODEL_TEXT_WEIGHT_COLUMN:
        return G_TYPE_INT;
	default:
		if (index < (int)(NEMO_LIST_MODEL_NUM_COLUMNS + NEMO_LIST_MODEL (tree_model)->details->columns->len)) {
			return G_TYPE_STRING;
		} else {
			return G_TYPE_INVALID;
		}
	}
}

static void
nemo_list_model_ptr_to_iter (NemoListModel *model, GSequenceIter *ptr, GtkTreeIter *iter)
{
	g_assert (!g_sequence_iter_is_end (ptr));
	if (iter != NULL) {
		iter->stamp = model->details->stamp;
		iter->user_data = ptr;
	}
}

static gboolean model_entry_is_hidden (NemoListModel *model, GSequenceIter *iter);

static gboolean
nemo_list_model_get_iter (GtkTreeModel *tree_model, GtkTreeIter *iter, GtkTreePath *path)
{
	NemoListModel *model;
	GSequence *files;
	GSequenceIter *ptr;
	FileEntry *file_entry;
	int i, d;

	model = (NemoListModel *)tree_model;
	ptr = NULL;

	files = model->details->files;
	for (d = 0; d < gtk_tree_path_get_depth (path); d++) {
		i = gtk_tree_path_get_indices (path)[d];

		if (files == NULL) {
			return FALSE;
		}

		if (d == 0 && model->details->group_by_date && model->details->collapsed_groups != NULL &&
		    g_hash_table_size (model->details->collapsed_groups) > 0) {
			gint visible_idx = 0;
			GSequenceIter *scan;

			ptr = NULL;
			for (scan = g_sequence_get_begin_iter (files);
			     !g_sequence_iter_is_end (scan);
			     scan = g_sequence_iter_next (scan)) {
				if (!model_entry_is_hidden (model, scan)) {
					if (visible_idx == i) {
						ptr = scan;
						break;
					}
					visible_idx++;
				}
			}
			if (ptr == NULL) {
				return FALSE;
			}
		} else {
			if (i >= g_sequence_get_length (files)) {
				return FALSE;
			}
			ptr = g_sequence_get_iter_at_pos (files, i);
		}
		file_entry = g_sequence_get (ptr);
		files = file_entry->files;
	}

	nemo_list_model_ptr_to_iter (model, ptr, iter);

	return TRUE;
}


/* Fork addition: Windows Explorer-style date buckets, shared by the
 * model (row hiding for collapsible groups) and the list view
 * (group header labels). Buckets: 0 Today, 1 Yesterday, 2 Earlier
 * this week, 3 Last week, 4 Earlier this month, 5 Last month,
 * 6 Earlier this year, 7 Last year, 8 A long time ago, 9 Unknown. */
gint
nemo_list_model_date_bucket_for_time (time_t t)
{
    struct tm now_tm, file_tm;
    time_t now_t;
    gint diff_days;
    gint now_julian, file_julian;
    gint now_week_start, file_week_start;
    gint month_index_now, month_index_file;

    if (t == (time_t) -1) {
        return 9;
    }

    /* Stack-only date math (no GDateTime/GDate allocations): this runs
     * in model iteration over potentially thousands of files. */
    now_t = time (NULL);
    localtime_r (&now_t, &now_tm);
    localtime_r (&t, &file_tm);

    /* Julian day number (Fliegel-Van Flandern) for diff in days */
    #define JULIAN_DAY(y, m, d) (1461 * ((y) + 4800 + ((m) - 14) / 12)) / 4 + \
        (367 * ((m) - 2 - 12 * (((m) - 14) / 12))) / 12 - \
        (3 * (((y) + 4900 + ((m) - 14) / 12) / 100)) / 4 + (d) - 32075

    now_julian = JULIAN_DAY (now_tm.tm_year + 1900, now_tm.tm_mon + 1, now_tm.tm_mday);
    file_julian = JULIAN_DAY (file_tm.tm_year + 1900, file_tm.tm_mon + 1, file_tm.tm_mday);
    diff_days = now_julian - file_julian;

    if (diff_days <= 0) {
        return 0;
    }
    if (diff_days == 1) {
        return 1;
    }

    now_week_start = now_julian - now_tm.tm_wday;
    file_week_start = file_julian - file_tm.tm_wday;
    if (file_week_start == now_week_start) {
        return 2;
    }
    if (file_week_start == now_week_start - 7) {
        return 3;
    }

    month_index_now = (now_tm.tm_year * 12) + now_tm.tm_mon;
    month_index_file = (file_tm.tm_year * 12) + file_tm.tm_mon;
    if (month_index_file == month_index_now) {
        return 4;
    }
    if (month_index_file == month_index_now - 1) {
        return 5;
    }
    if (file_tm.tm_year == now_tm.tm_year) {
        return 6;
    }
    if (file_tm.tm_year == now_tm.tm_year - 1) {
        return 7;
    }
    return 8;
}

static gint
model_bucket_for_entry (FileEntry *entry)
{
    if (entry == NULL || entry->file == NULL) {
        return 9;
    }
    if (entry->date_bucket < 0) {
        entry->date_bucket = nemo_list_model_date_bucket_for_time (nemo_file_get_mtime (entry->file));
    }
    return entry->date_bucket;
}

gint
nemo_list_model_bucket_for_iter (NemoListModel *model, GtkTreeIter *iter)
{
    FileEntry *entry;

    g_return_val_if_fail (NEMO_IS_LIST_MODEL (model), 9);
    g_return_val_if_fail (iter != NULL, 9);
    if (g_sequence_iter_is_end (iter->user_data)) {
        return 9;
    }
    entry = g_sequence_get (iter->user_data);
    return model_bucket_for_entry (entry);
}

/* A top-level entry is hidden when grouping is on, its bucket is
 * collapsed, and it is not the first entry of that bucket. */
const gchar *
nemo_list_model_date_bucket_label (gint bucket)
{
    static const gchar *labels[] = {
        N_("Today"), N_("Yesterday"), N_("Earlier this week"), N_("Last week"),
        N_("Earlier this month"), N_("Last month"), N_("Earlier this year"),
        N_("Last year"), N_("A long time ago"), N_("Unknown")
    };

    if (bucket < 0 || bucket > 9) {
        bucket = 9;
    }
    return labels[bucket];
}

static gboolean
model_entry_is_hidden (NemoListModel *model, GSequenceIter *iter)
{
    FileEntry *entry, *top;
    gint bucket;

    if (!model->details->group_by_date || model->details->collapsed_groups == NULL ||
        g_hash_table_size (model->details->collapsed_groups) == 0) {
        return FALSE;
    }
    if (g_sequence_iter_is_end (iter)) {
        return FALSE;
    }

    entry = g_sequence_get (iter);
    if (entry == NULL) {
        return FALSE;
    }

    /* Find the top-level ancestor. Descendants of a collapsed group's
     * folder are hidden along with it; the top-level entry itself is
     * only hidden when it is not the first row of its bucket (the
     * first row carries the group header). */
    top = entry;
    while (top->parent != NULL) {
        top = top->parent;
    }

    bucket = model_bucket_for_entry (top);
    if (!g_hash_table_contains (model->details->collapsed_groups, GINT_TO_POINTER (bucket))) {
        return FALSE;
    }

    if (entry != top) {
        return TRUE;
    }

    if (g_sequence_iter_is_begin (top->ptr)) {
        return FALSE;
    }

    return model_bucket_for_entry (g_sequence_get (g_sequence_iter_prev (top->ptr))) == bucket;
}

gboolean
nemo_list_model_iter_is_top_level (NemoListModel *model, GtkTreeIter *iter)
{
    FileEntry *entry;

    g_return_val_if_fail (NEMO_IS_LIST_MODEL (model), FALSE);
    g_return_val_if_fail (iter != NULL, FALSE);
    if (g_sequence_iter_is_end (iter->user_data)) {
        return FALSE;
    }
    entry = g_sequence_get (iter->user_data);
    return entry != NULL && entry->parent == NULL;
}

static gboolean
model_entry_is_collapsed_first (NemoListModel *model, GSequenceIter *iter)
{
    FileEntry *entry;
    gint bucket;

    if (!model->details->group_by_date || model->details->collapsed_groups == NULL ||
        g_hash_table_size (model->details->collapsed_groups) == 0) {
        return FALSE;
    }
    if (g_sequence_iter_is_end (iter)) {
        return FALSE;
    }
    entry = g_sequence_get (iter);
    if (entry == NULL || entry->parent != NULL) {
        return FALSE;
    }
    bucket = model_bucket_for_entry (entry);
    if (!g_hash_table_contains (model->details->collapsed_groups, GINT_TO_POINTER (bucket))) {
        return FALSE;
    }
    if (g_sequence_iter_is_begin (iter)) {
        return TRUE;
    }
    return model_bucket_for_entry (g_sequence_get (g_sequence_iter_prev (iter))) != bucket;
}


static GSequenceIter *
model_next_visible (NemoListModel *model, GSequenceIter *iter)
{
    iter = g_sequence_iter_next (iter);
    while (!g_sequence_iter_is_end (iter) && model_entry_is_hidden (model, iter)) {
        iter = g_sequence_iter_next (iter);
    }
    return iter;
}

static void
model_ensure_visible_cache (NemoListModel *model)
{
    GSequenceIter *iter;
    gint idx = 0;

    if (model->details->collapsed_groups == NULL ||
        g_hash_table_size (model->details->collapsed_groups) == 0) {
        return;
    }
    if (!model->details->visible_cache_dirty) {
        return;
    }

    if (model->details->visible_iters != NULL) {
        g_array_free (model->details->visible_iters, TRUE);
    }
    model->details->visible_iters = g_array_new (FALSE, FALSE, sizeof (GSequenceIter *));

    for (iter = g_sequence_get_begin_iter (model->details->files);
         !g_sequence_iter_is_end (iter);
         iter = g_sequence_iter_next (iter)) {
        FileEntry *entry = g_sequence_get (iter);

        if (entry != NULL) {
            if (!model_entry_is_hidden (model, iter)) {
                entry->visible_index = idx;
                g_array_append_val (model->details->visible_iters, iter);
                idx++;
            } else {
                entry->visible_index = idx;
            }
        }
    }
    model->details->visible_cache_dirty = FALSE;
}

static void
model_mark_visible_cache_dirty (NemoListModel *model)
{
    model->details->visible_cache_dirty = TRUE;
}

gboolean
nemo_list_model_is_group_collapsed (NemoListModel *model, gint bucket)
{
    g_return_val_if_fail (NEMO_IS_LIST_MODEL (model), FALSE);
    if (model->details->collapsed_groups == NULL) {
        return FALSE;
    }
    return g_hash_table_contains (model->details->collapsed_groups, GINT_TO_POINTER (bucket));
}

void
nemo_list_model_set_group_collapsed (NemoListModel *model, gint bucket, gboolean collapsed)
{
    GSequenceIter *iter;
    GList *paths = NULL, *l;
    GtkTreeIter *first_iter = NULL;

    g_return_if_fail (NEMO_IS_LIST_MODEL (model));
    if (!model->details->group_by_date) {
        return;
    }
    if (nemo_list_model_is_group_collapsed (model, bucket) == collapsed) {
        return;
    }

    model_mark_visible_cache_dirty (model);

    if (collapsed) {
        gint idx = 0;

        /* Collect visible indices of rows to hide (all but first in bucket) */
        for (iter = g_sequence_get_begin_iter (model->details->files);
             !g_sequence_iter_is_end (iter);
             iter = g_sequence_iter_next (iter)) {
            FileEntry *entry = g_sequence_get (iter);

            if (entry != NULL && entry->parent == NULL && !model_entry_is_hidden (model, iter)) {
                if (model_bucket_for_entry (entry) == bucket) {
                    if (first_iter == NULL) {
                        GtkTreeIter *fi = g_new (GtkTreeIter, 1);
                        nemo_list_model_ptr_to_iter (model, iter, fi);
                        first_iter = fi;
                    } else {
                        paths = g_list_prepend (paths, gtk_tree_path_new_from_indices (idx, -1));
                    }
                }
                idx++;
            }
        }

        g_hash_table_add (model->details->collapsed_groups, GINT_TO_POINTER (bucket));

        /* paths are in descending index order (prepended) */
        for (l = paths; l != NULL; l = l->next) {
            gtk_tree_model_row_deleted (GTK_TREE_MODEL (model), (GtkTreePath *) l->data);
        }
        if (first_iter != NULL) {
            GtkTreePath *fp = gtk_tree_model_get_path (GTK_TREE_MODEL (model), first_iter);
            if (fp != NULL) {
                gtk_tree_model_row_changed (GTK_TREE_MODEL (model), fp, first_iter);
                gtk_tree_path_free (fp);
            }
        }
    } else {
        g_hash_table_remove (model->details->collapsed_groups, GINT_TO_POINTER (bucket));

        for (iter = g_sequence_get_begin_iter (model->details->files);
             !g_sequence_iter_is_end (iter);
             iter = g_sequence_iter_next (iter)) {
            FileEntry *entry = g_sequence_get (iter);

            if (entry != NULL && entry->parent == NULL && model_bucket_for_entry (entry) == bucket) {
                GtkTreeIter ti;

                if (first_iter == NULL) {
                    first_iter = g_new (GtkTreeIter, 1);
                    nemo_list_model_ptr_to_iter (model, iter, first_iter);
                } else {
                    GtkTreePath *path;

                    nemo_list_model_ptr_to_iter (model, iter, &ti);
                    path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &ti);
                    if (path != NULL) {
                        gtk_tree_model_row_inserted (GTK_TREE_MODEL (model), path, &ti);
                        gtk_tree_path_free (path);
                    }
                }
            }
        }
        if (first_iter != NULL) {
            GtkTreePath *fp = gtk_tree_model_get_path (GTK_TREE_MODEL (model), first_iter);
            if (fp != NULL) {
                gtk_tree_model_row_changed (GTK_TREE_MODEL (model), fp, first_iter);
                gtk_tree_path_free (fp);
            }
        }
    }

    g_list_free_full (paths, (GDestroyNotify) gtk_tree_path_free);
    g_free (first_iter);
}

void
nemo_list_model_set_group_by_date (NemoListModel *model, gboolean enabled)
{
    GSequenceIter *iter;
    GList *hidden_iters = NULL, *l;

    g_return_if_fail (NEMO_IS_LIST_MODEL (model));
    if (model->details->group_by_date == enabled) {
        return;
    }

    model_mark_visible_cache_dirty (model);

    if (!enabled && model->details->collapsed_groups != NULL &&
        g_hash_table_size (model->details->collapsed_groups) > 0) {
        for (iter = g_sequence_get_begin_iter (model->details->files);
             !g_sequence_iter_is_end (iter);
             iter = g_sequence_iter_next (iter)) {
            if (model_entry_is_hidden (model, iter)) {
                hidden_iters = g_list_append (hidden_iters, iter);
            }
        }

        g_hash_table_remove_all (model->details->collapsed_groups);
        model->details->group_by_date = FALSE;

        for (l = hidden_iters; l != NULL; l = l->next) {
            GtkTreeIter ti;
            GtkTreePath *path;

            nemo_list_model_ptr_to_iter (model, (GSequenceIter *) l->data, &ti);
            path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &ti);
            if (path != NULL) {
                gtk_tree_model_row_inserted (GTK_TREE_MODEL (model), path, &ti);
                gtk_tree_path_free (path);
            }
        }
        g_list_free (hidden_iters);
    } else {
        model->details->group_by_date = enabled;
    }
}

gboolean
nemo_list_model_get_group_by_date (NemoListModel *model)
{
    g_return_val_if_fail (NEMO_IS_LIST_MODEL (model), FALSE);
    return model->details->group_by_date;
}

static GtkTreePath *
nemo_list_model_get_path (GtkTreeModel *tree_model, GtkTreeIter *iter)
{
	GtkTreePath *path;
	NemoListModel *model;
	GSequenceIter *ptr;
	FileEntry *file_entry;


	model = (NemoListModel *)tree_model;

	g_return_val_if_fail (iter->stamp == model->details->stamp, NULL);

	if (g_sequence_iter_is_end (iter->user_data)) {
		/* FIXME is this right? */
		return NULL;
	}

	path = gtk_tree_path_new ();
	ptr = iter->user_data;
	while (ptr != NULL) {
		file_entry = g_sequence_get (ptr);
		if (file_entry->parent == NULL && model->details->group_by_date &&
		    model->details->collapsed_groups != NULL &&
		    g_hash_table_size (model->details->collapsed_groups) > 0) {
			model_ensure_visible_cache (model);
			gtk_tree_path_prepend_index (path, file_entry->visible_index);
		} else {
			gtk_tree_path_prepend_index (path, g_sequence_iter_get_position (ptr));
		}
		if (file_entry->parent != NULL) {
			ptr = file_entry->parent->ptr;
		} else {
			ptr = NULL;
		}
	}

	return path;
}

static gint
nemo_list_model_get_filter_match (NemoListModel *model, NemoFile *file)
{
    gint retval = -1;

    g_signal_emit (model, list_model_signals[GET_FILTER_MATCH], 0,
                   file, &retval);

    return retval;
}

static gint
nemo_list_model_get_icon_scale (NemoListModel *model)
{
   gint retval = -1;

   g_signal_emit (model, list_model_signals[GET_ICON_SCALE], 0,
              &retval);

   if (retval == -1) {
       retval = gdk_screen_get_monitor_scale_factor (gdk_screen_get_default (), 0);
   }

   return retval;
}

static void
nemo_list_model_get_value (GtkTreeModel *tree_model, GtkTreeIter *iter, int column, GValue *value)
{
	NemoListModel *model;
    NemoFile *parent_file;
	FileEntry *file_entry;
	NemoFile *file;
	char *str;

	model = (NemoListModel *)tree_model;

	g_return_if_fail (model->details->stamp == iter->stamp);
	g_return_if_fail (!g_sequence_iter_is_end (iter->user_data));

	file_entry = g_sequence_get (iter->user_data);
	file = file_entry->file;
    parent_file = file_entry->parent ? file_entry->parent->file : NULL;
	{
		/* declared below via goto-free block: see collapsed_first usage */
	}

	gboolean collapsed_first = model_entry_is_collapsed_first (model, iter->user_data);

	switch (column) {
	case NEMO_LIST_MODEL_FILE_COLUMN:
		g_value_init (value, NEMO_TYPE_FILE);

		g_value_set_object (value, file);
		break;
	case NEMO_LIST_MODEL_SUBDIRECTORY_COLUMN:
		g_value_init (value, NEMO_TYPE_DIRECTORY);

		g_value_set_object (value, file_entry->subdirectory);
		break;
	case NEMO_LIST_MODEL_SMALLEST_ICON_COLUMN:
	case NEMO_LIST_MODEL_SMALLER_ICON_COLUMN:
	case NEMO_LIST_MODEL_SMALL_ICON_COLUMN:
	case NEMO_LIST_MODEL_STANDARD_ICON_COLUMN:
	case NEMO_LIST_MODEL_LARGE_ICON_COLUMN:
	case NEMO_LIST_MODEL_LARGER_ICON_COLUMN:
	case NEMO_LIST_MODEL_LARGEST_ICON_COLUMN:
		g_value_init (value, CAIRO_GOBJECT_TYPE_SURFACE);

		if (file != NULL && !collapsed_first) {
            NemoFileIconFlags flags;
            cairo_surface_t *surface;
            int icon_size, icon_scale;
            NemoZoomLevel zoom_level;
            GdkPixbuf *icon, *rendered_icon;
            NemoIconInfo *icon_info;
            GList *emblem_icons, *l;

			zoom_level = nemo_list_model_get_zoom_level_from_column_id (column);
			icon_size = nemo_get_list_icon_size_for_zoom_level (zoom_level);
            icon_scale = nemo_list_model_get_icon_scale (model);

			flags = NEMO_FILE_ICON_FLAGS_FORCE_THUMBNAIL_SIZE |
				NEMO_FILE_ICON_FLAGS_USE_MOUNT_ICON_AS_EMBLEM;

            if (file_entry->ok_to_show_thumb) {
                flags |= NEMO_FILE_ICON_FLAGS_USE_THUMBNAILS;
            }

			if (model->details->drag_view != NULL) {
				GtkTreePath *path_a, *path_b;

				gtk_tree_view_get_drag_dest_row (model->details->drag_view,
								 &path_a,
								 NULL);
				if (path_a != NULL) {
					path_b = gtk_tree_model_get_path (tree_model, iter);

					if (gtk_tree_path_compare (path_a, path_b) == 0) {
						flags |= NEMO_FILE_ICON_FLAGS_FOR_DRAG_ACCEPT;
					}

					gtk_tree_path_free (path_a);
					gtk_tree_path_free (path_b);
				}
			}

            icon_info = nemo_file_get_icon (file, icon_size, 0, icon_scale, flags);
            emblem_icons = nemo_file_get_emblem_icons (file, parent_file);

            if (emblem_icons) {
                GdkPixbuf *initial_pixbuf;
                GIcon *gicon, *emblemed_icon, *emblem_icon;
                GEmblem *emblem;
                gint w, h, s;
                gboolean bad_ratio;

                initial_pixbuf = nemo_icon_info_get_pixbuf_at_size (icon_info, icon_size * icon_scale);

                w = gdk_pixbuf_get_width (initial_pixbuf);
                h = gdk_pixbuf_get_height (initial_pixbuf);

                s = MAX (w, h);
                if (s < icon_size)
                    icon_size = s;

                bad_ratio = (int)(nemo_icon_get_emblem_size_for_icon_size (icon_size) * icon_scale) > (int)(w * 0.75) ||
                            (int)(nemo_icon_get_emblem_size_for_icon_size (icon_size) * icon_scale) > (int)(h * 0.75);

                gicon = G_ICON (initial_pixbuf);

                /* pick only the first emblem we can render for the list view */
                for (l = emblem_icons; !bad_ratio && l != NULL; l = l->next) {
                    emblem_icon = l->data;
                    emblem = g_emblem_new (emblem_icon);
                    emblemed_icon = g_emblemed_icon_new (gicon, emblem);

                    g_object_unref (gicon);
                    g_object_unref (emblem);
                    gicon = emblemed_icon;

                    break;
                }

                nemo_icon_info_clear (&icon_info);
                icon_info = nemo_icon_info_lookup (gicon, icon_size, icon_scale);

                g_list_free_full (emblem_icons, g_object_unref);
                g_object_unref (gicon);
            }

			icon = nemo_icon_info_get_pixbuf_at_size (icon_info, icon_size * icon_scale);

			nemo_icon_info_unref (icon_info);

			if (model->details->highlight_files != NULL &&
			    g_list_find_custom (model->details->highlight_files,
			                        file, (GCompareFunc) nemo_file_compare_location))
			{
				rendered_icon = eel_create_spotlight_pixbuf (icon);

				if (rendered_icon != NULL) {
					g_object_unref (icon);
					icon = rendered_icon;
				}
			}

            surface = gdk_cairo_surface_create_from_pixbuf (icon, icon_scale, NULL);
            g_value_take_boxed (value, surface);
			g_object_unref (icon);
		}
		break;
	case NEMO_LIST_MODEL_FILE_NAME_IS_EDITABLE_COLUMN:
		g_value_init (value, G_TYPE_BOOLEAN);

                g_value_set_boolean (value, file != NULL && nemo_file_can_rename (file));
                break;
    case NEMO_LIST_MODEL_TEXT_WEIGHT_COLUMN:
        g_value_init (value, G_TYPE_INT);

        if (file != NULL) {
            if (nemo_file_is_unavailable_favorite (file)) {
                g_value_set_int (value, UNAVAILABLE_TEXT_WEIGHT);
            }
            else
            if (nemo_file_get_pinning (file) && !nemo_file_is_in_favorites (file)) {
                g_value_set_int (value, PINNED_TEXT_WEIGHT);
            }
            else
            {
                g_value_set_int (value, NORMAL_TEXT_WEIGHT);
            }
        }
        break;
    case NEMO_LIST_MODEL_ICON_SHOWN:
        g_value_init (value, G_TYPE_BOOLEAN);

        g_value_set_boolean (value, file_entry->ok_to_show_thumb);
        file_entry->ok_to_show_thumb = TRUE;
        break;
 	default:
 		if (column >= NEMO_LIST_MODEL_NUM_COLUMNS || column < (int)(NEMO_LIST_MODEL_NUM_COLUMNS + model->details->columns->len)) {
			NemoColumn *nemo_column;
			GQuark attribute;
			nemo_column = model->details->columns->pdata[column - NEMO_LIST_MODEL_NUM_COLUMNS];

			g_value_init (value, G_TYPE_STRING);
			g_object_get (nemo_column,
				      "attribute_q", &attribute,
				      NULL);
			if (file != NULL && collapsed_first) {
				g_value_take_string (value, g_strdup (""));
			} else if (file != NULL) {
                if (attribute == attribute_search_result_count_q) {
                    str = nemo_file_get_search_result_count_as_string (file, (gpointer) model->details->view_dir);
                } else {
                    str = nemo_file_get_string_attribute_with_default_q (file, attribute);
                }
				g_value_take_string (value, str);
			} else if (attribute == attribute_name_q) {
				if (file_entry->parent->loaded) {
					g_value_set_string (value, _("(Empty)"));
				} else {
					g_value_set_string (value, _("Loading..."));
				}
			}
		} else {
			g_assert_not_reached ();
		}
	}
}

static gboolean
nemo_list_model_iter_next (GtkTreeModel *tree_model, GtkTreeIter *iter)
{
	NemoListModel *model;

	model = (NemoListModel *)tree_model;

	g_return_val_if_fail (model->details->stamp == iter->stamp, FALSE);

	iter->user_data = model_next_visible (model, iter->user_data);

	return !g_sequence_iter_is_end (iter->user_data);
}

static gboolean
nemo_list_model_iter_children (GtkTreeModel *tree_model, GtkTreeIter *iter, GtkTreeIter *parent)
{
	NemoListModel *model;
	GSequence *files;
	FileEntry *file_entry;

	model = (NemoListModel *)tree_model;

	if (parent == NULL) {
		files = model->details->files;
	} else {
		file_entry = g_sequence_get (parent->user_data);
		files = file_entry->files;
	}

	if (files == NULL || g_sequence_get_length (files) == 0) {
		return FALSE;
	}

	iter->stamp = model->details->stamp;
	if (parent == NULL && model->details->group_by_date &&
	    model->details->collapsed_groups != NULL &&
	    g_hash_table_size (model->details->collapsed_groups) > 0) {
		model_ensure_visible_cache (model);
		if (model->details->visible_iters->len == 0) {
			return FALSE;
		}
		iter->user_data = g_array_index (model->details->visible_iters, GSequenceIter *, 0);
		return TRUE;
	}
	iter->user_data = g_sequence_get_begin_iter (files);

	return TRUE;
}

static gboolean
nemo_list_model_iter_has_child (GtkTreeModel *tree_model, GtkTreeIter *iter)
{
	FileEntry *file_entry;

	if (iter == NULL) {
		return !nemo_list_model_is_empty (NEMO_LIST_MODEL (tree_model));
	}

	file_entry = g_sequence_get (iter->user_data);

	return (file_entry->files != NULL && g_sequence_get_length (file_entry->files) > 0);
}

static int
nemo_list_model_iter_n_children (GtkTreeModel *tree_model, GtkTreeIter *iter)
{
	NemoListModel *model;
	GSequence *files;
	FileEntry *file_entry;

	model = (NemoListModel *)tree_model;

	if (iter == NULL) {
		files = model->details->files;
	} else {
		file_entry = g_sequence_get (iter->user_data);
		files = file_entry->files;
	}

	if (iter == NULL && model->details->group_by_date && files != NULL &&
	    model->details->collapsed_groups != NULL &&
	    g_hash_table_size (model->details->collapsed_groups) > 0) {
		model_ensure_visible_cache (model);
		return (gint) model->details->visible_iters->len;
	}

	return g_sequence_get_length (files);
}

static gboolean
nemo_list_model_iter_nth_child (GtkTreeModel *tree_model, GtkTreeIter *iter, GtkTreeIter *parent, int n)
{
	NemoListModel *model;
	GSequenceIter *child;
	GSequence *files;
	FileEntry *file_entry;

	model = (NemoListModel *)tree_model;

	if (parent != NULL) {
		file_entry = g_sequence_get (parent->user_data);
		files = file_entry->files;
	} else {
		files = model->details->files;
	}

	if (parent == NULL && model->details->group_by_date && model->details->collapsed_groups != NULL &&
	    g_hash_table_size (model->details->collapsed_groups) > 0) {
		model_ensure_visible_cache (model);
		if (n < 0 || n >= (gint) model->details->visible_iters->len) {
			return FALSE;
		}
		child = g_array_index (model->details->visible_iters, GSequenceIter *, n);
	} else {
		child = g_sequence_get_iter_at_pos (files, n);

		if (g_sequence_iter_is_end (child)) {
			return FALSE;
		}
	}

	iter->stamp = model->details->stamp;
	iter->user_data = child;

	return TRUE;
}

static gboolean
nemo_list_model_iter_parent (GtkTreeModel *tree_model, GtkTreeIter *iter, GtkTreeIter *child)
{
	NemoListModel *model;
	FileEntry *file_entry;

	model = (NemoListModel *)tree_model;

	file_entry = g_sequence_get (child->user_data);

	if (file_entry->parent == NULL) {
		return FALSE;
	}

	iter->stamp = model->details->stamp;
	iter->user_data = file_entry->parent->ptr;

	return TRUE;
}

static GSequenceIter *
lookup_file (NemoListModel *model, NemoFile *file,
	     NemoDirectory *directory)
{
	FileEntry *file_entry;
	GSequenceIter *ptr, *parent_ptr;

	parent_ptr = NULL;
	if (directory) {
		parent_ptr = g_hash_table_lookup (model->details->directory_reverse_map,
						  directory);
	}

	if (parent_ptr) {
		file_entry = g_sequence_get (parent_ptr);
		ptr = g_hash_table_lookup (file_entry->reverse_map, file);
	} else {
		ptr = g_hash_table_lookup (model->details->top_reverse_map, file);
	}

	if (ptr) {
		g_assert (((FileEntry *)g_sequence_get (ptr))->file == file);
	}

	return ptr;
}


struct GetIters {
	NemoListModel *model;
	NemoFile *file;
	GList *iters;
};

static void
dir_to_iters (struct GetIters *data,
	      GHashTable *reverse_map)
{
	GSequenceIter *ptr;

	ptr = g_hash_table_lookup (reverse_map, data->file);
	if (ptr) {
		GtkTreeIter *iter;
		iter = g_new0 (GtkTreeIter, 1);
		nemo_list_model_ptr_to_iter (data->model, ptr, iter);
		data->iters = g_list_prepend (data->iters, iter);
	}
}

static void
file_to_iter_cb (gpointer  key,
		 gpointer  value,
		 gpointer  user_data)
{
	struct GetIters *data;
	FileEntry *dir_file_entry;

	data = user_data;
	dir_file_entry = g_sequence_get ((GSequenceIter *)value);
	dir_to_iters (data, dir_file_entry->reverse_map);
}

GList *
nemo_list_model_get_all_iters_for_file (NemoListModel *model, NemoFile *file)
{
	struct GetIters data;

	data.file = file;
	data.model = model;
	data.iters = NULL;

	dir_to_iters (&data, model->details->top_reverse_map);
	g_hash_table_foreach (model->details->directory_reverse_map,
			      file_to_iter_cb, &data);

	return g_list_reverse (data.iters);
}

gboolean
nemo_list_model_get_first_iter_for_file (NemoListModel          *model,
					     NemoFile         *file,
					     GtkTreeIter          *iter)
{
	GList *list;
	gboolean res;

	res = FALSE;

	list = nemo_list_model_get_all_iters_for_file (model, file);
	if (list != NULL) {
		res = TRUE;
		*iter = *(GtkTreeIter *)list->data;
	}
	g_list_free_full (list, g_free);

	return res;
}


gboolean
nemo_list_model_get_tree_iter_from_file (NemoListModel *model, NemoFile *file,
					     NemoDirectory *directory,
					     GtkTreeIter *iter)
{
	GSequenceIter *ptr;

	ptr = lookup_file (model, file, directory);
	if (!ptr) {
		return FALSE;
	}

	nemo_list_model_ptr_to_iter (model, ptr, iter);

	return TRUE;
}

static int
nemo_list_model_file_entry_compare_func (gconstpointer a,
					     gconstpointer b,
					     gpointer      user_data)
{
	FileEntry *file_entry1;
	FileEntry *file_entry2;
	NemoListModel *model;
	int result;

	model = (NemoListModel *)user_data;

	file_entry1 = (FileEntry *)a;
	file_entry2 = (FileEntry *)b;

	if (file_entry1->file != NULL && file_entry2->file != NULL) {
		gboolean filtering = model->details->filter_active;

		if (filtering) {
			gint match1 = nemo_list_model_get_filter_match (model, file_entry1->file);
			gint match2 = nemo_list_model_get_filter_match (model, file_entry2->file);

			if (match1 != match2) {
				return (match1 < match2) ? -1 : 1;
			}
		}

		result = nemo_file_compare_for_sort_by_attribute_q (file_entry1->file, file_entry2->file,
									filtering ? attribute_name_q : model->details->sort_attribute,
									model->details->sort_directories_first,
									model->details->sort_favorites_first,
									!filtering && (model->details->order == GTK_SORT_DESCENDING),
                                    model->details->view_dir);
	} else if (file_entry1->file == NULL) {
		return -1;
	} else {
		return 1;
	}

	return result;
}

int
nemo_list_model_compare_func (NemoListModel *model,
				  NemoFile *file1,
				  NemoFile *file2)
{
	int result;

	result = nemo_file_compare_for_sort_by_attribute_q (file1, file2,
								model->details->sort_attribute,
								model->details->sort_directories_first,
								model->details->sort_favorites_first,
								(model->details->order == GTK_SORT_DESCENDING),
                                model->details->view_dir);

	return result;
}

static void
nemo_list_model_sort_file_entries (NemoListModel *model, GSequence *files, GtkTreePath *path)
{
	GSequenceIter **old_order;
	GtkTreeIter iter;
	int *new_order;
	int length;
	int i;
	FileEntry *file_entry;
	gboolean has_iter;

	length = g_sequence_get_length (files);

	if (length <= 1) {
		return;
	}

	/* generate old order of GSequenceIter's */
	old_order = g_new (GSequenceIter *, length);
	for (i = 0; i < length; ++i) {
		GSequenceIter *ptr = g_sequence_get_iter_at_pos (files, i);

		file_entry = g_sequence_get (ptr);
		if (file_entry->files != NULL) {
			gtk_tree_path_append_index (path, i);
			nemo_list_model_sort_file_entries (model, file_entry->files, path);
			gtk_tree_path_up (path);
		}

		old_order[i] = ptr;
	}

	/* sort */
	g_sequence_sort (files, nemo_list_model_file_entry_compare_func, model);

	/* generate new order */
	new_order = g_new (int, length);
	/* Note: new_order[newpos] = oldpos */
	for (i = 0; i < length; ++i) {
		new_order[g_sequence_iter_get_position (old_order[i])] = i;
	}

	/* Let the world know about our new order */

	g_assert (new_order != NULL);

	has_iter = FALSE;
	if (gtk_tree_path_get_depth (path) != 0) {
		gboolean get_iter_result;
		has_iter = TRUE;
		get_iter_result = gtk_tree_model_get_iter (GTK_TREE_MODEL (model), &iter, path);
		g_assert (get_iter_result);
	}

	gtk_tree_model_rows_reordered (GTK_TREE_MODEL (model),
				       path, has_iter ? &iter : NULL, new_order);

	g_free (old_order);
	g_free (new_order);
}

static void
nemo_list_model_sort (NemoListModel *model)
{
	GtkTreePath *path;

	model_mark_visible_cache_dirty (model);

	path = gtk_tree_path_new ();

	nemo_list_model_sort_file_entries (model, model->details->files, path);

	gtk_tree_path_free (path);
}

static gboolean
nemo_list_model_get_sort_column_id (GtkTreeSortable *sortable,
					gint            *sort_column_id,
					GtkSortType     *order)
{
	NemoListModel *model;
	int id;

	model = (NemoListModel *)sortable;

	if (model->details->filter_active) {
		return FALSE;
	}

	id = nemo_list_model_get_sort_column_id_from_attribute
		(model, model->details->sort_attribute);

	if (id == -1) {
		return FALSE;
	}

	if (sort_column_id != NULL) {
		*sort_column_id = id;
	}

	if (order != NULL) {
		*order = model->details->order;
	}

	return TRUE;
}

/* Fork addition: expanding all collapsed groups before a resort keeps
 * the visible row count consistent with the rows_reordered signal. */
static void
model_expand_all_groups (NemoListModel *model)
{
    GList *buckets, *l;

    if (model->details->collapsed_groups == NULL ||
        g_hash_table_size (model->details->collapsed_groups) == 0) {
        return;
    }

    buckets = g_hash_table_get_keys (model->details->collapsed_groups);
    for (l = buckets; l != NULL; l = l->next) {
        nemo_list_model_set_group_collapsed (model, GPOINTER_TO_INT (l->data), FALSE);
    }
    g_list_free (buckets);
}

static void
nemo_list_model_set_sort_column_id (GtkTreeSortable *sortable, gint sort_column_id, GtkSortType order)
{
	NemoListModel *model;

	model = (NemoListModel *)sortable;

	if (model->details->group_by_date) {
		model_expand_all_groups (model);
	}

	model->details->sort_attribute = nemo_list_model_get_attribute_from_sort_column_id (model, sort_column_id);

	model->details->order = order;

	nemo_list_model_sort (model);
	gtk_tree_sortable_sort_column_changed (sortable);
}

static gboolean
nemo_list_model_has_default_sort_func (GtkTreeSortable *sortable)
{
	return FALSE;
}

static gboolean
nemo_list_model_multi_row_draggable (EggTreeMultiDragSource *drag_source, GList *path_list)
{
	return TRUE;
}

static void
each_path_get_data_binder (NemoDragEachSelectedItemDataGet data_get,
			   gpointer context,
			   gpointer data)
{
	DragDataGetInfo *info;
	GList *l;
	NemoFile *file;
	GtkTreeRowReference *row;
	GtkTreePath *path;
	char *uri;
	char *path_str;
	GdkRectangle cell_area;
	GtkTreeViewColumn *column;

	info = context;

	g_return_if_fail (info->model->details->drag_view);

	column = gtk_tree_view_get_column (info->model->details->drag_view, 0);

	for (l = info->path_list; l != NULL; l = l->next) {
		row = l->data;

		path = gtk_tree_row_reference_get_path (row);
		file = nemo_list_model_file_for_path (info->model, path);
		if (file) {
			gtk_tree_view_get_cell_area
				(info->model->details->drag_view,
				 path,
				 column,
				 &cell_area);

			uri = nemo_file_get_local_uri (file);
			path_str = nemo_file_get_path (file);

			(*data_get) (uri,
					 path_str,
				     0,
				     cell_area.y - info->model->details->drag_begin_y,
				     cell_area.width, cell_area.height,
				     data);

			g_free (uri);
			g_free (path_str);

			nemo_file_unref (file);
		}

		gtk_tree_path_free (path);
	}
}

static gboolean
nemo_list_model_multi_drag_data_get (EggTreeMultiDragSource *drag_source,
					 GList *path_list,
					 GtkSelectionData *selection_data)
{
	NemoListModel *model;
	DragDataGetInfo context;
	guint target_info;

	model = NEMO_LIST_MODEL (drag_source);

	context.model = model;
	context.path_list = path_list;

	if (!drag_target_list) {
		drag_target_list = nemo_list_model_get_drag_target_list ();
	}

	if (gtk_target_list_find (drag_target_list,
				  gtk_selection_data_get_target (selection_data),
				  &target_info)) {
		nemo_drag_drag_data_get (NULL,
					     NULL,
					     selection_data,
					     target_info,
					     GDK_CURRENT_TIME,
					     &context,
					     each_path_get_data_binder);
		return TRUE;
	} else {
		return FALSE;
	}
}

static gboolean
nemo_list_model_multi_drag_data_delete (EggTreeMultiDragSource *drag_source, GList *path_list)
{
	return TRUE;
}

static void
add_dummy_row (NemoListModel *model, FileEntry *parent_entry)
{
	FileEntry *dummy_file_entry;
	GtkTreeIter iter;
	GtkTreePath *path;

	dummy_file_entry = g_new0 (FileEntry, 1);
	dummy_file_entry->parent = parent_entry;
	dummy_file_entry->ptr = g_sequence_insert_sorted (parent_entry->files, dummy_file_entry,
							  nemo_list_model_file_entry_compare_func, model);
	iter.stamp = model->details->stamp;
	iter.user_data = dummy_file_entry->ptr;

	path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &iter);
	gtk_tree_model_row_inserted (GTK_TREE_MODEL (model), path, &iter);
	gtk_tree_path_free (path);
}

gboolean
nemo_list_model_add_file (NemoListModel *model, NemoFile *file,
			      NemoDirectory *directory)
{
	GtkTreeIter iter;
	GtkTreePath *path;
	FileEntry *file_entry;
	GSequenceIter *ptr, *parent_ptr;
	GSequence *files;
	gboolean replace_dummy;
	GHashTable *parent_hash;

	parent_ptr = g_hash_table_lookup (model->details->directory_reverse_map,
					  directory);
	if (parent_ptr) {
		file_entry = g_sequence_get (parent_ptr);
		ptr = g_hash_table_lookup (file_entry->reverse_map, file);
	} else {
		file_entry = NULL;
		ptr = g_hash_table_lookup (model->details->top_reverse_map, file);
	}

	if (ptr != NULL) {
		if (!model->details->filter_active) {
			g_warning ("file already in tree (parent_ptr: %p)!!!", parent_ptr);
		}
		return FALSE;
	}

	file_entry = g_new0 (FileEntry, 1);
	file_entry->file = nemo_file_ref (file);
	file_entry->date_bucket = -1;
	model->details->visible_cache_dirty = TRUE;
	file_entry->parent = NULL;
	file_entry->subdirectory = NULL;
	file_entry->files = NULL;
    file_entry->ok_to_show_thumb =
        nemo_file_get_load_deferred_attrs (file) == NEMO_FILE_LOAD_DEFERRED_ATTRS_PRELOAD;
	files = model->details->files;
	parent_hash = model->details->top_reverse_map;

	replace_dummy = FALSE;

	if (parent_ptr != NULL) {
		file_entry->parent = g_sequence_get (parent_ptr);
		/* At this point we set loaded. Either we saw
		 * "done" and ignored it waiting for this, or we do this
		 * earlier, but then we replace the dummy row anyway,
		 * so it doesn't matter */
		file_entry->parent->loaded = 1;
		parent_hash = file_entry->parent->reverse_map;
		files = file_entry->parent->files;
		if (g_sequence_get_length (files) == 1) {
			GSequenceIter *dummy_ptr = g_sequence_get_iter_at_pos (files, 0);
			FileEntry *dummy_entry = g_sequence_get (dummy_ptr);
			if (dummy_entry->file == NULL) {
				/* replace the dummy loading entry */
				model->details->stamp++;
				g_sequence_remove (dummy_ptr);

				replace_dummy = TRUE;
			}
		}
	}

	if (model->details->temp_unsorted)
                file_entry->ptr = g_sequence_append (files, file_entry);
        else
                file_entry->ptr = g_sequence_insert_sorted (files, file_entry,
                                                            nemo_list_model_file_entry_compare_func, model);

	g_hash_table_insert (parent_hash, file, file_entry->ptr);

	iter.stamp = model->details->stamp;
	iter.user_data = file_entry->ptr;

	path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &iter);
	if (replace_dummy) {
		gtk_tree_model_row_changed (GTK_TREE_MODEL (model), path, &iter);
	} else {
		gtk_tree_model_row_inserted (GTK_TREE_MODEL (model), path, &iter);
	}

    if (nemo_file_is_directory (file) && model->details->expansion_enabled) {
        guint count;
        gboolean got_count, unreadable;

        file_entry->files = g_sequence_new ((GDestroyNotify)file_entry_free);

        got_count = nemo_file_get_directory_item_count (file, &count, &unreadable);

        if ((!got_count && !unreadable) || count > 0) {
            add_dummy_row (model, file_entry);
            gtk_tree_model_row_has_child_toggled (GTK_TREE_MODEL (model),
                                                  path, &iter);
        }
    }

    gtk_tree_path_free (path);

	return TRUE;
}

static gboolean
update_dummy_row (NemoListModel *model,
                  NemoFile      *file,
                  FileEntry     *file_entry)
{
    GSequence *files;
    gboolean changed;
    guint count;
    gboolean got_count, unreadable;

    changed = FALSE;

    /* Directories added while folder expansion was disabled have no children
     * sequence. This can be hit for a moment after expansion gets enabled,
     * until the view reloads. */
    if (file_entry->files == NULL) {
        return FALSE;
    }

    got_count = nemo_file_get_directory_item_count (file, &count, &unreadable);

    if ((got_count && count == 0) || (!got_count && unreadable)) {
        /* The directory doesn't have any items in it, so we want to
         * hide the the expander. Check if there is any dummy entry
         * (which would force its appearence) and remove it. */
        files = file_entry->files;
        if (g_sequence_get_length (files) == 1) {
            GSequenceIter *dummy_ptr = g_sequence_get_iter_at_pos (files, 0);
            FileEntry *dummy_entry = g_sequence_get (dummy_ptr);

            if (dummy_entry->file == NULL) {
                if (!file_entry->expanding) {
                    GtkTreePath *path;
                    GtkTreeIter iter;

                    iter.stamp = model->details->stamp;
                    iter.user_data = dummy_ptr;
                    path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &iter);

                    g_sequence_remove (dummy_ptr);
                    model->details->stamp++;
                    gtk_tree_model_row_deleted (GTK_TREE_MODEL (model), path);
                    gtk_tree_path_free (path);
                    changed = TRUE;
                }
            }
        }
    } else if (got_count && count > 0) {
        /* The directory does have items in it. We want an expander present,
         * so check if there are any entries, and if not add a dummy one. */
        files = file_entry->files;

        if (g_sequence_get_length (files) == 0) {
            add_dummy_row (model, file_entry);
			changed = TRUE;
		}
    }

    file_entry->expanding = FALSE;

    return changed;
}

void
nemo_list_model_file_changed (NemoListModel *model, NemoFile *file,
				  NemoDirectory *directory)
{
	FileEntry *parent_file_entry;
	GtkTreeIter iter;
	GtkTreePath *path, *parent_path;
	GSequenceIter *ptr;
	int pos_before, pos_after, length, i, old;
	int *new_order;
	gboolean has_iter;
	GSequence *files;

	ptr = lookup_file (model, file, directory);
	if (!ptr) {
		return;
	}

	((FileEntry *) g_sequence_get (ptr))->date_bucket = -1;
	model->details->visible_cache_dirty = TRUE;

	pos_before = g_sequence_iter_get_position (ptr);

        if (!model->details->temp_unsorted)
                g_sequence_sort_changed (ptr, nemo_list_model_file_entry_compare_func, model);

	pos_after = g_sequence_iter_get_position (ptr);

	if (pos_before != pos_after) {
		/* The file moved, we need to send rows_reordered */

		parent_file_entry = ((FileEntry *)g_sequence_get (ptr))->parent;

		if (parent_file_entry == NULL) {
			has_iter = FALSE;
			parent_path = gtk_tree_path_new ();
			files = model->details->files;
		} else {
			has_iter = TRUE;
			nemo_list_model_ptr_to_iter (model, parent_file_entry->ptr, &iter);
			parent_path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &iter);
			files = parent_file_entry->files;
		}

		length = g_sequence_get_length (files);
		new_order = g_new (int, length);
		/* Note: new_order[newpos] = oldpos */
		for (i = 0, old = 0; i < length; ++i) {
			if (i == pos_after) {
				new_order[i] = pos_before;
			} else {
				if (old == pos_before)
					old++;
				new_order[i] = old++;
			}
		}

		gtk_tree_model_rows_reordered (GTK_TREE_MODEL (model),
					       parent_path, has_iter ? &iter : NULL, new_order);

		gtk_tree_path_free (parent_path);
		g_free (new_order);
	}

	nemo_list_model_ptr_to_iter (model, ptr, &iter);
	path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &iter);

    gtk_tree_model_row_changed (GTK_TREE_MODEL (model), path, &iter);

    if (nemo_file_is_directory (file) && model->details->expansion_enabled) {
        if (update_dummy_row (model, file, g_sequence_get (ptr))) {
            gtk_tree_model_row_has_child_toggled (GTK_TREE_MODEL (model),
                                                  path, &iter);
        }
    }

    gtk_tree_path_free (path);
}

gboolean
nemo_list_model_is_empty (NemoListModel *model)
{
	return (g_sequence_get_length (model->details->files) == 0);
}

guint
nemo_list_model_get_length (NemoListModel *model)
{
	return g_sequence_get_length (model->details->files);
}

static void
nemo_list_model_remove (NemoListModel *model, GtkTreeIter *iter)
{
	GSequenceIter *ptr, *child_ptr;
	FileEntry *file_entry, *child_file_entry, *parent_file_entry;
	GtkTreePath *path;
	GtkTreeIter parent_iter;

	ptr = iter->user_data;
	file_entry = g_sequence_get (ptr);

	if (file_entry->files != NULL) {
		while (g_sequence_get_length (file_entry->files) > 0) {
			child_ptr = g_sequence_get_begin_iter (file_entry->files);
			child_file_entry = g_sequence_get (child_ptr);
			if (child_file_entry->file != NULL) {
				nemo_list_model_remove_file (model,
							   child_file_entry->file,
							   file_entry->subdirectory);
			} else {
				path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), iter);
				gtk_tree_path_append_index (path, 0);
				model->details->stamp++;
				g_sequence_remove (child_ptr);
				gtk_tree_model_row_deleted (GTK_TREE_MODEL (model), path);
				gtk_tree_path_free (path);
			}

			/* the parent iter didn't actually change */
			iter->stamp = model->details->stamp;
		}

	}

	if (file_entry->file != NULL) { /* Don't try to remove dummy row */
		if (file_entry->parent != NULL) {
			g_hash_table_remove (file_entry->parent->reverse_map, file_entry->file);
		} else {
			g_hash_table_remove (model->details->top_reverse_map, file_entry->file);
		}
	}

	parent_file_entry = file_entry->parent;
	if (parent_file_entry && g_sequence_get_length (parent_file_entry->files) == 1 &&
	    file_entry->file != NULL) {
		/* this is the last non-dummy child, add a dummy node */
		/* We need to do this before removing the last file to avoid
		 * collapsing the row.
		 */

        guint count;
        gboolean got_count, unreadable;

        got_count = nemo_file_get_directory_item_count (parent_file_entry->file, &count, &unreadable);

        if ((!got_count && !unreadable) || count > 0) {
            add_dummy_row (model, parent_file_entry);
        }
    }

	if (file_entry->subdirectory != NULL) {
		g_signal_emit (model,
			       list_model_signals[SUBDIRECTORY_UNLOADED], 0,
			       file_entry->subdirectory);
		g_hash_table_remove (model->details->directory_reverse_map,
				     file_entry->subdirectory);
	}

	path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), iter);

	g_sequence_remove (ptr);
	model->details->stamp++;
	gtk_tree_model_row_deleted (GTK_TREE_MODEL (model), path);

	gtk_tree_path_free (path);

	if (parent_file_entry && g_sequence_get_length (parent_file_entry->files) == 0) {
		parent_iter.stamp = model->details->stamp;
		parent_iter.user_data = parent_file_entry->ptr;
		path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &parent_iter);
		gtk_tree_model_row_has_child_toggled (GTK_TREE_MODEL (model),
						      path, &parent_iter);
		gtk_tree_path_free (path);
	}
}

void
nemo_list_model_remove_file (NemoListModel *model, NemoFile *file,
			   NemoDirectory *directory)
{
	GtkTreeIter iter;

	model_mark_visible_cache_dirty (model);

	if (nemo_list_model_get_tree_iter_from_file (model, file, directory, &iter)) {
		nemo_list_model_remove (model, &iter);
	}
}

static void
nemo_list_model_clear_directory (NemoListModel *model, GSequence *files)
{
	GtkTreeIter iter;
	FileEntry *file_entry;

	while (g_sequence_get_length (files) > 0) {
		iter.user_data = g_sequence_get_begin_iter (files);

		file_entry = g_sequence_get (iter.user_data);
		if (file_entry->files != NULL) {
			nemo_list_model_clear_directory (model, file_entry->files);
		}

		iter.stamp = model->details->stamp;
		nemo_list_model_remove (model, &iter);
	}
}

void
nemo_list_model_clear (NemoListModel *model)
{
	g_return_if_fail (model != NULL);

	nemo_list_model_clear_directory (model, model->details->files);
}

NemoFile *
nemo_list_model_file_for_path (NemoListModel *model, GtkTreePath *path)
{
	NemoFile *file;
	GtkTreeIter iter;

	file = NULL;
	if (gtk_tree_model_get_iter (GTK_TREE_MODEL (model),
				     &iter, path)) {
		gtk_tree_model_get (GTK_TREE_MODEL (model),
				    &iter,
				    NEMO_LIST_MODEL_FILE_COLUMN, &file,
				    -1);
	}
	return file;
}

gboolean
nemo_list_model_load_subdirectory (NemoListModel *model, GtkTreePath *path, NemoDirectory **directory)
{
	GtkTreeIter iter;
	FileEntry *file_entry;
	NemoDirectory *subdirectory;

	if (!gtk_tree_model_get_iter (GTK_TREE_MODEL (model), &iter, path)) {
		return FALSE;
	}

	file_entry = g_sequence_get (iter.user_data);
	if (file_entry->file == NULL ||
	    file_entry->subdirectory != NULL) {
		return FALSE;
	}

	subdirectory = nemo_directory_get_for_file (file_entry->file);

	if (g_hash_table_lookup (model->details->directory_reverse_map,
				 subdirectory) != NULL) {
		nemo_directory_unref (subdirectory);
		g_warning ("Already in directory_reverse_map, failing\n");
		return FALSE;
	}

	file_entry->subdirectory = subdirectory,
	g_hash_table_insert (model->details->directory_reverse_map,
			     subdirectory, file_entry->ptr);
	file_entry->reverse_map = g_hash_table_new (g_direct_hash, g_direct_equal);

	/* Return a ref too */
	nemo_directory_ref (subdirectory);
	*directory = subdirectory;

	return TRUE;
}

/* removes all children of the subfolder and unloads the subdirectory */
void
nemo_list_model_unload_subdirectory (NemoListModel *model, GtkTreeIter *iter)
{
	GSequenceIter *child_ptr;
	FileEntry *file_entry, *child_file_entry;
	GtkTreeIter child_iter;

	file_entry = g_sequence_get (iter->user_data);
	if (file_entry->file == NULL ||
	    file_entry->subdirectory == NULL) {
		return;
	}

	file_entry->loaded = 0;

	/* Remove all children */
	while (g_sequence_get_length (file_entry->files) > 0) {
		child_ptr = g_sequence_get_begin_iter (file_entry->files);
		child_file_entry = g_sequence_get (child_ptr);
		if (child_file_entry->file == NULL) {
			/* Don't delete the dummy node */
			break;
		} else {
			nemo_list_model_ptr_to_iter (model, child_ptr, &child_iter);
			nemo_list_model_remove (model, &child_iter);
		}
	}

	/* Emit unload signal */
	g_signal_emit (model,
		       list_model_signals[SUBDIRECTORY_UNLOADED], 0,
		       file_entry->subdirectory);

	/* actually unload */
	g_hash_table_remove (model->details->directory_reverse_map,
			     file_entry->subdirectory);
	nemo_directory_unref (file_entry->subdirectory);
	file_entry->subdirectory = NULL;

	g_assert (g_hash_table_size (file_entry->reverse_map) == 0);
	g_hash_table_destroy (file_entry->reverse_map);
	file_entry->reverse_map = NULL;
}



void
nemo_list_model_set_should_sort_directories_first (NemoListModel *model, gboolean sort_directories_first)
{
	if (model->details->sort_directories_first == sort_directories_first) {
		return;
	}

	model->details->sort_directories_first = sort_directories_first;
	nemo_list_model_sort (model);
}

void
nemo_list_model_set_should_sort_favorites_first (NemoListModel *model, gboolean sort_favorites_first)
{
	if (model->details->sort_favorites_first == sort_favorites_first) {
		return;
	}

	model->details->sort_favorites_first = sort_favorites_first;
	nemo_list_model_sort (model);
}

int
nemo_list_model_get_sort_column_id_from_attribute (NemoListModel *model,
						       GQuark attribute)
{
	guint i;

	if (attribute == 0) {
		return -1;
	}

	/* Hack - the preferences dialog sets modification_date for some
	 * rather than date_modified for some reason.  Make sure that
	 * works. */
	if (attribute == attribute_modification_date_q) {
		attribute = attribute_date_modified_q;
	}

	for (i = 0; i < model->details->columns->len; i++) {
		NemoColumn *column;
		GQuark column_attribute;

		column =
			NEMO_COLUMN (model->details->columns->pdata[i]);
		g_object_get (G_OBJECT (column),
			      "attribute_q", &column_attribute,
			      NULL);
		if (column_attribute == attribute) {
			return NEMO_LIST_MODEL_NUM_COLUMNS + i;
		}
	}

	return -1;
}

GQuark
nemo_list_model_get_attribute_from_sort_column_id (NemoListModel *model,
						       int sort_column_id)
{
	NemoColumn *column;
	int index;
	GQuark attribute;

	index = sort_column_id - NEMO_LIST_MODEL_NUM_COLUMNS;

	if (index < 0 || index >= (int)model->details->columns->len) {
		g_warning ("unknown sort column id: %d", sort_column_id);
		return 0;
	}

	column = NEMO_COLUMN (model->details->columns->pdata[index]);
	g_object_get (G_OBJECT (column), "attribute_q", &attribute, NULL);

	return attribute;
}

NemoZoomLevel
nemo_list_model_get_zoom_level_from_column_id (int column)
{
	switch (column) {
	case NEMO_LIST_MODEL_SMALLEST_ICON_COLUMN:
		return NEMO_ZOOM_LEVEL_SMALLEST;
	case NEMO_LIST_MODEL_SMALLER_ICON_COLUMN:
		return NEMO_ZOOM_LEVEL_SMALLER;
	case NEMO_LIST_MODEL_SMALL_ICON_COLUMN:
		return NEMO_ZOOM_LEVEL_SMALL;
	case NEMO_LIST_MODEL_STANDARD_ICON_COLUMN:
		return NEMO_ZOOM_LEVEL_STANDARD;
	case NEMO_LIST_MODEL_LARGE_ICON_COLUMN:
		return NEMO_ZOOM_LEVEL_LARGE;
	case NEMO_LIST_MODEL_LARGER_ICON_COLUMN:
		return NEMO_ZOOM_LEVEL_LARGER;
	case NEMO_LIST_MODEL_LARGEST_ICON_COLUMN:
		return NEMO_ZOOM_LEVEL_LARGEST;
        default:
                break;
	}

	g_return_val_if_reached (NEMO_ZOOM_LEVEL_STANDARD);
}

int
nemo_list_model_get_column_id_from_zoom_level (NemoZoomLevel zoom_level)
{
	switch (zoom_level) {
	case NEMO_ZOOM_LEVEL_SMALLEST:
		return NEMO_LIST_MODEL_SMALLEST_ICON_COLUMN;
	case NEMO_ZOOM_LEVEL_SMALLER:
		return NEMO_LIST_MODEL_SMALLER_ICON_COLUMN;
	case NEMO_ZOOM_LEVEL_SMALL:
		return NEMO_LIST_MODEL_SMALL_ICON_COLUMN;
	case NEMO_ZOOM_LEVEL_STANDARD:
		return NEMO_LIST_MODEL_STANDARD_ICON_COLUMN;
	case NEMO_ZOOM_LEVEL_LARGE:
		return NEMO_LIST_MODEL_LARGE_ICON_COLUMN;
	case NEMO_ZOOM_LEVEL_LARGER:
		return NEMO_LIST_MODEL_LARGER_ICON_COLUMN;
	case NEMO_ZOOM_LEVEL_LARGEST:
		return NEMO_LIST_MODEL_LARGEST_ICON_COLUMN;
        case NEMO_ZOOM_LEVEL_NULL:
    default:
        g_return_val_if_reached (NEMO_LIST_MODEL_STANDARD_ICON_COLUMN);
	}
}

void
nemo_list_model_set_drag_view (NemoListModel *model,
				   GtkTreeView *view,
				   int drag_begin_x,
				   int drag_begin_y)
{
	g_return_if_fail (model != NULL);
	g_return_if_fail (NEMO_IS_LIST_MODEL (model));
	g_return_if_fail (!view || GTK_IS_TREE_VIEW (view));

	model->details->drag_view = view;
	model->details->drag_begin_x = drag_begin_x;
	model->details->drag_begin_y = drag_begin_y;
}

GtkTargetList *
nemo_list_model_get_drag_target_list (void)
{
	GtkTargetList *target_list;

	target_list = gtk_target_list_new (drag_types, G_N_ELEMENTS (drag_types));
	gtk_target_list_add_text_targets (target_list, NEMO_ICON_DND_TEXT);

	return target_list;
}

int
nemo_list_model_add_column (NemoListModel *model,
				NemoColumn *column)
{
	g_ptr_array_add (model->details->columns, column);
	g_object_ref (column);

	return NEMO_LIST_MODEL_NUM_COLUMNS + (model->details->columns->len - 1);
}

int
nemo_list_model_get_column_number (NemoListModel *model,
				       const char *column_name)
{
	guint i;

	for (i = 0; i < model->details->columns->len; i++) {
		NemoColumn *column;
		char *name;

		column = model->details->columns->pdata[i];

		g_object_get (G_OBJECT (column), "name", &name, NULL);

		if (!strcmp (name, column_name)) {
			g_free (name);
			return NEMO_LIST_MODEL_NUM_COLUMNS + i;
		}
		g_free (name);
	}

	return -1;
}

static void
nemo_list_model_dispose (GObject *object)
{
	NemoListModel *model;
	guint i;

	model = NEMO_LIST_MODEL (object);

	if (model->details->columns) {
		for (i = 0; i < model->details->columns->len; i++) {
			g_object_unref (model->details->columns->pdata[i]);
		}
		g_ptr_array_free (model->details->columns, TRUE);
		model->details->columns = NULL;
	}

	if (model->details->files) {
		g_sequence_free (model->details->files);
		model->details->files = NULL;
	}

	if (model->details->top_reverse_map) {
		g_hash_table_destroy (model->details->top_reverse_map);
		model->details->top_reverse_map = NULL;
	}
	if (model->details->directory_reverse_map) {
		g_hash_table_destroy (model->details->directory_reverse_map);
		model->details->directory_reverse_map = NULL;
	}

	G_OBJECT_CLASS (nemo_list_model_parent_class)->dispose (object);
}

static void
nemo_list_model_finalize (GObject *object)
{
	NemoListModel *model;

	model = NEMO_LIST_MODEL (object);

	if (model->details->highlight_files != NULL) {
		nemo_file_list_free (model->details->highlight_files);
		model->details->highlight_files = NULL;
	}

	if (model->details->collapsed_groups != NULL) {
		g_hash_table_destroy (model->details->collapsed_groups);
		model->details->collapsed_groups = NULL;
	}
	if (model->details->visible_iters != NULL) {
		g_array_free (model->details->visible_iters, TRUE);
		model->details->visible_iters = NULL;
	}

	g_free (model->details);

	G_OBJECT_CLASS (nemo_list_model_parent_class)->finalize (object);
}

void
nemo_list_model_set_filter_active (NemoListModel *model,
                                   gboolean       active)
{
	gboolean changed;

	g_return_if_fail (NEMO_IS_LIST_MODEL (model));

	changed = model->details->filter_active != active;
	model->details->filter_active = active;

	nemo_list_model_sort (model);

	if (changed) {
		gtk_tree_sortable_sort_column_changed (GTK_TREE_SORTABLE (model));
	}
}

gboolean
nemo_list_model_get_filter_active (NemoListModel *model)
{
	g_return_val_if_fail (NEMO_IS_LIST_MODEL (model), FALSE);
	return model->details->filter_active;
}

static void
nemo_list_model_init (NemoListModel *model)
{
	model->details = g_new0 (NemoListModelDetails, 1);
	model->details->files = g_sequence_new ((GDestroyNotify)file_entry_free);
	model->details->top_reverse_map = g_hash_table_new (g_direct_hash, g_direct_equal);
	model->details->directory_reverse_map = g_hash_table_new (g_direct_hash, g_direct_equal);
	model->details->stamp = g_random_int ();
	model->details->sort_attribute = 0;
	model->details->columns = g_ptr_array_new ();
	model->details->collapsed_groups = g_hash_table_new (g_direct_hash, g_direct_equal);
	model->details->visible_cache_dirty = TRUE;
	model->details->visible_iters = NULL;
}

static void
nemo_list_model_class_init (NemoListModelClass *klass)
{
	GObjectClass *object_class;

	attribute_name_q = g_quark_from_static_string ("name");
	attribute_modification_date_q = g_quark_from_static_string ("modification_date");
	attribute_date_modified_q = g_quark_from_static_string ("date_modified");
    attribute_search_result_count_q = g_quark_from_string ("search_result_count");

	object_class = (GObjectClass *)klass;
	object_class->finalize = nemo_list_model_finalize;
	object_class->dispose = nemo_list_model_dispose;

      list_model_signals[SUBDIRECTORY_UNLOADED] =
        g_signal_new ("subdirectory_unloaded",
                      NEMO_TYPE_LIST_MODEL,
                      G_SIGNAL_RUN_FIRST,
                      G_STRUCT_OFFSET (NemoListModelClass, subdirectory_unloaded),
                      NULL, NULL,
                      g_cclosure_marshal_VOID__OBJECT,
                      G_TYPE_NONE, 1,
                      NEMO_TYPE_DIRECTORY);

      list_model_signals[GET_ICON_SCALE] =
        g_signal_new ("get-icon-scale",
                      NEMO_TYPE_LIST_MODEL,
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL,
                      NULL,
                      G_TYPE_INT, 0);

     list_model_signals[GET_FILTER_MATCH] =
        g_signal_new ("get-filter-match",
                      NEMO_TYPE_LIST_MODEL,
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL,
                      NULL,
                      G_TYPE_INT, 1,
                      NEMO_TYPE_FILE);
}

static void
nemo_list_model_tree_model_init (GtkTreeModelIface *iface)
{
	iface->get_flags = nemo_list_model_get_flags;
	iface->get_n_columns = nemo_list_model_get_n_columns;
	iface->get_column_type = nemo_list_model_get_column_type;
	iface->get_iter = nemo_list_model_get_iter;
	iface->get_path = nemo_list_model_get_path;
	iface->get_value = nemo_list_model_get_value;
	iface->iter_next = nemo_list_model_iter_next;
	iface->iter_children = nemo_list_model_iter_children;
	iface->iter_has_child = nemo_list_model_iter_has_child;
	iface->iter_n_children = nemo_list_model_iter_n_children;
	iface->iter_nth_child = nemo_list_model_iter_nth_child;
	iface->iter_parent = nemo_list_model_iter_parent;
}

static void
nemo_list_model_sortable_init (GtkTreeSortableIface *iface)
{
	iface->get_sort_column_id = nemo_list_model_get_sort_column_id;
	iface->set_sort_column_id = nemo_list_model_set_sort_column_id;
	iface->has_default_sort_func = nemo_list_model_has_default_sort_func;
}

static void
nemo_list_model_multi_drag_source_init (EggTreeMultiDragSourceIface *iface)
{
	iface->row_draggable = nemo_list_model_multi_row_draggable;
	iface->drag_data_get = nemo_list_model_multi_drag_data_get;
	iface->drag_data_delete = nemo_list_model_multi_drag_data_delete;
}

void
nemo_list_model_subdirectory_done_loading (NemoListModel *model, NemoDirectory *directory)
{
	GtkTreeIter iter;
	GtkTreePath *path;
	FileEntry *file_entry, *dummy_entry;
	GSequenceIter *parent_ptr, *dummy_ptr;
	GSequence *files;

	if (model == NULL || model->details->directory_reverse_map == NULL) {
		return;
	}
	parent_ptr = g_hash_table_lookup (model->details->directory_reverse_map,
					  directory);
	if (parent_ptr == NULL) {
		return;
	}



	file_entry = g_sequence_get (parent_ptr);
	files = file_entry->files;

	/* Only swap loading -> empty if we saw no files yet at "done",
	 * otherwise, toggle loading at first added file to the model.
	 */
	if (!nemo_directory_is_not_empty (directory) &&
	    g_sequence_get_length (files) == 1) {
		dummy_ptr = g_sequence_get_iter_at_pos (file_entry->files, 0);
		dummy_entry = g_sequence_get (dummy_ptr);
		if (dummy_entry->file == NULL) {
			/* was the dummy file */
			file_entry->loaded = 1;

			iter.stamp = model->details->stamp;
			iter.user_data = dummy_ptr;

			path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), &iter);
			gtk_tree_model_row_changed (GTK_TREE_MODEL (model), path, &iter);
			gtk_tree_path_free (path);
		}
	}
}

static void
refresh_row (gpointer data,
             gpointer user_data)
{
	NemoFile *file;
	NemoListModel *model;
	GList *iters, *l;
	GtkTreePath *path;

	model = user_data;
	file = data;

	iters = nemo_list_model_get_all_iters_for_file (model, file);
	for (l = iters; l != NULL; l = l->next) {
		path = gtk_tree_model_get_path (GTK_TREE_MODEL (model), l->data);
		gtk_tree_model_row_changed (GTK_TREE_MODEL (model), path, l->data);

		gtk_tree_path_free (path);
	}

	g_list_free_full (iters, g_free);
}

void
nemo_list_model_set_highlight_for_files (NemoListModel *model,
					     GList *files)
{
	if (model->details->highlight_files != NULL) {
		g_list_foreach (model->details->highlight_files,
		                refresh_row, model);
		nemo_file_list_free (model->details->highlight_files);
		model->details->highlight_files = NULL;
	}

	if (files != NULL) {
		model->details->highlight_files = nemo_file_list_copy (files);
		g_list_foreach (model->details->highlight_files,
		                refresh_row, model);

	}
}

void
nemo_list_model_set_temporarily_disable_sort (NemoListModel *model, gboolean disable)
{
    model->details->temp_unsorted = disable;

    if (!disable)
        nemo_list_model_sort (model);
}

gboolean
nemo_list_model_get_temporarily_disable_sort (NemoListModel *model)
{
    return model->details->temp_unsorted;
}

void
nemo_list_model_set_expanding (NemoListModel *model, NemoDirectory *directory)
{
    FileEntry *entry;
    GSequenceIter *ptr;

    ptr = NULL;

    if (directory) {
        ptr = g_hash_table_lookup (model->details->directory_reverse_map,
                                   directory);
    }

    if (!ptr) {
        g_warning ("nemo_list_model_set_expanding: No pointer found, something's wrong?");
        return;
    }

    entry = g_sequence_get (ptr);
    entry->expanding = TRUE;
}

void
nemo_list_model_set_view_directory (NemoListModel *model, NemoDirectory *dir)
{
    model->details->view_dir = dir;
}

void
nemo_list_model_set_expansion_enabled (NemoListModel *model, gboolean enabled)
{
    model->details->expansion_enabled = enabled;
}

