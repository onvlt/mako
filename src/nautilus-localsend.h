/*
 * nautilus-localsend.h: LocalSend, sending files to devices nearby
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

#include "nautilus-types.h"

G_BEGIN_DECLS

/* The sidebar's place: opening it shows the devices in the tab. */
#define NAUTILUS_LOCALSEND_URI "localsend:///"

/* Whether @files (NautilusFile) can be sent: local files and folders. */
gboolean nautilus_localsend_can_send          (GList              *files);

/* A dialog listing the devices, to send @files (NautilusFile) to one or
 * several of them. */
void     nautilus_localsend_present           (GList              *files,
                                               GtkWidget          *parent);
/* The same for @locations (GFile), e.g. files dropped on the sidebar. */
void     nautilus_localsend_present_locations (GSList             *locations,
                                               GtkWidget          *parent);

gboolean nautilus_localsend_is_location       (GFile              *location);
/* Whether LocalSend is on in Preferences > Features. */
gboolean nautilus_localsend_enabled           (void);

/* Shows the devices in place of @slot's files, or takes them away. Any
 * other location opened in the tab takes them away too. */
void     nautilus_localsend_page_set_shown    (NautilusWindowSlot *slot,
                                               gboolean            shown);

G_END_DECLS
