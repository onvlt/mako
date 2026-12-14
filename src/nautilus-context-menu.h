/*
 * nautilus-context-menu.h: the right-click menus, laid out by the user
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <adwaita.h>

G_BEGIN_DECLS

/* The menu about to pop up (@which "selection" or "background"), with
 * the user's order, separators and hidden items. Items the user hasn't
 * placed (new ones, extensions', apps') keep their place after the item
 * they follow by default. */
GMenuModel *nautilus_context_menu_apply      (GMenuModel         *model,
                                              const char         *which);

/* @defaults in the order kept in the string-list setting @order_key
 * (ids missing from it after the one they follow by default). */
GStrv       nautilus_context_menu_ordered    (const char * const *defaults,
                                              const char         *order_key);

/* Preferences > Menu: both menus and the Convert To formats, each item
 * with a switch, to drag into any order. */
GtkWidget  *nautilus_context_menu_preferences_page_new (void);

G_END_DECLS
