/*
 * Copyright (C) 2000 Eazel, Inc.
 * Copyright (C) 2001, 2002 Anders Carlsson <andersca@gnu.org>
 * Copyright (C) 2022 GNOME project contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib/gi18n.h>

/* Needed for NautilusColumn. */
#include <nautilus-extension.h>

#include "nautilus-columns.h"
#include "nautilus-labels.h"
#include "nautilus-list-base-private.h"
#include "nautilus-list-view.h"
#include "nautilus-group-directory.h"
#include "nautilus-ui-utilities.h"

#include "nautilus-column-chooser.h"
#include "nautilus-column-utilities.h"
#include "nautilus-directory.h"
#include "nautilus-file.h"
#include "nautilus-file-utilities.h"
#include "nautilus-global-preferences.h"
#include "nautilus-label-cell.h"
#include "nautilus-metadata.h"
#include "nautilus-name-cell.h"
#include "nautilus-scheme.h"
#include "nautilus-search-directory.h"
#include "nautilus-grouping.h"
#include "nautilus-marks-cell.h"
#include "nautilus-star-cell.h"
#include "nautilus-tag-manager.h"
#include "nautilus-view-item.h"
#include "nautilus-view-model.h"

/* We wait two seconds after row is collapsed to unload the subdirectory */
#define COLLAPSE_TO_UNLOAD_DELAY 2

struct _NautilusListView
{
    NautilusListBase parent_instance;

    NautilusGroupBy group_by;
    GHashTable *collapsed_groups;   /* group labels folded to their heading */
    NautilusViewModel *folded_model; /* weak: the model told about them */
    guint fold_idle_id;
    guint top_idle_id;

    GtkColumnView *view_ui;

    NautilusSearchDirectory *search_directory;

    gint zoom_level;

    gboolean directories_first;
    gboolean expand_as_a_tree;

    GQuark path_attribute_q;
    GFile *file_path_base_location;

    GtkColumnViewColumn *star_column;
    GtkWidget *column_editor;
    GHashTable *factory_to_column_map;

    GtkSorter *view_model_sorter;
};

G_DEFINE_TYPE (NautilusListView, nautilus_list_view, NAUTILUS_TYPE_LIST_BASE)

enum
{
    LOAD_SUBDIRECTORY,
    UNLOAD_SUBDIRECTORY,
    FOLDING_CHANGED,
    LAST_SIGNAL
};

static guint signals[LAST_SIGNAL];

#define get_view_item(cell) \
        (NAUTILUS_VIEW_ITEM (gtk_tree_list_row_get_item (GTK_TREE_LIST_ROW (gtk_column_view_cell_get_item (cell)))))

static const NautilusViewInfo list_view_info =
{
    .view_id = NAUTILUS_VIEW_LIST_ID,
    .zoom_level_min = NAUTILUS_LIST_ZOOM_LEVEL_SMALL,
    .zoom_level_max = NAUTILUS_LIST_ZOOM_LEVEL_LARGE,
    .zoom_level_standard = NAUTILUS_LIST_ZOOM_LEVEL_MEDIUM,
};

static NautilusViewInfo
real_get_view_info (NautilusListBase *list_base)
{
    return list_view_info;
}

static guint
get_icon_size_for_zoom_level (NautilusListZoomLevel zoom_level)
{
    switch (zoom_level)
    {
        case NAUTILUS_LIST_ZOOM_LEVEL_SMALL:
        {
            return NAUTILUS_LIST_ICON_SIZE_SMALL;
        }
        break;

        case NAUTILUS_LIST_ZOOM_LEVEL_MEDIUM:
        {
            return NAUTILUS_LIST_ICON_SIZE_MEDIUM;
        }
        break;

        case NAUTILUS_LIST_ZOOM_LEVEL_LARGE:
        {
            return NAUTILUS_LIST_ICON_SIZE_LARGE;
        }
        break;
    }
    g_return_val_if_reached (NAUTILUS_LIST_ICON_SIZE_MEDIUM);
}

static guint
real_get_icon_size (NautilusListBase *list_base_view)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base_view);

    return nautilus_density_icon_size (get_icon_size_for_zoom_level (self->zoom_level));
}

static void
on_density_changed (NautilusListView *self)
{
    g_object_notify (G_OBJECT (self), "icon-size");
}

static int
real_get_zoom_level (NautilusListBase *list_base_view)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base_view);

    return self->zoom_level;
}

static void
apply_columns_settings (NautilusListView  *self,
                        char             **column_order,
                        char             **visible_columns)
{
    g_autolist (NautilusColumn) all_columns = NULL;
    NautilusFile *file = nautilus_list_base_get_directory_as_file (NAUTILUS_LIST_BASE (self));
    g_autoptr (GFile) location = NULL;
    g_autoptr (GList) view_columns = NULL;
    GListModel *old_view_columns;
    g_autoptr (GHashTable) visible_columns_hash = NULL;
    g_autoptr (GHashTable) old_view_columns_hash = NULL;
    int column_i = 0;

    if (self->search_directory != NULL)
    {
        location = nautilus_search_directory_get_search_location (self->search_directory);
    }

    if (location == NULL)
    {
        location = nautilus_file_get_location (file);
    }

    all_columns = nautilus_get_columns_for_file (file);
    all_columns = nautilus_sort_columns (all_columns, column_order);

    /* hash table to lookup if a given column should be visible */
    visible_columns_hash = g_hash_table_new_full (g_str_hash,
                                                  g_str_equal,
                                                  (GDestroyNotify) g_free,
                                                  (GDestroyNotify) g_free);
    /* always show name column */
    g_hash_table_insert (visible_columns_hash, g_strdup ("name"), g_strdup ("name"));

    /* The star column where starring works, if its setting is on: one for
     * list and tree, one for column view. It isn't kept with the folder's
     * columns, so it's the same in every folder. */
    GtkWidget *columns_widget = gtk_widget_get_ancestor (GTK_WIDGET (self), NAUTILUS_TYPE_COLUMNS);
    gboolean names_only = columns_widget != NULL &&
                          nautilus_columns_get_names_only (NAUTILUS_COLUMNS (columns_widget));
    gboolean want_stars = g_settings_get_boolean (nautilus_flier_settings (),
                                                  names_only ? "columns-stars" : "list-stars");

    if (want_stars &&
        (nautilus_tag_manager_can_star_contents (nautilus_tag_manager_get (), location) ||
         g_file_has_uri_scheme (location, SCHEME_STARRED)))
    {
        g_hash_table_insert (visible_columns_hash, g_strdup ("starred"), g_strdup ("starred"));
    }

    if (visible_columns != NULL)
    {
        for (int i = 0; visible_columns[i] != NULL; ++i)
        {
            g_hash_table_insert (visible_columns_hash,
                                 g_ascii_strdown (visible_columns[i], -1),
                                 g_ascii_strdown (visible_columns[i], -1));
        }
    }
    if (!want_stars)
    {
        g_hash_table_remove (visible_columns_hash, "starred");
    }

    old_view_columns_hash = g_hash_table_new_full (g_str_hash,
                                                   g_str_equal,
                                                   (GDestroyNotify) g_free,
                                                   NULL);
    old_view_columns = gtk_column_view_get_columns (self->view_ui);
    for (guint i = 0; i < g_list_model_get_n_items (old_view_columns); i++)
    {
        g_autoptr (GtkColumnViewColumn) view_column = NULL;
        GtkListItemFactory *factory;
        NautilusColumn *nautilus_column;
        gchar *name;

        view_column = g_list_model_get_item (old_view_columns, i);
        factory = gtk_column_view_column_get_factory (view_column);
        nautilus_column = g_hash_table_lookup (self->factory_to_column_map, factory);
        g_object_get (nautilus_column, "name", &name, NULL);
        g_hash_table_insert (old_view_columns_hash, name, view_column);
    }

    for (GList *l = all_columns; l != NULL; l = l->next)
    {
        g_autofree char *name = NULL;
        g_autofree char *lowercase = NULL;

        g_object_get (G_OBJECT (l->data), "name", &name, NULL);
        lowercase = g_ascii_strdown (name, -1);

        if (g_hash_table_lookup (visible_columns_hash, lowercase) != NULL)
        {
            GtkColumnViewColumn *view_column;

            view_column = g_hash_table_lookup (old_view_columns_hash, name);
            if (view_column != NULL)
            {
                view_columns = g_list_prepend (view_columns, view_column);
            }
        }
    }

    view_columns = g_list_reverse (view_columns);

    /* GTK leaves the group headers' cells behind when columns change under
     * them, and crashes later on: no headers while the columns change. */
    g_autoptr (GtkListItemFactory) header_factory = gtk_column_view_get_header_factory (self->view_ui);

    if (header_factory != NULL)
    {
        g_object_ref (header_factory);
        gtk_column_view_set_header_factory (self->view_ui, NULL);
    }

    /* hide columns that are not present in the configuration */
    for (guint i = 0; i < g_list_model_get_n_items (old_view_columns); i++)
    {
        g_autoptr (GtkColumnViewColumn) view_column = NULL;

        view_column = g_list_model_get_item (old_view_columns, i);
        if (g_list_find (view_columns, view_column) == NULL)
        {
            gtk_column_view_column_set_visible (view_column, FALSE);
        }
        else
        {
            gtk_column_view_column_set_visible (view_column, TRUE);
        }
    }

    /* place columns in the correct order */
    for (GList *l = view_columns; l != NULL; l = l->next, column_i++)
    {
        gtk_column_view_insert_column (self->view_ui, column_i, l->data);
    }

    if (header_factory != NULL)
    {
        gtk_column_view_set_header_factory (self->view_ui, header_factory);
    }
}

/* GTK keeps a file at the top edge while the list changes, and a group's
 * heading just above it is left out of sight: the first group's heading,
 * always, since the list starts on the first file. When the topmost file
 * sits right at the edge under its hidden heading, scroll up to show it. */
static gboolean
reveal_top_header_idle (gpointer user_data)
{
    NautilusListView *self = user_data;
    GtkWidget *scrolled_window = nautilus_list_base_get_scrolled_window (NAUTILUS_LIST_BASE (self));
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scrolled_window));
    GtkWidget *list = gtk_widget_get_last_child (GTK_WIDGET (self->view_ui));
    GtkWidget *header = NULL;
    graphene_rect_t header_bounds, row_bounds;

    self->top_idle_id = 0;
    if (self->group_by == NAUTILUS_GROUP_BY_NONE || list == NULL ||
        gtk_adjustment_get_value (adjustment) <= gtk_adjustment_get_lower (adjustment))
    {
        return G_SOURCE_REMOVE;
    }
    for (GtkWidget *child = gtk_widget_get_first_child (list); child != NULL;
         child = gtk_widget_get_next_sibling (child))
    {
        gboolean is_header = g_strcmp0 (gtk_widget_get_css_name (child), "header") == 0;

        if (!gtk_widget_get_visible (child) || !gtk_widget_compute_bounds (child, list, &row_bounds))
        {
            continue;
        }
        if (row_bounds.origin.y + row_bounds.size.height <= 0)
        {
            /* Above the view: the last heading there is the one wanted. */
            header = is_header ? child : NULL;
            continue;
        }
        /* The first widget reaching into view: a file starting at the edge,
         * right under a heading that ends above it. */
        if (!is_header && header != NULL && G_APPROX_VALUE (row_bounds.origin.y, 0, 1) &&
            gtk_widget_compute_bounds (header, list, &header_bounds) &&
            header_bounds.origin.y > -200)
        {
            gtk_adjustment_set_value (adjustment,
                                      gtk_adjustment_get_value (adjustment) + header_bounds.origin.y);
        }
        break;
    }
    return G_SOURCE_REMOVE;
}

static void
on_vadjustment_changed (NautilusListView *self)
{
    if (self->group_by != NAUTILUS_GROUP_BY_NONE && self->top_idle_id == 0)
    {
        self->top_idle_id = g_idle_add_full (G_PRIORITY_LOW, reveal_top_header_idle, self, NULL);
    }
}

static void
real_scroll_to (NautilusListBase   *list_base_view,
                guint               position,
                GtkListScrollFlags  flags,
                GtkScrollInfo      *scroll)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base_view);

    gtk_column_view_scroll_to (self->view_ui, position, NULL, flags, scroll);
}

static gint
nautilus_list_view_sort (gconstpointer a,
                         gconstpointer b,
                         gpointer      user_data)
{
    GQuark attribute_q = GPOINTER_TO_UINT (user_data);
    NautilusFile *file_a = nautilus_view_item_get_file ((NautilusViewItem *) a);
    NautilusFile *file_b = nautilus_view_item_get_file ((NautilusViewItem *) b);

    /* The reversed argument is FALSE because the columnview sorter handles that
     * itself and if we don't want to reverse the reverse. The directories_first
     * argument is also FALSE for the same reason: we don't want the columnview
     * sorter to reverse it (it would display directories last!); instead we
     * handle directories_first in a separate sorter. */
    return nautilus_file_compare_for_sort_by_attribute_q (file_a, file_b,
                                                          attribute_q,
                                                          FALSE /* directories_first */,
                                                          FALSE /* reversed */);
}

static gint
sort_directories_func (gconstpointer a,
                       gconstpointer b,
                       gpointer      user_data)
{
    gboolean *directories_first = user_data;

    if (*directories_first)
    {
        NautilusFile *file_a = nautilus_view_item_get_file ((NautilusViewItem *) a);
        NautilusFile *file_b = nautilus_view_item_get_file ((NautilusViewItem *) b);
        gboolean a_is_directory = nautilus_file_is_directory (file_a);
        gboolean b_is_directory = nautilus_file_is_directory (file_b);

        if (a_is_directory && !b_is_directory)
        {
            return GTK_ORDERING_SMALLER;
        }
        if (b_is_directory && !a_is_directory)
        {
            return GTK_ORDERING_LARGER;
        }
    }
    return GTK_ORDERING_EQUAL;
}

static void
update_columns_settings_from_metadata_and_preferences (NautilusListView *self)
{
    NautilusFile *file = nautilus_list_base_get_directory_as_file (NAUTILUS_LIST_BASE (self));
    g_auto (GStrv) column_order = nautilus_column_get_column_order (file);
    g_auto (GStrv) visible_columns = nautilus_column_get_visible_columns (file);
    GtkWidget *columns = gtk_widget_get_ancestor (GTK_WIDGET (self), NAUTILUS_TYPE_COLUMNS);
    gboolean names_only = columns != NULL && nautilus_columns_get_names_only (NAUTILUS_COLUMNS (columns));
    GtkWidget *header = gtk_widget_get_first_child (GTK_WIDGET (self->view_ui));

    /* In Columns mode the list is one column among others: names only,
     * and no header (the columns show the folder's name above it). */
    if (names_only)
    {
        g_strfreev (visible_columns);
        visible_columns = g_strsplit ("name", ",", -1);
    }
    if (header != NULL)
    {
        gtk_widget_set_visible (header, !names_only);
    }

    apply_columns_settings (self, column_order, visible_columns);
}

void
nautilus_list_view_refresh_visible_columns (NautilusListView *self)
{
    update_columns_settings_from_metadata_and_preferences (self);
}

static GFile *
get_base_location (NautilusListView *self)
{
    GFile *base_location = NULL;

    if (self->search_directory != NULL)
    {
        g_autoptr (GFile) location = NULL;

        location = nautilus_search_directory_get_search_location (self->search_directory);

        if (location != NULL &&
            !g_file_has_uri_scheme (location, SCHEME_RECENT) &&
            !g_file_has_uri_scheme (location, SCHEME_STARRED) &&
            !g_file_has_uri_scheme (location, SCHEME_TRASH))
        {
            base_location = g_steal_pointer (&location);
        }
    }

    return base_location;
}

static void
on_column_view_item_activated (GtkGridView *grid_view,
                               guint        position,
                               gpointer     user_data)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (user_data);

    nautilus_list_base_activate_selection (NAUTILUS_LIST_BASE (self), FALSE);
}

static void
setup_row (GtkSignalListItemFactory *factory,
           GtkColumnViewRow         *columnviewrow,
           gpointer                  user_data)
{
    GtkExpression *expression;

    /* Use file display name as accessible label. Explaining in pseudo-code:
     * columnviewrow:accessible-name :- columnviewrow:item:item:file:a11y-name */
    expression = gtk_property_expression_new (GTK_TYPE_LIST_ITEM, NULL, "item");
    expression = gtk_property_expression_new (GTK_TYPE_TREE_LIST_ROW, expression, "item");
    expression = gtk_property_expression_new (NAUTILUS_TYPE_VIEW_ITEM, expression, "file");
    expression = gtk_property_expression_new (NAUTILUS_TYPE_FILE, expression, "a11y-name");
    gtk_expression_bind (expression, columnviewrow, "accessible-label", columnviewrow);
}

/* A folded group's stub row can't be clicked, focused or selected. */
static void
sync_row_stub (GtkColumnViewRow *row)
{
    GtkTreeListRow *tree_row = gtk_column_view_row_get_item (row);
    g_autoptr (NautilusViewItem) item = tree_row != NULL ? gtk_tree_list_row_get_item (tree_row) : NULL;
    gboolean stub = item != NULL && nautilus_view_item_get_group_stub (item);

    gtk_column_view_row_set_selectable (row, !stub);
    gtk_column_view_row_set_activatable (row, !stub);
    gtk_column_view_row_set_focusable (row, !stub);
}

static void
bind_row (GtkSignalListItemFactory *factory,
          GtkColumnViewRow         *row,
          gpointer                  user_data)
{
    GtkTreeListRow *tree_row = gtk_column_view_row_get_item (row);
    g_autoptr (NautilusViewItem) item = tree_row != NULL ? gtk_tree_list_row_get_item (tree_row) : NULL;

    if (item != NULL)
    {
        g_signal_connect_object (item, "notify::group-stub", G_CALLBACK (sync_row_stub), row,
                                 G_CONNECT_SWAPPED);
    }
    sync_row_stub (row);
}

static void
unbind_row (GtkSignalListItemFactory *factory,
            GtkColumnViewRow         *row,
            gpointer                  user_data)
{
    GtkTreeListRow *tree_row = gtk_column_view_row_get_item (row);
    g_autoptr (NautilusViewItem) item = tree_row != NULL ? gtk_tree_list_row_get_item (tree_row) : NULL;

    if (item != NULL)
    {
        g_signal_handlers_disconnect_by_func (item, sync_row_stub, row);
    }
}

static GtkColumnView *
create_view_ui (NautilusListView *self)
{
    GtkWidget *widget;
    g_autoptr (GtkListItemFactory) row_factory = gtk_signal_list_item_factory_new ();

    widget = gtk_column_view_new (NULL);

    gtk_widget_set_hexpand (widget, TRUE);

    g_signal_connect (row_factory, "setup", G_CALLBACK (setup_row), self);
    g_signal_connect (row_factory, "bind", G_CALLBACK (bind_row), self);
    g_signal_connect (row_factory, "unbind", G_CALLBACK (unbind_row), self);

    /* We don't use the built-in child activation feature for click because it
     * doesn't fill all our needs nor does it match our expected behavior.
     * Instead, we roll our own event handling and double/single click mode.
     * However, GtkColumnView:single-click-activate has other effects besides
     * activation, as it affects the selection behavior as well (e.g. selects on
     * hover). Setting it to FALSE gives us the expected behavior. */
    gtk_column_view_set_single_click_activate (GTK_COLUMN_VIEW (widget), FALSE);
    gtk_column_view_set_tab_behavior (GTK_COLUMN_VIEW (widget), GTK_LIST_TAB_ITEM);
    gtk_column_view_set_row_factory (GTK_COLUMN_VIEW (widget), row_factory);

    gtk_accessible_update_property (GTK_ACCESSIBLE (widget),
                                    GTK_ACCESSIBLE_PROPERTY_LABEL,
                                    _("Content View"),
                                    GTK_ACCESSIBLE_PROPERTY_ROLE_DESCRIPTION,
                                    _("View of the current location"),
                                    -1);

    /* While we don't want to use GTK's click activation, we'll let it handle
     * the key activation part (with Enter).
     */
    g_signal_connect (widget, "activate", G_CALLBACK (on_column_view_item_activated), self);

    return GTK_COLUMN_VIEW (widget);
}

/* ------------------------------------------- The column headers' menu */

/* A right click on the column headers: which columns to show. Folders with
 * columns of their own keep them; otherwise the default changes. */
static void
toggle_column (NautilusListView *self,
               const char       *name,
               gboolean          show)
{
    NautilusFile *file = nautilus_list_base_get_directory_as_file (NAUTILUS_LIST_BASE (self));
    g_auto (GStrv) own = nautilus_file_get_metadata_list (file, NAUTILUS_METADATA_KEY_LIST_VIEW_VISIBLE_COLUMNS);
    g_auto (GStrv) visible = nautilus_column_get_visible_columns (file);
    g_auto (GStrv) order = nautilus_column_get_column_order (file);
    g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();
    g_autolist (NautilusColumn) all = nautilus_get_columns_for_file (file);

    all = nautilus_sort_columns (all, order);
    for (GList *l = all; l != NULL; l = l->next)
    {
        g_autofree char *column = NULL;
        gboolean on;

        g_object_get (l->data, "name", &column, NULL);
        on = g_strcmp0 (column, name) == 0 ? show : g_strv_contains ((const char * const *) visible, column);
        if (on)
        {
            g_strv_builder_add (builder, column);
        }
    }

    g_auto (GStrv) result = g_strv_builder_end (builder);

    if (own != NULL && own[0] != NULL)
    {
        nautilus_file_set_metadata_list (file, NAUTILUS_METADATA_KEY_LIST_VIEW_VISIBLE_COLUMNS, result);
        update_columns_settings_from_metadata_and_preferences (self);
    }
    else
    {
        g_settings_set_strv (nautilus_list_view_preferences,
                             NAUTILUS_PREFERENCES_LIST_VIEW_DEFAULT_VISIBLE_COLUMNS,
                             (const char * const *) result);
    }
}

static void
on_column_toggled (GSimpleAction *action,
                   GVariant      *value,
                   gpointer       user_data)
{
    g_simple_action_set_state (action, value);
    if (g_str_equal (g_action_get_name (G_ACTION (action)), "starred"))
    {
        g_settings_set_boolean (nautilus_flier_settings (), "list-stars", g_variant_get_boolean (value));
        return;
    }
    toggle_column (NAUTILUS_LIST_VIEW (user_data), g_action_get_name (G_ACTION (action)),
                   g_variant_get_boolean (value));
}

static gboolean
unparent_later (gpointer popover)
{
    gtk_widget_unparent (popover);
    g_object_unref (popover);
    return G_SOURCE_REMOVE;
}

static void
on_header_menu_closed (GtkWidget *popover)
{
    g_idle_add (unparent_later, g_object_ref (popover));
}

static void
on_header_pressed (GtkGestureClick  *gesture,
                   int               n_press,
                   double            x,
                   double            y,
                   NautilusListView *self)
{
    GtkWidget *view = GTK_WIDGET (self->view_ui);
    GtkWidget *header = gtk_widget_get_first_child (view);
    GtkWidget *columns = gtk_widget_get_ancestor (GTK_WIDGET (self), NAUTILUS_TYPE_COLUMNS);
    NautilusFile *file = nautilus_list_base_get_directory_as_file (NAUTILUS_LIST_BASE (self));
    graphene_rect_t bounds;

    if (header == NULL || !gtk_widget_compute_bounds (header, view, &bounds) ||
        y > bounds.origin.y + bounds.size.height || file == NULL ||
        (columns != NULL && nautilus_columns_get_names_only (NAUTILUS_COLUMNS (columns))))
    {
        return;
    }

    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);

    g_autoptr (GSimpleActionGroup) group = g_simple_action_group_new ();
    g_autoptr (GMenu) menu = g_menu_new ();
    g_autoptr (GMenu) items = g_menu_new ();
    g_auto (GStrv) visible = nautilus_column_get_visible_columns (file);
    g_auto (GStrv) order = nautilus_column_get_column_order (file);
    g_autolist (NautilusColumn) all = nautilus_sort_columns (nautilus_get_columns_for_file (file), order);

    for (GList *l = all; l != NULL; l = l->next)
    {
        g_autofree char *name = NULL;
        g_autofree char *label = NULL;
        g_autofree char *detailed = NULL;
        g_autoptr (GSimpleAction) action = NULL;

        g_object_get (l->data, "name", &name, "label", &label, NULL);
        /* The star column's header is empty; in the menu it needs a name. */
        if (g_strcmp0 (name, "starred") == 0)
        {
            g_free (label);
            label = g_strdup (_("Starred"));
        }
        if (g_strcmp0 (name, "name") == 0 || !g_action_name_is_valid (name))
        {
            continue;
        }
        action = g_simple_action_new_stateful (name, NULL, g_variant_new_boolean (
                                                   g_str_equal (name, "starred")
                                                   ? g_settings_get_boolean (nautilus_flier_settings (), "list-stars")
                                                   : g_strv_contains ((const char * const *) visible, name)));
        g_signal_connect (action, "change-state", G_CALLBACK (on_column_toggled), self);
        g_action_map_add_action (G_ACTION_MAP (group), G_ACTION (action));
        detailed = g_strconcat ("column-header.", name, NULL);
        g_menu_append (items, label, detailed);
    }
    g_menu_append_section (menu, NULL, G_MENU_MODEL (items));
    g_menu_append (menu, _("_Visible Columns…"), "view.visible-columns");

    gtk_widget_insert_action_group (view, "column-header", G_ACTION_GROUP (group));

    GtkWidget *popover = gtk_popover_menu_new_from_model (G_MENU_MODEL (menu));

    gtk_widget_set_parent (popover, view);
    gtk_popover_set_has_arrow (GTK_POPOVER (popover), FALSE);
    gtk_widget_set_halign (popover, GTK_ALIGN_START);
    gtk_popover_set_pointing_to (GTK_POPOVER (popover), &(GdkRectangle) { (int) x, (int) y, 1, 1 });
    /* Later: the menu's action runs after it closes. */
    g_signal_connect (popover, "closed", G_CALLBACK (on_header_menu_closed), NULL);
    gtk_popover_popup (GTK_POPOVER (popover));
}

static GtkWidget *
create_column_editor (NautilusListView *view)
{
    GtkWidget *column_chooser;
    NautilusFile *file;

    file = nautilus_list_base_get_directory_as_file (NAUTILUS_LIST_BASE (view));
    column_chooser = nautilus_column_chooser_new (file);

    g_signal_connect_swapped (column_chooser, "changed",
                              G_CALLBACK (apply_columns_settings),
                              view);

    return column_chooser;
}

/* ------------------------------------------------------ Group headers */

static char *
group_key (NautilusFile *file,
           gpointer      data)
{
    NautilusListView *self = data;

    return self->group_by != NAUTILUS_GROUP_BY_NONE ? nautilus_group_get_label (self->group_by, file) : NULL;
}

static void
apply_folding (NautilusListView *self)
{
    NautilusViewModel *model = nautilus_list_base_get_model (NAUTILUS_LIST_BASE (self));

    /* The model outlives this view (other views share it): it must not keep
     * a key function that points here. */
    if (self->folded_model != NULL && self->folded_model != model)
    {
        nautilus_view_model_set_group_folding (self->folded_model, NULL, NULL, NULL);
    }
    g_set_weak_pointer (&self->folded_model, model);
    if (model != NULL)
    {
        nautilus_view_model_set_group_folding (model, group_key, self,
                                               self->group_by != NAUTILUS_GROUP_BY_NONE
                                               ? self->collapsed_groups : NULL);
    }
}

/* The heading's arrow and look, from whether its group is folded. */
static void
sync_group_header (GtkWidget        *box,
                   NautilusListView *self)
{
    const char *key = g_object_get_data (G_OBJECT (box), "group-key");
    GtkWidget *arrow = g_object_get_data (G_OBJECT (box), "group-arrow");
    gboolean folded = key != NULL && g_hash_table_contains (self->collapsed_groups, key);

    gtk_image_set_from_icon_name (GTK_IMAGE (arrow), folded ? "pan-end-symbolic" : "pan-down-symbolic");
    if (folded)
    {
        gtk_widget_add_css_class (box, "folded");
    }
    else
    {
        gtk_widget_remove_css_class (box, "folded");
    }
}

static gboolean
apply_folding_idle (gpointer user_data)
{
    NautilusListView *self = user_data;

    self->fold_idle_id = 0;
    apply_folding (self);
    return G_SOURCE_REMOVE;
}

/* Folds a group to its heading, or opens it again. The files go away on the
 * next idle: never under the click that asked for it, since that removes
 * the very heading being clicked (GTK crashed on it). */
void
nautilus_list_view_toggle_group (NautilusListView *self,
                                 const char       *key)
{
    g_return_if_fail (NAUTILUS_IS_LIST_VIEW (self));

    if (key == NULL || self->group_by == NAUTILUS_GROUP_BY_NONE)
    {
        return;
    }
    if (!g_hash_table_remove (self->collapsed_groups, key))
    {
        g_hash_table_add (self->collapsed_groups, g_strdup (key));
    }
    g_signal_emit (self, signals[FOLDING_CHANGED], 0);
    if (self->fold_idle_id == 0)
    {
        self->fold_idle_id = g_idle_add (apply_folding_idle, self);
    }
}

/* A click on a group's heading folds it, like the sidebar's groups. */
static void
on_group_header_released (GtkGestureClick  *gesture,
                          int               n_press,
                          double            x,
                          double            y,
                          NautilusListView *self)
{
    GtkWidget *box = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
    g_autofree char *key = g_strdup (g_object_get_data (G_OBJECT (box), "group-key"));

    if (key == NULL || n_press != 1)
    {
        return;
    }
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    nautilus_list_view_toggle_group (self, key);
}

static void
setup_group_header (GtkSignalListItemFactory *factory,
                    GtkListHeader            *header,
                    gpointer                  user_data)
{
    NautilusListView *self = user_data;
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *label = gtk_label_new (NULL);
    GtkWidget *arrow = gtk_image_new_from_icon_name ("pan-down-symbolic");
    GtkGesture *click = gtk_gesture_click_new ();

    /* Like a sidebar group's header: the name in bold, the arrow at the end. */
    gtk_label_set_xalign (GTK_LABEL (label), 0);
    gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand (label, TRUE);
    gtk_widget_add_css_class (label, "group-header-label");
    gtk_widget_add_css_class (arrow, "group-header-arrow");
    gtk_widget_add_css_class (box, "group-header");
    gtk_box_append (GTK_BOX (box), label);
    gtk_box_append (GTK_BOX (box), arrow);
    g_object_set_data (G_OBJECT (box), "group-arrow", arrow);
    g_object_set_data (G_OBJECT (box), "group-label", label);
    gtk_widget_set_cursor_from_name (box, "pointer");
    gtk_widget_set_tooltip_text (box, _("Click to fold or unfold this group"));
    g_signal_connect (click, "released", G_CALLBACK (on_group_header_released), self);
    gtk_widget_add_controller (box, GTK_EVENT_CONTROLLER (click));
    g_signal_connect_object (self, "folding-changed", G_CALLBACK (sync_group_header), box,
                             G_CONNECT_SWAPPED);
    gtk_list_header_set_child (header, box);
}

static void
bind_group_header (GtkSignalListItemFactory *factory,
                   GtkListHeader            *header,
                   gpointer                  user_data)
{
    NautilusListView *self = user_data;
    GtkTreeListRow *row = gtk_list_header_get_item (header);
    GtkWidget *box = gtk_list_header_get_child (header);
    g_autoptr (NautilusViewItem) item = NULL;
    g_autofree char *label = NULL;
    g_autofree char *escaped = NULL;
    g_autofree char *text = NULL;
    guint n = gtk_list_header_get_n_items (header);

    /* The section's first row; its folder, if it's inside an expanded one. */
    g_autoptr (GtkTreeListRow) top = row != NULL ? g_object_ref (row) : NULL;
    GtkTreeListRow *parent;

    while (top != NULL && (parent = gtk_tree_list_row_get_parent (top)) != NULL)
    {
        g_object_unref (top);
        top = parent;
    }
    item = top != NULL ? gtk_tree_list_row_get_item (top) : NULL;
    if (item == NULL || box == NULL)
    {
        return;
    }

    label = nautilus_group_get_label (self->group_by, nautilus_view_item_get_file (item));
    if (label == NULL)
    {
        return;
    }
    if (g_hash_table_contains (self->collapsed_groups, label))
    {
        /* The heading stands for all of them; only the stub is listed. */
        n = nautilus_view_model_count_group (nautilus_list_base_get_model (NAUTILUS_LIST_BASE (self)), label);
    }
    escaped = g_markup_escape_text (label, -1);
    text = g_strdup_printf ("%s  <span weight='normal' alpha='55%%'>%u</span>", escaped, n);
    gtk_label_set_markup (GTK_LABEL (g_object_get_data (G_OBJECT (box), "group-label")), text);
    g_object_set_data_full (G_OBJECT (box), "group-key", g_steal_pointer (&label), g_free);
    sync_group_header (box, self);
}

void
nautilus_list_view_set_group_by (NautilusListView *self,
                                 NautilusGroupBy   group_by)
{
    g_autoptr (GtkListItemFactory) factory = NULL;

    if (self->group_by == group_by)
    {
        return;
    }

    self->group_by = group_by;
    if (group_by != NAUTILUS_GROUP_BY_NONE)
    {
        gtk_widget_add_css_class (GTK_WIDGET (self), "grouped");
    }
    else
    {
        gtk_widget_remove_css_class (GTK_WIDGET (self), "grouped");
    }
    /* Other groups now: none folded. */
    g_hash_table_remove_all (self->collapsed_groups);
    apply_folding (self);

    if (group_by != NAUTILUS_GROUP_BY_NONE)
    {
        factory = gtk_signal_list_item_factory_new ();
        g_signal_connect (factory, "setup", G_CALLBACK (setup_group_header), self);
        g_signal_connect (factory, "bind", G_CALLBACK (bind_group_header), self);
    }

    gtk_column_view_set_header_factory (self->view_ui, factory);
}

void
nautilus_list_view_present_column_editor (NautilusListView *self)
{
    if (self->column_editor == NULL)
    {
        self->column_editor = create_column_editor (self);
        g_object_add_weak_pointer (G_OBJECT (self->column_editor),
                                   (gpointer *) &self->column_editor);
    }

    adw_dialog_present (ADW_DIALOG (self->column_editor), GTK_WIDGET (self));
}

static void
on_sorter_changed (GtkSorter       *sorter,
                   GtkSorterChange  change,
                   gpointer         user_data)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (user_data);

    /* Notify about changes not effected by nautilus_list_base_set_sort_state(),
     * such as when the user clicks the column headers. This is important to
     * update the selected item in the sort menu, assuming this property is
     * bound to the state of the "view.sort" action. */
    g_object_notify (G_OBJECT (self), "sort-state");
}

static GVariant *
real_get_sort_state (NautilusListBase *list_base)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base);
    GtkColumnViewSorter *column_view_sorter = GTK_COLUMN_VIEW_SORTER (gtk_column_view_get_sorter (self->view_ui));
    GtkColumnViewColumn *primary;
    const char *sort_text;
    gboolean reversed;

    primary = gtk_column_view_sorter_get_primary_sort_column (column_view_sorter);

    if (primary == NULL)
    {
        return NULL;
    }

    sort_text = gtk_column_view_column_get_id (primary);
    reversed = gtk_column_view_sorter_get_primary_sort_order (column_view_sorter);

    return g_variant_take_ref (g_variant_new ("(sb)", sort_text, reversed));
}

static void
real_set_enable_rubberband (NautilusListBase *list_base,
                            gboolean          enabled)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base);

    gtk_column_view_set_enable_rubberband (self->view_ui, enabled);
}

static void
real_set_sort_state (NautilusListBase *list_base,
                     GVariant         *value)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base);
    GtkSorter *column_view_sorter = gtk_column_view_get_sorter (self->view_ui);
    const gchar *target_name;
    gboolean reversed;
    GListModel *view_columns;
    g_autoptr (GtkColumnViewColumn) sort_column = NULL;

    g_variant_get (value, "(&sb)", &target_name, &reversed);

    view_columns = gtk_column_view_get_columns (self->view_ui);
    for (guint i = 0; i < g_list_model_get_n_items (view_columns); i++)
    {
        g_autoptr (GtkColumnViewColumn) view_column = NULL;
        const char *attribute;

        view_column = g_list_model_get_item (view_columns, i);
        attribute = gtk_column_view_column_get_id (view_column);
        if (g_strcmp0 (target_name, attribute) == 0)
        {
            sort_column = g_steal_pointer (&view_column);
            break;
        }
    }

    g_signal_handlers_block_by_func (column_view_sorter, on_sorter_changed, self);
    /* Clear sorting before setting new sort column, to avoid double triangle,
     * as per https://gitlab.gnome.org/GNOME/gtk/-/issues/4696#note_1578945 */
    gtk_column_view_sort_by_column (self->view_ui, NULL, FALSE);

    gtk_column_view_sort_by_column (self->view_ui, sort_column, reversed);

    g_signal_handlers_unblock_by_func (column_view_sorter, on_sorter_changed, self);
}

static void
real_set_zoom_level (NautilusListBase *list_base,
                     int               new_level)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base);

    g_return_if_fail (new_level >= list_view_info.zoom_level_min &&
                      new_level <= list_view_info.zoom_level_max);

    self->zoom_level = new_level;

    if (g_settings_get_enum (nautilus_list_view_preferences,
                             NAUTILUS_PREFERENCES_LIST_VIEW_DEFAULT_ZOOM_LEVEL) != new_level)
    {
        g_settings_set_enum (nautilus_list_view_preferences,
                             NAUTILUS_PREFERENCES_LIST_VIEW_DEFAULT_ZOOM_LEVEL,
                             new_level);
    }

    g_object_notify (G_OBJECT (self), "icon-size");

    if (self->zoom_level == NAUTILUS_LIST_ZOOM_LEVEL_SMALL)
    {
        gtk_widget_add_css_class (GTK_WIDGET (self), "compact");
    }
    else
    {
        gtk_widget_remove_css_class (GTK_WIDGET (self), "compact");
    }
}

static void
update_sort_directories_first (NautilusListView *self)
{
    NautilusFile *directory_as_file = nautilus_list_base_get_directory_as_file (NAUTILUS_LIST_BASE (self));
    NautilusViewModel *model = nautilus_list_base_get_model (NAUTILUS_LIST_BASE (self));

    /* Always treat directories as normal items in search and recent. Recent
     * can accidentally contain directories when they were picked via file chooser. */
    if (nautilus_file_is_in_search (directory_as_file) ||
        nautilus_file_is_in_recent (directory_as_file))
    {
        self->directories_first = FALSE;
    }
    else
    {
        self->directories_first = g_settings_get_boolean (gtk_filechooser_preferences,
                                                          NAUTILUS_PREFERENCES_SORT_DIRECTORIES_FIRST);
    }

    if (model != NULL)
    {
        nautilus_view_model_sort (model);
    }
}

static void
nautilus_list_view_setup_directory (NautilusListBase  *list_base,
                                    NautilusDirectory *new_directory)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base);
    NautilusViewModel *model;
    NautilusFile *file;

    NAUTILUS_LIST_BASE_CLASS (nautilus_list_view_parent_class)->setup_directory (list_base, new_directory);

    g_clear_object (&self->search_directory);
    if (NAUTILUS_IS_SEARCH_DIRECTORY (new_directory))
    {
        self->search_directory = g_object_ref (NAUTILUS_SEARCH_DIRECTORY (new_directory));
    }

    update_columns_settings_from_metadata_and_preferences (self);

    /* Each tab's own Tree mode, if it's in one. */
    GtkWidget *columns = gtk_widget_get_ancestor (GTK_WIDGET (self), NAUTILUS_TYPE_COLUMNS);

    self->expand_as_a_tree = columns != NULL
                             ? nautilus_columns_get_tree (NAUTILUS_COLUMNS (columns))
                             : g_settings_get_boolean (nautilus_list_view_preferences,
                                                       NAUTILUS_PREFERENCES_LIST_VIEW_USE_TREE);

    self->path_attribute_q = 0;
    g_clear_object (&self->file_path_base_location);
    file = nautilus_list_base_get_directory_as_file (list_base);
    if (nautilus_file_is_in_trash (file))
    {
        self->path_attribute_q = g_quark_from_string ("trash_orig_path");
        self->file_path_base_location = get_base_location (self);
    }
    else if (nautilus_file_is_in_search (file) ||
             nautilus_file_is_in_recent (file) ||
             nautilus_file_is_in_starred (file) ||
             NAUTILUS_IS_GROUP_DIRECTORY (nautilus_file_get_directory (file)))
    {
        self->path_attribute_q = g_quark_from_string ("where");
        self->file_path_base_location = get_base_location (self);

        /* Forcefully disabling tree in these special locations because this
         * view and its model currently don't expect the same file appearing
         * more than once.
         *
         * NautilusFilesView still has support for the same file being present
         * in multiple directories (struct FileAndDirectory), so, if someone
         * cares enough about expanding folders in these special locations:
         * TODO: Making the model items aware of their current model instead of
         * relying on `nautilus_file_get_parent()`. */
        self->expand_as_a_tree = FALSE;
    }

    update_sort_directories_first (self);

    model = nautilus_list_base_get_model (NAUTILUS_LIST_BASE (self));
    if (model != NULL)
    {
        nautilus_view_model_expand_as_a_tree (model, self->expand_as_a_tree);
    }
}

static gint
get_default_zoom_level (void)
{
    gint default_zoom_level = g_settings_get_enum (nautilus_list_view_preferences,
                                                   NAUTILUS_PREFERENCES_LIST_VIEW_DEFAULT_ZOOM_LEVEL);

    /* Sanitize preference value. */
    return CLAMP (default_zoom_level,
                  list_view_info.zoom_level_min,
                  list_view_info.zoom_level_max);
}

static NautilusViewItem *
real_get_backing_item (NautilusListBase *list_base)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (list_base);
    NautilusViewModel *model = nautilus_list_base_get_model (list_base);

    if (model == NULL || !self->expand_as_a_tree)
    {
        return NULL;
    }

    /* If we are using tree expanders use the items parent, unless it
     * is an expanded folder, in which case we should use that folder directly.
     * When dealing with multiple selections, use the same rules, but only
     * if a common parent exists. */
    g_autoptr (GtkBitset) selection = gtk_selection_model_get_selection (GTK_SELECTION_MODEL (model));
    g_autoptr (GtkTreeListRow) common_parent = NULL;
    GtkBitsetIter iter;
    guint i;

    for (gtk_bitset_iter_init_first (&iter, selection, &i);
         gtk_bitset_iter_is_valid (&iter);
         gtk_bitset_iter_next (&iter, &i))
    {
        g_autoptr (GtkTreeListRow) row = g_list_model_get_item (G_LIST_MODEL (model), i);
        g_autoptr (GtkTreeListRow) parent = gtk_tree_list_row_get_parent (row);
        GtkTreeListRow *current_parent = gtk_tree_list_row_get_expanded (row) ? row : parent;

        if (current_parent == NULL)
        {
            return NULL;
        }

        if (common_parent == NULL)
        {
            common_parent = g_object_ref (current_parent);
        }
        else if (current_parent != common_parent)
        {
            g_clear_object (&common_parent);
            break;
        }
    }

    if (common_parent != NULL)
    {
        return gtk_tree_list_row_get_item (common_parent);
    }

    return NULL;
}

typedef struct
{
    NautilusListView *self;
    GtkTreeListRow *row;
} UnloadDelayData;

static void
unload_delay_data_free (UnloadDelayData *unload_data)
{
    g_clear_weak_pointer (&unload_data->self);
    g_clear_object (&unload_data->row);

    g_free (unload_data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (UnloadDelayData, unload_delay_data_free)

static UnloadDelayData *
unload_delay_data_new (NautilusListView *self,
                       GtkTreeListRow   *row)
{
    UnloadDelayData *unload_data;

    unload_data = g_new0 (UnloadDelayData, 1);
    g_set_weak_pointer (&unload_data->self, self);
    g_set_object (&unload_data->row, row);

    return unload_data;
}

static void
unload_file_timeout (gpointer data)
{
    g_autoptr (UnloadDelayData) unload_data = data;
    NautilusListView *self = unload_data->self;

    if (unload_data->self == NULL)
    {
        return;
    }

    if (gtk_tree_list_row_get_expanded (unload_data->row))
    {
        /* It has been expanded again before the timeout. Do nothing. */
        return;
    }

    g_autoptr (NautilusViewItem) item = gtk_tree_list_row_get_item (unload_data->row);

    if (nautilus_file_is_gone (nautilus_view_item_get_file (item)))
    {
        /* It's been removed in the meantime. */
        return;
    }

    g_signal_emit (self, signals[UNLOAD_SUBDIRECTORY], 0, item);
}

static void
on_row_expanded_changed (GObject    *gobject,
                         GParamSpec *pspec,
                         gpointer    user_data)
{
    GtkTreeListRow *row = GTK_TREE_LIST_ROW (gobject);
    NautilusListView *self = NAUTILUS_LIST_VIEW (user_data);
    g_autoptr (NautilusViewItem) item = NAUTILUS_VIEW_ITEM (gtk_tree_list_row_get_item (row));

    if (gtk_tree_list_row_get_expanded (row))
    {
        g_signal_emit (self, signals[LOAD_SUBDIRECTORY], 0, item);
    }
    else
    {
        nautilus_view_item_set_loading (item, FALSE);
        g_timeout_add_seconds_once (COLLAPSE_TO_UNLOAD_DELAY,
                                    unload_file_timeout,
                                    unload_delay_data_new (self, row));
    }
}

static gboolean
tree_expander_shortcut_cb (GtkWidget *widget,
                           GVariant  *args,
                           gpointer   user_data)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (widget);
    GtkWidget *child;
    g_autoptr (NautilusViewItem) item = NULL;
    GtkTreeExpander *expander;
    GtkTreeListRow *row;
    GtkTextDirection direction = gtk_widget_get_direction (widget);
    char *action;
    guint keyval = GPOINTER_TO_INT (user_data);

    if (!self->expand_as_a_tree)
    {
        return FALSE;
    }

    /* Hack to find the focus item. */
    child = gtk_root_get_focus (gtk_widget_get_root (widget));
    while (child != NULL && !NAUTILUS_IS_VIEW_CELL (child))
    {
        child = gtk_widget_get_first_child (child);
    }

    if (!NAUTILUS_IS_VIEW_CELL (child))
    {
        return FALSE;
    }

    /* The name cell might not be the first column (the user may have changed
     * column order), but the expander is always on the name cell. */
    item = nautilus_view_cell_get_item (NAUTILUS_VIEW_CELL (child));
    expander = nautilus_name_cell_get_expander (NAUTILUS_NAME_CELL (nautilus_view_item_get_item_ui (item)));
    row = gtk_tree_expander_get_list_row (expander);
    /* End of hack. */

    if ((keyval == GDK_KEY_Right && direction == GTK_TEXT_DIR_LTR) ||
        (keyval == GDK_KEY_Left && direction == GTK_TEXT_DIR_RTL))
    {
        action = "listitem.expand";
    }
    else
    {
        action = "listitem.collapse";
    }

    if (!gtk_tree_list_row_get_expanded (row) &&
        g_strcmp0 (action, "listitem.collapse") == 0)
    {
        g_autoptr (GtkTreeListRow) parent = gtk_tree_list_row_get_parent (row);

        if (parent != NULL)
        {
            guint parent_position = gtk_tree_list_row_get_position (parent);

            g_return_val_if_fail (parent_position != GTK_INVALID_LIST_POSITION, FALSE);

            gtk_column_view_scroll_to (self->view_ui, parent_position, NULL,
                                       GTK_LIST_SCROLL_FOCUS | GTK_LIST_SCROLL_SELECT, NULL);
        }
    }
    else
    {
        gtk_widget_activate_action (GTK_WIDGET (expander), action, NULL);
    }

    return TRUE;
}

static void
setup_name_cell (GtkSignalListItemFactory *factory,
                 GtkColumnViewCell        *listitem,
                 gpointer                  user_data)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (user_data);
    NautilusViewCell *cell;

    cell = nautilus_name_cell_new (NAUTILUS_LIST_BASE (self));
    gtk_column_view_cell_set_child (listitem, GTK_WIDGET (cell));
    setup_cell_common (G_OBJECT (listitem), cell);
    setup_cell_hover_inner_target (cell, nautilus_name_cell_get_content (NAUTILUS_NAME_CELL (cell)));
    nautilus_stripe_track (G_OBJECT (listitem), GTK_WIDGET (cell));

    g_object_bind_property (self, "icon-size",
                            cell, "icon-size",
                            G_BINDING_SYNC_CREATE);

    nautilus_name_cell_set_path (NAUTILUS_NAME_CELL (cell),
                                 self->path_attribute_q,
                                 self->file_path_base_location);
    if (self->search_directory != NULL)
    {
        nautilus_name_cell_show_snippet (NAUTILUS_NAME_CELL (cell));
    }

    if (self->expand_as_a_tree)
    {
        GtkTreeExpander *expander;

        expander = nautilus_name_cell_get_expander (NAUTILUS_NAME_CELL (cell));
        gtk_tree_expander_set_indent_for_icon (expander, TRUE);
        g_object_bind_property (listitem, "item",
                                expander, "list-row",
                                G_BINDING_SYNC_CREATE);
    }
}

static void
on_n_items_notify (GObject    *object,
                   GParamSpec *pspec,
                   gpointer    user_data)
{
    GListModel *model = G_LIST_MODEL (object);
    GtkTreeExpander *expander = GTK_TREE_EXPANDER (user_data);
    guint n_items = g_list_model_get_n_items (model);

    gtk_tree_expander_set_hide_expander (expander, n_items == 0);
}

static void
on_row_children_changed (GObject    *gobject,
                         GParamSpec *pspec,
                         gpointer    user_data)
{
    GtkTreeExpander *expander = user_data;
    GListModel *model = gtk_tree_list_row_get_children (GTK_TREE_LIST_ROW (gobject));

    if (model == NULL)
    {
        return;
    }

    g_signal_connect_object (model, "notify::n-items",
                             G_CALLBACK (on_n_items_notify), expander,
                             0);
}

static void
bind_name_cell (GtkSignalListItemFactory *factory,
                GtkColumnViewCell        *listitem,
                gpointer                  user_data)
{
    GtkWidget *cell;
    NautilusListView *self = user_data;
    g_autoptr (NautilusViewItem) item = NULL;

    cell = gtk_column_view_cell_get_child (listitem);
    item = get_view_item (listitem);

    nautilus_view_item_set_item_ui (item, gtk_column_view_cell_get_child (listitem));

    if (self->expand_as_a_tree)
    {
        GtkTreeExpander *expander = nautilus_name_cell_get_expander (NAUTILUS_NAME_CELL (cell));
        GtkTreeListRow *row = GTK_TREE_LIST_ROW (gtk_column_view_cell_get_item (listitem));

        g_signal_connect_object (row,
                                 "notify::expanded",
                                 G_CALLBACK (on_row_expanded_changed),
                                 self, 0);
        g_signal_connect_object (row,
                                 "notify::children",
                                 G_CALLBACK (on_row_children_changed),
                                 expander, 0);
    }
}

static void
unbind_name_cell (GtkSignalListItemFactory *factory,
                  GtkColumnViewCell        *listitem,
                  gpointer                  user_data)
{
    NautilusListView *self = user_data;
    g_autoptr (NautilusViewItem) item = NULL;

    item = get_view_item (listitem);
    if (item == NULL)
    {
        /* The row is gone */
        return;
    }
    g_return_if_fail (NAUTILUS_IS_VIEW_ITEM (item));

    nautilus_view_item_set_item_ui (item, NULL);

    if (self->expand_as_a_tree)
    {
        GtkWidget *cell = gtk_column_view_cell_get_child (listitem);
        GtkTreeExpander *expander = nautilus_name_cell_get_expander (NAUTILUS_NAME_CELL (cell));

        g_signal_handlers_disconnect_by_func (gtk_column_view_cell_get_item (listitem),
                                              on_row_expanded_changed,
                                              self);
        g_signal_handlers_disconnect_by_func (gtk_column_view_cell_get_item (listitem),
                                              on_row_children_changed,
                                              expander);
    }
}

static void
setup_star_cell (GtkSignalListItemFactory *factory,
                 GtkColumnViewCell        *listitem,
                 gpointer                  user_data)
{
    NautilusViewCell *cell;

    cell = nautilus_star_cell_new (NAUTILUS_LIST_BASE (user_data));
    gtk_column_view_cell_set_child (listitem, GTK_WIDGET (cell));
    setup_cell_common (G_OBJECT (listitem), cell);
    setup_cell_hover (cell);
}

static void
setup_marks_cell (GtkSignalListItemFactory *factory,
                  GtkColumnViewCell        *listitem,
                  gpointer                  user_data,
                  NautilusMarksCellKind     kind)
{
    NautilusViewCell *cell;

    cell = nautilus_marks_cell_new (NAUTILUS_LIST_BASE (user_data), kind);
    gtk_column_view_cell_set_child (listitem, GTK_WIDGET (cell));
    setup_cell_common (G_OBJECT (listitem), cell);
    setup_cell_hover (cell);
}

static void
setup_rating_cell (GtkSignalListItemFactory *factory,
                   GtkColumnViewCell        *listitem,
                   gpointer                  user_data)
{
    setup_marks_cell (factory, listitem, user_data, NAUTILUS_MARKS_CELL_RATING);
}

static void
setup_tags_cell (GtkSignalListItemFactory *factory,
                 GtkColumnViewCell        *listitem,
                 gpointer                  user_data)
{
    setup_marks_cell (factory, listitem, user_data, NAUTILUS_MARKS_CELL_TAGS);
}

static void
setup_label_cell (GtkSignalListItemFactory *factory,
                  GtkColumnViewCell        *listitem,
                  gpointer                  user_data)
{
    NautilusListView *self = user_data;
    NautilusColumn *nautilus_column;
    NautilusViewCell *cell;

    nautilus_column = g_hash_table_lookup (self->factory_to_column_map, factory);

    cell = nautilus_label_cell_new (NAUTILUS_LIST_BASE (user_data), nautilus_column);
    gtk_column_view_cell_set_child (listitem, GTK_WIDGET (cell));
    setup_cell_common (G_OBJECT (listitem), cell);
    setup_cell_hover (cell);
}

static void
setup_view_columns (NautilusListView *self)
{
    GtkListItemFactory *factory;
    g_autolist (NautilusColumn) nautilus_columns = NULL;

    nautilus_columns = nautilus_get_all_columns ();

    self->factory_to_column_map = g_hash_table_new_full (g_direct_hash,
                                                         g_direct_equal,
                                                         NULL,
                                                         g_object_unref);

    for (GList *l = nautilus_columns; l != NULL; l = l->next)
    {
        NautilusColumn *nautilus_column = NAUTILUS_COLUMN (l->data);
        g_autofree gchar *name = NULL;
        g_autofree gchar *label = NULL;
        GQuark attribute_q = 0;
        GtkSortType sort_order;
        g_autoptr (GtkCustomSorter) sorter = NULL;
        g_autoptr (GtkColumnViewColumn) view_column = NULL;

        g_object_get (nautilus_column,
                      "name", &name,
                      "label", &label,
                      "attribute_q", &attribute_q,
                      "default-sort-order", &sort_order,
                      NULL);

        sorter = gtk_custom_sorter_new (nautilus_list_view_sort,
                                        GUINT_TO_POINTER (attribute_q),
                                        NULL);

        factory = gtk_signal_list_item_factory_new ();
        view_column = gtk_column_view_column_new (NULL, factory);
        gtk_column_view_column_set_expand (view_column, FALSE);
        gtk_column_view_column_set_resizable (view_column, TRUE);
        gtk_column_view_column_set_title (view_column, label);
        gtk_column_view_column_set_sorter (view_column, GTK_SORTER (sorter));

        if (!strcmp (name, "name"))
        {
            g_signal_connect (factory, "setup", G_CALLBACK (setup_name_cell), self);
            g_signal_connect (factory, "bind", G_CALLBACK (bind_name_cell), self);
            g_signal_connect (factory, "unbind", G_CALLBACK (unbind_name_cell), self);

            gtk_column_view_column_set_expand (view_column, TRUE);
        }
        else if (g_strcmp0 (name, "starred") == 0)
        {
            g_signal_connect (factory, "setup", G_CALLBACK (setup_star_cell), self);

            gtk_column_view_column_set_title (view_column, "");
            gtk_column_view_column_set_resizable (view_column, FALSE);

            self->star_column = view_column;
        }
        else if (g_strcmp0 (name, "rating") == 0)
        {
            g_signal_connect (factory, "setup", G_CALLBACK (setup_rating_cell), self);
            gtk_column_view_column_set_resizable (view_column, FALSE);
        }
        else if (g_strcmp0 (name, "tags") == 0)
        {
            g_signal_connect (factory, "setup", G_CALLBACK (setup_tags_cell), self);
            gtk_column_view_column_set_fixed_width (view_column, 160);
        }
        else
        {
            g_signal_connect (factory, "setup", G_CALLBACK (setup_label_cell), self);
        }

        gtk_column_view_append_column (self->view_ui, view_column);
        gtk_column_view_column_set_id (view_column, name);

        g_hash_table_insert (self->factory_to_column_map,
                             factory,
                             g_object_ref (nautilus_column));
    }
}

static void
nautilus_list_view_reload (NautilusListView *self)
{
    gtk_widget_activate_action (GTK_WIDGET (self), "slot.reload", NULL);
}

static void
on_model_changed (NautilusListView *self)
{
    NautilusViewModel *model = nautilus_list_base_get_model (NAUTILUS_LIST_BASE (self));

    if (model != NULL)
    {
        g_autoptr (GtkMultiSorter) sorter = gtk_multi_sorter_new ();
        GtkSorter *column_view_sorter = gtk_column_view_get_sorter (self->view_ui);
        g_autoptr (GtkCustomSorter) directories_sorter = NULL;

        directories_sorter = gtk_custom_sorter_new (sort_directories_func, &self->directories_first, NULL);
        gtk_multi_sorter_append (sorter, g_object_ref (GTK_SORTER (directories_sorter)));
        gtk_multi_sorter_append (sorter, g_object_ref (column_view_sorter));
        g_set_object (&self->view_model_sorter, GTK_SORTER (sorter));

        nautilus_view_model_set_sorter (model, self->view_model_sorter);

        nautilus_view_model_expand_as_a_tree (model, self->expand_as_a_tree);

        gtk_column_view_set_enable_rubberband (GTK_COLUMN_VIEW (self->view_ui),
                                               !nautilus_view_model_get_single_selection (model));
    }

    gtk_column_view_set_model (self->view_ui, GTK_SELECTION_MODEL (model));
}

static void
nautilus_list_view_init (NautilusListView *self)
{
    GtkWidget *scrolled_window = nautilus_list_base_get_scrolled_window (NAUTILUS_LIST_BASE (self));

    self->collapsed_groups = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    g_signal_connect_object (gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scrolled_window)),
                             "changed", G_CALLBACK (on_vadjustment_changed), self, G_CONNECT_SWAPPED);
    g_signal_connect (self, "notify::model", G_CALLBACK (apply_folding), NULL);
    GtkSorter *column_view_sorter;
    GtkEventController *controller;
    GtkShortcut *shortcut;

    gtk_widget_add_css_class (GTK_WIDGET (self), "nautilus-list-view");
    /* "extra-dense" draws the icons smaller. */
    g_signal_connect_object (nautilus_labels_get (), "density-icons-changed",
                             G_CALLBACK (on_density_changed), self, G_CONNECT_SWAPPED);

    g_signal_connect_object (nautilus_flier_settings (), "changed::columns-stars",
                             G_CALLBACK (update_columns_settings_from_metadata_and_preferences),
                             self, G_CONNECT_SWAPPED);
    g_signal_connect_object (nautilus_flier_settings (), "changed::list-stars",
                             G_CALLBACK (update_columns_settings_from_metadata_and_preferences),
                             self, G_CONNECT_SWAPPED);
    g_signal_connect_object (nautilus_list_view_preferences,
                             "changed::" NAUTILUS_PREFERENCES_LIST_VIEW_DEFAULT_VISIBLE_COLUMNS,
                             G_CALLBACK (update_columns_settings_from_metadata_and_preferences),
                             self,
                             G_CONNECT_SWAPPED);
    g_signal_connect_object (nautilus_list_view_preferences,
                             "changed::" NAUTILUS_PREFERENCES_LIST_VIEW_DEFAULT_COLUMN_ORDER,
                             G_CALLBACK (update_columns_settings_from_metadata_and_preferences),
                             self,
                             G_CONNECT_SWAPPED);
    g_signal_connect_object (nautilus_list_view_preferences,
                             "changed::" NAUTILUS_PREFERENCES_LIST_VIEW_USE_TREE,
                             G_CALLBACK (nautilus_list_view_reload),
                             self,
                             G_CONNECT_SWAPPED);

    self->view_ui = create_view_ui (self);

    GtkGesture *header_click = gtk_gesture_click_new ();

    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (header_click), GDK_BUTTON_SECONDARY);
    gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (header_click), GTK_PHASE_CAPTURE);
    g_signal_connect (header_click, "pressed", G_CALLBACK (on_header_pressed), self);
    gtk_widget_add_controller (GTK_WIDGET (self->view_ui), GTK_EVENT_CONTROLLER (header_click));

    nautilus_list_base_setup_gestures (NAUTILUS_LIST_BASE (self));

    setup_view_columns (self);

    column_view_sorter = gtk_column_view_get_sorter (self->view_ui);
    g_signal_connect (column_view_sorter, "changed", G_CALLBACK (on_sorter_changed), self);

    g_signal_connect_swapped (self, "notify::model", G_CALLBACK (on_model_changed), self);

    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scrolled_window),
                                   GTK_WIDGET (self->view_ui));

    g_signal_connect_object (gtk_filechooser_preferences,
                             "changed::" NAUTILUS_PREFERENCES_SORT_DIRECTORIES_FIRST,
                             G_CALLBACK (update_sort_directories_first),
                             self,
                             G_CONNECT_SWAPPED);

    nautilus_list_base_set_zoom_level (NAUTILUS_LIST_BASE (self), get_default_zoom_level ());

    /* Set up tree expand/collapse shortcuts in capture phase otherwise they
     * would be handled by GtkListBase's cursor movement shortcuts. */
    controller = gtk_shortcut_controller_new ();
    gtk_widget_add_controller (GTK_WIDGET (self), controller);
    gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_CAPTURE);
    shortcut = gtk_shortcut_new (gtk_keyval_trigger_new (GDK_KEY_Left, 0),
                                 gtk_callback_action_new (tree_expander_shortcut_cb, GINT_TO_POINTER (GDK_KEY_Left), NULL));
    gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (controller), shortcut);
    shortcut = gtk_shortcut_new (gtk_keyval_trigger_new (GDK_KEY_Right, 0),
                                 gtk_callback_action_new (tree_expander_shortcut_cb, GINT_TO_POINTER (GDK_KEY_Right), NULL));
    gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (controller), shortcut);
}

static void
nautilus_list_view_dispose (GObject *object)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (object);
    NautilusViewModel *model = nautilus_list_base_get_model (NAUTILUS_LIST_BASE (self));

    g_clear_handle_id (&self->fold_idle_id, g_source_remove);
    g_clear_handle_id (&self->top_idle_id, g_source_remove);
    if (self->folded_model != NULL)
    {
        nautilus_view_model_set_group_folding (self->folded_model, NULL, NULL, NULL);
        g_clear_weak_pointer (&self->folded_model);
    }

    if (model != NULL)
    {
        GtkSorter *sorter = nautilus_view_model_get_sorter (model);

        /* We should unset the sorter if it references the view. */
        if (sorter == self->view_model_sorter)
        {
            nautilus_view_model_set_sorter (model, NULL);
        }
    }
    g_clear_object (&self->view_model_sorter);

    g_clear_object (&self->search_directory);

    g_signal_handlers_disconnect_by_func (nautilus_list_view_preferences,
                                          update_columns_settings_from_metadata_and_preferences,
                                          self);
    g_signal_handlers_disconnect_by_func (nautilus_list_view_preferences,
                                          nautilus_list_view_reload,
                                          self);

    g_clear_object (&self->file_path_base_location);
    g_clear_pointer (&self->factory_to_column_map, g_hash_table_destroy);

    g_signal_handlers_disconnect_by_func (gtk_column_view_get_sorter (self->view_ui), on_sorter_changed, self);

    G_OBJECT_CLASS (nautilus_list_view_parent_class)->dispose (object);
}

static void
nautilus_list_view_finalize (GObject *object)
{
    NautilusListView *self = NAUTILUS_LIST_VIEW (object);

    g_clear_pointer (&self->collapsed_groups, g_hash_table_unref);
    G_OBJECT_CLASS (nautilus_list_view_parent_class)->finalize (object);
}

static void
nautilus_list_view_class_init (NautilusListViewClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    NautilusListBaseClass *list_base_view_class = NAUTILUS_LIST_BASE_CLASS (klass);

    object_class->dispose = nautilus_list_view_dispose;
    object_class->finalize = nautilus_list_view_finalize;

    list_base_view_class->get_backing_item = real_get_backing_item;
    list_base_view_class->get_icon_size = real_get_icon_size;
    list_base_view_class->get_sort_state = real_get_sort_state;
    list_base_view_class->get_view_info = real_get_view_info;
    list_base_view_class->get_zoom_level = real_get_zoom_level;
    list_base_view_class->scroll_to = real_scroll_to;
    list_base_view_class->set_enable_rubberband = real_set_enable_rubberband;
    list_base_view_class->set_sort_state = real_set_sort_state;
    list_base_view_class->set_zoom_level = real_set_zoom_level;
    list_base_view_class->setup_directory = nautilus_list_view_setup_directory;

    signals[LOAD_SUBDIRECTORY] = g_signal_new ("load-subdirectory",
                                               G_TYPE_FROM_CLASS (klass),
                                               G_SIGNAL_RUN_LAST,
                                               0, NULL, NULL,
                                               g_cclosure_marshal_VOID__OBJECT,
                                               G_TYPE_NONE,
                                               1, NAUTILUS_TYPE_VIEW_ITEM);
    signals[UNLOAD_SUBDIRECTORY] = g_signal_new ("unload-subdirectory",
                                                 G_TYPE_FROM_CLASS (klass),
                                                 G_SIGNAL_RUN_LAST,
                                                 0, NULL, NULL,
                                                 g_cclosure_marshal_VOID__OBJECT,
                                                 G_TYPE_NONE,
                                                 1, NAUTILUS_TYPE_VIEW_ITEM);
    signals[FOLDING_CHANGED] = g_signal_new ("folding-changed",
                                             G_TYPE_FROM_CLASS (klass),
                                             G_SIGNAL_RUN_LAST,
                                             0, NULL, NULL, NULL,
                                             G_TYPE_NONE, 0);
}

NautilusListView *
nautilus_list_view_new (void)
{
    return g_object_new (NAUTILUS_TYPE_LIST_VIEW, NULL);
}
