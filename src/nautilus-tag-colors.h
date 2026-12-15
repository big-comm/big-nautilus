/* nautilus-tag-colors.h: Color tags for files and folders
 *
 * Copyright (C) 2026 BigCommunity
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib-object.h>
#include <glib/gi18n.h>
#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Fork-local translation domain, mirroring the embedded terminal. Keeping
 * these strings out of the upstream catalog means an upstream merge, which
 * brings GNOME's own .po files, cannot wipe them. */
#define GETTEXT_PACKAGE_TAGS "nautilus-tags"
#define _TAG(s) dgettext (GETTEXT_PACKAGE_TAGS, (s))

/**
 * NautilusTagColor:
 *
 * Fixed palette. Colors are named rather than free-form so that they can map
 * onto libadwaita's palette variables and stay legible in both light and dark
 * themes. Stored by name, so the numeric values may be reordered freely.
 */
typedef enum
{
    NAUTILUS_TAG_COLOR_NONE = 0,
    NAUTILUS_TAG_COLOR_RED,
    NAUTILUS_TAG_COLOR_ORANGE,
    NAUTILUS_TAG_COLOR_YELLOW,
    NAUTILUS_TAG_COLOR_GREEN,
    NAUTILUS_TAG_COLOR_BLUE,
    NAUTILUS_TAG_COLOR_PURPLE,
    NAUTILUS_TAG_COLOR_BROWN,
    NAUTILUS_TAG_COLOR_GRAY,
    NAUTILUS_TAG_COLOR_LAST
} NautilusTagColor;

#define NAUTILUS_TYPE_TAG_COLORS (nautilus_tag_colors_get_type ())

G_DECLARE_FINAL_TYPE (NautilusTagColors, nautilus_tag_colors, NAUTILUS, TAG_COLORS, GObject)

/**
 * nautilus_tag_colors_get:
 *
 * Returns the process-wide store. The backing file is read once, on first use.
 */
NautilusTagColors *nautilus_tag_colors_get (void);

/**
 * nautilus_tag_colors_get_color:
 *
 * Looks up @uri in the in-memory table. This is called once per visible cell on
 * every redraw, so it must never touch the disk.
 */
NautilusTagColor nautilus_tag_colors_get_color (NautilusTagColors *self,
                                                const char        *uri);

/**
 * nautilus_tag_colors_set_color:
 *
 * Assigns @color to @uri, or clears it when @color is %NAUTILUS_TAG_COLOR_NONE.
 * Emits #NautilusTagColors::changed and schedules a write.
 */
void nautilus_tag_colors_set_color (NautilusTagColors *self,
                                    const char        *uri,
                                    NautilusTagColor   color);

/**
 * nautilus_tag_colors_get_uris:
 *
 * Every URI carrying @color. This is the reverse lookup that a plain metadata
 * store cannot do, and what makes tag locations possible.
 *
 * Returns: (transfer full) (element-type utf8)
 */
GList *nautilus_tag_colors_get_uris (NautilusTagColors *self,
                                     NautilusTagColor   color);

/**
 * nautilus_tag_colors_apply_to_widget:
 * @uri: (nullable): the file the widget stands for
 *
 * Puts the right tag class on @widget, removing whichever one was there
 * before. The applied colour is remembered on the widget, so a call that
 * changes nothing costs one hash lookup and no style invalidation. Shared by
 * the grid and list cells, which refresh on every bind.
 */
void nautilus_tag_colors_apply_to_widget (GtkWidget  *widget,
                                          const char *uri);

/**
 * nautilus_tag_colors_has_color:
 *
 * Whether any file carries @color. Use this instead of testing
 * nautilus_tag_colors_get_uris() against %NULL: that builds, and then frees, a
 * copy of every matching URI just to answer a yes-or-no question.
 */
gboolean nautilus_tag_colors_has_color (NautilusTagColors *self,
                                        NautilusTagColor   color);

/**
 * nautilus_tag_colors_flush:
 *
 * Writes any pending change immediately. Saves are coalesced on a timeout, so
 * without this a tag applied just before quitting is lost. The store is a
 * never-released singleton, so finalize() cannot be relied on for this.
 */
void nautilus_tag_colors_flush (NautilusTagColors *self);

/**
 * nautilus_tag_colors_move:
 *
 * Follows a rename or move performed inside Nautilus, so the tag is not lost.
 * When what moved is a folder, the tags of everything inside it follow too.
 * Safe to call twice for the same move.
 */
void nautilus_tag_colors_move (NautilusTagColors *self,
                               const char        *old_uri,
                               const char        *new_uri);

/**
 * nautilus_tag_colors_file_removed:
 *
 * Drops the tag of a file that was removed, remembering it for the rest of
 * the session in case the file comes back, see
 * nautilus_tag_colors_file_restored().
 */
void nautilus_tag_colors_file_removed (NautilusTagColors *self,
                                       const char        *uri);

/**
 * nautilus_tag_colors_file_restored:
 *
 * Gives a file that came back, out of the trash or by undoing its removal,
 * the tag it had when it went. Does nothing for a file not seen being removed.
 */
void nautilus_tag_colors_file_restored (NautilusTagColors *self,
                                        const char        *uri);

/**
 * nautilus_tag_colors_file_created:
 *
 * The same for a file reported as created where one was removed, which is how
 * a program that rewrites by deleting and creating looks. Does nothing once
 * another file was moved to that name: what is created there is then that
 * file, not the removed one.
 */
void nautilus_tag_colors_file_created (NautilusTagColors *self,
                                       const char        *uri);

/**
 * nautilus_tag_colors_prune:
 *
 * Drops the tags of files that are certain to be gone: local, missing, from a
 * folder that is still there with other things in it. A file that is merely
 * out of reach -- on a disk that is unplugged, a share that is not mounted --
 * keeps its tag.
 *
 * Asks the filesystem about every tagged file and blocks while it does; meant
 * for tests. The application uses nautilus_tag_colors_schedule_prune().
 *
 * Returns: the number of tags dropped
 */
guint nautilus_tag_colors_prune (NautilusTagColors *self);

/**
 * nautilus_tag_colors_schedule_prune:
 *
 * Does what nautilus_tag_colors_prune() does, once, a while from now and
 * without blocking.
 */
void nautilus_tag_colors_schedule_prune (NautilusTagColors *self);

/* Presentation helpers. Both return static strings. */
const char *nautilus_tag_color_get_css_class (NautilusTagColor color);
const char *nautilus_tag_color_get_name      (NautilusTagColor color);
const char *nautilus_tag_color_get_label     (NautilusTagColor color);

/**
 * nautilus_tag_colors_set_display_name:
 * @name: (nullable): user-chosen name, or %NULL to fall back to the colour name
 *
 * The dot already shows which colour it is, so a named tag shows only the
 * name. Everything that labels a tag goes through
 * nautilus_tag_color_get_label(), so this reaches the sidebar, the context
 * menu, the path bar and the undo labels at once.
 */
void nautilus_tag_colors_set_display_name (NautilusTagColors *self,
                                           NautilusTagColor   color,
                                           const char        *name);

/**
 * nautilus_tag_colors_get_display_name:
 *
 * The user-chosen name, or %NULL if the tag has never been renamed.
 */
const char *nautilus_tag_colors_get_display_name (NautilusTagColors *self,
                                                  NautilusTagColor   color);

/**
 * nautilus_tag_colors_apply_with_undo:
 * @uris: (element-type utf8): files to tag
 *
 * Applies @color to every uri and registers a single undoable action that
 * restores each file's previous colour. Use this instead of calling
 * nautilus_tag_colors_set_color() in a loop, so that every way of tagging --
 * menu, shortcut, drag and drop -- is undoable the same way.
 */
void nautilus_tag_colors_apply_with_undo (GList            *uris,
                                          NautilusTagColor  color);

G_END_DECLS
