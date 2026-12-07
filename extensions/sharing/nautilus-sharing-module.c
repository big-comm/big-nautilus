/* nautilus-sharing-module.c: Sharing folders on the network through Samba
 *
 * Copyright (C) 2026 BigCommunity
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nautilus-sharing-dialog.h"
#include "nautilus-usershares.h"

#include <glib/gi18n-lib.h>
#include <gtk/gtk.h>
#include <nautilus-extension.h>

#define NAUTILUS_TYPE_SHARING_PROVIDER (nautilus_sharing_provider_get_type ())

G_DECLARE_FINAL_TYPE (NautilusSharingProvider, nautilus_sharing_provider,
                      NAUTILUS, SHARING_PROVIDER,
                      GObject)

struct _NautilusSharingProvider
{
    GObject parent_instance;
};

static void menu_provider_iface_init (NautilusMenuProviderInterface *iface);
static void info_provider_iface_init (NautilusInfoProviderInterface *iface);

G_DEFINE_DYNAMIC_TYPE_EXTENDED (NautilusSharingProvider,
                                nautilus_sharing_provider,
                                G_TYPE_OBJECT,
                                G_TYPE_FLAG_FINAL,
                                G_IMPLEMENT_INTERFACE_DYNAMIC (NAUTILUS_TYPE_MENU_PROVIDER,
                                                               menu_provider_iface_init)
                                G_IMPLEMENT_INTERFACE_DYNAMIC (NAUTILUS_TYPE_INFO_PROVIDER,
                                                               info_provider_iface_init))

/* The local path of @file when it is a folder Samba can share. */
static char *
shareable_path (NautilusFileInfo *file)
{
    g_autoptr (GFile) location = NULL;

    if (!nautilus_file_info_is_directory (file))
    {
        return NULL;
    }

    location = nautilus_file_info_get_location (file);
    if (!g_file_has_uri_scheme (location, "file"))
    {
        return NULL;
    }

    return g_file_get_path (location);
}

static void
on_share_activated (NautilusMenuItem *item,
                    const char       *path)
{
    GtkApplication *application = GTK_APPLICATION (g_application_get_default ());

    nautilus_sharing_dialog_present (path,
                                   GTK_WIDGET (gtk_application_get_active_window (application)));
}

static GList *
get_file_items (NautilusMenuProvider *provider,
                GList                *files)
{
    g_autofree char *path = NULL;
    NautilusMenuItem *item;

    if (files == NULL || files->next != NULL || !nautilus_usershares_samba_installed ())
    {
        return NULL;
    }

    path = shareable_path (NAUTILUS_FILE_INFO (files->data));
    if (path == NULL)
    {
        return NULL;
    }

    item = nautilus_menu_item_new ("NautilusSharing::share", _("Share on the Network…"),
                                   NULL, NULL);
    g_signal_connect_data (item, "activate", G_CALLBACK (on_share_activated),
                           g_steal_pointer (&path), (GClosureNotify) g_free, 0);

    return g_list_prepend (NULL, item);
}

static void
menu_provider_iface_init (NautilusMenuProviderInterface *iface)
{
    iface->get_file_items = get_file_items;
}

static NautilusOperationResult
update_file_info (NautilusInfoProvider     *provider,
                  NautilusFileInfo         *file,
                  GClosure                 *update_complete,
                  NautilusOperationHandle **handle)
{
    NautilusUsershares *shares = nautilus_usershares_get_default ();
    g_autofree char *path = NULL;

    if (nautilus_usershares_is_empty (shares))
    {
        return NAUTILUS_OPERATION_COMPLETE;
    }

    path = shareable_path (file);
    if (path != NULL && nautilus_usershares_find_path (shares, path) != NULL)
    {
        nautilus_file_info_add_emblem (file, "shared");
    }

    return NAUTILUS_OPERATION_COMPLETE;
}

static void
info_provider_iface_init (NautilusInfoProviderInterface *iface)
{
    iface->update_file_info = update_file_info;
}

/* Folders shown with or without the shared emblem are asked again. */
static void
on_shares_changed (NautilusUsershares *shares,
                   GPtrArray          *paths)
{
    for (guint i = 0; i < paths->len; i++)
    {
        g_autoptr (GFile) location = g_file_new_for_path (g_ptr_array_index (paths, i));
        g_autoptr (NautilusFileInfo) file = nautilus_file_info_lookup (location);

        if (file != NULL)
        {
            nautilus_file_info_invalidate_extension_info (file);
        }
    }
}

static void
nautilus_sharing_provider_init (NautilusSharingProvider *self)
{
}

static void
nautilus_sharing_provider_class_init (NautilusSharingProviderClass *klass)
{
}

static void
nautilus_sharing_provider_class_finalize (NautilusSharingProviderClass *klass)
{
}

void
nautilus_module_initialize (GTypeModule *module)
{
    bindtextdomain (GETTEXT_PACKAGE, LOCALEDIR);
    bind_textdomain_codeset (GETTEXT_PACKAGE, "UTF-8");

    nautilus_sharing_provider_register_type (module);
    g_signal_connect (nautilus_usershares_get_default (), "changed",
                      G_CALLBACK (on_shares_changed), NULL);
}

void
nautilus_module_shutdown (void)
{
}

void
nautilus_module_list_types (const GType **types,
                            int          *num_types)
{
    static GType type_list[1] = { 0 };

    type_list[0] = NAUTILUS_TYPE_SHARING_PROVIDER;
    *types = type_list;
    *num_types = G_N_ELEMENTS (type_list);
}
