/* nautilus-sharing-dialog.h: Sharing a folder on the network
 *
 * Copyright (C) 2026 BigCommunity
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

void nautilus_sharing_dialog_present (const char *path,
                                      GtkWidget  *parent);

G_END_DECLS
