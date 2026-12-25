/*
 * Copyright (C) 2026 The Big Community contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Shows a large picture and the facts of the selected file, or of the open
 * folder when nothing is selected. It follows the slot only while mapped, so
 * a hidden panel costs nothing. */

#include "nautilus-details-panel.h"

#include <glib/gi18n.h>
#include <nautilus-extension.h>

#include "nautilus-enums.h"
#include "nautilus-file.h"
#include "nautilus-image.h"
#include "nautilus-module.h"
#include "nautilus-window-slot.h"

/* Reading a photo or a song waits until the selection rests on it. */
#define EXTENSIONS_DELAY_MS 200
/* A file still being written is read again once it rests. */
#define REFRESH_DELAY_MS 1000

struct _NautilusDetailsPanel
{
    AdwBin parent_instance;

    NautilusWindowSlot *window_slot;

    /* The file shown, NULL while several are selected. */
    NautilusFile *file;
    time_t file_mtime;
    guint contents_timeout_id;
    GList *extension_models;

    NautilusImage *thumbnail;
    GtkLabel *name_label;
    GtkWidget *facts_group;
    AdwActionRow *type_row;
    AdwActionRow *size_row;
    AdwActionRow *parent_row;
    AdwActionRow *modified_row;
    AdwActionRow *created_row;
    AdwActionRow *accessed_row;
    AdwActionRow *owner_row;
    AdwActionRow *permissions_row;
    GtkBox *extensions_box;
};

G_DEFINE_FINAL_TYPE (NautilusDetailsPanel, nautilus_details_panel, ADW_TYPE_BIN)

enum
{
    PROP_0,
    PROP_WINDOW_SLOT,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
set_row (AdwActionRow *row,
         const char   *value)
{
    adw_action_row_set_subtitle (row, value != NULL ? value : "");
    gtk_widget_set_visible (GTK_WIDGET (row), value != NULL && *value != '\0');
}

static void
set_row_from_attribute (AdwActionRow *row,
                        NautilusFile *file,
                        const char   *attribute)
{
    g_autofree char *value = nautilus_file_get_string_attribute (file, attribute);

    set_row (row, value);
}

static GtkWidget *
create_extension_row (NautilusPropertiesItem *item)
{
    GtkWidget *row = adw_action_row_new ();

    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
    adw_action_row_set_subtitle_selectable (ADW_ACTION_ROW (row), TRUE);
    gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
    gtk_list_box_row_set_selectable (GTK_LIST_BOX_ROW (row), FALSE);
    gtk_widget_add_css_class (row, "property");
    g_object_bind_property (item, "name", row, "title", G_BINDING_SYNC_CREATE);
    g_object_bind_property (item, "value", row, "subtitle", G_BINDING_SYNC_CREATE);

    return row;
}

static void
clear_extensions (NautilusDetailsPanel *self)
{
    GtkWidget *child;

    while ((child = gtk_widget_get_first_child (GTK_WIDGET (self->extensions_box))) != NULL)
    {
        gtk_box_remove (self->extensions_box, child);
    }

    g_clear_list (&self->extension_models, g_object_unref);
}

static void
load_extensions (gpointer user_data)
{
    NautilusDetailsPanel *self = user_data;
    g_autolist (GObject) providers =
        nautilus_module_get_extensions_for_type (NAUTILUS_TYPE_PROPERTIES_MODEL_PROVIDER);
    GList files = { .data = self->file };

    self->contents_timeout_id = 0;
    clear_extensions (self);

    for (GList *l = providers; l != NULL; l = l->next)
    {
        self->extension_models =
            g_list_concat (self->extension_models,
                           nautilus_properties_model_provider_get_models (l->data, &files));
    }

    for (GList *l = self->extension_models; l != NULL; l = l->next)
    {
        GtkWidget *group = adw_preferences_group_new ();

        g_object_bind_property (l->data, "title", group, "title", G_BINDING_SYNC_CREATE);
        adw_preferences_group_bind_model (ADW_PREFERENCES_GROUP (group),
                                          nautilus_properties_model_get_model (l->data),
                                          (GtkListBoxCreateWidgetFunc) create_extension_row,
                                          NULL, NULL);
        gtk_box_append (self->extensions_box, group);
    }
}

static void
load_contents (gpointer user_data)
{
    NautilusDetailsPanel *self = user_data;
    g_autoptr (GFile) location = nautilus_file_get_location (self->file);

    self->contents_timeout_id = 0;

    /* Set again, the same source would keep the old picture. */
    nautilus_image_set_source (self->thumbnail, NULL);

    if (nautilus_file_should_show_thumbnail (self->file))
    {
        nautilus_image_set_source (self->thumbnail, location);
    }

    /* The extensions read the file on the spot, which over a network would
     * hold the window. */
    if (!nautilus_file_is_directory (self->file) && g_file_is_native (location))
    {
        self->contents_timeout_id =
            g_timeout_add_once (EXTENSIONS_DELAY_MS, load_extensions, self);
    }
}

static const char *
get_access_text (NautilusFile *file)
{
    if (!nautilus_file_can_get_permissions (file))
    {
        return NULL;
    }

    if (!nautilus_file_can_read (file))
    {
        return _("None");
    }

    return nautilus_file_can_write (file) ? _("Read and Write") : _("Read-Only");
}

static void
update_facts (NautilusDetailsPanel *self)
{
    int scale = gtk_widget_get_scale_factor (GTK_WIDGET (self));
    g_autoptr (GdkPaintable) icon =
        nautilus_file_get_icon_paintable (self->file, nautilus_image_get_size (self->thumbnail),
                                          scale, NAUTILUS_FILE_ICON_FLAGS_NONE);

    nautilus_image_set_fallback (self->thumbnail, icon);
    gtk_label_set_text (self->name_label, nautilus_file_get_display_name (self->file));
    gtk_widget_set_visible (self->facts_group, TRUE);
    set_row_from_attribute (self->type_row, self->file, "detailed_type");
    set_row_from_attribute (self->size_row, self->file, "size");
    set_row_from_attribute (self->parent_row, self->file, "where");
    set_row_from_attribute (self->modified_row, self->file, "date_modified_full");
    set_row_from_attribute (self->created_row, self->file, "date_created_full");
    set_row_from_attribute (self->accessed_row, self->file, "date_accessed_full");
    set_row_from_attribute (self->owner_row, self->file, "owner");
    set_row (self->permissions_row, get_access_text (self->file));
}

static void
on_file_changed (NautilusDetailsPanel *self)
{
    if (nautilus_file_is_gone (self->file))
    {
        /* The selection or the location is about to change. */
        return;
    }

    update_facts (self);

    if (nautilus_file_get_mtime (self->file) != self->file_mtime)
    {
        self->file_mtime = nautilus_file_get_mtime (self->file);
        g_clear_handle_id (&self->contents_timeout_id, g_source_remove);
        self->contents_timeout_id =
            g_timeout_add_once (REFRESH_DELAY_MS, load_contents, self);
    }
}

static void
set_file (NautilusDetailsPanel *self,
          NautilusFile         *file)
{
    if (self->file == file)
    {
        return;
    }

    if (self->file != NULL)
    {
        g_signal_handlers_disconnect_by_func (self->file, on_file_changed, self);
        nautilus_file_monitor_remove (self->file, self);
        g_clear_handle_id (&self->contents_timeout_id, g_source_remove);
        clear_extensions (self);
        nautilus_image_set_source (self->thumbnail, NULL);
    }

    g_set_object (&self->file, file);

    if (file != NULL)
    {
        g_signal_connect_swapped (file, "changed", G_CALLBACK (on_file_changed), self);
        nautilus_file_monitor_add (file, self,
                                   NAUTILUS_ATTRIBUTE_INFO |
                                   NAUTILUS_ATTRIBUTE_DIRECTORY_ITEM_COUNT);
        self->file_mtime = nautilus_file_get_mtime (file);
        update_facts (self);
        load_contents (self);
    }
}

static void
show_several (NautilusDetailsPanel *self,
              GList                *files)
{
    guint count = g_list_length (files);
    g_autofree char *text = g_strdup_printf (ngettext ("%'d item selected",
                                                       "%'d items selected", count), count);
    g_autofree char *size = NULL;
    g_autoptr (GIcon) icon = g_themed_icon_new ("edit-copy");
    g_autoptr (GtkIconPaintable) paintable = NULL;
    guint64 total = 0;
    gboolean only_files = TRUE;

    set_file (self, NULL);

    for (GList *l = files; l != NULL && only_files; l = l->next)
    {
        only_files = !nautilus_file_is_directory (l->data);
        total += nautilus_file_get_size (l->data);
    }

    /* What is inside a folder is not counted, so a total would mislead. */
    if (only_files)
    {
        size = g_format_size (total);
    }

    paintable = gtk_icon_theme_lookup_by_gicon (gtk_icon_theme_get_for_display (gtk_widget_get_display (GTK_WIDGET (self))),
                                                icon,
                                                nautilus_image_get_size (self->thumbnail),
                                                gtk_widget_get_scale_factor (GTK_WIDGET (self)),
                                                gtk_widget_get_direction (GTK_WIDGET (self)),
                                                0);
    nautilus_image_set_fallback (self->thumbnail, GDK_PAINTABLE (paintable));
    gtk_label_set_text (self->name_label, text);
    gtk_widget_set_visible (self->facts_group, size != NULL);
    set_row (self->type_row, NULL);
    set_row (self->size_row, size);
    set_row (self->parent_row, NULL);
    set_row (self->modified_row, NULL);
    set_row (self->created_row, NULL);
    set_row (self->accessed_row, NULL);
    set_row (self->owner_row, NULL);
    set_row (self->permissions_row, NULL);
}

static void
update (NautilusDetailsPanel *self)
{
    GList *selection;
    GFile *location;

    if (self->window_slot == NULL || !gtk_widget_get_mapped (GTK_WIDGET (self)))
    {
        return;
    }

    selection = nautilus_window_slot_get_selection (self->window_slot);
    location = nautilus_window_slot_get_location (self->window_slot);

    /* A new tab has nothing to describe until its folder is known. */
    gtk_widget_set_visible (adw_bin_get_child (ADW_BIN (self)),
                            selection != NULL || location != NULL);

    if (selection != NULL && selection->next != NULL)
    {
        show_several (self, selection);
    }
    else if (selection != NULL)
    {
        set_file (self, selection->data);
    }
    else if (location != NULL)
    {
        g_autoptr (NautilusFile) folder = nautilus_file_get (location);

        set_file (self, folder);
    }
    else
    {
        set_file (self, NULL);
    }
}

static void
nautilus_details_panel_set_window_slot (NautilusDetailsPanel *self,
                                        NautilusWindowSlot   *window_slot)
{
    if (self->window_slot == window_slot)
    {
        return;
    }

    if (self->window_slot != NULL)
    {
        g_signal_handlers_disconnect_by_func (self->window_slot, update, self);
    }

    g_set_object (&self->window_slot, window_slot);

    if (window_slot != NULL)
    {
        g_signal_connect_swapped (window_slot, "notify::selection", G_CALLBACK (update), self);
        g_signal_connect_swapped (window_slot, "notify::location", G_CALLBACK (update), self);
        update (self);
    }
    else
    {
        set_file (self, NULL);
    }

    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_WINDOW_SLOT]);
}

static void
nautilus_details_panel_map (GtkWidget *widget)
{
    GTK_WIDGET_CLASS (nautilus_details_panel_parent_class)->map (widget);

    update (NAUTILUS_DETAILS_PANEL (widget));
}

static void
nautilus_details_panel_unmap (GtkWidget *widget)
{
    set_file (NAUTILUS_DETAILS_PANEL (widget), NULL);

    GTK_WIDGET_CLASS (nautilus_details_panel_parent_class)->unmap (widget);
}

static void
nautilus_details_panel_get_property (GObject    *object,
                                     guint       prop_id,
                                     GValue     *value,
                                     GParamSpec *pspec)
{
    NautilusDetailsPanel *self = NAUTILUS_DETAILS_PANEL (object);

    switch (prop_id)
    {
        case PROP_WINDOW_SLOT:
        {
            g_value_set_object (value, self->window_slot);
        }
        break;

        default:
        {
            G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
        }
    }
}

static void
nautilus_details_panel_set_property (GObject      *object,
                                     guint         prop_id,
                                     const GValue *value,
                                     GParamSpec   *pspec)
{
    NautilusDetailsPanel *self = NAUTILUS_DETAILS_PANEL (object);

    switch (prop_id)
    {
        case PROP_WINDOW_SLOT:
        {
            nautilus_details_panel_set_window_slot (self, g_value_get_object (value));
        }
        break;

        default:
        {
            G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
        }
    }
}

static void
nautilus_details_panel_dispose (GObject *object)
{
    NautilusDetailsPanel *self = NAUTILUS_DETAILS_PANEL (object);

    nautilus_details_panel_set_window_slot (self, NULL);
    gtk_widget_dispose_template (GTK_WIDGET (self), NAUTILUS_TYPE_DETAILS_PANEL);

    G_OBJECT_CLASS (nautilus_details_panel_parent_class)->dispose (object);
}

static void
nautilus_details_panel_class_init (NautilusDetailsPanelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

    object_class->dispose = nautilus_details_panel_dispose;
    object_class->get_property = nautilus_details_panel_get_property;
    object_class->set_property = nautilus_details_panel_set_property;

    widget_class->map = nautilus_details_panel_map;
    widget_class->unmap = nautilus_details_panel_unmap;

    properties[PROP_WINDOW_SLOT] =
        g_param_spec_object ("window-slot", NULL, NULL,
                             NAUTILUS_TYPE_WINDOW_SLOT,
                             G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
    g_object_class_install_properties (object_class, N_PROPS, properties);

    g_type_ensure (NAUTILUS_TYPE_IMAGE);
    gtk_widget_class_set_template_from_resource (widget_class,
                                                 "/org/gnome/nautilus/ui/nautilus-details-panel.ui");
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, thumbnail);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, name_label);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, facts_group);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, type_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, size_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, parent_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, modified_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, created_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, accessed_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, owner_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, permissions_row);
    gtk_widget_class_bind_template_child (widget_class, NautilusDetailsPanel, extensions_box);
}

static void
nautilus_details_panel_init (NautilusDetailsPanel *self)
{
    gtk_widget_init_template (GTK_WIDGET (self));
}
