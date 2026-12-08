/* nautilus-usershares.h: Folders shared through Samba's user shares
 *
 * Copyright (C) 2026 BigCommunity
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct
{
    char *name;
    char *path;
    char *comment;
    gboolean writable;
    gboolean guests;
} NautilusUsershare;

NautilusUsershare *nautilus_usershare_copy (const NautilusUsershare *share);
void               nautilus_usershare_free (NautilusUsershare       *share);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (NautilusUsershare, nautilus_usershare_free)

#define NAUTILUS_TYPE_USERSHARES (nautilus_usershares_get_type ())

G_DECLARE_FINAL_TYPE (NautilusUsershares, nautilus_usershares,
                      NAUTILUS, USERSHARES,
                      GObject)

gboolean                 nautilus_usershares_samba_installed (void);

NautilusUsershares      *nautilus_usershares_get_default (void);
void                     nautilus_usershares_reload      (NautilusUsershares *self);
gboolean                 nautilus_usershares_is_loaded   (NautilusUsershares *self);
const GError            *nautilus_usershares_get_error   (NautilusUsershares *self);
const NautilusUsershare *nautilus_usershares_find_path   (NautilusUsershares *self,
                                                          const char         *path);
gboolean                 nautilus_usershares_name_taken  (NautilusUsershares *self,
                                                          const char         *name,
                                                          const char         *own_name);
gboolean                 nautilus_usershares_is_empty    (NautilusUsershares *self);

void     nautilus_usershares_apply_async  (const char              *old_name,
                                           const NautilusUsershare *wanted,
                                           GAsyncReadyCallback      callback,
                                           gpointer                 user_data);
gboolean nautilus_usershares_apply_finish (GAsyncResult  *result,
                                           GError       **error);

void     nautilus_usershares_password_status_async  (GAsyncReadyCallback callback,
                                                     gpointer            user_data);
gboolean nautilus_usershares_password_status_finish (GAsyncResult  *result,
                                                     gboolean      *set,
                                                     GError       **error);
void     nautilus_usershares_set_password_async     (const char          *password,
                                                     GAsyncReadyCallback  callback,
                                                     gpointer             user_data);
gboolean nautilus_usershares_set_password_finish    (GAsyncResult  *result,
                                                     GError       **error);

void     nautilus_usershares_serve_async  (GAsyncReadyCallback callback,
                                           gpointer            user_data);
gboolean nautilus_usershares_serve_finish (GAsyncResult  *result,
                                           GError       **error);
void     nautilus_usershares_check_async  (GAsyncReadyCallback callback,
                                           gpointer            user_data);

G_END_DECLS
