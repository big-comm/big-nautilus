/* nautilus-usershares.c: Folders shared through Samba's user shares
 *
 * Copyright (C) 2026 BigCommunity
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nautilus-usershares.h"

#include <fcntl.h>
#include <glib/gi18n-lib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The "usershare path" biglinux-settings-samba sets: one file per share, named
 * by the share's name in lower case, readable by the sambashare group. */
#ifndef USERSHARE_DIR
#define USERSHARE_DIR "/var/lib/samba/usershare"
#endif
/* Samba's MAX_USERSHARE_FILE_SIZE: smbd ignores a larger share file. */
#define USERSHARE_FILE_MAX 10240
#ifndef NET_COMMAND
#define NET_COMMAND "/usr/bin/net"
#endif
#define PKEXEC_COMMAND "/usr/bin/pkexec"
/* Sets or reports the Samba password of the account that runs it through
 * pkexec, and no other (biglinux-settings-samba). */
#define PASSWORD_HELPER "/usr/lib/biglinux-settings-samba/samba-password"
#define SAMBA_UNIT "smb.service"
/* biglinux-settings-samba's target: it starts nmb beside smb, so the
 * computer also answers to its name on the network. */
#define SHARES_TARGET "biglinux-samba-shares.target"

/* Everyone, by its well-known SID: net turns a name such as "Everyone" into a
 * SID by asking smbd, which does not run until something is shared. */
#define EVERYONE_SID "S-1-1-0"

#define SYSTEMD_NAME "org.freedesktop.systemd1"
#define SYSTEMD_PATH "/org/freedesktop/systemd1"
#define SYSTEMD_MANAGER "org.freedesktop.systemd1.Manager"

/* How long a path unit watching the shares gets to start Samba before it is
 * asked for here, and how long Samba then gets to start. */
#define PATH_UNIT_WAIT_US (2 * G_USEC_PER_SEC)
#define SAMBA_START_WAIT_US (8 * G_USEC_PER_SEC)
#define STATE_POLL_MS 250

struct _NautilusUsershares
{
    GObject parent_instance;

    /* The first share of each folder, by its path. */
    GHashTable *by_path;
    /* How many shares have each name, case-folded. */
    GHashTable *names;
    /* Why the share list could not be read; NULL when it was. */
    GError *error;
    gboolean loaded;

    GFileMonitor *monitor;
    gboolean reading;
    gboolean read_again;
};

G_DEFINE_FINAL_TYPE (NautilusUsershares, nautilus_usershares, G_TYPE_OBJECT)

enum
{
    CHANGED,
    LAST_SIGNAL
};

static guint signals[LAST_SIGNAL];

NautilusUsershare *
nautilus_usershare_copy (const NautilusUsershare *share)
{
    NautilusUsershare *copy = g_new0 (NautilusUsershare, 1);

    copy->name = g_strdup (share->name);
    copy->path = g_strdup (share->path);
    copy->comment = g_strdup (share->comment);
    copy->writable = share->writable;
    copy->guests = share->guests;

    return copy;
}

void
nautilus_usershare_free (NautilusUsershare *share)
{
    g_free (share->name);
    g_free (share->path);
    g_free (share->comment);
    g_free (share);
}

gboolean
nautilus_usershares_samba_installed (void)
{
    return g_file_test (NET_COMMAND, G_FILE_TEST_IS_EXECUTABLE);
}

/* Only full control for everyone reads as writable: a share that lets one
 * account change files is not one that lets others do it. */
static gboolean
acl_lets_everyone_write (const char *acl)
{
    g_auto (GStrv) grants = g_strsplit (acl, ",", -1);

    for (char **grant = grants; *grant != NULL; grant++)
    {
        if (g_ascii_strcasecmp (*grant, EVERYONE_SID ":F") == 0)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/* The value of @line when it sets @key, else %NULL. */
static const char *
value_of (const char *line,
          const char *key)
{
    size_t length = strlen (key);

    if (strncmp (line, key, length) != 0 || line[length] != '=')
    {
        return NULL;
    }

    return line + length + 1;
}

/* A share file as net writes it:
 *
 *   #VERSION 2
 *   path=/home/someone/Public
 *   comment=
 *   usershare_acl=S-1-1-0:R,
 *   guest_ok=n
 *   sharename=Public
 */
static NautilusUsershare *
parse_share (const char *contents)
{
    g_auto (GStrv) lines = g_strsplit (contents, "\n", -1);
    g_autoptr (NautilusUsershare) share = g_new0 (NautilusUsershare, 1);

    for (char **line = lines; *line != NULL; line++)
    {
        const char *value;

        if ((value = value_of (*line, "path")) != NULL)
        {
            g_free (share->path);
            share->path = g_strdup (value);
        }
        else if ((value = value_of (*line, "comment")) != NULL)
        {
            g_free (share->comment);
            share->comment = g_strdup (value);
        }
        else if ((value = value_of (*line, "usershare_acl")) != NULL)
        {
            share->writable = acl_lets_everyone_write (value);
        }
        else if ((value = value_of (*line, "guest_ok")) != NULL)
        {
            share->guests = g_ascii_tolower (value[0]) == 'y';
        }
        else if ((value = value_of (*line, "sharename")) != NULL)
        {
            g_free (share->name);
            share->name = g_strdup (value);
        }
    }

    if (share->path == NULL || share->path[0] == '\0' ||
        share->name == NULL || share->name[0] == '\0' ||
        !g_utf8_validate (share->name, -1, NULL))
    {
        return NULL;
    }
    if (share->comment == NULL || !g_utf8_validate (share->comment, -1, NULL))
    {
        g_free (share->comment);
        share->comment = g_strdup ("");
    }

    return g_steal_pointer (&share);
}

/* Every member of the sambashare group writes to the share directory, so a
 * file there is read only when it is a regular file of a size Samba reads:
 * not a link, nor a FIFO that would hold the reading thread. @owner is set to
 * the account that wrote it. */
static char *
read_share_file (const char *dir,
                 const char *name,
                 uid_t      *owner)
{
    g_autofree char *path = g_build_filename (dir, name, NULL);
    g_autofd int fd = g_open (path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    g_autofree char *contents = NULL;
    struct stat info;
    gssize length;

    if (fd < 0 || fstat (fd, &info) != 0 || !S_ISREG (info.st_mode) ||
        info.st_size > USERSHARE_FILE_MAX)
    {
        return NULL;
    }

    contents = g_malloc (info.st_size + 1);
    length = read (fd, contents, info.st_size);
    if (length < 0)
    {
        return NULL;
    }
    contents[length] = '\0';
    *owner = info.st_uid;

    return g_steal_pointer (&contents);
}

typedef struct
{
    GHashTable *by_path;
    GHashTable *names;
} ShareList;

static void
share_list_free (ShareList *list)
{
    g_hash_table_unref (list->by_path);
    g_hash_table_unref (list->names);
    g_free (list);
}

static void
read_share_list (GTask        *task,
                 gpointer      source_object,
                 gpointer      task_data,
                 GCancellable *cancellable)
{
    g_autoptr (GError) error = NULL;
    g_autoptr (GDir) dir = g_dir_open (USERSHARE_DIR, 0, &error);
    ShareList *list;
    const char *entry;

    if (dir == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }

    list = g_new0 (ShareList, 1);
    list->by_path = g_hash_table_new_full (g_str_hash, g_str_equal, NULL,
                                           (GDestroyNotify) nautilus_usershare_free);
    list->names = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

    while ((entry = g_dir_read_name (dir)) != NULL)
    {
        uid_t owner;
        g_autofree char *contents = read_share_file (USERSHARE_DIR, entry, &owner);
        NautilusUsershare *share;
        char *folded;

        /* net replaces a share's file through a temporary one, which may be
         * gone or half written by now; its next change reads the list again. */
        if (contents == NULL || (share = parse_share (contents)) == NULL)
        {
            continue;
        }

        /* A name is taken whoever shares it, but a folder is this account's
         * to show as shared, and to unshare, only through its own share: smbd
         * serves a share only from the account that owns the folder. */
        folded = g_utf8_casefold (share->name, -1);
        g_hash_table_insert (list->names, folded,
                             GUINT_TO_POINTER (GPOINTER_TO_UINT (g_hash_table_lookup (list->names, folded)) + 1));
        if (owner != getuid () || g_hash_table_contains (list->by_path, share->path))
        {
            nautilus_usershare_free (share);
        }
        else
        {
            g_hash_table_insert (list->by_path, share->path, share);
        }
    }

    g_task_return_pointer (task, list, (GDestroyNotify) share_list_free);
}

static void start_reading (NautilusUsershares *self);

/* Adds to @paths each folder shared in @from and not in @to. */
static void
add_paths_missing (GPtrArray  *paths,
                   GHashTable *from,
                   GHashTable *to)
{
    GHashTableIter iter;
    const char *path;

    g_hash_table_iter_init (&iter, from);
    while (g_hash_table_iter_next (&iter, (gpointer *) &path, NULL))
    {
        if (to == NULL || !g_hash_table_contains (to, path))
        {
            g_ptr_array_add (paths, g_strdup (path));
        }
    }
}

static void
on_share_list_read (GObject      *source_object,
                    GAsyncResult *result,
                    gpointer      user_data)
{
    NautilusUsershares *self = NAUTILUS_USERSHARES (source_object);
    g_autoptr (GError) error = NULL;
    ShareList *list = g_task_propagate_pointer (G_TASK (result), &error);
    g_autoptr (GPtrArray) changed = g_ptr_array_new_with_free_func (g_free);

    self->reading = FALSE;

    if (self->by_path != NULL)
    {
        add_paths_missing (changed, self->by_path, list != NULL ? list->by_path : NULL);
    }
    if (list != NULL)
    {
        add_paths_missing (changed, list->by_path, self->by_path);
    }

    g_clear_pointer (&self->by_path, g_hash_table_unref);
    g_clear_pointer (&self->names, g_hash_table_unref);
    g_clear_error (&self->error);
    if (list != NULL)
    {
        self->by_path = g_hash_table_ref (list->by_path);
        self->names = g_hash_table_ref (list->names);
        share_list_free (list);
    }
    else
    {
        self->error = g_steal_pointer (&error);
    }
    self->loaded = TRUE;

    g_signal_emit (self, signals[CHANGED], 0, changed);

    if (self->read_again)
    {
        self->read_again = FALSE;
        start_reading (self);
    }
}

static void
start_reading (NautilusUsershares *self)
{
    g_autoptr (GTask) task = NULL;

    if (self->reading)
    {
        self->read_again = TRUE;
        return;
    }

    self->reading = TRUE;
    task = g_task_new (self, NULL, on_share_list_read, NULL);
    g_task_run_in_thread (task, read_share_list);
}

static void
on_usershare_dir_changed (GFileMonitor      *monitor,
                          GFile             *file,
                          GFile             *other_file,
                          GFileMonitorEvent  event_type,
                          gpointer           user_data)
{
    start_reading (NAUTILUS_USERSHARES (user_data));
}

static void
nautilus_usershares_finalize (GObject *object)
{
    NautilusUsershares *self = NAUTILUS_USERSHARES (object);

    g_clear_object (&self->monitor);
    g_clear_pointer (&self->by_path, g_hash_table_unref);
    g_clear_pointer (&self->names, g_hash_table_unref);
    g_clear_error (&self->error);

    G_OBJECT_CLASS (nautilus_usershares_parent_class)->finalize (object);
}

/* Reads the share list again, and watches it once it can be read: Samba may
 * have been installed, or the account added to sambashare, since. */
void
nautilus_usershares_reload (NautilusUsershares *self)
{
    start_reading (self);

    /* GLib polls a directory inotify cannot watch every few seconds, so one
     * this account cannot read, or Samba without user shares, is not watched. */
    if (self->monitor == NULL && g_access (USERSHARE_DIR, R_OK | X_OK) == 0)
    {
        g_autoptr (GFile) dir = g_file_new_for_path (USERSHARE_DIR);

        self->monitor = g_file_monitor_directory (dir, G_FILE_MONITOR_NONE, NULL, NULL);
        if (self->monitor != NULL)
        {
            g_signal_connect (self->monitor, "changed",
                              G_CALLBACK (on_usershare_dir_changed), self);
        }
    }
}

static void
nautilus_usershares_init (NautilusUsershares *self)
{
    nautilus_usershares_reload (self);
}

static void
nautilus_usershares_class_init (NautilusUsersharesClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);

    object_class->finalize = nautilus_usershares_finalize;

    /**
     * NautilusUsershares::changed:
     * @paths: (element-type utf8): the folders that became shared or stopped
     *   being shared
     *
     * The share list was read again.
     */
    signals[CHANGED] = g_signal_new ("changed",
                                     G_TYPE_FROM_CLASS (klass),
                                     G_SIGNAL_RUN_LAST,
                                     0, NULL, NULL, NULL,
                                     G_TYPE_NONE, 1, G_TYPE_PTR_ARRAY);
}

NautilusUsershares *
nautilus_usershares_get_default (void)
{
    static NautilusUsershares *shares = NULL;

    if (shares == NULL)
    {
        shares = g_object_new (NAUTILUS_TYPE_USERSHARES, NULL);
    }

    return shares;
}

gboolean
nautilus_usershares_is_loaded (NautilusUsershares *self)
{
    return self->loaded;
}

const GError *
nautilus_usershares_get_error (NautilusUsershares *self)
{
    return self->error;
}

const NautilusUsershare *
nautilus_usershares_find_path (NautilusUsershares *self,
                               const char         *path)
{
    return self->by_path != NULL ? g_hash_table_lookup (self->by_path, path) : NULL;
}

/* Samba names a share's file by the name in lower case, so a name that
 * differs from another only in case would replace that share. Samba lowers
 * each character by a table of its own, whatever the locale: every pair it
 * takes for one name folds alike here, and g_utf8_strdown() would follow the
 * locale, where Turkish lowers "I" to a dotless "ı". */
gboolean
nautilus_usershares_name_taken (NautilusUsershares *self,
                                const char         *name,
                                const char         *own_name)
{
    g_autofree char *folded = g_utf8_casefold (name, -1);
    g_autofree char *own_folded = own_name != NULL ? g_utf8_casefold (own_name, -1) : NULL;
    guint shares = self->names != NULL ? GPOINTER_TO_UINT (g_hash_table_lookup (self->names, folded)) : 0;

    /* A share that folds like the unchanged one is another name to Samba,
     * or the two would not both exist. */
    if (g_strcmp0 (name, own_name) == 0)
    {
        return FALSE;
    }

    /* The folder's own share is one of them. */
    if (own_folded != NULL && g_str_equal (folded, own_folded))
    {
        return shares > 1;
    }

    return shares > 0;
}

/* Whether this account shares no folder. */
gboolean
nautilus_usershares_is_empty (NautilusUsershares *self)
{
    return self->by_path == NULL || g_hash_table_size (self->by_path) == 0;
}

/* What a command wrote, as text a label can show. */
static char *
text_of (GBytes *bytes)
{
    gsize size = 0;
    const char *data = g_bytes_get_data (bytes, &size);

    return g_utf8_make_valid (data != NULL ? data : "", size);
}

static void
on_command_finished (GObject      *source_object,
                     GAsyncResult *result,
                     gpointer      user_data)
{
    GSubprocess *process = G_SUBPROCESS (source_object);
    g_autoptr (GTask) task = user_data;
    g_autoptr (GError) error = NULL;
    g_autoptr (GBytes) stdout_bytes = NULL;
    g_autoptr (GBytes) stderr_bytes = NULL;
    g_autofree char *output = NULL;
    g_autofree char *complaint = NULL;

    if (!g_subprocess_communicate_finish (process, result, &stdout_bytes, &stderr_bytes, &error))
    {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    output = text_of (stdout_bytes);
    complaint = text_of (stderr_bytes);
    if (g_subprocess_get_successful (process))
    {
        g_task_return_pointer (task, g_strstrip (g_steal_pointer (&output)), g_free);
    }
    /* pkexec's statuses for an authentication dismissed or refused. */
    else if (g_subprocess_get_if_exited (process) &&
             (g_subprocess_get_exit_status (process) == 126 ||
              g_subprocess_get_exit_status (process) == 127))
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                 "%s", g_strstrip (complaint));
    }
    else if (g_strstrip (complaint)[0] != '\0')
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", complaint);
    }
    else if (g_strstrip (output)[0] != '\0')
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", output);
    }
    else
    {
        g_autoptr (GError) status = NULL;

        g_spawn_check_wait_status (g_subprocess_get_status (process), &status);
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", status->message);
    }
}

/* Runs @arguments with @input on its standard input, if any; the task gives
 * its standard output, and a refusal fails with the command's own
 * explanation, from its standard error first. */
static void
run_command (const char * const  *arguments,
             GBytes              *input,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    g_autoptr (GTask) task = g_task_new (NULL, NULL, callback, user_data);
    g_autoptr (GError) error = NULL;
    GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;
    g_autoptr (GSubprocess) process = NULL;

    if (input != NULL)
    {
        flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    }
    process = g_subprocess_newv (arguments, flags, &error);

    if (process == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }

    g_subprocess_communicate_async (process, input, NULL, on_command_finished,
                                    g_steal_pointer (&task));
}

static void
remove_share (const char          *name,
              GAsyncReadyCallback  callback,
              gpointer             user_data)
{
    /* "--" ends net's options: a share name may start with "-". */
    const char *arguments[] = { NET_COMMAND, "usershare", "delete", "--", name, NULL };

    run_command (arguments, NULL, callback, user_data);
}

static void
on_net_step_done (GObject      *source_object,
                  GAsyncResult *result,
                  gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    g_autoptr (GError) error = NULL;
    g_autofree char *output = g_task_propagate_pointer (G_TASK (result), &error);

    if (output == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
    }
    else
    {
        g_task_return_boolean (task, TRUE);
    }
}

/* The new name goes again after the old one could not: the old one stays the
 * folder's only share, and the task fails with why the old one stayed. */
static void
on_new_share_removed (GObject      *source_object,
                      GAsyncResult *result,
                      gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    const GError *refusal = g_object_get_data (G_OBJECT (task), "refusal");
    g_autofree char *output = g_task_propagate_pointer (G_TASK (result), NULL);

    g_task_return_error (task, g_error_copy (refusal));
}

static void
on_old_share_removed (GObject      *source_object,
                      GAsyncResult *result,
                      gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    g_autoptr (GError) error = NULL;
    g_autofree char *output = g_task_propagate_pointer (G_TASK (result), &error);
    const char *new_name = g_object_get_data (G_OBJECT (task), "new-name");

    if (output != NULL)
    {
        g_task_return_boolean (task, TRUE);
        return;
    }

    g_object_set_data_full (G_OBJECT (task), "refusal", g_steal_pointer (&error),
                            (GDestroyNotify) g_error_free);
    remove_share (new_name, on_new_share_removed, g_steal_pointer (&task));
}

/* Says whether this account has a share file for the name in @task_data. */
static void
look_for_own_share (GTask        *task,
                    gpointer      source_object,
                    gpointer      task_data,
                    GCancellable *cancellable)
{
    const char *name = task_data;
    g_autoptr (GError) error = NULL;
    g_autoptr (GDir) dir = g_dir_open (USERSHARE_DIR, 0, &error);
    const char *entry;

    if (dir == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }

    while ((entry = g_dir_read_name (dir)) != NULL)
    {
        uid_t owner;
        g_autofree char *contents = read_share_file (USERSHARE_DIR, entry, &owner);
        g_autoptr (NautilusUsershare) share = contents != NULL ? parse_share (contents) : NULL;

        if (share != NULL && owner == getuid () && g_str_equal (share->name, name))
        {
            g_task_return_boolean (task, TRUE);
            return;
        }
    }

    g_task_return_boolean (task, FALSE);
}

static void
on_old_share_looked_for (GObject      *source_object,
                         GAsyncResult *result,
                         gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    g_autoptr (GError) error = NULL;
    const char *old_name = g_object_get_data (G_OBJECT (task), "old-name");
    gboolean kept_its_file = g_task_propagate_boolean (G_TASK (result), &error);

    if (error != NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
    }
    else if (kept_its_file)
    {
        remove_share (old_name, on_old_share_removed, g_steal_pointer (&task));
    }
    else
    {
        g_task_return_boolean (task, TRUE);
    }
}

static void
on_share_added (GObject      *source_object,
                GAsyncResult *result,
                gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    g_autoptr (GError) error = NULL;
    const char *old_name = g_object_get_data (G_OBJECT (task), "old-name");
    const char *new_name = g_object_get_data (G_OBJECT (task), "new-name");
    g_autofree char *output = g_task_propagate_pointer (G_TASK (result), &error);
    g_autoptr (GTask) lookup = NULL;

    if (output == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    if (old_name == NULL || g_str_equal (old_name, new_name))
    {
        g_task_return_boolean (task, TRUE);
        return;
    }

    /* Samba keeps a new name it lowers like the old one in the old one's
     * file, where deleting the old name would delete the share just made.
     * Only the old name still having a share file says it did not: no GLib
     * function lowers a name exactly as Samba does. */
    lookup = g_task_new (NULL, NULL, on_old_share_looked_for, g_steal_pointer (&task));
    g_task_set_task_data (lookup, g_strdup (old_name), g_free);
    g_task_run_in_thread (lookup, look_for_own_share);
}

/**
 * nautilus_usershares_apply_async:
 * @old_name: (nullable): the name the folder is shared under now
 * @wanted: (nullable): the share the folder should have; %NULL stops sharing it
 *
 * Makes the folder's share @wanted. A renamed share is added under its new
 * name before the old name goes, so a refused name leaves it shared as it
 * was; when the old name cannot go, the new one goes again. The old name goes
 * only while it still has a share file of its own.
 */
void
nautilus_usershares_apply_async (const char              *old_name,
                                 const NautilusUsershare *wanted,
                                 GAsyncReadyCallback      callback,
                                 gpointer                 user_data)
{
    g_autoptr (GTask) task = g_task_new (NULL, NULL, callback, user_data);
    g_autofree char *acl = NULL;

    if (wanted == NULL)
    {
        remove_share (old_name, on_net_step_done, g_steal_pointer (&task));
        return;
    }

    /* Everyone, and the owner by the SID Samba gives each Unix account, reads
     * or changes what the share allows: a share that is not public is opened
     * with the owner's account, so the owner's grant is everyone's too. */
    acl = g_strdup_printf (EVERYONE_SID ":%c,S-1-22-1-%u:%c",
                           wanted->writable ? 'F' : 'R', (guint) getuid (),
                           wanted->writable ? 'F' : 'R');

    const char *arguments[] =
    {
        NET_COMMAND, "usershare", "add", "--",
        wanted->name, wanted->path, wanted->comment, acl,
        wanted->guests ? "guest_ok=y" : "guest_ok=n",
        NULL
    };

    g_object_set_data_full (G_OBJECT (task), "old-name", g_strdup (old_name), g_free);
    g_object_set_data_full (G_OBJECT (task), "new-name", g_strdup (wanted->name), g_free);
    run_command (arguments, NULL, on_share_added, g_steal_pointer (&task));
}

gboolean
nautilus_usershares_apply_finish (GAsyncResult  *result,
                                  GError       **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

/**
 * nautilus_usershares_password_status_async:
 *
 * Asks whether this account has a Samba password, which opens its shares
 * that are not public. polkit lets an active session ask without a prompt.
 * Fails with G_IO_ERROR_NOT_FOUND without the helper.
 */
void
nautilus_usershares_password_status_async (GAsyncReadyCallback callback,
                                           gpointer            user_data)
{
    const char *arguments[] = { PKEXEC_COMMAND, PASSWORD_HELPER, "status", NULL };

    if (!g_file_test (PASSWORD_HELPER, G_FILE_TEST_IS_EXECUTABLE))
    {
        g_task_report_new_error (NULL, callback, user_data, nautilus_usershares_password_status_async,
                                 G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s", PASSWORD_HELPER);
        return;
    }
    run_command (arguments, NULL, callback, user_data);
}

/* Sets @set from the helper's "set" or "unset". */
gboolean
nautilus_usershares_password_status_finish (GAsyncResult  *result,
                                            gboolean      *set,
                                            GError       **error)
{
    g_autofree char *output = g_task_propagate_pointer (G_TASK (result), error);

    if (output == NULL)
    {
        return FALSE;
    }
    if (!g_str_equal (output, "set") && !g_str_equal (output, "unset"))
    {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                     "%s: %s", PASSWORD_HELPER, output);
        return FALSE;
    }

    *set = g_str_equal (output, "set");
    return TRUE;
}

/* The password entry keeps its text in memory that is wiped; this copy is
 * wiped too before it is freed. */
static void
forget_line (gpointer line)
{
    explicit_bzero (line, strlen (line));
    g_free (line);
}

/**
 * nautilus_usershares_set_password_async:
 *
 * Gives this account @password as its Samba password, read by the helper from
 * standard input; polkit asks for the administrator's password.
 */
void
nautilus_usershares_set_password_async (const char          *password,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data)
{
    const char *arguments[] = { PKEXEC_COMMAND, PASSWORD_HELPER, "set", NULL };
    char *line = NULL;
    g_autoptr (GBytes) input = NULL;

    if (!g_file_test (PASSWORD_HELPER, G_FILE_TEST_IS_EXECUTABLE))
    {
        g_task_report_new_error (NULL, callback, user_data, nautilus_usershares_set_password_async,
                                 G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s", PASSWORD_HELPER);
        return;
    }
    line = g_strconcat (password, "\n", NULL);
    input = g_bytes_new_with_free_func (line, strlen (line), forget_line, line);
    run_command (arguments, input, callback, user_data);
}

/* Fails with G_IO_ERROR_NOT_FOUND without the helper, and with
 * G_IO_ERROR_PERMISSION_DENIED when polkit did not authorize it. */
gboolean
nautilus_usershares_set_password_finish (GAsyncResult  *result,
                                         GError       **error)
{
    g_autofree char *output = g_task_propagate_pointer (G_TASK (result), error);

    return output != NULL;
}

typedef struct
{
    GDBusConnection *bus;
    char *unit_path;
    gint64 deadline;
    /* Only say whether Samba runs; start nothing. */
    gboolean check_only;
    /* Samba is on its way up, started here or by the path unit. */
    gboolean starting;
    /* A "failed" read before any other state is left from an earlier run. */
    gboolean seen_not_failed;
} ServeData;

static void
serve_data_free (ServeData *data)
{
    g_clear_object (&data->bus);
    g_free (data->unit_path);
    g_free (data);
}

static void return_dbus_error (GTask  *task,
                               GError *error);
static void ask_samba_state (GTask *task);

static void
on_samba_start_asked (GObject      *source_object,
                      GAsyncResult *result,
                      gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    ServeData *data = g_task_get_task_data (task);
    g_autoptr (GError) error = NULL;
    g_autoptr (GVariant) reply = g_dbus_connection_call_finish (data->bus, result, &error);

    if (reply == NULL)
    {
        return_dbus_error (task, g_steal_pointer (&error));
        return;
    }

    data->starting = TRUE;
    data->deadline = g_get_monotonic_time () + SAMBA_START_WAIT_US;
    ask_samba_state (g_steal_pointer (&task));
}

/* systemd asks the person for the administrator's password through polkit.
 * GetUnitFileState refusing is how systemd says it has no shares target. */
static void
on_shares_target_looked_up (GObject      *source_object,
                            GAsyncResult *result,
                            gpointer      user_data)
{
    GTask *task = user_data;
    ServeData *data = g_task_get_task_data (task);
    g_autoptr (GVariant) reply = g_dbus_connection_call_finish (data->bus, result, NULL);

    g_dbus_connection_call (data->bus, SYSTEMD_NAME, SYSTEMD_PATH, SYSTEMD_MANAGER,
                            "StartUnit",
                            g_variant_new ("(ss)", reply != NULL ? SHARES_TARGET : SAMBA_UNIT,
                                           "replace"),
                            G_VARIANT_TYPE ("(o)"),
                            G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                            G_MAXINT, NULL, on_samba_start_asked, task);
}

static void
ask_samba_start (GTask *task)
{
    ServeData *data = g_task_get_task_data (task);

    g_dbus_connection_call (data->bus, SYSTEMD_NAME, SYSTEMD_PATH, SYSTEMD_MANAGER,
                            "GetUnitFileState", g_variant_new ("(s)", SHARES_TARGET),
                            G_VARIANT_TYPE ("(s)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                            on_shares_target_looked_up, task);
}

static void
on_poll_due (gpointer user_data)
{
    ask_samba_state (user_data);
}

static void
on_samba_state (GObject      *source_object,
                GAsyncResult *result,
                gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    ServeData *data = g_task_get_task_data (task);
    g_autoptr (GError) error = NULL;
    g_autoptr (GVariant) reply = g_dbus_connection_call_finish (data->bus, result, &error);
    g_autoptr (GVariant) value = NULL;
    const char *state;

    if (reply == NULL)
    {
        return_dbus_error (task, g_steal_pointer (&error));
        return;
    }

    g_variant_get (reply, "(v)", &value);
    state = g_variant_get_string (value, NULL);
    if (data->check_only &&
        (g_str_equal (state, "active") || g_str_equal (state, "activating") ||
         g_str_equal (state, "reloading")))
    {
        g_task_return_boolean (task, TRUE);
        return;
    }
    if (data->check_only)
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                                 "%s", _("Samba is not running"));
        return;
    }

    if (!g_str_equal (state, "failed"))
    {
        data->seen_not_failed = TRUE;
    }
    /* The path unit started it: wait for it to get there as for a start
     * asked for here. */
    if (!data->starting && g_str_equal (state, "activating"))
    {
        data->starting = TRUE;
        data->deadline = g_get_monotonic_time () + SAMBA_START_WAIT_US;
    }

    if (g_str_equal (state, "active"))
    {
        g_task_return_boolean (task, TRUE);
    }
    else if (data->starting && data->seen_not_failed && g_str_equal (state, "failed"))
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                                 "%s", _("Samba did not start"));
    }
    else if (g_get_monotonic_time () < data->deadline)
    {
        g_timeout_add_once (STATE_POLL_MS, on_poll_due, g_steal_pointer (&task));
    }
    else if (!data->starting)
    {
        ask_samba_start (g_steal_pointer (&task));
    }
    else
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                 "%s", _("Samba did not start"));
    }
}

static void
ask_samba_state (GTask *task)
{
    ServeData *data = g_task_get_task_data (task);

    g_dbus_connection_call (data->bus, SYSTEMD_NAME, data->unit_path,
                            "org.freedesktop.DBus.Properties", "Get",
                            g_variant_new ("(ss)", "org.freedesktop.systemd1.Unit", "ActiveState"),
                            G_VARIANT_TYPE ("(v)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                            on_samba_state, task);
}

static void
on_samba_unit_loaded (GObject      *source_object,
                      GAsyncResult *result,
                      gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    ServeData *data = g_task_get_task_data (task);
    g_autoptr (GError) error = NULL;
    g_autoptr (GVariant) reply = g_dbus_connection_call_finish (data->bus, result, &error);

    if (reply == NULL)
    {
        return_dbus_error (task, g_steal_pointer (&error));
        return;
    }

    g_variant_get (reply, "(o)", &data->unit_path);
    data->deadline = g_get_monotonic_time () + PATH_UNIT_WAIT_US;
    ask_samba_state (g_steal_pointer (&task));
}

static void
on_system_bus (GObject      *source_object,
               GAsyncResult *result,
               gpointer      user_data)
{
    g_autoptr (GTask) task = user_data;
    ServeData *data = g_task_get_task_data (task);
    g_autoptr (GError) error = NULL;

    data->bus = g_bus_get_finish (result, &error);
    if (data->bus == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }

    /* LoadUnit, not GetUnit: a unit that never ran is not loaded, and GetUnit
     * answers it as one that does not exist. */
    g_dbus_connection_call (data->bus, SYSTEMD_NAME, SYSTEMD_PATH, SYSTEMD_MANAGER,
                            "LoadUnit", g_variant_new ("(s)", SAMBA_UNIT),
                            G_VARIANT_TYPE ("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                            on_samba_unit_loaded, g_steal_pointer (&task));
}

static void
return_dbus_error (GTask  *task,
                   GError *error)
{
    g_dbus_error_strip_remote_error (error);
    g_task_return_error (task, error);
}

/**
 * nautilus_usershares_serve_async:
 *
 * Makes sure Samba serves the shares: a share is saved without smbd, and
 * nobody can open it until smbd runs. A path unit may start Samba when a share
 * appears, so this waits for it first, and asks systemd to start Samba only
 * when it did not come.
 */
void
nautilus_usershares_serve_async (GAsyncReadyCallback callback,
                                 gpointer            user_data)
{
    GTask *task = g_task_new (NULL, NULL, callback, user_data);

    g_task_set_task_data (task, g_new0 (ServeData, 1), (GDestroyNotify) serve_data_free);
    g_bus_get (G_BUS_TYPE_SYSTEM, NULL, on_system_bus, task);
}

gboolean
nautilus_usershares_serve_finish (GAsyncResult  *result,
                                  GError       **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

/**
 * nautilus_usershares_check_async:
 *
 * Says whether Samba runs, as nautilus_usershares_serve_finish() does,
 * without starting it.
 */
void
nautilus_usershares_check_async (GAsyncReadyCallback callback,
                                 gpointer            user_data)
{
    GTask *task = g_task_new (NULL, NULL, callback, user_data);
    ServeData *data = g_new0 (ServeData, 1);

    data->check_only = TRUE;
    g_task_set_task_data (task, data, (GDestroyNotify) serve_data_free);
    g_bus_get (G_BUS_TYPE_SYSTEM, NULL, on_system_bus, task);
}
