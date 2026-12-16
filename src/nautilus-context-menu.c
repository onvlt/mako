/*
 * nautilus-context-menu.c: the right-click menus, laid out by the user
 *
 * The menus are still built as GNOME Files builds them; just before one
 * pops up, it is flattened into a list of items and separators, put in
 * the order the user chose in Preferences > Menu, its hidden items left
 * out, and cut into sections again at the separators.
 *
 * Items are known by an id: their "nautilus-menu-item" or "custom" name,
 * else their detailed action (view.copy, view.convert::video-mp4). The
 * layout is kept as a list of ids with "---" for separators (keys
 * menu-order-selection, menu-order-background), hidden ids in
 * menu-hidden-selection and menu-hidden-background.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "nautilus-context-menu"

#include "nautilus-context-menu.h"

#include <glib/gi18n.h>

#include "nautilus-convert.h"
#include "nautilus-labels.h"

#define SEPARATOR "---"

/* ------------------------------------------------------------- Items */

typedef struct
{
    char *id;               /* SEPARATOR for a separator */
    GMenuItem *item;        /* NULL for a separator */
} Entry;

static void
entry_free (Entry *entry)
{
    g_free (entry->id);
    g_clear_object (&entry->item);
    g_free (entry);
}

static char *
item_id (GMenuModel *model,
         int         i)
{
    char *value = NULL;

    if (g_menu_model_get_item_attribute (model, i, "nautilus-menu-item", "s", &value) ||
        g_menu_model_get_item_attribute (model, i, "custom", "s", &value))
    {
        return value;
    }
    if (g_menu_model_get_item_attribute (model, i, G_MENU_ATTRIBUTE_ACTION, "s", &value))
    {
        g_autoptr (GVariant) target = g_menu_model_get_item_attribute_value (model, i, G_MENU_ATTRIBUTE_TARGET,
                                                                             NULL);
        g_autofree char *action = value;

        return g_action_print_detailed_name (action, target);
    }
    if (g_menu_model_get_item_attribute (model, i, G_MENU_ATTRIBUTE_LABEL, "s", &value))
    {
        g_autofree char *label = value;

        return g_strconcat ("label:", label, NULL);
    }
    return g_strdup_printf ("item:%d", i);
}

static void
add_separator (GPtrArray *entries)
{
    Entry *last = entries->len > 0 ? g_ptr_array_index (entries, entries->len - 1) : NULL;

    if (last != NULL && g_strcmp0 (last->id, SEPARATOR) != 0)
    {
        Entry *entry = g_new0 (Entry, 1);

        entry->id = g_strdup (SEPARATOR);
        g_ptr_array_add (entries, entry);
    }
}

static void
flatten (GMenuModel *model,
         GPtrArray  *entries,
         GHashTable *seen)
{
    int n = g_menu_model_get_n_items (model);

    for (int i = 0; i < n; i++)
    {
        g_autoptr (GMenuModel) section = g_menu_model_get_item_link (model, i, G_MENU_LINK_SECTION);

        if (section != NULL)
        {
            add_separator (entries);
            flatten (section, entries, seen);
            add_separator (entries);
            continue;
        }

        Entry *entry = g_new0 (Entry, 1);
        g_autofree char *id = item_id (model, i);

        /* The same item twice (Open With… at the top and in Open). */
        entry->id = g_strdup (id);
        for (guint k = 2; g_hash_table_contains (seen, entry->id); k++)
        {
            g_free (entry->id);
            entry->id = g_strdup_printf ("%s#%u", id, k);
        }
        g_hash_table_add (seen, g_strdup (entry->id));
        entry->item = g_menu_item_new_from_model (model, i);
        g_ptr_array_add (entries, entry);
    }
}

static GPtrArray *
flatten_menu (GMenuModel *model)
{
    GPtrArray *entries = g_ptr_array_new_with_free_func ((GDestroyNotify) entry_free);
    g_autoptr (GHashTable) seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

    flatten (model, entries, seen);
    return entries;
}

/* ------------------------------------------------------------- Order */

static int
index_of (GPtrArray  *ids,
          const char *id)
{
    for (guint i = 0; i < ids->len; i++)
    {
        if (g_strcmp0 (g_ptr_array_index (ids, i), id) == 0)
        {
            return i;
        }
    }
    return -1;
}

/* @defaults (with separators) in the user's @order. */
static GPtrArray *
merge (const char * const *defaults,
       const char * const *order)
{
    GPtrArray *result = g_ptr_array_new_with_free_func (g_free);
    g_autoptr (GHashTable) known = g_hash_table_new (g_str_hash, g_str_equal);
    g_autoptr (GHashTable) placed = g_hash_table_new (g_str_hash, g_str_equal);
    guint n = defaults != NULL ? g_strv_length ((char **) defaults) : 0;

    if (order == NULL || order[0] == NULL)
    {
        for (guint i = 0; i < n; i++)
        {
            g_ptr_array_add (result, g_strdup (defaults[i]));
        }
        return result;
    }

    for (guint i = 0; i < n; i++)
    {
        g_hash_table_add (known, (gpointer) defaults[i]);
    }
    for (guint i = 0; order[i] != NULL; i++)
    {
        if (g_str_equal (order[i], SEPARATOR))
        {
            g_ptr_array_add (result, g_strdup (SEPARATOR));
        }
        else if (g_hash_table_contains (known, order[i]) && !g_hash_table_contains (placed, order[i]))
        {
            g_hash_table_add (placed, (gpointer) order[i]);
            g_ptr_array_add (result, g_strdup (order[i]));
        }
    }

    /* The rest after the item they follow by default. */
    for (guint i = 0; i < n; i++)
    {
        int at = 0;

        if (g_str_equal (defaults[i], SEPARATOR) || g_hash_table_contains (placed, defaults[i]))
        {
            continue;
        }
        for (int j = (int) i - 1; j >= 0; j--)
        {
            if (!g_str_equal (defaults[j], SEPARATOR) && g_hash_table_contains (placed, defaults[j]))
            {
                at = index_of (result, defaults[j]) + 1;
                break;
            }
        }
        g_ptr_array_insert (result, at, g_strdup (defaults[i]));
        g_hash_table_add (placed, (gpointer) defaults[i]);
    }

    return result;
}

GStrv
nautilus_context_menu_ordered (const char * const *defaults,
                               const char         *order_key)
{
    g_auto (GStrv) order = g_settings_get_strv (nautilus_flier_settings (), order_key);
    g_autoptr (GPtrArray) merged = merge (defaults, (const char * const *) order);

    g_ptr_array_add (merged, NULL);
    return (GStrv) g_ptr_array_steal (merged, NULL);
}

static char *
key_for (const char *what,
         const char *which)
{
    return g_strdup_printf ("menu-%s-%s", what, which);
}

GMenuModel *
nautilus_context_menu_apply (GMenuModel *model,
                             const char *which)
{
    GSettings *settings = nautilus_flier_settings ();
    g_autofree char *order_key = key_for ("order", which);
    g_autofree char *hidden_key = key_for ("hidden", which);
    g_auto (GStrv) order = g_settings_get_strv (settings, order_key);
    g_auto (GStrv) hidden = g_settings_get_strv (settings, hidden_key);
    g_autoptr (GPtrArray) entries = NULL;
    g_autoptr (GPtrArray) defaults = g_ptr_array_new ();
    g_autoptr (GHashTable) by_id = g_hash_table_new (g_str_hash, g_str_equal);
    g_autoptr (GPtrArray) layout = NULL;
    GMenu *menu;
    g_autoptr (GMenu) section = NULL;

    if (model == NULL || (order[0] == NULL && hidden[0] == NULL))
    {
        return model != NULL ? g_object_ref (model) : NULL;
    }

    entries = flatten_menu (model);
    for (guint i = 0; i < entries->len; i++)
    {
        Entry *entry = g_ptr_array_index (entries, i);

        g_ptr_array_add (defaults, entry->id);
        g_hash_table_insert (by_id, entry->id, entry);
    }
    g_ptr_array_add (defaults, NULL);
    layout = merge ((const char * const *) defaults->pdata, (const char * const *) order);

    menu = g_menu_new ();
    section = g_menu_new ();
    for (guint i = 0; i < layout->len; i++)
    {
        const char *id = g_ptr_array_index (layout, i);
        Entry *entry;

        if (g_str_equal (id, SEPARATOR))
        {
            if (g_menu_model_get_n_items (G_MENU_MODEL (section)) > 0)
            {
                g_menu_append_section (menu, NULL, G_MENU_MODEL (section));
                g_set_object (&section, g_menu_new ());
            }
            continue;
        }
        entry = g_hash_table_lookup (by_id, id);
        if (entry != NULL && !g_strv_contains ((const char * const *) hidden, id))
        {
            g_menu_append_item (section, entry->item);
        }
    }
    if (g_menu_model_get_n_items (G_MENU_MODEL (section)) > 0)
    {
        g_menu_append_section (menu, NULL, G_MENU_MODEL (section));
    }

    return G_MENU_MODEL (menu);
}

/* ------------------------------------------------------- Preferences */

/* Where an item shows, for the ones that don't show everywhere. */
static const struct
{
    const char *id;
    const char *title;      /* when the menu's own label says too little */
    const char *where;
} item_notes[] =
{
    { "rating-row", N_("Rating"), NULL },
    { "folder-color-row", N_("Folder Color"), N_("Folders") },
    { "open_in_view_submenu", N_("Open ▸"), N_("Submenu: new tab, new window, other app") },
    { "open_with_in_main_menu", NULL, N_("When the item has no app to open it") },
    { "scripts-submenu", N_("Scripts ▸"), N_("When there are scripts") },
    { "convert-submenu", N_("Convert To ▸"), N_("Pictures, videos, sound, documents") },
    { "resize-submenu", N_("Resize Image ▸"), N_("Pictures: small, medium, big") },
    { "rotate-submenu", N_("Rotate ▸"), N_("Pictures and videos, turned in place") },
    { "gdrive-submenu", N_("Google Drive ▸"), N_("Files in the Google Drive folder") },
    { "templates-submenu", N_("New Document ▸"), N_("When there are templates") },
    { "view.extract-here", NULL, N_("Archives") },
    { "view.extract-to", NULL, N_("Archives") },
    { "view.run-in-terminal", NULL, N_("Programs") },
    { "view.open-item-location", NULL, N_("Search, Recent and Starred") },
    { "view.mount-volume", NULL, N_("Drives") },
    { "view.unmount-volume", NULL, N_("Drives") },
    { "view.eject-volume", NULL, N_("Drives") },
    { "view.start-volume", NULL, N_("Drives") },
    { "view.stop-volume", NULL, N_("Drives") },
    { "view.detect-media", NULL, N_("Drives") },
    { "view.paste-into", NULL, N_("Folders") },
    { "view.set-as-wallpaper", NULL, N_("Pictures") },
    { "view.delete-from-trash", NULL, N_("Trash") },
    { "view.restore-from-trash", NULL, N_("Trash") },
    { "view.delete-permanently-menu-item", NULL, N_("Where there is no trash") },
    { "view.permanent-delete-permanently-menu-item", NULL, N_("With the permanent-delete setting") },
    { "view.remove-from-recent", NULL, N_("Recent") },
    { "view.unstar", NULL, N_("Starred") },
    { "view.copy-network-address", NULL, N_("Network") },
    { "view.remove-recent-server", NULL, N_("Network") },
    { "view.empty-trash", NULL, N_("Trash") },
    { "view.create-link", NULL, N_("After copying") },
    { "view.visible-columns", NULL, N_("List view") },
    { "view.visible-captions", NULL, N_("Grid view") },
    { "view.current-directory-console", NULL, N_("With a terminal app") },
};

static char *
plain_label (const char *label)
{
    GString *out = g_string_new (NULL);

    for (const char *p = label; *p != '\0'; p++)
    {
        if (*p != '_')
        {
            g_string_append_c (out, *p);
        }
    }
    return g_string_free (out, FALSE);
}

typedef struct
{
    char *id;
    char *title;
    char *where;
} CatalogItem;

static void
catalog_item_free (CatalogItem *item)
{
    g_free (item->id);
    g_free (item->title);
    g_free (item->where);
    g_free (item);
}

typedef struct
{
    GPtrArray *defaults;        /* ids, with separators, NULL-ended */
    GHashTable *items;          /* id -> CatalogItem */
} Catalog;

static void
catalog_free (Catalog *catalog)
{
    g_ptr_array_unref (catalog->defaults);
    g_hash_table_unref (catalog->items);
    g_free (catalog);
}

static Catalog *
catalog_for_menu (const char *which)
{
    g_autoptr (GtkBuilder) builder = gtk_builder_new_from_resource ("/org/gnome/nautilus/menu/nautilus-files-view-context-menus.ui");
    g_autofree char *name = g_strdup_printf ("%s-menu", which);
    GMenuModel *model = G_MENU_MODEL (gtk_builder_get_object (builder, name));
    g_autoptr (GPtrArray) entries = flatten_menu (model);
    Catalog *catalog = g_new0 (Catalog, 1);

    catalog->defaults = g_ptr_array_new_with_free_func (g_free);
    catalog->items = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify) catalog_item_free);

    for (guint i = 0; i < entries->len; i++)
    {
        Entry *entry = g_ptr_array_index (entries, i);
        CatalogItem *item;
        g_autofree char *label = NULL;
        g_autofree char *base = NULL;
        const char *hash;

        g_ptr_array_add (catalog->defaults, g_strdup (entry->id));
        if (entry->item == NULL)
        {
            continue;
        }

        item = g_new0 (CatalogItem, 1);
        item->id = g_strdup (entry->id);
        hash = strchr (entry->id, '#');
        base = hash != NULL ? g_strndup (entry->id, hash - entry->id) : g_strdup (entry->id);
        if (g_menu_item_get_attribute (entry->item, G_MENU_ATTRIBUTE_LABEL, "s", &label))
        {
            item->title = plain_label (label);
        }
        for (guint k = 0; k < G_N_ELEMENTS (item_notes); k++)
        {
            if (g_str_equal (item_notes[k].id, base))
            {
                if (item_notes[k].title != NULL)
                {
                    g_free (item->title);
                    item->title = g_strdup (_(item_notes[k].title));
                }
                if (item_notes[k].where != NULL)
                {
                    item->where = g_strdup (_(item_notes[k].where));
                }
            }
        }
        if (item->title == NULL)
        {
            item->title = g_strdup (entry->id);
        }
        g_hash_table_insert (catalog->items, item->id, item);
    }
    g_ptr_array_add (catalog->defaults, NULL);

    return catalog;
}

static Catalog *
catalog_for_convert (void)
{
    Catalog *catalog = g_new0 (Catalog, 1);

    catalog->defaults = g_ptr_array_new_with_free_func (g_free);
    catalog->items = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify) catalog_item_free);

    /* The defaults are the table's order: ask with an empty order. */
    for (guint i = 0; i < nautilus_convert_get_n_targets (); i++)
    {
        const char *id = nautilus_convert_target_id (i);
        CatalogItem *item = g_new0 (CatalogItem, 1);
        const char *missing = nautilus_convert_target_missing (id);

        item->id = g_strdup (id);
        item->title = nautilus_convert_target_title (id);
        item->where = missing != NULL ? g_strdup_printf (_("Needs %s"), missing) : NULL;
        g_hash_table_insert (catalog->items, item->id, item);
    }
    return catalog;
}

/* One list to put in order: a menu, or the Convert To formats. */
typedef struct
{
    AdwPreferencesGroup *group;
    GPtrArray *rows;
    Catalog *catalog;
    const char *which;          /* "selection", "background", NULL for Convert */
    char *order_key;
    char *hidden_key;
    GPtrArray *layout;          /* ids shown, in order */
    guint rebuild_id;
} Editor;

static void editor_rebuild (Editor *editor);

static void
editor_free (Editor *editor)
{
    g_clear_handle_id (&editor->rebuild_id, g_source_remove);
    g_ptr_array_unref (editor->rows);
    catalog_free (editor->catalog);
    g_free (editor->order_key);
    g_free (editor->hidden_key);
    g_clear_pointer (&editor->layout, g_ptr_array_unref);
    g_free (editor);
}

static void
save_layout (Editor *editor)
{
    g_ptr_array_add (editor->layout, NULL);
    g_settings_set_strv (nautilus_flier_settings (), editor->order_key,
                         (const char * const *) editor->layout->pdata);
    g_ptr_array_remove_index (editor->layout, editor->layout->len - 1);
}

static gboolean
rebuild_idle (gpointer data)
{
    Editor *editor = data;

    editor->rebuild_id = 0;
    editor_rebuild (editor);
    return G_SOURCE_REMOVE;
}

static void
schedule_rebuild (Editor *editor)
{
    if (editor->rebuild_id == 0)
    {
        editor->rebuild_id = g_idle_add (rebuild_idle, editor);
    }
}

static void
move_item (Editor *editor,
           guint   from,
           int     to)
{
    char *id;

    if (from >= editor->layout->len || to < 0 || to >= (int) editor->layout->len || (int) from == to)
    {
        return;
    }
    id = g_ptr_array_steal_index (editor->layout, from);
    g_ptr_array_insert (editor->layout, to, id);
    save_layout (editor);
}

static void
on_move_clicked (GtkButton *button,
                 Editor    *editor)
{
    guint index = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "index"));
    int step = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "step"));

    move_item (editor, index, (int) index + step);
}

static void
on_remove_separator (GtkButton *button,
                     Editor    *editor)
{
    guint index = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "index"));

    if (index < editor->layout->len)
    {
        g_ptr_array_remove_index (editor->layout, index);
        save_layout (editor);
    }
}

static void
on_shown_toggled (GtkSwitch  *toggle,
                  GParamSpec *pspec,
                  Editor     *editor)
{
    GSettings *settings = nautilus_flier_settings ();
    const char *id = g_object_get_data (G_OBJECT (toggle), "id");
    g_auto (GStrv) hidden = g_settings_get_strv (settings, editor->hidden_key);
    g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();
    gboolean shown = gtk_switch_get_active (toggle);
    g_auto (GStrv) result = NULL;

    if (shown != g_strv_contains ((const char * const *) hidden, id))
    {
        return;
    }
    for (guint i = 0; hidden[i] != NULL; i++)
    {
        if (!g_str_equal (hidden[i], id))
        {
            g_strv_builder_add (builder, hidden[i]);
        }
    }
    if (!shown)
    {
        g_strv_builder_add (builder, id);
    }
    result = g_strv_builder_end (builder);
    g_settings_set_strv (settings, editor->hidden_key, (const char * const *) result);
}

/* Dragging a row onto another moves it there. */
static GdkContentProvider *
on_drag_prepare (GtkDragSource *source,
                 double         x,
                 double         y,
                 GtkWidget     *row)
{
    guint index = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (row), "index"));
    g_autoptr (GdkPaintable) paintable = gtk_widget_paintable_new (row);

    gtk_drag_source_set_icon (source, paintable, (int) x, (int) y);
    return gdk_content_provider_new_typed (G_TYPE_UINT, index);
}

static gboolean
on_drop (GtkDropTarget *target,
         const GValue  *value,
         double         x,
         double         y,
         Editor        *editor)
{
    GtkWidget *row = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (target));
    guint to = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (row), "index"));
    guint from = g_value_get_uint (value);

    if (g_object_get_data (G_OBJECT (row), "editor") != editor)
    {
        return FALSE;
    }
    /* Rebuilt after the drop is over, not inside it. */
    g_ptr_array_insert (editor->layout, to, g_ptr_array_steal_index (editor->layout, from));
    save_layout (editor);
    return TRUE;
}

static GtkWidget *
move_button (Editor     *editor,
             const char *icon,
             const char *tooltip,
             guint       index,
             int         step)
{
    GtkWidget *button = gtk_button_new_from_icon_name (icon);

    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text (button, tooltip);
    g_object_set_data (G_OBJECT (button), "index", GUINT_TO_POINTER (index));
    g_object_set_data (G_OBJECT (button), "step", GINT_TO_POINTER (step));
    g_signal_connect (button, "clicked", G_CALLBACK (on_move_clicked), editor);
    if ((step < 0 && index == 0) || (step > 0 && index + 1 >= editor->layout->len))
    {
        gtk_widget_set_sensitive (button, FALSE);
    }
    return button;
}

static void
editor_rebuild (Editor *editor)
{
    g_auto (GStrv) hidden = g_settings_get_strv (nautilus_flier_settings (), editor->hidden_key);
    g_auto (GStrv) order = g_settings_get_strv (nautilus_flier_settings (), editor->order_key);

    for (guint i = 0; i < editor->rows->len; i++)
    {
        adw_preferences_group_remove (editor->group, g_ptr_array_index (editor->rows, i));
    }
    g_ptr_array_set_size (editor->rows, 0);

    g_clear_pointer (&editor->layout, g_ptr_array_unref);
    if (editor->which != NULL)
    {
        editor->layout = merge ((const char * const *) editor->catalog->defaults->pdata,
                                (const char * const *) order);
    }
    else
    {
        g_autoptr (GPtrArray) defaults = g_ptr_array_new ();

        for (guint i = 0; i < nautilus_convert_get_n_targets (); i++)
        {
            g_ptr_array_add (defaults, (gpointer) nautilus_convert_target_id (i));
        }
        g_ptr_array_add (defaults, NULL);
        /* nautilus_convert_target_id() is in the user's order already. */
        editor->layout = merge ((const char * const *) defaults->pdata, NULL);
    }

    for (guint i = 0; i < editor->layout->len; i++)
    {
        const char *id = g_ptr_array_index (editor->layout, i);
        gboolean separator = g_str_equal (id, SEPARATOR);
        CatalogItem *item = separator ? NULL : g_hash_table_lookup (editor->catalog->items, id);
        GtkWidget *row = adw_action_row_new ();
        GtkWidget *handle = gtk_image_new_from_icon_name ("list-drag-handle-symbolic");
        GtkDragSource *source = gtk_drag_source_new ();
        GtkDropTarget *drop = gtk_drop_target_new (G_TYPE_UINT, GDK_ACTION_MOVE);

        if (!separator && item == NULL)
        {
            g_object_ref_sink (row);
            g_object_unref (row);
            continue;
        }

        g_object_set_data (G_OBJECT (row), "index", GUINT_TO_POINTER (i));
        g_object_set_data (G_OBJECT (row), "editor", editor);
        gtk_widget_add_css_class (handle, "dim-label");
        adw_action_row_add_prefix (ADW_ACTION_ROW (row), handle);

        if (separator)
        {
            GtkWidget *remove = gtk_button_new_from_icon_name ("edit-delete-symbolic");

            adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), _("Separator"));
            gtk_widget_add_css_class (row, "menu-separator-row");
            gtk_widget_add_css_class (remove, "flat");
            gtk_widget_set_valign (remove, GTK_ALIGN_CENTER);
            gtk_widget_set_tooltip_text (remove, _("Remove Separator"));
            g_object_set_data (G_OBJECT (remove), "index", GUINT_TO_POINTER (i));
            g_signal_connect (remove, "clicked", G_CALLBACK (on_remove_separator), editor);
            adw_action_row_add_suffix (ADW_ACTION_ROW (row), move_button (editor, "go-up-symbolic", _("Move Up"), i, -1));
            adw_action_row_add_suffix (ADW_ACTION_ROW (row), move_button (editor, "go-down-symbolic", _("Move Down"), i, 1));
            adw_action_row_add_suffix (ADW_ACTION_ROW (row), remove);
        }
        else
        {
            GtkWidget *toggle = gtk_switch_new ();

            adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
            adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), item->title);
            if (item->where != NULL)
            {
                adw_action_row_set_subtitle (ADW_ACTION_ROW (row), item->where);
            }
            gtk_widget_set_valign (toggle, GTK_ALIGN_CENTER);
            gtk_switch_set_active (GTK_SWITCH (toggle), !g_strv_contains ((const char * const *) hidden, id));
            g_object_set_data_full (G_OBJECT (toggle), "id", g_strdup (id), g_free);
            g_signal_connect (toggle, "notify::active", G_CALLBACK (on_shown_toggled), editor);
            adw_action_row_add_suffix (ADW_ACTION_ROW (row), move_button (editor, "go-up-symbolic", _("Move Up"), i, -1));
            adw_action_row_add_suffix (ADW_ACTION_ROW (row), move_button (editor, "go-down-symbolic", _("Move Down"), i, 1));
            adw_action_row_add_suffix (ADW_ACTION_ROW (row), toggle);
            adw_action_row_set_activatable_widget (ADW_ACTION_ROW (row), toggle);
        }

        gtk_drag_source_set_actions (source, GDK_ACTION_MOVE);
        g_signal_connect (source, "prepare", G_CALLBACK (on_drag_prepare), row);
        gtk_widget_add_controller (row, GTK_EVENT_CONTROLLER (source));
        g_signal_connect (drop, "drop", G_CALLBACK (on_drop), editor);
        gtk_widget_add_controller (row, GTK_EVENT_CONTROLLER (drop));
        gtk_widget_set_cursor_from_name (handle, "grab");

        adw_preferences_group_add (editor->group, row);
        g_ptr_array_add (editor->rows, row);
    }
}

static void
on_setting_changed (GSettings  *settings,
                    const char *key,
                    GtkWidget  *group)
{
    schedule_rebuild (g_object_get_data (G_OBJECT (group), "editor"));
}

static void
on_reset (GtkButton *button,
          Editor    *editor)
{
    g_settings_reset (nautilus_flier_settings (), editor->order_key);
    g_settings_reset (nautilus_flier_settings (), editor->hidden_key);
}

static void
on_add_separator (GtkButton *button,
                  Editor    *editor)
{
    g_ptr_array_insert (editor->layout, 0, g_strdup (SEPARATOR));
    save_layout (editor);
}

static GtkWidget *
editor_new (const char *title,
            const char *description,
            const char *which)
{
    Editor *editor = g_new0 (Editor, 1);
    GtkWidget *group = adw_preferences_group_new ();
    GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *button;
    g_autofree char *changed_order = NULL;
    g_autofree char *changed_hidden = NULL;

    editor->group = ADW_PREFERENCES_GROUP (group);
    editor->rows = g_ptr_array_new ();
    editor->which = which;
    if (which != NULL)
    {
        editor->catalog = catalog_for_menu (which);
        editor->order_key = key_for ("order", which);
        editor->hidden_key = key_for ("hidden", which);
    }
    else
    {
        editor->catalog = catalog_for_convert ();
        editor->order_key = g_strdup ("convert-order");
        editor->hidden_key = g_strdup ("convert-hidden");
    }
    g_object_set_data_full (G_OBJECT (group), "editor", editor, (GDestroyNotify) editor_free);

    adw_preferences_group_set_title (editor->group, title);
    adw_preferences_group_set_description (editor->group, description);

    if (which != NULL)
    {
        button = gtk_button_new_from_icon_name ("list-add-symbolic");
        gtk_widget_add_css_class (button, "flat");
        gtk_widget_set_tooltip_text (button, _("Add a Separator at the Top"));
        g_signal_connect (button, "clicked", G_CALLBACK (on_add_separator), editor);
        gtk_box_append (GTK_BOX (buttons), button);
    }
    button = gtk_button_new_from_icon_name ("edit-undo-symbolic");
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_tooltip_text (button, _("Reset to the Default Order"));
    g_signal_connect (button, "clicked", G_CALLBACK (on_reset), editor);
    gtk_box_append (GTK_BOX (buttons), button);
    adw_preferences_group_set_header_suffix (editor->group, buttons);

    changed_order = g_strconcat ("changed::", editor->order_key, NULL);
    changed_hidden = g_strconcat ("changed::", editor->hidden_key, NULL);
    g_signal_connect_object (nautilus_flier_settings (), changed_order,
                             G_CALLBACK (on_setting_changed), group, G_CONNECT_DEFAULT);
    g_signal_connect_object (nautilus_flier_settings (), changed_hidden,
                             G_CALLBACK (on_setting_changed), group, G_CONNECT_DEFAULT);

    editor_rebuild (editor);
    return group;
}

GtkWidget *
nautilus_context_menu_preferences_page_new (void)
{
    GtkWidget *page = adw_preferences_page_new ();

    adw_preferences_page_set_title (ADW_PREFERENCES_PAGE (page), _("Menu"));
    adw_preferences_page_set_icon_name (ADW_PREFERENCES_PAGE (page), "open-menu-symbolic");
    adw_preferences_page_set_name (ADW_PREFERENCES_PAGE (page), "menu");
    adw_preferences_page_set_description (ADW_PREFERENCES_PAGE (page),
                                          _("Turn off what you don't use and drag the rest into your order. "
                                            "Separators split the menu into groups. Many items show only where "
                                            "they apply, as noted under them."));

    adw_preferences_page_add (ADW_PREFERENCES_PAGE (page), ADW_PREFERENCES_GROUP (
                                  editor_new (_("Files Menu"), _("Right-click on files and folders"), "selection")));
    adw_preferences_page_add (ADW_PREFERENCES_PAGE (page), ADW_PREFERENCES_GROUP (
                                  editor_new (_("Convert To and Resize"), _("The formats and sizes offered, when they fit the files"), NULL)));
    adw_preferences_page_add (ADW_PREFERENCES_PAGE (page), ADW_PREFERENCES_GROUP (
                                  editor_new (_("Folder Menu"), _("Right-click on empty space"), "background")));

    return page;
}
