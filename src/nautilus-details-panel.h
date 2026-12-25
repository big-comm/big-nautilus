/*
 * Copyright (C) 2026 The Big Community contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <adwaita.h>

G_BEGIN_DECLS

#define NAUTILUS_TYPE_DETAILS_PANEL (nautilus_details_panel_get_type())

G_DECLARE_FINAL_TYPE (NautilusDetailsPanel, nautilus_details_panel, NAUTILUS, DETAILS_PANEL, AdwBin)

G_END_DECLS
