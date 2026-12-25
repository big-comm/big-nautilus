/* nautilus-batch-rename-utilities.c
 *
 * Copyright (C) 2016 Alexandru Pandelea <alexandru.pandelea@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "nautilus-batch-rename-dialog.h"
#include "nautilus-batch-rename-utilities.h"
#include "nautilus-directory.h"
#include "nautilus-file.h"
#include "nautilus-filename-utilities.h"

#include <gexiv2/gexiv2.h>
#include <glib.h>
#include <gst/pbutils/pbutils.h>
#include <gst/tag/tag.h>
#include <gtk/gtk.h>
#include <string.h>
#include <stdarg.h>

/* For one audio or video file. */
#define METADATA_TIMEOUT (5 * GST_SECOND)

typedef struct
{
    NautilusFile *file;
    gint position;
} CreateDateElem;

/* What the thread fills in for one file, and what it needs to do so. */
typedef struct
{
    char *uri;
    char *path;
    char *mime_type;

    char *values[METADATA_INVALID];
    GDateTime *created;
} FileTags;

typedef struct
{
    NautilusBatchRenameDialog *dialog;
    /* In the order of the selection. */
    GPtrArray *tags;
    gboolean has_metadata[METADATA_INVALID];
} QueryData;

void
string_free (gpointer mem)
{
    if (mem != NULL)
    {
        g_string_free (mem, TRUE);
    }
}

void
conflict_data_free (gpointer mem)
{
    ConflictData *conflict_data = mem;

    g_free (conflict_data->name);
    g_free (conflict_data);
}

static void
file_metadata_free (gpointer data)
{
    FileMetadata *file_metadata = data;

    for (guint i = 0; i < G_N_ELEMENTS (file_metadata->metadata); i++)
    {
        if (file_metadata->metadata[i] != NULL)
        {
            g_string_free (file_metadata->metadata[i], TRUE);
        }
    }

    g_free (file_metadata);
}

const gchar *
batch_rename_get_tag_text_representation (TagConstants tag_constants)
{
    static GHashTable *tag_text_hash;

    if (G_UNLIKELY (tag_text_hash == NULL))
    {
        tag_text_hash = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, g_free);
    }

    const gchar *tag_text = g_hash_table_lookup (tag_text_hash, tag_constants.label);
    if (G_UNLIKELY (tag_text == NULL))
    {
        tag_text = g_strdup_printf ("[%s]", gettext (tag_constants.label));

        g_hash_table_insert (tag_text_hash,
                             (gpointer) tag_constants.label,
                             (gpointer) tag_text);
    }

    return tag_text;
}

GString *
markup_hightlight_text (const char  *label,
                        const gchar *substring,
                        const gchar *replacement_text,
                        const gchar *text_color,
                        const gchar *background_color)
{
    g_autoptr (GString) new_label = g_string_new_take (g_markup_escape_text (label, -1));

    if (substring == NULL || *substring == '\0')
    {
        return g_steal_pointer (&new_label);
    }

    g_autofree gchar *escaped_substring = g_markup_escape_text (substring, -1);
    g_autofree gchar *escaped_replacement = g_markup_escape_text (replacement_text, -1);
    g_autofree gchar *highlighted_string = g_strdup_printf ("<span background='%s' color='%s'>%s</span>",
                                                            background_color, text_color,
                                                            escaped_replacement);

    g_string_replace (new_label, escaped_substring, highlighted_string, -1);

    return g_steal_pointer (&new_label);
}

static gchar *
get_metadata (GHashTable   *selection_metadata,
              NautilusFile *file,
              MetadataType  metadata_type)
{
    if (selection_metadata == NULL)
    {
        /* We did not start collecting metadata yet */
        return NULL;
    }

    FileMetadata *file_metadata = g_hash_table_lookup (selection_metadata,
                                                       file);
    gchar *metadata = NULL;

    if (file_metadata != NULL &&
        file_metadata->metadata[metadata_type] != NULL &&
        file_metadata->metadata[metadata_type]->len > 0)
    {
        metadata = file_metadata->metadata[metadata_type]->str;
    }

    return metadata;
}

static GString *
batch_rename_format (NautilusFile *file,
                     GList        *text_chunks,
                     GHashTable   *selection_metadata,
                     gint          count)
{
    GList *l;
    GString *tag_string;
    GString *new_name;
    gboolean added_tag;
    MetadataType metadata_type;
    const char *file_name;
    gchar *metadata;

    file_name = nautilus_file_get_display_name (file);
    new_name = g_string_new ("");

    for (l = text_chunks; l != NULL; l = l->next)
    {
        added_tag = FALSE;
        tag_string = l->data;

        for (guint i = 0; i < G_N_ELEMENTS (numbering_tags_constants); i++)
        {
            const gchar *tag_text_representation;

            tag_text_representation = batch_rename_get_tag_text_representation (numbering_tags_constants[i]);
            if (g_strcmp0 (tag_string->str, tag_text_representation) == 0)
            {
                switch (numbering_tags_constants[i].numbering_type)
                {
                    case NUMBERING_NO_ZERO_PAD:
                    {
                        g_string_append_printf (new_name, "%d", count);
                    }
                    break;

                    case NUMBERING_ONE_ZERO_PAD:
                    {
                        g_string_append_printf (new_name, "%02d", count);
                    }
                    break;

                    case NUMBERING_TWO_ZERO_PAD:
                    {
                        g_string_append_printf (new_name, "%03d", count);
                    }
                    break;

                    default:
                    {
                        g_warn_if_reached ();
                    }
                    break;
                }

                added_tag = TRUE;
                break;
            }
        }

        if (added_tag)
        {
            continue;
        }

        for (guint i = 0; i < G_N_ELEMENTS (metadata_tags_constants); i++)
        {
            const gchar *tag_text_representation;

            tag_text_representation = batch_rename_get_tag_text_representation (metadata_tags_constants[i]);
            if (g_strcmp0 (tag_string->str, tag_text_representation) == 0)
            {
                metadata_type = metadata_tags_constants[i].metadata_type;
                metadata = get_metadata (selection_metadata, file, metadata_type);

                /* TODO: This is a hack, we should provide a cancellable for checking
                 * the metadata, and if that is happening don't enter here. We can
                 * special case original file name upper in the call stack */
                if (!metadata && metadata_type != ORIGINAL_FILE_NAME)
                {
                    g_warning ("Metadata not present in one file, it shouldn't have been added. File name: %s, Metadata: %s",
                               file_name, metadata_tags_constants[i].label);
                    continue;
                }

                switch (metadata_type)
                {
                    case ORIGINAL_FILE_NAME:
                    {
                        if (nautilus_file_is_directory (file))
                        {
                            new_name = g_string_append (new_name, file_name);
                        }
                        else
                        {
                            const char *extension = nautilus_filename_get_extension (file_name);
                            new_name = g_string_append_len (new_name, file_name, extension - file_name);
                        }
                    }
                    break;

                    case TRACK_NUMBER:
                    {
                        g_string_append_printf (new_name, "%02d", atoi (metadata));
                    }
                    break;

                    default:
                    {
                        new_name = g_string_append (new_name, metadata);
                    }
                    break;
                }

                added_tag = TRUE;
                break;
            }
        }

        if (!added_tag)
        {
            new_name = g_string_append (new_name, tag_string->str);
        }
    }

    if (g_strcmp0 (new_name->str, "") == 0)
    {
        new_name = g_string_append (new_name, file_name);
    }
    else if (!nautilus_file_is_directory (file))
    {
        const char *name = nautilus_file_get_name (file);
        if (name != NULL)
        {
            const char *extension = nautilus_filename_get_extension (name);
            new_name = g_string_append (new_name, extension);
        }
    }

    return new_name;
}

GList *
batch_rename_dialog_get_new_names_list (NautilusBatchRenameDialogMode  mode,
                                        GList                         *selection,
                                        GList                         *text_chunks,
                                        GHashTable                    *selection_metadata,
                                        gchar                         *entry_text,
                                        gchar                         *replace_text)
{
    GList *l;
    GList *result;
    GString *new_name;
    gint count;

    result = NULL;
    count = 1;

    for (l = selection; l != NULL; l = l->next)
    {
        NautilusFile *file = NAUTILUS_FILE (l->data);

        /* get the new name here and add it to the list*/
        if (mode == NAUTILUS_BATCH_RENAME_DIALOG_FORMAT)
        {
            new_name = batch_rename_format (file,
                                            text_chunks,
                                            selection_metadata,
                                            count++);
            result = g_list_prepend (result, new_name);
        }

        if (mode == NAUTILUS_BATCH_RENAME_DIALOG_REPLACE)
        {
            new_name = g_string_new (nautilus_file_get_name (file));

            /* g_string_replace() with an empty needle inserts the replacement
             * at every position, turning "photo.jpg" into "XpXhXoXtXoX.XjXpXgX".
             * The preview does not show it either, because the highlighter
             * returns the name untouched for an empty substring. */
            if (entry_text != NULL && *entry_text != '\0')
            {
                g_string_replace (new_name, entry_text, replace_text, -1);
            }

            result = g_list_prepend (result, new_name);
        }
    }

    return result;
}

/* There is a case that a new name for a file conflicts with an existing file name
 * in the directory but it's not a problem because the file in the directory that
 * conflicts is part of the batch renaming selection and it's going to change the name anyway. */
gboolean
file_name_conflicts_with_results (GList   *selection,
                                  GList   *new_names,
                                  GString *old_name,
                                  gchar   *parent_uri)
{
    GList *l1;
    GList *l2;
    GString *new_name;

    for (l1 = selection, l2 = new_names; l1 != NULL && l2 != NULL; l1 = l1->next, l2 = l2->next)
    {
        NautilusFile *selection_file = NAUTILUS_FILE (l1->data);
        const char *name1 = nautilus_file_get_name (selection_file);

        if (g_strcmp0 (name1, old_name->str) == 0)
        {
            new_name = l2->data;

            /* if the name didn't change, then there's a conflict */
            if (g_string_equal (old_name, new_name))
            {
                if (parent_uri == NULL)
                {
                    return FALSE;
                }

                g_autofree gchar *selection_parent_uri = NULL;

                selection_parent_uri = nautilus_file_get_parent_uri (selection_file);

                if (g_strcmp0 (parent_uri, selection_parent_uri) == 0)
                {
                    return FALSE;
                }
            }

            /* if this file exists and it changed it's name, then there's no
             * conflict */
            return TRUE;
        }
    }

    /* the case this function searched for doesn't exist, so the file
     * has a conlfict */
    return FALSE;
}

static gint
compare_files_by_name_ascending (gconstpointer a,
                                 gconstpointer b)
{
    NautilusFile *file1;
    NautilusFile *file2;

    file1 = NAUTILUS_FILE (a);
    file2 = NAUTILUS_FILE (b);

    return nautilus_file_compare_for_sort (file1, file2,
                                           NAUTILUS_FILE_SORT_BY_DISPLAY_NAME,
                                           FALSE, FALSE);
}

static gint
compare_files_by_name_descending (gconstpointer a,
                                  gconstpointer b)
{
    NautilusFile *file1;
    NautilusFile *file2;

    file1 = NAUTILUS_FILE (a);
    file2 = NAUTILUS_FILE (b);

    return nautilus_file_compare_for_sort (file1, file2,
                                           NAUTILUS_FILE_SORT_BY_DISPLAY_NAME,
                                           FALSE, TRUE);
}

static gint
compare_files_by_first_modified (gconstpointer a,
                                 gconstpointer b)
{
    NautilusFile *file1;
    NautilusFile *file2;

    file1 = NAUTILUS_FILE (a);
    file2 = NAUTILUS_FILE (b);

    return nautilus_file_compare_for_sort (file1, file2,
                                           NAUTILUS_FILE_SORT_BY_MTIME,
                                           FALSE, FALSE);
}

static gint
compare_files_by_last_modified (gconstpointer a,
                                gconstpointer b)
{
    NautilusFile *file1;
    NautilusFile *file2;

    file1 = NAUTILUS_FILE (a);
    file2 = NAUTILUS_FILE (b);

    return nautilus_file_compare_for_sort (file1, file2,
                                           NAUTILUS_FILE_SORT_BY_MTIME,
                                           FALSE, TRUE);
}

static gint
compare_files_by_first_created (gconstpointer a,
                                gconstpointer b)
{
    CreateDateElem *elem1;
    CreateDateElem *elem2;

    elem1 = (CreateDateElem *) a;
    elem2 = (CreateDateElem *) b;

    return elem1->position - elem2->position;
}

static gint
compare_files_by_last_created (gconstpointer a,
                               gconstpointer b)
{
    CreateDateElem *elem1;
    CreateDateElem *elem2;

    elem1 = (CreateDateElem *) a;
    elem2 = (CreateDateElem *) b;

    return elem2->position - elem1->position;
}

GList *
nautilus_batch_rename_dialog_sort (GList      *selection,
                                   SortMode    mode,
                                   GHashTable *creation_date_table)
{
    g_return_val_if_fail (selection != NULL, NULL);

    GList *l;

    if (mode == ORIGINAL_ASCENDING)
    {
        return g_list_sort (selection, compare_files_by_name_ascending);
    }

    if (mode == ORIGINAL_DESCENDING)
    {
        return g_list_sort (selection, compare_files_by_name_descending);
    }

    if (mode == FIRST_MODIFIED)
    {
        return g_list_sort (selection, compare_files_by_first_modified);
    }

    if (mode == LAST_MODIFIED)
    {
        return g_list_sort (selection, compare_files_by_last_modified);
    }

    if (mode == FIRST_CREATED || mode == LAST_CREATED)
    {
        g_autoptr (GPtrArray) create_date_list = g_ptr_array_new_with_free_func (g_free);
        guint i = 0;

        for (l = selection; l != NULL; l = l->next)
        {
            NautilusFile *file = NAUTILUS_FILE (l->data);
            g_autofree gchar *uri = nautilus_file_get_uri (file);
            CreateDateElem *elem = g_new (CreateDateElem, 1);

            elem->file = file;
            elem->position = GPOINTER_TO_INT (g_hash_table_lookup (creation_date_table, uri));

            g_ptr_array_add (create_date_list, elem);
        }

        if (mode == FIRST_CREATED)
        {
            g_ptr_array_sort_values (create_date_list, compare_files_by_first_created);
        }
        else
        {
            g_ptr_array_sort_values (create_date_list, compare_files_by_last_created);
        }

        for (l = selection, i = 0; i < create_date_list->len; l = l->next, i++)
        {
            CreateDateElem *elem = create_date_list->pdata[i];
            l->data = elem->file;
        }
    }

    return selection;
}

static void
file_tags_free (FileTags *tags)
{
    g_free (tags->uri);
    g_free (tags->path);
    g_free (tags->mime_type);
    for (guint i = 0; i < G_N_ELEMENTS (tags->values); i++)
    {
        g_free (tags->values[i]);
    }
    g_clear_pointer (&tags->created, g_date_time_unref);
    g_free (tags);
}

static void
query_data_free (QueryData *query_data)
{
    g_ptr_array_unref (query_data->tags);
    g_free (query_data);
}

static char *
get_image_tag (GExiv2Metadata *metadata,
               const char     *tag)
{
    g_autofree char *value = gexiv2_metadata_get_tag_string (metadata, tag, NULL);

    return (value != NULL && *g_strstrip (value) != '\0') ? g_steal_pointer (&value) : NULL;
}

static void
read_image_tags (FileTags *tags)
{
    g_autoptr (GExiv2Metadata) metadata = gexiv2_metadata_new ();
    g_autofree char *taken = NULL;
    int year, month, day, hour, minute, second;

    if (!gexiv2_metadata_open_path (metadata, tags->path, NULL))
    {
        return;
    }

    tags->values[EQUIPMENT] = get_image_tag (metadata, "Exif.Image.Model");
    tags->values[TITLE] = get_image_tag (metadata, "Xmp.dc.title");

    taken = get_image_tag (metadata, "Exif.Photo.DateTimeOriginal");
    if (taken != NULL &&
        sscanf (taken, "%4d:%2d:%2d %2d:%2d:%2d",
                &year, &month, &day, &hour, &minute, &second) == 6)
    {
        /* NULL for a camera that never had its clock set. */
        tags->created = g_date_time_new_local (year, month, day, hour, minute, second);
    }
}

static char *
get_media_number (const GstTagList *list,
                  const char       *tag)
{
    guint value;

    return gst_tag_list_get_uint (list, tag, &value) ? g_strdup_printf ("%u", value) : NULL;
}

static char *
get_media_string (const GstTagList *list,
                  const char       *tag)
{
    char *value = NULL;

    gst_tag_list_get_string (list, tag, &value);

    return value;
}

static void
read_media_tags (FileTags      *tags,
                 GstDiscoverer *discoverer)
{
    g_autoptr (GstDiscovererInfo) info = gst_discoverer_discover_uri (discoverer, tags->uri, NULL);
    const GstTagList *list = (info != NULL) ? gst_discoverer_info_get_tags (info) : NULL;
    g_autoptr (GstDateTime) date_time = NULL;
    g_autoptr (GDate) date = NULL;

    if (list == NULL)
    {
        return;
    }

    tags->values[SEASON_NUMBER] = get_media_number (list, GST_TAG_SHOW_SEASON_NUMBER);
    tags->values[EPISODE_NUMBER] = get_media_number (list, GST_TAG_SHOW_EPISODE_NUMBER);
    tags->values[TRACK_NUMBER] = get_media_number (list, GST_TAG_TRACK_NUMBER);
    tags->values[ARTIST_NAME] = get_media_string (list, GST_TAG_ARTIST);
    tags->values[TITLE] = get_media_string (list, GST_TAG_TITLE);
    tags->values[ALBUM_NAME] = get_media_string (list, GST_TAG_ALBUM);

    if (gst_tag_list_get_date_time (list, GST_TAG_DATE_TIME, &date_time))
    {
        if (gst_date_time_has_time (date_time))
        {
            g_autoptr (GDateTime) created = gst_date_time_to_g_date_time (date_time);

            tags->created = (created != NULL) ? g_date_time_to_local (created) : NULL;
        }
        else if (gst_date_time_has_year (date_time))
        {
            /* Music often carries the year alone. */
            tags->created = g_date_time_new_local (gst_date_time_get_year (date_time),
                                                   gst_date_time_has_month (date_time)
                                                   ? gst_date_time_get_month (date_time) : 1,
                                                   gst_date_time_has_day (date_time)
                                                   ? gst_date_time_get_day (date_time) : 1,
                                                   0, 0, 0);
        }
    }
    else if (gst_tag_list_get_date (list, GST_TAG_DATE, &date) && g_date_valid (date))
    {
        tags->created = g_date_time_new_local (g_date_get_year (date),
                                               g_date_get_month (date),
                                               g_date_get_day (date),
                                               0, 0, 0);
    }
}

/* A tag is offered only when every file has it, so the reading ends with the
 * first file that leaves none. */
static void
read_tags_thread_func (GTask        *task,
                       gpointer      source_object,
                       gpointer      task_data,
                       GCancellable *cancellable)
{
    QueryData *query_data = task_data;
    g_autoptr (GstDiscoverer) discoverer = NULL;
    gboolean any_left = TRUE;

    for (guint i = 0; any_left && i < query_data->tags->len; i++)
    {
        FileTags *tags = query_data->tags->pdata[i];

        if (g_task_return_error_if_cancelled (task))
        {
            return;
        }

        if (tags->path == NULL)
        {
            /* Remote: reading it could take minutes. */
        }
        else if (g_str_has_prefix (tags->mime_type, "image/"))
        {
            read_image_tags (tags);
        }
        else if (g_str_has_prefix (tags->mime_type, "audio/") ||
                 g_str_has_prefix (tags->mime_type, "video/"))
        {
            if (discoverer == NULL && gst_init_check (NULL, NULL, NULL))
            {
                discoverer = gst_discoverer_new (METADATA_TIMEOUT, NULL);
            }
            if (discoverer != NULL)
            {
                read_media_tags (tags, discoverer);
            }
        }

        if (tags->created != NULL)
        {
            tags->values[CREATION_DATE] = g_date_time_format (tags->created, "%F");
        }

        any_left = FALSE;
        for (guint type = 0; type < ORIGINAL_FILE_NAME; type++)
        {
            query_data->has_metadata[type] &= (tags->values[type] != NULL);
            any_left |= query_data->has_metadata[type];
        }
    }

    g_task_return_boolean (task, TRUE);
}

static int
compare_tags_by_created (gconstpointer a,
                         gconstpointer b)
{
    const FileTags *tags_a = a;
    const FileTags *tags_b = b;

    return g_date_time_compare (tags_a->created, tags_b->created);
}

static void
read_tags_callback (GObject      *object,
                    GAsyncResult *result,
                    gpointer      user_data)
{
    QueryData *query_data = g_task_get_task_data (G_TASK (result));
    GHashTable *date_order_hash_table = NULL;
    GHashTable *selection_metadata;

    if (!g_task_propagate_boolean (G_TASK (result), NULL))
    {
        /* Cancelled: the dialog is gone. */
        return;
    }

    selection_metadata = g_hash_table_new_full (NULL, NULL,
                                                (GDestroyNotify) nautilus_file_unref,
                                                file_metadata_free);
    for (guint i = 0; i < query_data->tags->len; i++)
    {
        FileTags *tags = query_data->tags->pdata[i];
        /* The selection of the dialog keeps it, so this is the same object. */
        NautilusFile *file = nautilus_file_get_by_uri (tags->uri);
        FileMetadata *file_metadata = g_new0 (FileMetadata, 1);

        file_metadata->file = file;
        g_hash_table_insert (selection_metadata, file, file_metadata);

        for (guint type = 0; type < METADATA_INVALID; type++)
        {
            if (query_data->has_metadata[type] && tags->values[type] != NULL)
            {
                file_metadata->metadata[type] = g_string_new (tags->values[type]);
                g_string_replace (file_metadata->metadata[type], "/", "_", 0);
            }
        }
    }

    if (query_data->has_metadata[CREATION_DATE])
    {
        date_order_hash_table = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
        g_ptr_array_sort_values (query_data->tags, compare_tags_by_created);
        for (guint i = 0; i < query_data->tags->len; i++)
        {
            FileTags *tags = query_data->tags->pdata[i];

            g_hash_table_insert (date_order_hash_table,
                                 g_strdup (tags->uri), GINT_TO_POINTER (i));
        }
    }

    nautilus_batch_rename_dialog_query_finished (query_data->dialog,
                                                 date_order_hash_table,
                                                 selection_metadata,
                                                 query_data->has_metadata);
}

void
check_metadata_for_selection (NautilusBatchRenameDialog *dialog,
                              GList                     *selection,
                              GCancellable              *cancellable)
{
    g_autoptr (GTask) task = g_task_new (NULL, cancellable, read_tags_callback, NULL);
    QueryData *query_data = g_new0 (QueryData, 1);

    /* The thread uses gexiv2, which is to be initialized from this one. */
    gexiv2_initialize ();

    query_data->dialog = dialog;
    query_data->tags = g_ptr_array_new_with_free_func ((GDestroyNotify) file_tags_free);
    for (guint i = 0; i < G_N_ELEMENTS (query_data->has_metadata); i++)
    {
        query_data->has_metadata[i] = TRUE;
    }

    for (GList *l = selection; l != NULL; l = l->next)
    {
        NautilusFile *file = NAUTILUS_FILE (l->data);
        g_autoptr (GFile) location = nautilus_file_get_location (file);
        FileTags *tags = g_new0 (FileTags, 1);

        tags->uri = nautilus_file_get_uri (file);
        tags->path = g_file_is_native (location) ? g_file_get_path (location) : NULL;
        tags->mime_type = g_strdup (nautilus_file_get_mime_type (file));
        tags->values[ORIGINAL_FILE_NAME] = g_strdup (nautilus_file_get_name (file));
        g_ptr_array_add (query_data->tags, tags);
    }

    g_task_set_task_data (task, query_data, (GDestroyNotify) query_data_free);
    g_task_run_in_thread (task, read_tags_thread_func);
}

GList *
batch_rename_files_get_distinct_parents (GList *selection)
{
    GList *result;
    GList *l1;
    NautilusFile *file;
    NautilusDirectory *directory;

    result = NULL;
    for (l1 = selection; l1 != NULL; l1 = l1->next)
    {
        file = NAUTILUS_FILE (l1->data);
        directory = nautilus_file_get_directory (file);
        if (!g_list_find (result, directory))
        {
            result = g_list_prepend (result, nautilus_directory_ref (directory));
        }
    }

    return result;
}
