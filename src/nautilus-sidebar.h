/*
 * Copyright (C) 2015 Red Hat
 *
 * SPDX-License-Identifier: GPL-2.1-or-later
 *
 * Authors: Carlos Soriano <csoriano@gnome.org>
 */
#pragma once

#include <glib.h>
#include <gtk/gtk.h>

#include "nautilus-enums.h"

G_BEGIN_DECLS

#define NAUTILUS_TYPE_PLACES_SIDEBAR (nautilus_sidebar_get_type ())
G_DECLARE_FINAL_TYPE (NautilusSidebar,
                      nautilus_sidebar,
                      NAUTILUS, PLACES_SIDEBAR,
                      GtkWidget)

GtkWidget *        nautilus_sidebar_new                        (void);

NautilusOpenFlags  nautilus_sidebar_get_open_flags             (NautilusSidebar   *sidebar);
void               nautilus_sidebar_set_open_flags             (NautilusSidebar   *sidebar,
                                                                           NautilusOpenFlags           flags);

GFile *            nautilus_sidebar_get_location               (NautilusSidebar   *sidebar);
void               nautilus_sidebar_set_location               (NautilusSidebar   *sidebar,
                                                                  GFile              *location);

GFile *            nautilus_sidebar_get_nth_bookmark           (NautilusSidebar   *sidebar,
                                                                  int                 n);
void               nautilus_sidebar_set_drop_targets_visible   (NautilusSidebar   *sidebar,
                                                                  gboolean            visible);

void               nautilus_sidebar_set_show_trash             (NautilusSidebar   *sidebar,
                                                                           gboolean                    show_trash);

char *nautilus_sidebar_get_location_title (NautilusSidebar *sidebar);

/* Opens the place @step rows below (or above) the current one, skipping
 * group headers, tags and folded groups. */
void   nautilus_sidebar_step                (NautilusSidebar *sidebar,
                                             int              step);

/* Folds (or unfolds) the group of the current place, with sidebar groups on. */
void   nautilus_sidebar_fold_current        (NautilusSidebar *sidebar,
                                             gboolean         fold);

/* The user's own sidebar layout: groups of their own (ids from
 * sidebar-custom-groups) and rows moved into them, by row key. */
typedef void (*GroupNameDone) (const char *title, gpointer data);

GHashTable *nautilus_sidebar_get_known_places  (void);
void        nautilus_sidebar_layout_set_group  (const char *key,
                                                const char *id);
char *      nautilus_sidebar_layout_add_group  (const char *title);
void        nautilus_sidebar_layout_edit_group (const char *id,
                                                const char *title);
void        nautilus_sidebar_layout_reset      (void);
void        nautilus_sidebar_ask_group_name    (GtkWidget      *parent,
                                                const char     *heading,
                                                const char     *initial,
                                                GroupNameDone   done,
                                                gpointer        data,
                                                GDestroyNotify  free_data);

G_END_DECLS
