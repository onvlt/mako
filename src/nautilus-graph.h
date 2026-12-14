/*
 * nautilus-graph.h: the Graph view (experimental)
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

#include "nautilus-types.h"

G_BEGIN_DECLS

#define NAUTILUS_TYPE_GRAPH (nautilus_graph_get_type ())

G_DECLARE_FINAL_TYPE (NautilusGraph, nautilus_graph, NAUTILUS, GRAPH, GtkWidget)

/* Puts @slot in the Graph view (Alt+5) or takes it out: the folder the tab
 * is in, as a tree of its subfolders, with a column listing the selected
 * folder on the right. It takes the place of the files while the tab is
 * in a local folder and not searching. Folds, cards, links and dragged
 * positions are kept in ~/.config/mako/graph.json. */
void     nautilus_graph_set_active (NautilusWindowSlot *slot,
                                    gboolean            active);
gboolean nautilus_graph_is_shown   (NautilusWindowSlot *slot);
/* Whether the experimental Graph view is offered at all (hidden setting
 * experimental-graph). */
gboolean nautilus_graph_enabled    (void);
/* What the graph has selected, for the inspector: the column's row, or the
 * selected folders; NULL when nothing is, or the graph isn't shown. Notified
 * as the slot's "selection". */
GList   *nautilus_graph_get_selection (NautilusWindowSlot *slot);

G_END_DECLS
