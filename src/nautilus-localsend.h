/*
 * nautilus-localsend.h: "Send to Device…", to LocalSend apps on the network
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Whether @files (NautilusFile) can be sent: local files, no folders. */
gboolean nautilus_localsend_can_send (GList     *files);

/* The dialog that finds devices and sends @files to the one picked. */
void     nautilus_localsend_present  (GList     *files,
                                      GtkWidget *parent);

G_END_DECLS
