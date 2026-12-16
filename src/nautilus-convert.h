/*
 * nautilus-convert.h: "Convert To" for pictures, videos, songs and documents
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

#include "nautilus-types.h"

G_BEGIN_DECLS

/* Fills @section with "view.convert::ID" items for the targets that fit
 * every file of @files, in the user's order, leaving out hidden ones and
 * those whose tool isn't installed: the formats, or with @resize the
 * picture sizes. Returns whether it added any. */
typedef enum
{
    NAUTILUS_CONVERT_MENU_CONVERT,
    NAUTILUS_CONVERT_MENU_RESIZE,
    NAUTILUS_CONVERT_MENU_ROTATE,
} NautilusConvertMenu;

/* Fills @section with what fits @files in Convert To, Resize Image or
 * Rotate; FALSE when nothing does. */
gboolean    nautilus_convert_fill_menu   (GMenu              *section,
                                          GList              *files,
                                          NautilusConvertMenu which);

/* Converts @files (NautilusFile) to the target @id, one after the other,
 * next to the originals, as an operation in the progress panel. */
void        nautilus_convert_run         (GList      *files,
                                          const char *id,
                                          GtkWidget  *parent);

/* Called when a run made or changed at least one file, if parent is still there. */
typedef void (*NautilusConvertDone) (GtkWidget *parent);

void        nautilus_convert_run_full    (GList              *files,
                                          const char         *id,
                                          GtkWidget          *parent,
                                          NautilusConvertDone done);

/* For Preferences: every target, in the user's order. */
guint       nautilus_convert_get_n_targets (void);
const char *nautilus_convert_target_id     (guint       i);
/* "Picture → JPEG" */
char       *nautilus_convert_target_title  (const char *id);
/* The program it needs when that isn't installed, or NULL. */
const char *nautilus_convert_target_missing (const char *id);

G_END_DECLS
