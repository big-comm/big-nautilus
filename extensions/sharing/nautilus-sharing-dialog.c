/* nautilus-sharing-dialog.c: Sharing a folder on the network
 *
 * Copyright (C) 2026 BigCommunity
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nautilus-sharing-dialog.h"

#include "nautilus-usershares.h"

#include <adwaita.h>
#include <glib/gi18n-lib.h>
#include <string.h>
#include <sys/stat.h>

/* Whether this account has a Samba password, which opens a share that is not
 * public; UNKNOWN when the helper could not say, NO_HELPER when it is not
 * installed and no password can be set. */
typedef enum
{
    PASSWORD_ASKING,
    PASSWORD_SET,
    PASSWORD_UNSET,
    PASSWORD_UNKNOWN,
    PASSWORD_NO_HELPER,
} PasswordState;

typedef struct
{
    AdwDialog *dialog;
    char *path;
    /* What the folder's permissions let others do, read once. */
    mode_t mode;
    /* The outermost folder above it that others cannot enter, if any. */
    char *enclosed;

    /* The folder's share as Samba has it; NULL while it is not shared. */
    NautilusUsershare *saved;
    /* The share being applied; NULL when the folder is being unshared. */
    NautilusUsershare *wanted;
    gboolean applying;
    /* Samba did not start for the saved share: Apply tries again. */
    gboolean unserved;

    AdwPreferencesGroup *group;
    GtkWidget *reading;
    AdwSwitchRow *shared;
    AdwEntryRow *name;
    GtkWidget *refusal_row;
    GtkLabel *refusal;
    AdwSwitchRow *writable;
    AdwSwitchRow *guests;
    PasswordState password_state;
    /* The entry was opened to replace a password already set. */
    gboolean changing_password;
    AdwActionRow *password_about;
    AdwActionRow *password_set;
    AdwEntryRow *password;
    GtkWidget *password_refusal_row;
    GtkLabel *password_refusal;
    AdwActionRow *warning;
    GtkButton *apply;
    GtkLabel *status;
    AdwPreferencesGroup *addresses;
    AdwActionRow *address;
    AdwActionRow *windows_address;
    GtkButton *address_copy;
    GtkButton *windows_address_copy;

    gboolean filled;
    gulong list_changed_id;
} ShareDialog;

static void
share_dialog_free (ShareDialog *self)
{
    g_signal_handler_disconnect (nautilus_usershares_get_default (), self->list_changed_id);
    g_free (self->path);
    g_free (self->enclosed);
    g_clear_pointer (&self->saved, nautilus_usershare_free);
    g_clear_pointer (&self->wanted, nautilus_usershare_free);
    g_free (self);
}

static ShareDialog *
share_dialog_of (AdwDialog *dialog)
{
    return g_object_get_data (G_OBJECT (dialog), "share-dialog");
}

/* What the folder's own permissions, and a closed folder above it, let others
 * do, against what the share promises; NULL when they agree. Samba serves a
 * guest as an account with no rights of its own, so the bits for others
 * decide, and listing a folder takes both read and enter. */
static char *
folder_warning (ShareDialog *self,
                gboolean     writable)
{
    if (self->enclosed != NULL)
    {
        /* Translators: %s is a folder's path. */
        return g_strdup_printf (_("%s lets only you in, so nobody on the network can reach this folder. Allow others to enter it in that folder's Properties."),
                                self->enclosed);
    }
    if ((self->mode & S_IROTH) == 0 || (self->mode & S_IXOTH) == 0)
    {
        return g_strdup (_("The folder's own permissions let only you open it, so nobody on the network will be able to. Allow others to read it in the folder's Properties, under Permissions."));
    }
    if (writable && (self->mode & S_IWOTH) == 0)
    {
        return g_strdup (_("The folder's own permissions allow others to read only: files will open over the network and refuse to save."));
    }

    return NULL;
}

static void
read_folder_access (ShareDialog *self)
{
    struct stat info;
    g_autofree char *above = g_path_get_dirname (self->path);

    if (stat (self->path, &info) == 0)
    {
        self->mode = info.st_mode;
    }

    for (;;)
    {
        char *next;

        if (stat (above, &info) == 0 && (info.st_mode & S_IXOTH) == 0)
        {
            g_free (self->enclosed);
            self->enclosed = g_filename_display_name (above);
        }
        if (g_str_equal (above, "/"))
        {
            break;
        }
        next = g_path_get_dirname (above);
        g_free (above);
        above = next;
    }
}

static void
show_addresses (ShareDialog *self)
{
    g_autofree char *escaped = NULL;
    g_autofree char *address = NULL;
    g_autofree char *windows_address = NULL;
    const char *host = g_get_host_name ();

    gtk_widget_set_visible (GTK_WIDGET (self->addresses), self->saved != NULL);
    if (self->saved == NULL)
    {
        return;
    }

    escaped = g_uri_escape_string (self->saved->name, NULL, FALSE);
    address = g_strdup_printf ("smb://%s/%s", host, escaped);
    windows_address = g_strdup_printf ("\\\\%s\\%s", host, self->saved->name);
    adw_action_row_set_subtitle (self->address, address);
    adw_action_row_set_subtitle (self->windows_address, windows_address);
    gtk_button_set_icon_name (self->address_copy, "edit-copy-symbolic");
    gtk_button_set_icon_name (self->windows_address_copy, "edit-copy-symbolic");
}

/* The dialog keeps the height it opened with until it is asked again, and
 * rows come and go as the folder is shared. */
static void
fit_content (ShareDialog *self)
{
    adw_dialog_set_content_height (self->dialog, -1);
}

static void
refresh (ShareDialog *self)
{
    gboolean on = adw_switch_row_get_active (self->shared);
    gboolean writable = adw_switch_row_get_active (self->writable);
    gboolean guests = adw_switch_row_get_active (self->guests);
    g_autofree char *name = g_strstrip (g_strdup (gtk_editable_get_text (GTK_EDITABLE (self->name))));
    const char *password = gtk_editable_get_text (GTK_EDITABLE (self->password));
    /* A share that is not public opens with this account's Samba password.
     * Until the helper answers, neither the password nor its field shows. */
    gboolean needs_password = on && !guests;
    gboolean asking = needs_password && self->password_state == PASSWORD_ASKING;
    gboolean no_helper = needs_password && self->password_state == PASSWORD_NO_HELPER;
    gboolean entering_password = needs_password && !asking && !no_helper &&
                                 (self->password_state != PASSWORD_SET || self->changing_password);
    const char *problem = NULL;
    const char *password_problem = NULL;
    g_autofree char *caution = NULL;
    gboolean changed;

    gtk_widget_set_visible (GTK_WIDGET (self->name), on);
    gtk_widget_set_visible (GTK_WIDGET (self->writable), on);
    gtk_widget_set_visible (GTK_WIDGET (self->guests), on);

    gtk_widget_set_visible (GTK_WIDGET (self->password_about), needs_password);
    gtk_widget_set_visible (GTK_WIDGET (self->password_set),
                            needs_password && self->password_state == PASSWORD_SET &&
                            !self->changing_password);
    gtk_widget_set_visible (GTK_WIDGET (self->password), entering_password);
    if (entering_password && !self->applying)
    {
        /* The helper takes one line of 1 to 254 bytes, and would keep only
         * the first line of more. */
        if (strlen (password) > 254)
        {
            password_problem = _("The password is too long");
        }
        else if (strpbrk (password, "\r\n") != NULL)
        {
            password_problem = _("A password cannot have line breaks");
        }
        /* When the helper said there is none; when it could not say, a
         * password typed is tried and none is not held back. */
        else if (password[0] == '\0' && self->password_state == PASSWORD_UNSET)
        {
            password_problem = _("Choose a password, or nobody will be able to open this folder.");
        }
    }
    /* Without the helper, a share that is not public would open for nobody. */
    if (no_helper && !self->applying)
    {
        password_problem = _("This computer cannot set a password for shared folders. Update biglinux-improve-compatibility.");
    }
    gtk_label_set_text (self->password_refusal, password_problem != NULL ? password_problem : "");
    gtk_widget_set_visible (self->password_refusal_row, password_problem != NULL);

    /* While a rename is applied the new name is briefly the folder's and
     * another share's at once. */
    if (on && !self->applying)
    {
        if (name[0] == '\0')
        {
            problem = _("A shared folder needs a name");
        }
        /* Samba's INVALID_SHARENAME_CHARS, which net refuses in English, and
         * the brackets that would end the name in the share list. */
        else if (strpbrk (name, "%<>*?|/\\+=;:\",[]") != NULL)
        {
            problem = _("That name cannot be used on a network. Letters, numbers and spaces work.");
        }
        else if (nautilus_usershares_name_taken (nautilus_usershares_get_default (), name,
                                                 self->saved != NULL ? self->saved->name : NULL))
        {
            problem = _("Something is already shared under that name");
        }
    }
    gtk_label_set_text (self->refusal, problem != NULL ? problem : "");
    gtk_widget_set_visible (self->refusal_row, problem != NULL);
    if (problem != NULL)
    {
        gtk_widget_add_css_class (GTK_WIDGET (self->name), "error");
    }
    else
    {
        gtk_widget_remove_css_class (GTK_WIDGET (self->name), "error");
    }

    /* Only guests meet the folder's permissions for others: an account opens
     * it with that account's own. */
    caution = on && guests ? folder_warning (self, writable) : NULL;
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->warning), caution != NULL ? caution : "");
    gtk_widget_set_visible (GTK_WIDGET (self->warning), caution != NULL);

    if (self->saved == NULL)
    {
        changed = on;
    }
    else
    {
        changed = !on ||
                  !g_str_equal (self->saved->name, name) ||
                  self->saved->writable != writable ||
                  self->saved->guests != guests ||
                  self->unserved;
    }
    changed = changed || (entering_password && password[0] != '\0');
    gtk_widget_set_sensitive (GTK_WIDGET (self->apply),
                              !self->applying && !asking && changed && problem == NULL &&
                              password_problem == NULL);
    fit_content (self);
}

/* The outcome of Apply, in the error style when it failed, so a refusal does
 * not read as the success line that shares its place. */
static void
show_outcome (ShareDialog *self,
              const char  *message,
              gboolean     failed)
{
    gtk_label_set_text (self->status, message);
    gtk_widget_set_visible (GTK_WIDGET (self->status), TRUE);
    gtk_widget_remove_css_class (GTK_WIDGET (self->status), failed ? "dimmed" : "error");
    gtk_widget_add_css_class (GTK_WIDGET (self->status), failed ? "error" : "dimmed");
    gtk_accessible_announce (GTK_ACCESSIBLE (self->status), message,
                             GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
    fit_content (self);
}

static void
show_samba_off (ShareDialog  *self,
                const GError *error)
{
    /* Translators: %s is why Samba is not running, in Samba's or systemd's words. */
    g_autofree char *message = g_strdup_printf (_("This folder is shared, but file sharing is off: %s"),
                                                error->message);

    show_outcome (self, message, TRUE);
}

static void
on_served (GObject      *source_object,
           GAsyncResult *result,
           gpointer      user_data)
{
    g_autoptr (AdwDialog) dialog = user_data;
    ShareDialog *self = share_dialog_of (dialog);
    g_autoptr (GError) error = NULL;

    self->applying = FALSE;
    self->unserved = !nautilus_usershares_serve_finish (result, &error);
    refresh (self);
    if (self->unserved)
    {
        show_samba_off (self, error);
    }
    else
    {
        show_outcome (self, _("This folder is shared on the network."), FALSE);
    }
}

/* What the dialog found when it opened, unless an Apply has overtaken it. */
static void
on_checked (GObject      *source_object,
            GAsyncResult *result,
            gpointer      user_data)
{
    g_autoptr (AdwDialog) dialog = user_data;
    ShareDialog *self = share_dialog_of (dialog);
    g_autoptr (GError) error = NULL;

    if (nautilus_usershares_serve_finish (result, &error) || self->applying || self->saved == NULL)
    {
        return;
    }

    self->unserved = TRUE;
    refresh (self);
    show_samba_off (self, error);
}

static void
on_applied (GObject      *source_object,
            GAsyncResult *result,
            gpointer      user_data)
{
    g_autoptr (AdwDialog) dialog = user_data;
    ShareDialog *self = share_dialog_of (dialog);
    g_autoptr (GError) error = NULL;
    g_autoptr (NautilusUsershare) wanted = g_steal_pointer (&self->wanted);
    gboolean shared = wanted != NULL;

    if (!nautilus_usershares_apply_finish (result, &error))
    {
        /* Translators: %s is Samba's own explanation, in English. */
        g_autofree char *message = g_strdup_printf (_("Samba refused: %s"), error->message);

        self->applying = FALSE;
        show_outcome (self, message, TRUE);
        refresh (self);
        return;
    }

    g_clear_pointer (&self->saved, nautilus_usershare_free);
    self->saved = g_steal_pointer (&wanted);
    self->unserved = FALSE;
    /* A saved share keeps Apply off until Samba serves it, or does not. */
    self->applying = shared;
    show_addresses (self);
    refresh (self);

    if (shared)
    {
        show_outcome (self, _("Starting file sharing…"), FALSE);
        nautilus_usershares_serve_async (on_served, g_object_ref (dialog));
    }
    else
    {
        show_outcome (self, _("This folder is no longer shared."), FALSE);
    }
}

static void
apply_share (ShareDialog *self)
{
    nautilus_usershares_apply_async (self->saved != NULL ? self->saved->name : NULL,
                                     self->wanted, on_applied, g_object_ref (self->dialog));
}

static void
on_password_set (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
    g_autoptr (AdwDialog) dialog = user_data;
    ShareDialog *self = share_dialog_of (dialog);
    g_autoptr (GError) error = NULL;

    if (!nautilus_usershares_set_password_finish (result, &error))
    {
        g_autofree char *message = NULL;

        if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
        {
            message = g_strdup (_("The password was not set: the administrator's password was not given."));
        }
        else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        {
            message = g_strdup (_("This computer cannot set a password for shared folders. Update biglinux-improve-compatibility."));
        }
        else
        {
            /* Translators: %s is why, in the words of pkexec or of Samba's tools. */
            message = g_strdup_printf (_("The password was not set: %s"), error->message);
        }

        g_clear_pointer (&self->wanted, nautilus_usershare_free);
        self->applying = FALSE;
        show_outcome (self, message, TRUE);
        refresh (self);
        return;
    }

    self->password_state = PASSWORD_SET;
    self->changing_password = FALSE;
    gtk_editable_set_text (GTK_EDITABLE (self->password), "");

    /* Only the password changed: the share and Samba are as they were. */
    if (self->saved != NULL && self->wanted != NULL && !self->unserved &&
        g_str_equal (self->saved->name, self->wanted->name) &&
        self->saved->writable == self->wanted->writable &&
        self->saved->guests == self->wanted->guests)
    {
        g_clear_pointer (&self->wanted, nautilus_usershare_free);
        self->applying = FALSE;
        refresh (self);
        show_outcome (self, _("Password set"), FALSE);
        return;
    }
    apply_share (self);
}

static void
on_apply_clicked (ShareDialog *self)
{
    const char *password = gtk_editable_get_text (GTK_EDITABLE (self->password));
    gboolean set_password = gtk_widget_get_visible (GTK_WIDGET (self->password)) &&
                            password[0] != '\0';

    if (adw_switch_row_get_active (self->shared))
    {
        self->wanted = g_new0 (NautilusUsershare, 1);
        self->wanted->name = g_strstrip (g_strdup (gtk_editable_get_text (GTK_EDITABLE (self->name))));
        self->wanted->path = g_strdup (self->path);
        self->wanted->comment = g_strdup (self->saved != NULL ? self->saved->comment : "");
        self->wanted->writable = adw_switch_row_get_active (self->writable);
        self->wanted->guests = adw_switch_row_get_active (self->guests);
    }

    self->applying = TRUE;
    show_outcome (self, _("Asking Samba…"), FALSE);
    refresh (self);
    if (set_password)
    {
        nautilus_usershares_set_password_async (password, on_password_set,
                                                g_object_ref (self->dialog));
    }
    else
    {
        apply_share (self);
    }
}

static void
on_change_password_clicked (ShareDialog *self)
{
    self->changing_password = TRUE;
    refresh (self);
    gtk_widget_grab_focus (GTK_WIDGET (self->password));
}

static void
on_password_status (GObject      *source_object,
                    GAsyncResult *result,
                    gpointer      user_data)
{
    g_autoptr (AdwDialog) dialog = user_data;
    ShareDialog *self = share_dialog_of (dialog);
    gboolean set = FALSE;
    g_autoptr (GError) error = NULL;

    if (nautilus_usershares_password_status_finish (result, &set, &error))
    {
        self->password_state = set ? PASSWORD_SET : PASSWORD_UNSET;
    }
    else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    {
        self->password_state = PASSWORD_NO_HELPER;
    }
    else
    {
        self->password_state = PASSWORD_UNKNOWN;
    }
    refresh (self);
}

/* A line of text the group shows between its rows, @role telling how a
 * screen reader takes it. */
static GtkWidget *
label_row (GtkLabel          **label,
           GtkAccessibleRole   role,
           const char         *css_class)
{
    GtkWidget *row = gtk_list_box_row_new ();
    GtkWidget *text = g_object_new (GTK_TYPE_LABEL,
                                    "accessible-role", role,
                                    "wrap", TRUE,
                                    "xalign", 0.0,
                                    "margin-start", 12,
                                    "margin-end", 12,
                                    "margin-top", 6,
                                    "margin-bottom", 6,
                                    NULL);

    gtk_widget_add_css_class (text, css_class);
    gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
    gtk_list_box_row_set_selectable (GTK_LIST_BOX_ROW (row), FALSE);
    gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), text);
    *label = GTK_LABEL (text);

    return row;
}

static void
on_copy_clicked (GtkButton    *button,
                 AdwActionRow *row)
{
    gdk_clipboard_set_text (gtk_widget_get_clipboard (GTK_WIDGET (button)),
                            adw_action_row_get_subtitle (row));
    gtk_button_set_icon_name (button, "object-select-symbolic");
}

static AdwActionRow *
address_row (AdwPreferencesGroup  *group,
             const char           *title,
             GtkButton           **copy_button)
{
    AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
    GtkWidget *copy = gtk_button_new_from_icon_name ("edit-copy-symbolic");

    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
    adw_action_row_set_subtitle_selectable (row, TRUE);
    gtk_widget_set_tooltip_text (copy, _("Copy Address"));
    gtk_widget_set_valign (copy, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class (copy, "flat");
    g_signal_connect (copy, "clicked", G_CALLBACK (on_copy_clicked), row);
    adw_action_row_add_suffix (row, copy);
    adw_preferences_group_add (group, GTK_WIDGET (row));
    *copy_button = GTK_BUTTON (copy);

    return row;
}

static void
show_unavailable (ShareDialog  *self,
                  const GError *error)
{
    GtkWidget *row = adw_action_row_new ();
    const char *reason = error->message;

    if (g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_ACCES))
    {
        reason = _("Your account needs to be in the sambashare group. Log in again after adding it.");
    }
    else if (g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
    {
        reason = _("Samba is not set up to share folders. Install manjaro-settings-samba.");
    }

    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row),
                                   _("Sharing is not available on this computer"));
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
    adw_action_row_set_subtitle (ADW_ACTION_ROW (row), reason);
    adw_action_row_set_subtitle_selectable (ADW_ACTION_ROW (row), TRUE);
    adw_action_row_add_prefix (ADW_ACTION_ROW (row),
                               gtk_image_new_from_icon_name ("dialog-warning-symbolic"));
    adw_preferences_group_add (self->group, row);
}

static void
fill (ShareDialog *self)
{
    NautilusUsershares *shares = nautilus_usershares_get_default ();
    const GError *error = nautilus_usershares_get_error (shares);
    const NautilusUsershare *existing;
    g_autofree char *folder_name = NULL;
    g_autofree char *about = NULL;
    GtkWidget *change;

    self->filled = TRUE;
    adw_preferences_group_remove (self->group, self->reading);
    if (error != NULL)
    {
        show_unavailable (self, error);
        return;
    }

    existing = nautilus_usershares_find_path (shares, self->path);
    self->saved = existing != NULL ? nautilus_usershare_copy (existing) : NULL;
    folder_name = g_filename_display_basename (self->path);
    read_folder_access (self);

    self->shared = ADW_SWITCH_ROW (adw_switch_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->shared), _("Share This Folder"));
    adw_switch_row_set_active (self->shared, self->saved != NULL);

    self->name = ADW_ENTRY_ROW (adw_entry_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->name), _("Name on the Network"));
    gtk_editable_set_text (GTK_EDITABLE (self->name),
                           self->saved != NULL ? self->saved->name : folder_name);

    self->refusal_row = label_row (&self->refusal, GTK_ACCESSIBLE_ROLE_ALERT, "error");

    self->writable = ADW_SWITCH_ROW (adw_switch_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->writable),
                                   _("Allow Others to Change Files"));
    adw_switch_row_set_active (self->writable, self->saved != NULL && self->saved->writable);

    self->guests = ADW_SWITCH_ROW (adw_switch_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->guests),
                                   _("Public Access on the Network"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->guests),
                                 _("Anyone connected to the same network can open it, without a password"));
    adw_switch_row_set_active (self->guests, self->saved != NULL && self->saved->guests);

    self->password_about = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->password_about),
                                   _("Password to Open from the Network"));
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (self->password_about), FALSE);
    /* Translators: %s is the account's user name. */
    about = g_strdup_printf (_("People open this folder with the user name %s and this password."),
                             g_get_user_name ());
    adw_action_row_set_subtitle (self->password_about, about);

    self->password_set = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->password_set), _("Password set"));
    change = gtk_button_new_with_label (_("Change…"));
    gtk_widget_set_valign (change, GTK_ALIGN_CENTER);
    adw_action_row_add_suffix (self->password_set, change);

    self->password = ADW_ENTRY_ROW (adw_password_entry_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->password), _("Password"));
    self->password_refusal_row = label_row (&self->password_refusal, GTK_ACCESSIBLE_ROLE_ALERT,
                                            "error");

    /* Plain text: the warning names a folder, and a path is not markup. */
    self->warning = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (self->warning), FALSE);
    gtk_widget_add_css_class (GTK_WIDGET (self->warning), "warning");
    adw_action_row_add_prefix (self->warning,
                               gtk_image_new_from_icon_name ("dialog-warning-symbolic"));

    self->status = g_object_new (GTK_TYPE_LABEL,
                                 "accessible-role", GTK_ACCESSIBLE_ROLE_STATUS,
                                 "wrap", TRUE,
                                 "xalign", 0.0,
                                 "selectable", TRUE,
                                 "visible", FALSE,
                                 "margin-top", 12,
                                 NULL);

    self->apply = GTK_BUTTON (gtk_button_new_with_label (_("Apply")));
    gtk_widget_add_css_class (GTK_WIDGET (self->apply), "suggested-action");
    gtk_widget_add_css_class (GTK_WIDGET (self->apply), "pill");
    gtk_widget_set_halign (GTK_WIDGET (self->apply), GTK_ALIGN_END);
    gtk_widget_set_margin_top (GTK_WIDGET (self->apply), 12);

    adw_preferences_group_add (self->group, GTK_WIDGET (self->shared));
    adw_preferences_group_add (self->group, GTK_WIDGET (self->name));
    adw_preferences_group_add (self->group, self->refusal_row);
    adw_preferences_group_add (self->group, GTK_WIDGET (self->writable));
    adw_preferences_group_add (self->group, GTK_WIDGET (self->guests));
    adw_preferences_group_add (self->group, GTK_WIDGET (self->password_about));
    adw_preferences_group_add (self->group, GTK_WIDGET (self->password_set));
    adw_preferences_group_add (self->group, GTK_WIDGET (self->password));
    adw_preferences_group_add (self->group, self->password_refusal_row);
    adw_preferences_group_add (self->group, GTK_WIDGET (self->warning));
    adw_preferences_group_add (self->group, GTK_WIDGET (self->status));
    adw_preferences_group_add (self->group, GTK_WIDGET (self->apply));

    g_signal_connect_swapped (self->shared, "notify::active", G_CALLBACK (refresh), self);
    g_signal_connect_swapped (self->writable, "notify::active", G_CALLBACK (refresh), self);
    g_signal_connect_swapped (self->guests, "notify::active", G_CALLBACK (refresh), self);
    g_signal_connect_swapped (self->name, "changed", G_CALLBACK (refresh), self);
    g_signal_connect_swapped (self->password, "changed", G_CALLBACK (refresh), self);
    g_signal_connect_swapped (change, "clicked",
                              G_CALLBACK (on_change_password_clicked), self);
    g_signal_connect_swapped (self->apply, "clicked", G_CALLBACK (on_apply_clicked), self);

    show_addresses (self);
    refresh (self);
    /* Focus on the outcome line, a selectable label, would select all its text. */
    adw_dialog_set_focus (self->dialog, GTK_WIDGET (self->shared));

    /* A shared folder nobody can open while Samba is off says so, and Apply
     * starts it. */
    if (self->saved != NULL)
    {
        nautilus_usershares_check_async (on_checked, g_object_ref (self->dialog));
    }
    nautilus_usershares_password_status_async (on_password_status, g_object_ref (self->dialog));
}

/* The list read again may free a name this dialog just stopped sharing. */
static void
on_share_list_changed (NautilusUsershares *shares,
                       GPtrArray          *changed,
                       ShareDialog        *self)
{
    if (!self->filled)
    {
        fill (self);
    }
    else if (self->shared != NULL)
    {
        refresh (self);
    }
}

void
nautilus_sharing_dialog_present (const char *path,
                                 GtkWidget  *parent)
{
    NautilusUsershares *shares = nautilus_usershares_get_default ();
    ShareDialog *self = g_new0 (ShareDialog, 1);
    GtkWidget *toolbar = adw_toolbar_view_new ();
    GtkWidget *page = adw_preferences_page_new ();

    self->path = g_strdup (path);
    self->dialog = ADW_DIALOG (adw_dialog_new ());
    g_object_set_data_full (G_OBJECT (self->dialog), "share-dialog", self,
                            (GDestroyNotify) share_dialog_free);
    adw_dialog_set_title (self->dialog, _("Share on the Network"));
    adw_dialog_set_content_width (self->dialog, 480);

    self->group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_description (self->group,
                                           _("People on the same network can open this folder from their file manager."));
    self->reading = adw_action_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->reading), _("Asking Samba…"));
    adw_preferences_group_add (self->group, self->reading);
    adw_preferences_page_add (ADW_PREFERENCES_PAGE (page), self->group);

    self->addresses = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (self->addresses, _("Address on the Network"));
    adw_preferences_group_set_description (self->addresses,
                                           _("Type it in another computer's file manager."));
    self->address = address_row (self->addresses, _("Address"), &self->address_copy);
    self->windows_address = address_row (self->addresses, _("Address for Windows"),
                                         &self->windows_address_copy);
    gtk_widget_set_visible (GTK_WIDGET (self->addresses), FALSE);
    adw_preferences_page_add (ADW_PREFERENCES_PAGE (page), self->addresses);

    adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), adw_header_bar_new ());
    adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), page);
    adw_dialog_set_child (self->dialog, toolbar);

    self->list_changed_id = g_signal_connect (shares, "changed",
                                              G_CALLBACK (on_share_list_changed), self);
    /* Otherwise the first read is on its way, or one that failed is tried
     * again, and the dialog fills in when it ends. */
    if (nautilus_usershares_is_loaded (shares) && nautilus_usershares_get_error (shares) == NULL)
    {
        fill (self);
    }
    else if (nautilus_usershares_is_loaded (shares))
    {
        nautilus_usershares_reload (shares);
    }

    adw_dialog_present (self->dialog, parent);
}
