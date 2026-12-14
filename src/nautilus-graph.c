/*
 * nautilus-graph.c: the Graph view (experimental)
 *
 * The folder a tab is in, as a tree of its subfolders on an endless
 * canvas, read from left to right, down to a depth set in the toolbar.
 * A folder with many subfolders lays the ones without subfolders of their
 * own out in several columns. Any folder can be folded or unfolded by
 * itself, or opened in place as a card that shows its files. A column on
 * the right lists what is in the selected folder.
 *
 * The tree arranges itself until a node is dragged; Arrange tidies it up
 * again. Shift+drag from node to node draws a link of one's own. Folds,
 * cards and links are shared by every graph; where nodes were dragged to
 * is kept per folder. All of it lives in ~/.config/mako/graph.json.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "nautilus-graph"

#include "nautilus-graph.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <math.h>

#include "nautilus-application.h"
#include "nautilus-bookmark-list.h"
#include "nautilus-columns.h"
#include "nautilus-enums.h"
#include "nautilus-file.h"
#include "nautilus-icon-info.h"
#include "nautilus-image.h"
#include "nautilus-labels.h"
#include "nautilus-metadata.h"
#include "nautilus-mime-actions.h"
#include "nautilus-window.h"
#include "nautilus-window-slot.h"

#define MIN_ZOOM 0.15
#define MAX_ZOOM 3.0
#define READABLE_ZOOM 0.6 /* fitting never goes below this on its own */
#define MIN_DEPTH 1
#define MAX_DEPTH 4
#define MAX_CHILDREN 60   /* subfolders shown per folder; the rest is a "+N" */
#define MAX_NODES 500
#define COLUMN_GAP (56.0 * gap_scale ())  /* between one level and the next */
#define ROW_GAP (8.0 * gap_scale ())      /* between siblings */
#define PACK_MIN 9        /* this many plain subfolders go into several columns */
#define PACK_GAP (18.0 * gap_scale ())    /* between those columns */
#define BENTO_GAP (8.0 * gap_scale ())    /* between folders in a row of a bento block */
#define GROUP_GAP (16.0 * gap_scale ())   /* between such a block and the folders after it */
#define CARD_ITEMS 9      /* files in a card in the graph */
#define CARD_COLUMNS 3
#define CARD_ICON 64
#define TYPEAHEAD_US (900 * 1000)
#define PREVIEW_ITEMS 24  /* items in a folder's preview popover */
#define PREVIEW_ICON 56
#define ANIMATION_US (320 * G_USEC_PER_SEC / 1000)

/* ------------------------------------------------------------------ Store */


/* Options, from the bottom bar while the Graph view is shown. Read often
 * while laying out, so kept until one changes. */
static GHashTable *option_cache;

static gboolean
graph_option (const char *key)
{
    gpointer value;

    if (option_cache == NULL)
    {
        option_cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    }
    if (!g_hash_table_lookup_extended (option_cache, key, NULL, &value))
    {
        value = GINT_TO_POINTER (g_settings_get_boolean (nautilus_flier_settings (), key));
        g_hash_table_insert (option_cache, g_strdup (key), value);
    }
    return GPOINTER_TO_INT (value);
}

static double
gap_scale (void)
{
    return graph_option ("graph-compact") ? 0.6 : 1.0;
}

typedef struct
{
    double x, y;
    double from_x, from_y, to_x, to_y;  /* while arranging */
} Pos;

typedef struct
{
    char *a, *b;
} Link;

typedef struct
{
    GPtrArray *names;  /* the subfolders' names, sorted */
} Listing;

typedef struct
{
    char *name;
    char *content_type;
    gboolean dir;
} Entry;

/* One folder's graph: where its nodes are. */
typedef struct
{
    gboolean free;          /* a node was dragged: stop arranging by itself */
    GHashTable *positions;  /* uri → Pos*, also of nodes gone, so they come back in place */
} View;

static struct
{
    gboolean loaded;
    GHashTable *views;      /* root uri → View* */
    GPtrArray *links;       /* Link*, user-drawn */
    GHashTable *folds;      /* uri → GINT_TO_POINTER (1 open, 2 folded), set by hand */
    GHashTable *cards;      /* uris of folders opened in place */
    int depth;              /* levels of subfolders under the folder */
    guint save_id;
    GList *graphs;          /* every NautilusGraph, to redraw them together */
    GHashTable *listings;   /* uri → Listing*, read this showing */
    GHashTable *reading;    /* uri → TRUE while being read */
    GHashTable *contents;   /* uri → GPtrArray of Entry*, for cards */
    GHashTable *contents_reading;
} store;

static void
link_free (Link *link)
{
    g_free (link->a);
    g_free (link->b);
    g_free (link);
}

static void
listing_free (Listing *listing)
{
    g_ptr_array_unref (listing->names);
    g_free (listing);
}

static void
entry_free (Entry *entry)
{
    g_free (entry->name);
    g_free (entry->content_type);
    g_free (entry);
}

static void
view_free (View *view)
{
    g_hash_table_unref (view->positions);
    g_free (view);
}

static View *
store_view (const char *root_uri)
{
    View *view = g_hash_table_lookup (store.views, root_uri);

    if (view == NULL)
    {
        view = g_new0 (View, 1);
        view->positions = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
        g_hash_table_insert (store.views, g_strdup (root_uri), view);
    }
    return view;
}

static char *
store_path (void)
{
    return g_build_filename (g_get_user_config_dir (), "mako", "graph.json", NULL);
}

static void
load_positions (View       *view,
                JsonObject *nodes)
{
    g_autoptr (GList) uris = json_object_get_members (nodes);

    for (GList *l = uris; l != NULL; l = l->next)
    {
        JsonNode *value = json_object_get_member (nodes, l->data);
        JsonArray *xy;
        Pos *pos;

        if (!JSON_NODE_HOLDS_ARRAY (value) ||
            json_array_get_length (xy = json_node_get_array (value)) != 2)
        {
            continue;
        }
        pos = g_new0 (Pos, 1);
        pos->x = json_array_get_double_element (xy, 0);
        pos->y = json_array_get_double_element (xy, 1);
        g_hash_table_insert (view->positions, g_strdup (l->data), pos);
    }
}

static void
store_load (void)
{
    g_autofree char *path = store_path ();
    g_autoptr (JsonParser) parser = json_parser_new ();
    JsonObject *root;

    if (store.loaded)
    {
        return;
    }
    store.loaded = TRUE;
    store.views = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) view_free);
    store.links = g_ptr_array_new_with_free_func ((GDestroyNotify) link_free);
    store.folds = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    store.cards = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    store.listings = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) listing_free);
    store.reading = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    store.contents = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_ptr_array_unref);
    store.contents_reading = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    store.depth = 2;

    if (!g_file_test (path, G_FILE_TEST_EXISTS) ||
        !json_parser_load_from_file (parser, path, NULL) ||
        !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    {
        return;
    }
    root = json_node_get_object (json_parser_get_root (parser));

    /* Version 2 was the bookmark graph: only its links and folds carry over. */
    if (json_object_get_int_member_with_default (root, "version", 0) >= 3)
    {
        store.depth = CLAMP (json_object_get_int_member_with_default (root, "depth", 2), MIN_DEPTH, MAX_DEPTH);
    }

    if (json_object_has_member (root, "views") &&
        JSON_NODE_HOLDS_OBJECT (json_object_get_member (root, "views")))
    {
        JsonObject *views = json_object_get_object_member (root, "views");
        g_autoptr (GList) uris = json_object_get_members (views);

        for (GList *l = uris; l != NULL; l = l->next)
        {
            JsonNode *value = json_object_get_member (views, l->data);
            JsonObject *object;
            View *view;

            if (!JSON_NODE_HOLDS_OBJECT (value))
            {
                continue;
            }
            object = json_node_get_object (value);
            view = store_view (l->data);
            view->free = json_object_get_boolean_member_with_default (object, "free", FALSE);
            if (json_object_has_member (object, "nodes") &&
                JSON_NODE_HOLDS_OBJECT (json_object_get_member (object, "nodes")))
            {
                load_positions (view, json_object_get_object_member (object, "nodes"));
            }
        }
    }

    if (json_object_has_member (root, "links") &&
        JSON_NODE_HOLDS_ARRAY (json_object_get_member (root, "links")))
    {
        JsonArray *links = json_object_get_array_member (root, "links");

        for (guint i = 0; i < json_array_get_length (links); i++)
        {
            JsonNode *value = json_array_get_element (links, i);
            JsonArray *pair;
            Link *link;

            if (!JSON_NODE_HOLDS_ARRAY (value) ||
                json_array_get_length (pair = json_node_get_array (value)) != 2)
            {
                continue;
            }
            link = g_new0 (Link, 1);
            link->a = g_strdup (json_array_get_string_element (pair, 0));
            link->b = g_strdup (json_array_get_string_element (pair, 1));
            if (link->a == NULL || link->b == NULL)
            {
                link_free (link);
                continue;
            }
            g_ptr_array_add (store.links, link);
        }
    }

    if (json_object_has_member (root, "folds") &&
        JSON_NODE_HOLDS_OBJECT (json_object_get_member (root, "folds")))
    {
        JsonObject *folds = json_object_get_object_member (root, "folds");
        g_autoptr (GList) uris = json_object_get_members (folds);

        for (GList *l = uris; l != NULL; l = l->next)
        {
            g_hash_table_insert (store.folds, g_strdup (l->data),
                                 GINT_TO_POINTER (json_object_get_boolean_member (folds, l->data) ? 1 : 2));
        }
    }

    if (json_object_has_member (root, "cards") &&
        JSON_NODE_HOLDS_ARRAY (json_object_get_member (root, "cards")))
    {
        JsonArray *cards = json_object_get_array_member (root, "cards");

        for (guint i = 0; i < json_array_get_length (cards); i++)
        {
            const char *uri = json_array_get_string_element (cards, i);

            if (uri != NULL)
            {
                g_hash_table_add (store.cards, g_strdup (uri));
            }
        }
    }
}

static gboolean
store_save_now (gpointer user_data)
{
    g_autofree char *path = store_path ();
    g_autofree char *dir = g_path_get_dirname (path);
    g_autoptr (JsonBuilder) builder = json_builder_new ();
    g_autoptr (JsonGenerator) generator = json_generator_new ();
    g_autoptr (JsonNode) root = NULL;
    g_autoptr (GError) error = NULL;
    GHashTableIter iter;
    gpointer key, value;

    store.save_id = 0;

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "version");
    json_builder_add_int_value (builder, 3);
    json_builder_set_member_name (builder, "depth");
    json_builder_add_int_value (builder, store.depth);

    /* Only graphs arranged by hand: the others arrange themselves again. */
    json_builder_set_member_name (builder, "views");
    json_builder_begin_object (builder);
    g_hash_table_iter_init (&iter, store.views);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        View *view = value;
        GHashTableIter nodes;
        gpointer uri, pos_data;

        if (!view->free)
        {
            continue;
        }
        json_builder_set_member_name (builder, key);
        json_builder_begin_object (builder);
        json_builder_set_member_name (builder, "free");
        json_builder_add_boolean_value (builder, TRUE);
        json_builder_set_member_name (builder, "nodes");
        json_builder_begin_object (builder);
        g_hash_table_iter_init (&nodes, view->positions);
        while (g_hash_table_iter_next (&nodes, &uri, &pos_data))
        {
            Pos *pos = pos_data;

            json_builder_set_member_name (builder, uri);
            json_builder_begin_array (builder);
            json_builder_add_double_value (builder, round (pos->x));
            json_builder_add_double_value (builder, round (pos->y));
            json_builder_end_array (builder);
        }
        json_builder_end_object (builder);
        json_builder_end_object (builder);
    }
    json_builder_end_object (builder);

    json_builder_set_member_name (builder, "links");
    json_builder_begin_array (builder);
    for (guint i = 0; i < store.links->len; i++)
    {
        Link *link = g_ptr_array_index (store.links, i);

        json_builder_begin_array (builder);
        json_builder_add_string_value (builder, link->a);
        json_builder_add_string_value (builder, link->b);
        json_builder_end_array (builder);
    }
    json_builder_end_array (builder);

    json_builder_set_member_name (builder, "folds");
    json_builder_begin_object (builder);
    g_hash_table_iter_init (&iter, store.folds);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        json_builder_set_member_name (builder, key);
        json_builder_add_boolean_value (builder, GPOINTER_TO_INT (value) == 1);
    }
    json_builder_end_object (builder);

    json_builder_set_member_name (builder, "cards");
    json_builder_begin_array (builder);
    g_hash_table_iter_init (&iter, store.cards);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        json_builder_add_string_value (builder, key);
    }
    json_builder_end_array (builder);
    json_builder_end_object (builder);

    root = json_builder_get_root (builder);
    json_generator_set_root (generator, root);
    json_generator_set_pretty (generator, TRUE);
    g_mkdir_with_parents (dir, 0700);
    if (!json_generator_to_file (generator, path, &error))
    {
        g_warning ("Could not save the graph: %s", error->message);
    }
    return G_SOURCE_REMOVE;
}

static void
store_save (void)
{
    if (store.save_id == 0)
    {
        store.save_id = g_timeout_add_seconds (1, store_save_now, NULL);
    }
}

static int
store_find_link (const char *a,
                 const char *b)
{
    for (guint i = 0; i < store.links->len; i++)
    {
        Link *link = g_ptr_array_index (store.links, i);

        if ((g_str_equal (link->a, a) && g_str_equal (link->b, b)) ||
            (g_str_equal (link->a, b) && g_str_equal (link->b, a)))
        {
            return i;
        }
    }
    return -1;
}

static void store_redraw_all (void);
static void store_rebuild_all (void);

/* ------------------------------------------------------- Reading folders */

static int
compare_names (gconstpointer a,
               gconstpointer b,
               gpointer      user_data)
{
    g_autofree char *ka = g_utf8_collate_key_for_filename (*(char **) a, -1);
    g_autofree char *kb = g_utf8_collate_key_for_filename (*(char **) b, -1);

    return strcmp (ka, kb);
}

static void
read_folder_thread (GTask        *task,
                    gpointer      source,
                    gpointer      data,
                    GCancellable *cancellable)
{
    g_autoptr (GFileEnumerator) enumerator = NULL;
    GPtrArray *names = g_ptr_array_new_with_free_func (g_free);
    GFileInfo *info;
    guint seen = 0;

    enumerator = g_file_enumerate_children (G_FILE (source),
                                            G_FILE_ATTRIBUTE_STANDARD_NAME ","
                                            G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                                            G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
                                            G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP,
                                            G_FILE_QUERY_INFO_NONE, cancellable, NULL);
    /* A folder of a million files gets a look at its first few thousand. */
    while (enumerator != NULL && seen++ < 5000 &&
           (info = g_file_enumerator_next_file (enumerator, cancellable, NULL)) != NULL)
    {
        if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY &&
            !g_file_info_get_is_hidden (info) && !g_file_info_get_is_backup (info))
        {
            g_ptr_array_add (names, g_strdup (g_file_info_get_name (info)));
        }
        g_object_unref (info);
    }
    g_ptr_array_sort_with_data (names, compare_names, NULL);
    g_task_return_pointer (task, names, (GDestroyNotify) g_ptr_array_unref);
}

static void
on_folder_read (GObject      *source,
                GAsyncResult *result,
                gpointer      user_data)
{
    g_autofree char *uri = user_data;
    Listing *listing = g_new0 (Listing, 1);

    listing->names = g_task_propagate_pointer (G_TASK (result), NULL);
    if (listing->names == NULL)
    {
        listing->names = g_ptr_array_new_with_free_func (g_free);
    }
    g_hash_table_remove (store.reading, uri);
    g_hash_table_insert (store.listings, g_strdup (uri), listing);
    store_rebuild_all ();
}

/* The subfolders of @location, or NULL while they are read. */
static Listing *
get_listing (GFile      *location,
             const char *uri)
{
    Listing *listing = g_hash_table_lookup (store.listings, uri);

    if (listing == NULL && !g_hash_table_contains (store.reading, uri))
    {
        g_autoptr (GTask) task = g_task_new (location, NULL, on_folder_read, g_strdup (uri));

        g_hash_table_add (store.reading, g_strdup (uri));
        g_task_run_in_thread (task, read_folder_thread);
    }
    return listing;
}

/* Folders first, then by name as people read it. */
static int
compare_entries (gconstpointer a,
                 gconstpointer b,
                 gpointer      user_data)
{
    const Entry *ea = *(Entry **) a, *eb = *(Entry **) b;
    g_autofree char *ka = NULL;
    g_autofree char *kb = NULL;

    if (ea->dir != eb->dir)
    {
        return ea->dir ? -1 : 1;
    }
    ka = g_utf8_collate_key_for_filename (ea->name, -1);
    kb = g_utf8_collate_key_for_filename (eb->name, -1);
    return strcmp (ka, kb);
}

static void
read_contents_thread (GTask        *task,
                      gpointer      source,
                      gpointer      data,
                      GCancellable *cancellable)
{
    g_autoptr (GFileEnumerator) enumerator = NULL;
    GPtrArray *entries = g_ptr_array_new_with_free_func ((GDestroyNotify) entry_free);
    GFileInfo *info;
    guint seen = 0;

    enumerator = g_file_enumerate_children (G_FILE (source),
                                            G_FILE_ATTRIBUTE_STANDARD_NAME ","
                                            G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                                            G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
                                            G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
                                            G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP,
                                            G_FILE_QUERY_INFO_NONE, cancellable, NULL);
    while (enumerator != NULL && seen++ < 20000 &&
           (info = g_file_enumerator_next_file (enumerator, cancellable, NULL)) != NULL)
    {
        if (!g_file_info_get_is_hidden (info) && !g_file_info_get_is_backup (info))
        {
            Entry *entry = g_new0 (Entry, 1);

            entry->name = g_strdup (g_file_info_get_name (info));
            entry->dir = g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY;
            entry->content_type = g_strdup (g_file_info_get_content_type (info));
            g_ptr_array_add (entries, entry);
        }
        g_object_unref (info);
    }
    g_ptr_array_sort_with_data (entries, compare_entries, NULL);
    g_task_return_pointer (task, entries, (GDestroyNotify) g_ptr_array_unref);
}

static void
on_card_contents_read (GObject      *source,
                       GAsyncResult *result,
                       gpointer      user_data)
{
    g_autofree char *uri = user_data;
    GPtrArray *entries = g_task_propagate_pointer (G_TASK (result), NULL);

    if (entries == NULL)
    {
        entries = g_ptr_array_new_with_free_func ((GDestroyNotify) entry_free);
    }
    g_hash_table_remove (store.contents_reading, uri);
    g_hash_table_insert (store.contents, g_strdup (uri), entries);
    store_rebuild_all ();
}

/* Everything in @location, for its card, or NULL while it is read. */
static GPtrArray *
get_contents (GFile      *location,
              const char *uri)
{
    GPtrArray *entries = g_hash_table_lookup (store.contents, uri);

    if (entries == NULL && !g_hash_table_contains (store.contents_reading, uri))
    {
        g_autoptr (GTask) task = g_task_new (location, NULL, on_card_contents_read, g_strdup (uri));

        g_hash_table_add (store.contents_reading, g_strdup (uri));
        g_task_run_in_thread (task, read_contents_thread);
    }
    return entries;
}

/* The icon a file of @content_type gets, or a folder's. */
static GdkPaintable *
entry_paintable (const Entry *entry,
                 int          size,
                 int          scale)
{
    g_autoptr (GIcon) icon = NULL;
    g_autoptr (NautilusIconInfo) info = NULL;

    if (entry->dir)
    {
        icon = g_themed_icon_new ("folder");
    }
    else if (entry->content_type != NULL)
    {
        icon = g_content_type_get_icon (entry->content_type);
    }
    else
    {
        icon = g_themed_icon_new ("text-x-generic");
    }
    info = nautilus_icon_info_lookup (icon, size, scale);
    return nautilus_icon_info_get_paintable (info);
}

/* ------------------------------------------------------------------ Graph */

typedef struct Node Node;
struct Node
{
    char *uri;
    char *name;
    GFile *location;
    int level;        /* 0 for the folder the graph shows, 1 for its subfolders… */
    Node *parent;
    GPtrArray *kids;  /* Node*, by name */
    guint more;       /* subfolders not shown */
    gboolean known;   /* its subfolders have been read */
    gboolean fresh;   /* had no position when it came */
    gboolean packed;  /* one of a block of plain subfolders in columns */
    gboolean card;    /* opened in place, with its files */
    int order;        /* among its siblings, as laid out */
    GtkWidget *widget;
    GtkWidget *image;
    NautilusFile *file;  /* for the icon the files show, in the folder's color */
    int w, h;
};

typedef enum
{
    DRAG_NONE,
    DRAG_NODE,
    DRAG_LINK,
    DRAG_BAND,  /* a selection box */
    DRAG_TRAY,  /* a block of plain folders, by its background */
} DragKind;

struct _NautilusGraph
{
    GtkWidget parent_instance;

    NautilusWindowSlot *slot;  /* weak */
    NautilusBookmarkList *bookmarks;
    gboolean active;           /* the tab is in the Graph view */
    GFile *root;               /* the folder shown */
    char *root_uri;
    View *view;
    char *pending_select;      /* gone up: the folder come from, selected once it is on the graph */

    GtkWidget *toolbar;
    GtkWidget *title;
    GtkWidget *depth_label;
    GtkWidget *columns_scale;
    NautilusWindowSlot *linked;  /* the tab beside that follows the graph */
    gboolean linked_dismissed;   /* closed by hand: not again until shown anew */
    gboolean from_linked;        /* selecting because the tab moved */
    char *pushed;                /* what the tab was last sent to: only a change moves it */
    guint linked_hide_id;        /* hiding or showing the tab with the graph */
    guint linked_side_id;        /* noting where the tab was moved to */
    GtkWidget *columns_label;
    gboolean syncing_columns;
    GtkWidget *empty;

    /* The column on the right: what is in the selected folder. */
    GtkWidget *panel_toggle;
    char *selected_entry;      /* uri of the file picked in a card */

    GString *typeahead;
    gint64 typeahead_time;

    GPtrArray *nodes;       /* Node*, parents before their children */
    GHashTable *by_uri;     /* uri → Node*, of nodes */
    Node *selected;         /* the one menus, keys and the column act on */
    GHashTable *selection;  /* uris of every selected node */
    guint rebuild_id;

    double pan_x, pan_y, zoom;
    gboolean fit_pending;
    gboolean view_moved;  /* panned or zoomed since shown: no more fitting */
    gboolean settled;     /* worked in since shown: the tree stays put around what changed */
    char *reveal_uri;     /* unfolded or opened: brought into sight once laid out */
    double pointer_x, pointer_y;
    double zoom_gesture_start;
    double pan_from_x, pan_from_y;
    gboolean panning;

    DragKind drag;
    Node *drag_node;
    double tray_last_x, tray_last_y;
    double drag_from_x, drag_from_y;
    double link_x, link_y;
    double band_x0, band_y0, band_x1, band_y1;
    GHashTable *band_base;  /* the selection a Shift/Ctrl box adds to */
    gboolean moved;

    guint tick_id;
    gint64 animation_start;

    /* A folder's contents, in a popover at its node (Alt+double-click). */
    GtkWidget *preview;
    char *preview_uri;
    GPtrArray *preview_items;  /* PreviewItem* */
    GCancellable *preview_cancellable;
};

typedef struct
{
    NautilusGraph *graph;
    NautilusFile *file;
    GtkWidget *image;
} PreviewItem;

G_DEFINE_FINAL_TYPE (NautilusGraph, nautilus_graph, GTK_TYPE_WIDGET)

static void close_preview (NautilusGraph *self);
static gboolean point_preview (NautilusGraph *self);
static void sync_panel (NautilusGraph *self);
static Node *kid_by_order (Node *parent, int order);
static void notify_inspector (NautilusGraph *self);
static void fit_view (NautilusGraph *self, gboolean readable);
static void show_subtree (NautilusGraph *self, Node *node);
static void on_file_ready (NautilusFile *file,
                           gpointer      data);

static void
node_free (Node *node)
{
    if (node->file != NULL)
    {
        nautilus_file_cancel_call_when_ready (node->file, on_file_ready, node);
        g_signal_handlers_disconnect_by_data (node->file, node);
        g_clear_object (&node->file);
    }
    g_free (node->uri);
    g_free (node->name);
    g_clear_object (&node->location);
    g_ptr_array_unref (node->kids);
    g_clear_pointer (&node->widget, gtk_widget_unparent);
    g_free (node);
}

static Pos *
pos_of (NautilusGraph *self,
        Node          *node)
{
    Pos *pos = g_hash_table_lookup (self->view->positions, node->uri);

    if (pos == NULL)
    {
        pos = g_new0 (Pos, 1);
        g_hash_table_insert (self->view->positions, g_strdup (node->uri), pos);
    }
    return pos;
}

/* The canvas: the widget but for the column on the right. */
static double
canvas_width (NautilusGraph *self)
{
    return gtk_widget_get_width (GTK_WIDGET (self));
}

/* Graph ↔ widget coordinates. */
static void
to_widget (NautilusGraph *self,
           double         gx,
           double         gy,
           double        *wx,
           double        *wy)
{
    *wx = canvas_width (self) / 2.0 + self->pan_x + gx * self->zoom;
    *wy = gtk_widget_get_height (GTK_WIDGET (self)) / 2.0 + self->pan_y + gy * self->zoom;
}

static void
to_graph (NautilusGraph *self,
          double         wx,
          double         wy,
          double        *gx,
          double        *gy)
{
    *gx = (wx - canvas_width (self) / 2.0 - self->pan_x) / self->zoom;
    *gy = (wy - gtk_widget_get_height (GTK_WIDGET (self)) / 2.0 - self->pan_y) / self->zoom;
}

static Node *
find_node (NautilusGraph *self,
           const char    *uri)
{
    return g_hash_table_lookup (self->by_uri, uri);
}

static GtkWidget *
node_child_at (NautilusGraph *self,
               double         x,
               double         y,
               GtkWidget    **picked_out)
{
    GtkWidget *picked = gtk_widget_pick (GTK_WIDGET (self), x, y, GTK_PICK_DEFAULT);

    if (picked_out != NULL)
    {
        *picked_out = picked;
    }
    while (picked != NULL && gtk_widget_get_parent (picked) != GTK_WIDGET (self))
    {
        picked = gtk_widget_get_parent (picked);
    }
    return picked;
}

static Node *
node_at (NautilusGraph *self,
         double         x,
         double         y)
{
    GtkWidget *child = node_child_at (self, x, y, NULL);

    return child != NULL ? g_object_get_data (G_OBJECT (child), "graph-node") : NULL;
}

/* The toolbar: not the canvas. */
static gboolean
in_chrome (NautilusGraph *self,
           double         x,
           double         y)
{
    GtkWidget *child = node_child_at (self, x, y, NULL);

    return x >= canvas_width (self) ||
           (child != NULL && child == self->toolbar);
}

/* Whether @node's subfolders are on the graph. */
static gboolean
node_open (Node *node)
{
    int fold = GPOINTER_TO_INT (g_hash_table_lookup (store.folds, node->uri));

    if (node->level == 0)
    {
        return TRUE;
    }
    if (fold != 0)
    {
        return fold == 1;
    }
    return node->level < store.depth;
}

static gboolean
is_selected (NautilusGraph *self,
             Node          *node)
{
    return node != NULL && g_hash_table_contains (self->selection, node->uri);
}

static void
sync_selection (NautilusGraph *self)
{
    Node *node = self->selected;

    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *n = g_ptr_array_index (self->nodes, i);

        if (is_selected (self, n))
        {
            gtk_widget_add_css_class (n->widget, "selected");
        }
        else
        {
            gtk_widget_remove_css_class (n->widget, "selected");
        }
    }
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.open", node != NULL);
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.open-tab", node != NULL);
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.fold", node != NULL && node->level > 0);
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.card", node != NULL);
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.bookmark", node != NULL);
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.unlink", node != NULL);
    sync_panel (self);
    notify_inspector (self);
    gtk_widget_queue_draw (GTK_WIDGET (self));
}

/* @node alone selected, or nothing. */
static void
select_node (NautilusGraph *self,
             Node          *node)
{
    g_hash_table_remove_all (self->selection);
    self->selected = node;
    if (node != NULL)
    {
        g_hash_table_add (self->selection, g_strdup (node->uri));
    }
    g_clear_pointer (&self->pending_select, g_free);
    g_clear_pointer (&self->selected_entry, g_free);
    self->settled = TRUE;
    sync_selection (self);
}

/* Ctrl+click: @node in or out of the selection. */
static void
toggle_node (NautilusGraph *self,
             Node          *node)
{
    if (!g_hash_table_remove (self->selection, node->uri))
    {
        g_hash_table_add (self->selection, g_strdup (node->uri));
        self->selected = node;
    }
    else if (self->selected == node)
    {
        self->selected = NULL;
    }
    sync_selection (self);
}

static void
sync_depth (NautilusGraph *self)
{
    g_autofree char *text = g_strdup_printf ("%d", store.depth);

    gtk_label_set_text (GTK_LABEL (self->depth_label), text);
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.depth-down", store.depth > MIN_DEPTH);
    gtk_widget_action_set_enabled (GTK_WIDGET (self), "graph.depth-up", store.depth < MAX_DEPTH);
}

/* --------------------------------------------------------------- Layout */

static void
measure_node (Node *node)
{
    gtk_widget_measure (node->widget, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &node->w, NULL, NULL);
    gtk_widget_measure (node->widget, GTK_ORIENTATION_VERTICAL, node->w, NULL, &node->h, NULL, NULL);
}

/* A folder's plain subfolders (no subfolders on the graph, no card) go
 * into a block of columns when there are many. */
static void
mark_packed (NautilusGraph *self)
{
    for (guint i = 0; i < self->nodes->len; i++)
    {
        ((Node *) g_ptr_array_index (self->nodes, i))->packed = FALSE;
    }
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        guint plain = 0;

        for (guint k = 0; k < node->kids->len; k++)
        {
            Node *kid = g_ptr_array_index (node->kids, k);

            plain += kid->kids->len == 0 && !kid->card;
        }
        if (plain < PACK_MIN)
        {
            continue;
        }
        for (guint k = 0; k < node->kids->len; k++)
        {
            Node *kid = g_ptr_array_index (node->kids, k);

            kid->packed = kid->kids->len == 0 && !kid->card;
        }
    }
}

/* A box taken by a folder, or by the lines to what is under it. */
typedef struct
{
    double x1, y1, x2, y2;
} Box;

static void
shift_subtree (NautilusGraph *self,
               GPtrArray     *nodes,
               GArray        *boxes,
               double         dy)
{
    for (guint i = 0; i < nodes->len; i++)
    {
        pos_of (self, g_ptr_array_index (nodes, i))->to_y += dy;
    }
    for (guint i = 0; i < boxes->len; i++)
    {
        g_array_index (boxes, Box, i).y1 += dy;
        g_array_index (boxes, Box, i).y2 += dy;
    }
}

/* How far down @boxes must go to clear @placed by @gap, where they share
 * some width; -G_MAXDOUBLE if they never meet. */
static double
clearance (GArray *placed,
           GArray *boxes,
           double  gap)
{
    double need = -G_MAXDOUBLE;

    for (guint i = 0; i < boxes->len; i++)
    {
        Box *b = &g_array_index (boxes, Box, i);

        for (guint j = 0; j < placed->len; j++)
        {
            Box *a = &g_array_index (placed, Box, j);

            if (b->x1 < a->x2 + 4 && b->x2 > a->x1 - 4)
            {
                need = MAX (need, a->y2 + gap - b->y1);
            }
        }
    }
    return need;
}

/* Lays the tree under @node out with its left edge at @x: what is under a
 * folder starts right after it, plain subfolders first (in columns if there
 * are many, read down, then across), then the folders with more under them,
 * each as high up as it fits without touching anything placed before it,
 * and the folder at the middle of what is under it. Adds the nodes and the
 * boxes they and their lines take to @nodes and @boxes. */
static void
tree_place (NautilusGraph *self,
            Node          *node,
            double         x,
            GPtrArray     *nodes,
            GArray        *boxes)
{
    Pos *pos = pos_of (self, node);
    g_autoptr (GPtrArray) block = g_ptr_array_new ();
    g_autoptr (GPtrArray) branches = g_ptr_array_new ();
    g_autoptr (GArray) placed = g_array_new (FALSE, FALSE, sizeof (Box));
    double kid_x = x + node->w + COLUMN_GAP;
    double top_y = G_MAXDOUBLE, bottom_y = -G_MAXDOUBLE, y = 0;
    gboolean last_single = TRUE;
    Box own;

    pos->to_x = x + node->w / 2.0;
    g_ptr_array_add (nodes, node);
    if (node->kids->len == 0)
    {
        pos->to_y = 0;
        own = (Box) { x, -node->h / 2.0, x + node->w, node->h / 2.0 };
        g_array_append_val (boxes, own);
        return;
    }
    for (guint k = 0; k < node->kids->len; k++)
    {
        Node *kid = g_ptr_array_index (node->kids, k);

        g_ptr_array_add (kid->packed ? block : branches, kid);
    }

    if (block->len > 0 && graph_option ("graph-bento"))
    {
        /* In rows, left aligned, each as wide as its name, wrapped at about
         * the width that makes the block a little wider than tall. */
        double row_h = 0, sum_w = 0, max_w = 0, wrap, cx = kid_x, cy = 0, right = kid_x, pad = 8;
        Box tray;

        for (guint k = 0; k < block->len; k++)
        {
            Node *kid = g_ptr_array_index (block, k);

            row_h = MAX (row_h, kid->h);
            sum_w += kid->w + BENTO_GAP;
            max_w = MAX (max_w, kid->w);
        }
        wrap = MAX (max_w, sqrt (sum_w * (row_h + ROW_GAP) * 2.4));
        if (g_settings_get_int (nautilus_flier_settings (), "graph-columns") > 0)
        {
            /* About that many in a row. */
            wrap = MAX (max_w, g_settings_get_int (nautilus_flier_settings (), "graph-columns") * sum_w / block->len - BENTO_GAP / 2);
        }
        for (guint k = 0; k < block->len; k++)
        {
            Node *kid = g_ptr_array_index (block, k);
            Pos *kp = pos_of (self, kid);

            if (cx > kid_x && cx + kid->w > kid_x + wrap)
            {
                cx = kid_x;
                cy += row_h + ROW_GAP;
            }
            kid->order = k;
            kp->to_x = cx + kid->w / 2.0;
            kp->to_y = cy + row_h / 2.0;
            right = MAX (right, cx + kid->w);
            cx += kid->w + BENTO_GAP;
            g_ptr_array_add (nodes, kid);
        }
        top_y = row_h / 2.0;
        bottom_y = cy + row_h / 2.0;
        tray = (Box) { kid_x - pad, -pad, right + pad, cy + row_h + pad };
        g_array_append_val (placed, tray);
        y = tray.y2 + GROUP_GAP;
        last_single = FALSE;
    }
    else if (block->len > 0)
    {
        guint rows = MAX (6, (guint) ceil (sqrt (block->len * 1.6)));
        guint cols = (block->len + rows - 1) / rows;
        guint wanted = g_settings_get_int (nautilus_flier_settings (), "graph-columns");

        if (wanted > 0)
        {
            cols = MIN (wanted, block->len);
        }
        double row_h = 0, cx = kid_x, pad = 8;
        Box tray;

        rows = (block->len + cols - 1) / cols;
        for (guint k = 0; k < block->len; k++)
        {
            row_h = MAX (row_h, ((Node *) g_ptr_array_index (block, k))->h);
        }
        for (guint c = 0; c < cols; c++)
        {
            double col_w = 0;

            for (guint r = 0; r < rows && c * rows + r < block->len; r++)
            {
                col_w = MAX (col_w, ((Node *) g_ptr_array_index (block, c * rows + r))->w);
            }
            for (guint r = 0; r < rows && c * rows + r < block->len; r++)
            {
                Node *kid = g_ptr_array_index (block, c * rows + r);
                Pos *kp = pos_of (self, kid);

                kid->order = c * rows + r;
                kp->to_x = cx + kid->w / 2.0;
                kp->to_y = r * (row_h + ROW_GAP) + row_h / 2.0;
                g_ptr_array_add (nodes, kid);
            }
            cx += col_w + PACK_GAP;
        }
        top_y = row_h / 2.0;
        bottom_y = (rows - 1) * (row_h + ROW_GAP) + row_h / 2.0;
        tray = (Box) { kid_x - pad, -pad, cx - PACK_GAP + pad, rows * (row_h + ROW_GAP) - ROW_GAP + pad };
        g_array_append_val (placed, tray);
        y = tray.y2 + GROUP_GAP;
        last_single = FALSE;
    }

    for (guint k = 0; k < branches->len; k++)
    {
        Node *kid = g_ptr_array_index (branches, k);
        g_autoptr (GPtrArray) sub_nodes = g_ptr_array_new ();
        g_autoptr (GArray) sub_boxes = g_array_new (FALSE, FALSE, sizeof (Box));
        gboolean single;
        double dy, kid_top;

        kid->order = block->len + k;
        tree_place (self, kid, kid_x, sub_nodes, sub_boxes);
        single = sub_nodes->len == 1;
        kid_top = pos_of (self, kid)->to_y - kid->h / 2.0;

        /* First as high as it may go: below the folder before it… */
        dy = (k == 0 && block->len == 0) ? -kid_top : y - kid_top;
        if (placed->len > 0)
        {
            /* …and clear of all that came before, a bit more between
             * branches than between plain folders. */
            double gap = (single && last_single) ? ROW_GAP : GROUP_GAP;

            dy = MAX (dy, clearance (placed, sub_boxes, gap));
        }
        shift_subtree (self, sub_nodes, sub_boxes, dy);
        g_array_append_vals (placed, sub_boxes->data, sub_boxes->len);
        g_ptr_array_extend (nodes, sub_nodes, NULL, NULL);

        y = pos_of (self, kid)->to_y + kid->h / 2.0 + ROW_GAP;
        top_y = MIN (top_y, pos_of (self, kid)->to_y);
        bottom_y = MAX (bottom_y, pos_of (self, kid)->to_y);
        last_single = single;
    }

    pos->to_y = (top_y + bottom_y) / 2;
    own = (Box) { x, pos->to_y - node->h / 2.0, x + node->w, pos->to_y + node->h / 2.0 };
    g_array_append_val (boxes, own);
    /* The lines out to what is under it. */
    own = (Box) { x + node->w, MIN (top_y, pos->to_y) - 4, kid_x, MAX (bottom_y, pos->to_y) + 4 };
    g_array_append_val (boxes, own);
    g_array_append_vals (boxes, placed->data, placed->len);
}

/* The tidy tree, into the positions' to_x/to_y. */
static void
compute_tree (NautilusGraph *self)
{
    g_autoptr (GPtrArray) nodes = g_ptr_array_new ();
    g_autoptr (GArray) boxes = g_array_new (FALSE, FALSE, sizeof (Box));
    double x1 = G_MAXDOUBLE, y1 = G_MAXDOUBLE, x2 = -G_MAXDOUBLE, y2 = -G_MAXDOUBLE;

    if (self->nodes->len == 0)
    {
        return;
    }
    mark_packed (self);
    for (guint i = 0; i < self->nodes->len; i++)
    {
        measure_node (g_ptr_array_index (self->nodes, i));
    }
    tree_place (self, g_ptr_array_index (self->nodes, 0), 0, nodes, boxes);

    /* Around the middle. */
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        Pos *pos = pos_of (self, node);

        x1 = MIN (x1, pos->to_x - node->w / 2.0);
        x2 = MAX (x2, pos->to_x + node->w / 2.0);
        y1 = MIN (y1, pos->to_y - node->h / 2.0);
        y2 = MAX (y2, pos->to_y + node->h / 2.0);
    }
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Pos *pos = pos_of (self, g_ptr_array_index (self->nodes, i));

        pos->from_x = pos->x;
        pos->from_y = pos->y;
        pos->to_x -= (x1 + x2) / 2;
        pos->to_y -= (y1 + y2) / 2;
    }
}

static gboolean
on_tick (GtkWidget     *widget,
         GdkFrameClock *clock,
         gpointer       user_data)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);
    double t = (double) (gdk_frame_clock_get_frame_time (clock) - self->animation_start) / ANIMATION_US;
    double e;

    t = CLAMP (t, 0.0, 1.0);
    e = 1.0 - pow (1.0 - t, 3);  /* ease out */
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Pos *pos = pos_of (self, g_ptr_array_index (self->nodes, i));

        pos->x = pos->from_x + (pos->to_x - pos->from_x) * e;
        pos->y = pos->from_y + (pos->to_y - pos->from_y) * e;
    }
    store_redraw_all ();

    if (t >= 1.0)
    {
        self->tick_id = 0;
        store_save ();
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* Moves the nodes to their to_x/to_y; new ones slide out of their folder,
 * the others glide. */
static void
animate_to_layout (NautilusGraph *self)
{
    gboolean animate = gtk_widget_get_mapped (GTK_WIDGET (self)) &&
                       adw_get_enable_animations (GTK_WIDGET (self));

    if (self->tick_id != 0)
    {
        gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->tick_id);
        self->tick_id = 0;
    }
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        Pos *pos = pos_of (self, node);

        if (node->fresh || !animate)
        {
            Pos *from = node->fresh && node->parent != NULL && !node->parent->fresh ? pos_of (self, node->parent) : NULL;

            pos->from_x = pos->x = animate && from != NULL ? from->x : pos->to_x;
            pos->from_y = pos->y = animate && from != NULL ? from->y : pos->to_y;
        }
    }
    for (guint i = 0; i < self->nodes->len; i++)
    {
        ((Node *) g_ptr_array_index (self->nodes, i))->fresh = FALSE;
    }
    if (!animate)
    {
        store_redraw_all ();
        store_save ();
        return;
    }
    self->animation_start = gdk_frame_clock_get_frame_time (gtk_widget_get_frame_clock (GTK_WIDGET (self)));
    self->tick_id = gtk_widget_add_tick_callback (GTK_WIDGET (self), on_tick, NULL, NULL);
}

/* Arranged by hand: nodes that came without a place go where the tidy tree
 * would put them next to their folder, wherever that folder was dragged. */
static void
place_fresh_freely (NautilusGraph *self)
{
    gboolean any = FALSE;

    for (guint i = 0; i < self->nodes->len; i++)
    {
        any |= ((Node *) g_ptr_array_index (self->nodes, i))->fresh;
    }
    if (!any)
    {
        return;
    }
    /* Each offset is taken from the tree and added to the parent's real
     * place; parents come before their children in self->nodes. */
    {
        g_autofree double *tx = g_new (double, self->nodes->len);
        g_autofree double *ty = g_new (double, self->nodes->len);

        compute_tree (self);
        for (guint i = 0; i < self->nodes->len; i++)
        {
            Pos *pos = pos_of (self, g_ptr_array_index (self->nodes, i));

            tx[i] = pos->to_x;
            ty[i] = pos->to_y;
        }
        for (guint i = 0; i < self->nodes->len; i++)
        {
            Node *node = g_ptr_array_index (self->nodes, i);
            Pos *pos = pos_of (self, node);
            guint p;

            if (!node->fresh)
            {
                pos->to_x = pos->x;
                pos->to_y = pos->y;
            }
            else if (node->parent != NULL && g_ptr_array_find (self->nodes, node->parent, &p))
            {
                Pos *parent = pos_of (self, node->parent);

                pos->to_x = parent->to_x + (tx[i] - tx[p]);
                pos->to_y = parent->to_y + (ty[i] - ty[p]);
            }
        }
    }
    animate_to_layout (self);
}

/* The tidy tree. Once worked in, it is kept in place around the selected
 * folder (or the graph's own), so what you work on doesn't jump. */
static void
arrange (NautilusGraph *self)
{
    Node *anchor = self->selected;
    double ax = 0, ay = 0;
    gboolean keep;

    if (anchor == NULL && self->nodes->len > 0)
    {
        anchor = g_ptr_array_index (self->nodes, 0);
    }
    keep = self->settled && anchor != NULL && !anchor->fresh;
    if (keep)
    {
        Pos *pos = pos_of (self, anchor);

        /* Where it is headed, if it is still moving. */
        ax = self->tick_id != 0 ? pos->to_x : pos->x;
        ay = self->tick_id != 0 ? pos->to_y : pos->y;
    }
    compute_tree (self);
    if (keep)
    {
        Pos *pos = pos_of (self, anchor);
        double dx = ax - pos->to_x, dy = ay - pos->to_y;

        for (guint i = 0; i < self->nodes->len; i++)
        {
            Pos *p = pos_of (self, g_ptr_array_index (self->nodes, i));

            p->to_x += dx;
            p->to_y += dy;
        }
    }
    animate_to_layout (self);
}

/* ----------------------------------------------------------- Building */

static void
on_file_changed_cb (Node *node)
{
    if (node->file != NULL && nautilus_file_check_if_ready (node->file, NAUTILUS_FILE_ATTRIBUTE_INFO))
    {
        on_file_ready (node->file, node);
    }
}

/* The folder's own icon, as the files view shows it: Pictures with its
 * picture, a colored folder in its color. */
static void
on_file_ready (NautilusFile *file,
               gpointer      data)
{
    Node *node = data;
    int size = gtk_image_get_pixel_size (GTK_IMAGE (node->image));
    g_autoptr (GdkPaintable) paintable = nautilus_file_get_icon_paintable (file, size,
                                                                           gtk_widget_get_scale_factor (node->image),
                                                                           NAUTILUS_FILE_ICON_FLAGS_NONE);

    if (paintable != NULL)
    {
        gtk_image_set_from_paintable (GTK_IMAGE (node->image), paintable);
    }
}

static void
watch_file (Node *node)
{
    node->file = nautilus_file_get (node->location);
    /* Recolored while the graph is up. */
    g_signal_connect_swapped (node->file, "changed", G_CALLBACK (on_file_changed_cb), node);
    if (nautilus_file_check_if_ready (node->file, NAUTILUS_FILE_ATTRIBUTE_INFO))
    {
        on_file_ready (node->file, node);
    }
    else
    {
        nautilus_file_call_when_ready (node->file, NAUTILUS_FILE_ATTRIBUTE_INFO, on_file_ready, node);
    }
}

static char *
display_name (GFile *location)
{
    g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
    g_autofree char *basename = NULL;

    if (g_file_equal (location, home))
    {
        return g_strdup (_("Home"));
    }
    basename = g_file_get_basename (location);
    if (basename == NULL || g_str_equal (basename, "/"))
    {
        return g_strdup (_("Computer"));
    }
    return g_utf8_make_valid (basename, -1);
}

static int
icon_size_for (Node *node)
{
    return node->level == 0 ? 32 : node->level == 1 ? 24 : 20;
}

/* The pill on a node: how many subfolders it has that are not shown. */
static GtkWidget *
more_badge (Node *node)
{
    gboolean folded = !node_open (node);
    g_autofree char *text = g_strdup_printf (folded ? "%u" : "+%u", node->more);
    GtkWidget *badge = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
    GtkWidget *label = gtk_label_new (text);
    g_autofree char *tooltip = NULL;

    gtk_widget_add_css_class (badge, "graph-more");
    gtk_box_append (GTK_BOX (badge), label);
    if (folded)
    {
        GtkWidget *arrow = gtk_image_new_from_icon_name ("pan-end-symbolic");

        gtk_image_set_pixel_size (GTK_IMAGE (arrow), 12);
        gtk_box_append (GTK_BOX (badge), arrow);
        tooltip = g_strdup_printf (ngettext ("%u subfolder, folded (Right shows it)",
                                             "%u subfolders, folded (Right shows them)", node->more),
                                   node->more);
    }
    else
    {
        tooltip = g_strdup_printf (ngettext ("%u more subfolder", "%u more subfolders", node->more), node->more);
    }
    gtk_widget_set_tooltip_text (badge, tooltip);
    gtk_widget_set_valign (badge, GTK_ALIGN_CENTER);
    return badge;
}

/* The name row of a node: icon, name, bookmark mark, count. */
static GtkWidget *
node_row_new (NautilusGraph *self,
              Node          *node)
{
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *label = gtk_label_new (node->name);
    g_autoptr (GIcon) icon = g_themed_icon_new (node->level == 0 && g_str_equal (node->name, _("Home"))
                                                ? "user-home" : "folder");

    node->image = gtk_image_new_from_gicon (icon);
    gtk_image_set_pixel_size (GTK_IMAGE (node->image), icon_size_for (node));
    gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars (GTK_LABEL (label), node->level == 0 ? 28 : 22);
    gtk_label_set_xalign (GTK_LABEL (label), 0);
    gtk_widget_set_hexpand (label, TRUE);
    gtk_widget_add_css_class (label, "graph-name");
    gtk_box_append (GTK_BOX (row), node->image);
    gtk_box_append (GTK_BOX (row), label);
    if (nautilus_bookmark_list_contains (self->bookmarks, node->location))
    {
        GtkWidget *mark = gtk_image_new_from_icon_name ("user-bookmarks-symbolic");

        gtk_image_set_pixel_size (GTK_IMAGE (mark), 12);
        gtk_widget_add_css_class (mark, "graph-mark");
        gtk_widget_set_tooltip_text (mark, _("Bookmarked"));
        gtk_box_append (GTK_BOX (row), mark);
    }
    if (node->more > 0)
    {
        gtk_box_append (GTK_BOX (row), more_badge (node));
    }
    return row;
}

/* A tile in a card: a file of the folder, thumbnail and name. */
static GtkWidget *
card_tile_new (NautilusGraph *self,
               Node          *node,
               const Entry   *entry)
{
    GtkWidget *tile = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *frame = gtk_center_box_new ();
    NautilusImage *image = nautilus_image_new ();
    GtkWidget *label = gtk_label_new (entry->name);
    g_autoptr (GFile) location = g_file_get_child (node->location, entry->name);
    g_autofree char *uri = g_file_get_uri (location);
    g_autoptr (GdkPaintable) paintable = entry_paintable (entry, CARD_ICON,
                                                          gtk_widget_get_scale_factor (GTK_WIDGET (self)));

    nautilus_image_set_size (image, CARD_ICON);
    nautilus_image_set_fallback (image, paintable);
    nautilus_image_set_source (image, location);
    gtk_widget_set_size_request (frame, CARD_ICON, CARD_ICON);
    gtk_center_box_set_center_widget (GTK_CENTER_BOX (frame), GTK_WIDGET (image));
    gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_width_chars (GTK_LABEL (label), 11);
    gtk_label_set_max_width_chars (GTK_LABEL (label), 11);
    gtk_widget_add_css_class (label, "caption");
    gtk_box_append (GTK_BOX (tile), frame);
    gtk_box_append (GTK_BOX (tile), label);
    gtk_widget_add_css_class (tile, "graph-tile");
    if (g_strcmp0 (self->selected_entry, uri) == 0)
    {
        gtk_widget_add_css_class (tile, "selected");
    }
    gtk_widget_set_tooltip_text (tile, entry->name);
    gtk_widget_set_cursor_from_name (tile, "pointer");
    g_object_set_data_full (G_OBJECT (tile), "graph-entry", g_strdup (entry->name), g_free);
    g_object_set_data (G_OBJECT (tile), "graph-entry-dir", GINT_TO_POINTER (entry->dir));
    return tile;
}

/* A folder opened in place: its name and a close button, then its files
 * (its folders are the nodes next to it). */
static GtkWidget *
card_new (NautilusGraph *self,
          Node          *node)
{
    GtkWidget *card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *row = node_row_new (self, node);
    GtkWidget *close = gtk_button_new_from_icon_name ("window-close-symbolic");
    GPtrArray *entries = get_contents (node->location, node->uri);
    GtkWidget *note = NULL;

    gtk_widget_add_css_class (close, "flat");
    gtk_widget_add_css_class (close, "circular");
    gtk_widget_add_css_class (close, "graph-card-close");
    gtk_widget_set_valign (close, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text (close, _("Close Card (Space)"));
    g_object_set_data (G_OBJECT (close), "graph-close-card", GINT_TO_POINTER (1));
    gtk_box_append (GTK_BOX (row), close);
    gtk_box_append (GTK_BOX (card), row);

    if (entries == NULL)
    {
        note = gtk_label_new (_("Loading…"));
    }
    else
    {
        GtkWidget *grid = gtk_grid_new ();
        guint files = 0, folders = 0;
        g_autofree char *text = NULL;

        gtk_grid_set_row_spacing (GTK_GRID (grid), 4);
        gtk_grid_set_column_spacing (GTK_GRID (grid), 4);
        gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
        for (guint i = 0; i < entries->len; i++)
        {
            Entry *entry = g_ptr_array_index (entries, i);

            if (entry->dir)
            {
                folders++;
                continue;
            }
            if (files < CARD_ITEMS)
            {
                gtk_grid_attach (GTK_GRID (grid), card_tile_new (self, node, entry),
                                 files % CARD_COLUMNS, files / CARD_COLUMNS, 1, 1);
            }
            files++;
        }
        if (files > 0)
        {
            gtk_box_append (GTK_BOX (card), grid);
        }
        else
        {
            g_object_ref_sink (grid);
            g_object_unref (grid);
        }
        if (files == 0)
        {
            text = folders == 0 ? g_strdup (_("Empty folder"))
                                : g_strdup_printf (ngettext ("No files, %u folder", "No files, %u folders", folders),
                                                   folders);
        }
        else if (files > CARD_ITEMS)
        {
            text = g_strdup_printf (ngettext ("%u file — all of them in the column (Tab)",
                                              "%u files — all of them in the column (Tab)", files), files);
        }
        else
        {
            text = g_strdup_printf (ngettext ("%u file", "%u files", files), files);
        }
        note = gtk_label_new (text);
    }
    gtk_widget_add_css_class (note, "dim-label");
    gtk_widget_add_css_class (note, "caption");
    gtk_label_set_xalign (GTK_LABEL (note), 0);
    gtk_box_append (GTK_BOX (card), note);
    gtk_widget_add_css_class (card, "graph-card");
    return card;
}

static GtkWidget *
node_widget_new (NautilusGraph *self,
                 Node          *node)
{
    GtkWidget *widget = node->card ? card_new (self, node) : node_row_new (self, node);
    g_autofree char *path = g_file_get_parse_name (node->location);

    gtk_widget_add_css_class (widget, "graph-node");
    gtk_widget_add_css_class (widget, node->level == 0 ? "root" : node->level == 1 ? "level1" : "deep");
    gtk_widget_set_tooltip_text (widget, path);
    g_object_set_data (G_OBJECT (widget), "graph-node", node);
    return widget;
}

static Node *
add_node (NautilusGraph *self,
          GFile         *location,
          Node          *parent)
{
    Node *node = g_new0 (Node, 1);

    node->location = g_object_ref (location);
    node->uri = g_file_get_uri (location);
    node->parent = parent;
    node->level = parent != NULL ? parent->level + 1 : 0;
    node->name = display_name (location);
    node->kids = g_ptr_array_new ();
    node->card = g_hash_table_contains (store.cards, node->uri);
    node->fresh = g_hash_table_lookup (self->view->positions, node->uri) == NULL;
    g_ptr_array_add (self->nodes, node);
    g_hash_table_insert (self->by_uri, node->uri, node);
    if (parent != NULL)
    {
        g_ptr_array_add (parent->kids, node);
    }
    return node;
}

static void
sync_title (NautilusGraph *self)
{
    g_autofree char *name = self->root != NULL ? display_name (self->root) : NULL;

    gtk_label_set_text (GTK_LABEL (self->title), name != NULL ? name : "");
}

static void
rebuild (NautilusGraph *self)
{
    g_autofree char *selected = self->selected != NULL ? g_strdup (self->selected->uri) : NULL;
    g_autoptr (GHashTable) keep = g_hash_table_ref (self->selection);
    gboolean any_fresh = FALSE;
    Node *root;

    g_clear_handle_id (&self->rebuild_id, g_source_remove);
    /* The same folders stay selected; their nodes are made anew. */
    g_hash_table_unref (self->selection);
    self->selection = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    self->selected = NULL;
    self->drag = DRAG_NONE;
    self->drag_node = NULL;
    g_hash_table_remove_all (self->by_uri);
    g_ptr_array_set_size (self->nodes, 0);

    if (self->root == NULL)
    {
        gtk_widget_set_visible (self->empty, FALSE);
        sync_selection (self);
        return;
    }

    /* The folder, then its subfolders level by level, as far as each is
     * open. */
    root = add_node (self, self->root, NULL);
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        Listing *listing = get_listing (node->location, node->uri);
        guint shown = 0;

        if (listing == NULL)
        {
            continue;
        }
        node->known = TRUE;
        if (!node_open (node))
        {
            node->more = listing->names->len;
            continue;
        }
        for (guint c = 0; c < listing->names->len; c++)
        {
            g_autoptr (GFile) child = g_file_get_child (node->location, g_ptr_array_index (listing->names, c));
            g_autofree char *uri = g_file_get_uri (child);

            if (find_node (self, uri) != NULL)
            {
                continue;
            }
            if (shown >= MAX_CHILDREN || self->nodes->len >= MAX_NODES)
            {
                node->more++;
                continue;
            }
            add_node (self, child, node);
            shown++;
        }
    }

    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);

        node->widget = node_widget_new (self, node);
        gtk_widget_insert_before (node->widget, GTK_WIDGET (self), self->toolbar);
        watch_file (node);
        any_fresh |= node->fresh;
    }

    /* The folder kept in place while arranging. */
    self->selected = selected != NULL ? find_node (self, selected) : NULL;
    if (!self->view->free)
    {
        /* Arranges itself: anything new may move the rest. */
        arrange (self);
    }
    else if (any_fresh)
    {
        place_fresh_freely (self);
    }

    {
        GHashTableIter iter;
        gpointer uri;

        g_hash_table_iter_init (&iter, keep);
        while (g_hash_table_iter_next (&iter, &uri, NULL))
        {
            if (find_node (self, uri) != NULL)
            {
                g_hash_table_add (self->selection, g_strdup (uri));
            }
        }
        g_hash_table_unref (keep);
        keep = NULL;
        self->selected = selected != NULL && g_hash_table_contains (self->selection, selected)
                         ? find_node (self, selected) : NULL;
        /* Gone up a level: the folder come from. */
        if (self->pending_select != NULL && g_str_has_prefix (self->pending_select, "first:"))
        {
            Node *parent = find_node (self, self->pending_select + 6);

            if (parent == NULL || (parent->known && parent->kids->len == 0 && parent->more == 0))
            {
                g_clear_pointer (&self->pending_select, g_free);
            }
            else if (parent->kids->len > 0)
            {
                Node *first = kid_by_order (parent, 0);

                g_free (self->pending_select);
                if (first == NULL)
                {
                    first = g_ptr_array_index (parent->kids, 0);
                }
                self->pending_select = g_strdup (first->uri);
            }
        }
        if (self->pending_select != NULL && find_node (self, self->pending_select) != NULL)
        {
            g_hash_table_remove_all (self->selection);
            g_hash_table_add (self->selection, g_strdup (self->pending_select));
            self->selected = find_node (self, self->pending_select);
            g_clear_pointer (&self->pending_select, g_free);
        }
        sync_selection (self);
    }

    gtk_widget_set_visible (self->empty, root->known && root->kids->len == 0 && root->more == 0 && !root->card);
    if (!self->view_moved && !self->settled)
    {
        self->fit_pending = TRUE;
    }
    if (self->reveal_uri != NULL && find_node (self, self->reveal_uri) != NULL)
    {
        Node *node = find_node (self, self->reveal_uri);

        /* Its new subfolders are there once read. */
        if (node->known || node->card)
        {
            g_clear_pointer (&self->reveal_uri, g_free);
        }
        show_subtree (self, node);
    }
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static gboolean
rebuild_idle (gpointer data)
{
    NautilusGraph *self = data;

    self->rebuild_id = 0;
    if (gtk_widget_get_visible (GTK_WIDGET (self)))
    {
        rebuild (self);
    }
    return G_SOURCE_REMOVE;
}

/* Folders read come in bursts: one rebuild for each. */
static void
queue_rebuild (NautilusGraph *self)
{
    if (self->rebuild_id == 0)
    {
        self->rebuild_id = g_timeout_add (40, rebuild_idle, self);
    }
}

static void
store_rebuild_all (void)
{
    for (GList *l = store.graphs; l != NULL; l = l->next)
    {
        queue_rebuild (l->data);
    }
}

static void
store_redraw_all (void)
{
    for (GList *l = store.graphs; l != NULL; l = l->next)
    {
        gtk_widget_queue_allocate (l->data);
    }
}

/* ---------------------------------------------------------------- View */

/* Everything in sight; @readable stops short of shrinking the names out
 * of reading and shows the folder and the start of the tree instead. */
static void
fit_view (NautilusGraph *self,
          gboolean       readable)
{
    double w = canvas_width (self);
    double h = gtk_widget_get_height (GTK_WIDGET (self));
    double x1 = G_MAXDOUBLE, y1 = G_MAXDOUBLE, x2 = -G_MAXDOUBLE, y2 = -G_MAXDOUBLE;
    double avail_w, avail_h, fit;
    double top = 64;  /* below the toolbar */

    if (w <= 1 || h <= 1)
    {
        self->fit_pending = TRUE;
        return;
    }
    self->fit_pending = FALSE;

    if (self->nodes->len == 0)
    {
        self->zoom = 1.0;
        self->pan_x = self->pan_y = 0;
        gtk_widget_queue_allocate (GTK_WIDGET (self));
        return;
    }
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        Pos *pos = pos_of (self, node);
        /* Where it is going, if it is moving. */
        double x = self->tick_id != 0 ? pos->to_x : pos->x;
        double y = self->tick_id != 0 ? pos->to_y : pos->y;

        if (node->w == 0)
        {
            measure_node (node);
        }
        x1 = MIN (x1, x - node->w / 2.0);
        x2 = MAX (x2, x + node->w / 2.0);
        y1 = MIN (y1, y - node->h / 2.0);
        y2 = MAX (y2, y + node->h / 2.0);
    }
    avail_w = w - 64;
    avail_h = h - top - 32;
    fit = MIN (avail_w / MAX (x2 - x1, 1), avail_h / MAX (y2 - y1, 1));

    if (!readable || fit >= READABLE_ZOOM)
    {
        self->zoom = CLAMP (fit, MIN_ZOOM, 1.15);
        self->pan_x = -(x1 + x2) / 2 * self->zoom;
        self->pan_y = top + avail_h / 2 - h / 2.0 - (y1 + y2) / 2 * self->zoom;
    }
    else
    {
        /* Too big to read whole: the left edge, the folder in the middle
         * as far as the tree goes on above and below it. */
        Node *root = g_ptr_array_index (self->nodes, 0);
        Pos *pos = pos_of (self, root);
        double root_y = self->tick_id != 0 ? pos->to_y : pos->y;
        double half;
        double center_y;

        self->zoom = 0.85;
        half = avail_h / 2 / self->zoom;
        center_y = y2 - y1 > 2 * half ? CLAMP (root_y, y1 + half, y2 - half) : (y1 + y2) / 2;
        self->pan_x = 32 - w / 2.0 - x1 * self->zoom;
        self->pan_y = top + avail_h / 2 - h / 2.0 - center_y * self->zoom;
    }
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
zoom_at (NautilusGraph *self,
         double         factor,
         double         wx,
         double         wy)
{
    double gx, gy;
    double zoom = CLAMP (self->zoom * factor, MIN_ZOOM, MAX_ZOOM);

    to_graph (self, wx, wy, &gx, &gy);
    self->view_moved = TRUE;
    self->zoom = zoom;
    self->pan_x = wx - canvas_width (self) / 2.0 - gx * zoom;
    self->pan_y = wy - gtk_widget_get_height (GTK_WIDGET (self)) / 2.0 - gy * zoom;
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

/* Moves the canvas just enough to show the box (@x1, @y1)–(@x2, @y2), in
 * widget coordinates; its top left first if it doesn't fit. */
static void
show_box (NautilusGraph *self,
          double         x1,
          double         y1,
          double         x2,
          double         y2)
{
    double w = canvas_width (self), h = gtk_widget_get_height (GTK_WIDGET (self));
    double top = 64, margin = 24, dx = 0, dy = 0;

    x1 -= margin;
    x2 += margin;
    y1 -= margin;
    y2 += margin;
    if (x2 > w)
    {
        dx = w - x2;
    }
    if (x1 + dx < 0)
    {
        dx = -x1;
    }
    if (y2 > h)
    {
        dy = h - y2;
    }
    if (y1 + dy < top)
    {
        dy = top - y1;
    }
    if (dx != 0 || dy != 0)
    {
        self->view_moved = TRUE;
        self->pan_x += dx;
        self->pan_y += dy;
        gtk_widget_queue_allocate (GTK_WIDGET (self));
    }
}

static void
node_box (NautilusGraph *self,
          Node          *node,
          double        *x1,
          double        *y1,
          double        *x2,
          double        *y2)
{
    Pos *pos = pos_of (self, node);
    double wx, wy;

    if (node->w == 0)
    {
        measure_node (node);
    }
    to_widget (self, self->tick_id != 0 ? pos->to_x : pos->x, self->tick_id != 0 ? pos->to_y : pos->y, &wx, &wy);
    *x1 = MIN (*x1, wx - node->w * self->zoom / 2);
    *x2 = MAX (*x2, wx + node->w * self->zoom / 2);
    *y1 = MIN (*y1, wy - node->h * self->zoom / 2);
    *y2 = MAX (*y2, wy + node->h * self->zoom / 2);
}

/* Moves the canvas just enough to show @node. */
static void
show_node (NautilusGraph *self,
           Node          *node)
{
    double x1 = G_MAXDOUBLE, y1 = G_MAXDOUBLE, x2 = -G_MAXDOUBLE, y2 = -G_MAXDOUBLE;

    if (node == NULL)
    {
        return;
    }
    node_box (self, node, &x1, &y1, &x2, &y2);
    show_box (self, x1, y1, x2, y2);
}

/* …and what is right under it, as much as fits. */
static void
show_subtree (NautilusGraph *self,
              Node          *node)
{
    double x1 = G_MAXDOUBLE, y1 = G_MAXDOUBLE, x2 = -G_MAXDOUBLE, y2 = -G_MAXDOUBLE;
    double h = gtk_widget_get_height (GTK_WIDGET (self)) - 64 - 48;
    double w = canvas_width (self) - 48;

    node_box (self, node, &x1, &y1, &x2, &y2);
    for (guint k = 0; k < node->kids->len; k++)
    {
        node_box (self, g_ptr_array_index (node->kids, k), &x1, &y1, &x2, &y2);
    }
    /* Too big: the folder and the start of what's under it. */
    if (y2 - y1 > h || x2 - x1 > w)
    {
        double nx1 = G_MAXDOUBLE, ny1 = G_MAXDOUBLE, nx2 = -G_MAXDOUBLE, ny2 = -G_MAXDOUBLE;

        node_box (self, node, &nx1, &ny1, &nx2, &ny2);
        x1 = MAX (x1, nx1 - 16);
        x2 = MIN (x2, x1 + w);
        y1 = MAX (y1, (ny1 + ny2) / 2 - h / 2);
        y2 = MIN (y2, y1 + h);
    }
    show_box (self, x1, y1, x2, y2);
}

/* ------------------------------------------------------------ Navigating */

static void
open_location (NautilusGraph *self,
               GFile         *location,
               gboolean       new_tab)
{
    g_autoptr (GFile) target = g_object_ref (location);

    if (self->slot == NULL)
    {
        return;
    }
    if (new_tab)
    {
        nautilus_application_open_location_full (NAUTILUS_APPLICATION (g_application_get_default ()),
                                                 target,
                                                 NAUTILUS_OPEN_FLAG_NEW_TAB | NAUTILUS_OPEN_FLAG_DONT_MAKE_ACTIVE,
                                                 NULL, NULL);
        return;
    }
    nautilus_window_slot_open_location_full (self->slot, target, NULL);
}

static void
open_node (NautilusGraph *self,
           Node          *node,
           gboolean       new_tab)
{
    if (node != NULL)
    {
        open_location (self, node->location, new_tab);
    }
}

/* A file opens with its app; a folder becomes the graph's. */
static void
open_child (NautilusGraph *self,
            GFile         *directory,
            const char    *name,
            gboolean       is_dir)
{
    g_autoptr (GFile) location = g_file_get_child (directory, name);
    g_autolist (NautilusFile) files = NULL;
    g_autofree char *dir = NULL;

    if (self->slot == NULL)
    {
        return;
    }
    if (is_dir)
    {
        open_location (self, location, FALSE);
        return;
    }
    files = g_list_prepend (NULL, nautilus_file_get (location));
    dir = g_file_get_path (directory);
    nautilus_mime_activate_files (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))), self->slot,
                                  files, dir, 0, TRUE);
}

/* Folds or unfolds @node by hand (@open), or the other way (-1). */
static void
fold_node (NautilusGraph *self,
           Node          *node,
           int            open)
{
    if (node == NULL || node->level == 0)
    {
        return;
    }
    if (open < 0)
    {
        open = !node_open (node);
    }
    g_hash_table_insert (store.folds, g_strdup (node->uri), GINT_TO_POINTER (open ? 1 : 2));
    if (!open)
    {
        g_hash_table_remove (store.cards, node->uri);
    }
    self->settled = TRUE;
    g_free (self->reveal_uri);
    self->reveal_uri = open ? g_strdup (node->uri) : NULL;
    store_save ();
    store_rebuild_all ();
}

/* Opens @node in place as a card with its files, or closes it again. */
static void
toggle_card (NautilusGraph *self,
             Node          *node)
{
    if (node == NULL)
    {
        return;
    }
    if (node->card)
    {
        g_hash_table_remove (store.cards, node->uri);
    }
    else
    {
        g_hash_table_add (store.cards, g_strdup (node->uri));
        g_free (self->reveal_uri);
        self->reveal_uri = g_strdup (node->uri);
    }
    self->settled = TRUE;
    store_save ();
    store_rebuild_all ();
}

static Node *
kid_by_order (Node *parent,
              int   order)
{
    for (guint k = 0; parent != NULL && k < parent->kids->len; k++)
    {
        Node *kid = g_ptr_array_index (parent->kids, k);

        if (kid->order == order)
        {
            return kid;
        }
    }
    return NULL;
}

/* The node nearest to @node in a direction, (@dx, @dy) one of the four;
 * among @only if given, of the same level if @same_level. */
static Node *
nearest (NautilusGraph *self,
         Node          *node,
         int            dx,
         int            dy,
         GPtrArray     *only,
         gboolean       same_level)
{
    GPtrArray *pool = only != NULL ? only : self->nodes;
    Pos *from = pos_of (self, node);
    Node *best = NULL;
    double best_score = G_MAXDOUBLE;

    for (guint i = 0; i < pool->len; i++)
    {
        Node *other = g_ptr_array_index (pool, i);
        Pos *to = pos_of (self, other);
        double ax = to->x - from->x, ay = to->y - from->y;
        double score;

        if (other == node || (same_level && other->level != node->level))
        {
            continue;
        }
        if (dx != 0)
        {
            if (ax * dx <= 2)
            {
                continue;
            }
            score = ax * dx + 2.5 * fabs (ay);
        }
        else
        {
            if (ay * dy <= 2)
            {
                continue;
            }
            score = ay * dy + 3 * fabs (ax);
        }
        if (score < best_score)
        {
            best_score = score;
            best = other;
        }
    }
    return best;
}

/* The arrow keys walk the graph as it looks: Right into a folder
 * (unfolding it first), Left out of it, and up from the graph's own
 * folder; Up and Down along a level, down a block of columns and on. */
static void
step (NautilusGraph *self,
      guint          keyval)
{
    Node *node = self->selected;
    Node *target = NULL;

    if (node == NULL)
    {
        target = self->nodes->len > 0 ? g_ptr_array_index (self->nodes, 0) : NULL;
    }
    else if (keyval == GDK_KEY_Up || keyval == GDK_KEY_Down)
    {
        int dy = keyval == GDK_KEY_Down ? 1 : -1;

        if (node->packed && graph_option ("graph-bento"))
        {
            target = nearest (self, node, 0, dy, node->parent->kids, FALSE);
        }
        else if (node->packed)
        {
            target = kid_by_order (node->parent, node->order + dy);
        }
        if (target == NULL)
        {
            target = nearest (self, node, 0, dy, NULL, TRUE);
        }
    }
    else if (keyval == GDK_KEY_Right)
    {
        if (node->kids->len > 0)
        {
            target = kid_by_order (node, 0);
            if (target == NULL)
            {
                target = g_ptr_array_index (node->kids, 0);
            }
        }
        else if (node->packed && node->parent != NULL)
        {
            target = nearest (self, node, 1, 0, node->parent->kids, FALSE);
        }
        if (target == NULL)
        {
            /* Nothing under it on the graph: whatever is to the right. */
            target = nearest (self, node, 1, 0, NULL, FALSE);
        }
    }
    else if (keyval == GDK_KEY_Left)
    {
        if (node->packed && node->parent != NULL)
        {
            target = nearest (self, node, -1, 0, node->parent->kids, FALSE);
        }
        if (target == NULL)
        {
            target = node->parent;
        }
    }
    if (target != NULL)
    {
        select_node (self, target);
        show_node (self, target);
    }
}

/* Typing a name selects the next folder on the graph that starts so. */
static gboolean
typeahead (NautilusGraph *self,
           guint          keyval)
{
    gunichar c = gdk_keyval_to_unicode (keyval);
    gint64 now = g_get_monotonic_time ();
    guint start = 0;
    g_autofree char *prefix = NULL;

    if (c == 0 || !g_unichar_isgraph (c) || self->nodes->len == 0)
    {
        return FALSE;
    }
    if (now - self->typeahead_time > TYPEAHEAD_US)
    {
        g_string_truncate (self->typeahead, 0);
    }
    self->typeahead_time = now;
    g_string_append_unichar (self->typeahead, c);
    prefix = g_utf8_casefold (self->typeahead->str, -1);

    if (self->selected != NULL && g_ptr_array_find (self->nodes, self->selected, &start))
    {
        /* A new first letter looks past the folder selected. */
        start += g_utf8_strlen (self->typeahead->str, -1) == 1 ? 1 : 0;
    }
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, (start + i) % self->nodes->len);
        g_autofree char *name = g_utf8_casefold (node->name, -1);

        if (g_str_has_prefix (name, prefix))
        {
            select_node (self, node);
            show_node (self, node);
            break;
        }
    }
    return TRUE;
}

/* ------------------------------------------------------- The column */

/* The column lists the selected folder, or the graph's own; going into
 * folders in the column itself keeps it there until the graph's selection
 * changes. */
/* ------------------------------------------------------- The tab beside */

static void
on_linked_gone (gpointer  data,
                GObject  *where_it_was)
{
    NautilusGraph *self = data;

    /* Closed by hand (or with the window): not reopened right away. */
    self->linked = NULL;
    g_clear_pointer (&self->pushed, g_free);
    self->linked_dismissed = TRUE;
}

static gboolean
close_slot_later (gpointer data)
{
    NautilusWindowSlot *slot = data;
    GtkWidget *window = gtk_widget_get_ancestor (GTK_WIDGET (slot), NAUTILUS_TYPE_WINDOW);

    if (window != NULL && !gtk_widget_in_destruction (window))
    {
        nautilus_window_close_slot (NAUTILUS_WINDOW (window), slot);
    }
    g_object_unref (slot);
    return G_SOURCE_REMOVE;
}

static void
unlink_tab (NautilusGraph *self,
            gboolean       close)
{
    NautilusWindowSlot *linked = self->linked;
    GtkWidget *window;

    g_clear_handle_id (&self->linked_side_id, g_source_remove);
    if (linked == NULL)
    {
        return;
    }
    g_object_weak_unref (G_OBJECT (linked), on_linked_gone, self);
    g_signal_handlers_disconnect_by_data (linked, self);
    self->linked = NULL;
    g_clear_pointer (&self->pushed, g_free);
    window = gtk_widget_get_ancestor (GTK_WIDGET (linked), NAUTILUS_TYPE_WINDOW);
    if (close && window != NULL && !gtk_widget_in_destruction (window))
    {
        nautilus_window_close_slot (NAUTILUS_WINDOW (window), linked);
    }
}

/* Where the tab beside should be: the selected folder, or the graph's. */
static GFile *
linked_target (NautilusGraph *self)
{
    return self->selected != NULL ? self->selected->location : self->root;
}

static void
push_linked (NautilusGraph *self)
{
    GFile *target = linked_target (self);
    g_autofree char *key = NULL;
    GFile *now;

    if (self->linked == NULL || self->from_linked || target == NULL)
    {
        return;
    }
    /* Rebuilding the graph keeps the selection: the tab stays wherever it
     * was taken since. */
    key = self->selected_entry != NULL ? g_strdup (self->selected_entry) : g_file_get_uri (target);
    if (g_strcmp0 (key, self->pushed) == 0)
    {
        return;
    }
    g_free (self->pushed);
    self->pushed = g_steal_pointer (&key);
    now = nautilus_window_slot_get_location (self->linked);
    if (self->selected_entry != NULL)
    {
        /* A file picked in a card: there, and selected. */
        g_autolist (NautilusFile) picked = g_list_prepend (NULL, nautilus_file_get_by_uri (self->selected_entry));

        nautilus_window_slot_open_location_full (self->linked, target, picked);
    }
    else if (now == NULL || !g_file_equal (now, target))
    {
        nautilus_window_slot_open_location_full (self->linked, target, NULL);
    }
}

/* The tab went somewhere: the graph selects that folder if it has it. */
static void
on_linked_location (NautilusGraph *self)
{
    GFile *location = self->linked != NULL ? nautilus_window_slot_get_location (self->linked) : NULL;
    g_autofree char *uri = NULL;
    Node *node;

    if (location == NULL || (self->selected != NULL && g_file_equal (location, self->selected->location)))
    {
        return;
    }
    uri = g_file_get_uri (location);
    node = find_node (self, uri);
    if (node != NULL)
    {
        g_free (self->pushed);
        self->pushed = g_strdup (uri);
        self->from_linked = TRUE;
        select_node (self, node);
        show_node (self, node);
        self->from_linked = FALSE;
    }
}

/* The tab shows it follows the graph: the graph's icon on it. */
static void
mark_linked (NautilusGraph *self)
{
    GtkWidget *view = self->linked != NULL ? gtk_widget_get_ancestor (GTK_WIDGET (self->linked), ADW_TYPE_TAB_VIEW) : NULL;
    AdwTabPage *page = view != NULL ? adw_tab_view_get_page (ADW_TAB_VIEW (view), GTK_WIDGET (self->linked)) : NULL;
    g_autoptr (GIcon) icon = NULL;

    if (page == NULL)
    {
        return;
    }
    icon = g_themed_icon_new ("mako-view-graph-symbolic");
    adw_tab_page_set_indicator_icon (page, icon);
    adw_tab_page_set_indicator_tooltip (page, _("Follows the Graph View"));
}

/* Where the tab was moved to, right of the graph or below it, is where it
 * opens next time. */
static gboolean
note_linked_side (gpointer data)
{
    NautilusGraph *self = data;
    GtkWidget *window;
    graphene_rect_t graph_box, tab_box;

    self->linked_side_id = 0;
    if (self->linked == NULL || self->slot == NULL)
    {
        return G_SOURCE_REMOVE;
    }
    mark_linked (self);
    window = gtk_widget_get_ancestor (GTK_WIDGET (self->slot), NAUTILUS_TYPE_WINDOW);
    if (window == NULL || !gtk_widget_get_mapped (GTK_WIDGET (self->linked)) ||
        gtk_widget_get_ancestor (GTK_WIDGET (self->linked), NAUTILUS_TYPE_WINDOW) != window ||
        !gtk_widget_compute_bounds (GTK_WIDGET (self->slot), window, &graph_box) ||
        !gtk_widget_compute_bounds (GTK_WIDGET (self->linked), window, &tab_box))
    {
        return G_SOURCE_REMOVE;
    }
    if (tab_box.origin.y >= graph_box.origin.y + graph_box.size.height - 1)
    {
        g_settings_set_boolean (nautilus_flier_settings (), "graph-tab-below", TRUE);
    }
    else if (tab_box.origin.x >= graph_box.origin.x + graph_box.size.width - 1)
    {
        g_settings_set_boolean (nautilus_flier_settings (), "graph-tab-below", FALSE);
    }
    return G_SOURCE_REMOVE;
}

static void
on_linked_moved (NautilusGraph *self)
{
    /* Once it has its place in the tile it went to. */
    g_clear_handle_id (&self->linked_side_id, g_source_remove);
    self->linked_side_id = g_timeout_add (300, note_linked_side, self);
}

/* With the files column on and the graph shown, a tab beside it. */
static void
sync_linked (NautilusGraph *self)
{
    gboolean wanted = graph_option ("graph-panel") && self->active && self->slot != NULL &&
                      gtk_widget_get_visible (GTK_WIDGET (self));
    GtkWidget *window;
    GFile *target = linked_target (self);

    if (!graph_option ("graph-panel") || !self->active)
    {
        unlink_tab (self, TRUE);
        return;
    }
    if (!wanted || self->linked != NULL || self->linked_dismissed || target == NULL ||
        g_object_get_data (G_OBJECT (self->slot), "mako-graph-follower") != NULL)
    {
        return;
    }
    window = gtk_widget_get_ancestor (GTK_WIDGET (self->slot), NAUTILUS_TYPE_WINDOW);
    if (window == NULL)
    {
        return;
    }
    self->linked = nautilus_window_open_beside (NAUTILUS_WINDOW (window), self->slot, target,
                                                graph_option ("graph-tab-below"));
    if (self->linked == NULL)
    {
        return;
    }
    g_object_weak_ref (G_OBJECT (self->linked), on_linked_gone, self);
    self->pushed = g_file_get_uri (target);
    g_signal_connect_swapped (self->linked, "notify::location", G_CALLBACK (on_linked_location), self);
    g_signal_connect_swapped (self->linked, "notify::parent", G_CALLBACK (on_linked_moved), self);
    mark_linked (self);
    if (self->selected_entry != NULL)
    {
        push_linked (self);
    }
}

/* Out of sight (another tab in front of the graph's): the tab beside goes
 * too, so it is clear it belongs to the graph; back when the graph is. */
static gboolean
hide_linked (gpointer data)
{
    NautilusGraph *self = data;
    GtkWidget *graph_view, *tab_view;

    self->linked_hide_id = 0;
    if (self->linked == NULL || gtk_widget_get_mapped (GTK_WIDGET (self)))
    {
        return G_SOURCE_REMOVE;
    }
    graph_view = self->slot != NULL ? gtk_widget_get_ancestor (GTK_WIDGET (self->slot), ADW_TYPE_TAB_VIEW) : NULL;
    tab_view = gtk_widget_get_ancestor (GTK_WIDGET (self->linked), ADW_TYPE_TAB_VIEW);
    if (graph_view != NULL && graph_view == tab_view)
    {
        /* Put among the graph's own tabs: it is what is looked at now. */
        return G_SOURCE_REMOVE;
    }
    unlink_tab (self, TRUE);
    return G_SOURCE_REMOVE;
}

static void
on_graph_unmap (NautilusGraph *self)
{
    /* Not for a moment's unmapping, as when the tab is dragged. */
    g_clear_handle_id (&self->linked_hide_id, g_source_remove);
    if (self->linked != NULL)
    {
        self->linked_hide_id = g_timeout_add (150, hide_linked, self);
    }
}

static gboolean
show_linked (gpointer data)
{
    NautilusGraph *self = data;

    self->linked_hide_id = 0;
    sync_linked (self);
    return G_SOURCE_REMOVE;
}

static void
on_graph_map (NautilusGraph *self)
{
    /* Not while mapping: the tab beside changes the window's tiles. */
    g_clear_handle_id (&self->linked_hide_id, g_source_remove);
    self->linked_hide_id = g_idle_add (show_linked, self);
}

static void
sync_panel (NautilusGraph *self)
{
    push_linked (self);
}

/* The inspector looks at the picked file or the selected folders. */
static void
notify_inspector (NautilusGraph *self)
{
    if (self->slot != NULL && gtk_widget_get_visible (GTK_WIDGET (self)))
    {
        g_object_notify (G_OBJECT (self->slot), "selection");
    }
}

static void
focus_panel (NautilusGraph *self)
{
    if (self->linked != NULL)
    {
        gtk_widget_grab_focus (GTK_WIDGET (self->linked));
    }
}

static void sync_linked (NautilusGraph *self);

/* The files of the selected folder are in a real tab beside the graph. */
static void
sync_panel_shown (NautilusGraph *self)
{
    gboolean shown = graph_option ("graph-panel");

    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->panel_toggle), shown);
    if (shown)
    {
        self->linked_dismissed = FALSE;
    }
    sync_linked (self);
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
on_panel_toggled (GtkToggleButton *button,
                  NautilusGraph   *self)
{
    if (gtk_toggle_button_get_active (button) != graph_option ("graph-panel"))
    {
        /* Every graph follows the setting. */
        g_settings_set_boolean (nautilus_flier_settings (), "graph-panel", gtk_toggle_button_get_active (button));
    }
}

static void
sync_columns (NautilusGraph *self)
{
    int columns = g_settings_get_int (nautilus_flier_settings (), "graph-columns");
    g_autofree char *text = columns > 0 ? g_strdup_printf ("%d", columns) : g_strdup (_("Auto"));

    self->syncing_columns = TRUE;
    gtk_range_set_value (GTK_RANGE (self->columns_scale), columns);
    self->syncing_columns = FALSE;
    gtk_label_set_text (GTK_LABEL (self->columns_label), text);
}

static void
on_columns_changed (GtkRange      *range,
                    NautilusGraph *self)
{
    int columns = (int) round (gtk_range_get_value (range));

    if (!self->syncing_columns && columns != g_settings_get_int (nautilus_flier_settings (), "graph-columns"))
    {
        self->settled = TRUE;
        g_settings_set_int (nautilus_flier_settings (), "graph-columns", columns);
    }
}

/* The bottom bar's options, for every graph. */
static void
on_graph_option (GSettings  *settings,
                 const char *key)
{
    if (option_cache != NULL)
    {
        g_hash_table_remove_all (option_cache);
    }
    for (GList *l = store.graphs; l != NULL; l = l->next)
    {
        NautilusGraph *graph = l->data;

        if (g_str_equal (key, "graph-panel"))
        {
            sync_panel_shown (graph);
        }
        else if (g_str_equal (key, "graph-path"))
        {
            gtk_widget_queue_draw (GTK_WIDGET (graph));
        }
    }
    if (g_str_equal (key, "graph-columns"))
    {
        for (GList *l = store.graphs; l != NULL; l = l->next)
        {
            sync_columns (l->data);
        }
    }
    if (g_str_equal (key, "graph-bento") || g_str_equal (key, "graph-compact") ||
        g_str_equal (key, "graph-columns"))
    {
        /* The arranging graphs rearrange; one arranged by hand keeps its places. */
        store_rebuild_all ();
    }
}

/* ------------------------------------------------------------ Preview */

static void
preview_item_free (PreviewItem *item)
{
    g_signal_handlers_disconnect_by_data (item->file, item);
    nautilus_file_monitor_remove (item->file, item);
    g_object_unref (item->file);
    g_free (item);
}

static void
preview_item_update (PreviewItem *item)
{
    g_autoptr (GdkPaintable) paintable = NULL;

    if (!nautilus_file_check_if_ready (item->file, NAUTILUS_FILE_ATTRIBUTE_INFO))
    {
        return;
    }
    /* Thumbnails as the views make them; "changed" brings them when done. */
    paintable = nautilus_file_get_icon_paintable (item->file, PREVIEW_ICON,
                                                  gtk_widget_get_scale_factor (item->image),
                                                  NAUTILUS_FILE_ICON_FLAGS_USE_THUMBNAILS);
    if (paintable != NULL)
    {
        gtk_image_set_from_paintable (GTK_IMAGE (item->image), paintable);
    }
}

static void
close_preview (NautilusGraph *self)
{
    if (self->preview_cancellable != NULL)
    {
        g_cancellable_cancel (self->preview_cancellable);
        g_clear_object (&self->preview_cancellable);
    }
    g_clear_pointer (&self->preview_items, g_ptr_array_unref);
    g_clear_pointer (&self->preview_uri, g_free);
    if (self->preview != NULL)
    {
        GtkWidget *preview = g_steal_pointer (&self->preview);

        gtk_popover_popdown (GTK_POPOVER (preview));
        gtk_widget_unparent (preview);
    }
}

static void
on_preview_activated (GtkFlowBox      *box,
                      GtkFlowBoxChild *child,
                      NautilusGraph   *self)
{
    PreviewItem *item = g_object_get_data (G_OBJECT (child), "preview-item");
    g_autoptr (GFile) location = NULL;
    g_autoptr (GFile) parent = NULL;
    g_autofree char *name = NULL;

    if (item == NULL)
    {
        return;
    }
    location = nautilus_file_get_location (item->file);
    parent = g_file_get_parent (location);
    name = g_file_get_basename (location);
    if (parent != NULL)
    {
        open_child (self, parent, name, nautilus_file_is_directory (item->file));
    }
}

static void
on_preview_open (GtkButton     *button,
                 NautilusGraph *self)
{
    Node *node = self->preview_uri != NULL ? find_node (self, self->preview_uri) : NULL;

    open_node (self, node, FALSE);
}

static void
on_preview_read (GObject      *source,
                 GAsyncResult *result,
                 gpointer      user_data)
{
    g_autoptr (NautilusGraph) self = user_data;
    GCancellable *cancellable = g_task_get_cancellable (G_TASK (result));
    g_autoptr (GPtrArray) entries = g_task_propagate_pointer (G_TASK (result), NULL);
    GtkWidget *box, *flow, *status;
    g_autofree char *count = NULL;

    /* Cancelled: closed, or another folder's card took its place. */
    if (entries == NULL || g_cancellable_is_cancelled (cancellable) || self->preview == NULL)
    {
        return;
    }
    box = gtk_popover_get_child (GTK_POPOVER (self->preview));
    flow = g_object_get_data (G_OBJECT (box), "flow");
    status = g_object_get_data (G_OBJECT (box), "status");

    count = g_strdup_printf (ngettext ("%u item", "%u items", entries->len), entries->len);
    gtk_label_set_text (GTK_LABEL (g_object_get_data (G_OBJECT (box), "count")), count);
    gtk_widget_set_visible (status, entries->len == 0 || entries->len > PREVIEW_ITEMS);
    if (entries->len == 0)
    {
        gtk_label_set_text (GTK_LABEL (status), _("Empty folder"));
    }
    else if (entries->len > PREVIEW_ITEMS)
    {
        g_autofree char *more = g_strdup_printf (_("and %u more"), entries->len - PREVIEW_ITEMS);

        gtk_label_set_text (GTK_LABEL (status), more);
    }

    for (guint i = 0; i < MIN (entries->len, PREVIEW_ITEMS); i++)
    {
        Entry *entry = g_ptr_array_index (entries, i);
        g_autoptr (GFile) location = g_file_get_child (G_FILE (source), entry->name);
        PreviewItem *item = g_new0 (PreviewItem, 1);
        GtkWidget *tile = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
        GtkWidget *label = gtk_label_new (entry->name);
        g_autoptr (GdkPaintable) fallback = entry_paintable (entry, PREVIEW_ICON,
                                                             gtk_widget_get_scale_factor (GTK_WIDGET (self)));
        GtkWidget *child;

        item->graph = self;
        item->file = nautilus_file_get (location);
        item->image = gtk_image_new_from_paintable (fallback);
        gtk_image_set_pixel_size (GTK_IMAGE (item->image), PREVIEW_ICON);
        gtk_widget_set_size_request (item->image, PREVIEW_ICON, PREVIEW_ICON);
        gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars (GTK_LABEL (label), 10);
        gtk_label_set_width_chars (GTK_LABEL (label), 10);
        gtk_box_append (GTK_BOX (tile), item->image);
        gtk_box_append (GTK_BOX (tile), label);
        gtk_widget_set_tooltip_text (tile, entry->name);
        gtk_flow_box_append (GTK_FLOW_BOX (flow), tile);
        child = gtk_widget_get_parent (tile);
        g_object_set_data (G_OBJECT (child), "preview-item", item);
        g_ptr_array_add (self->preview_items, item);

        g_signal_connect_swapped (item->file, "changed", G_CALLBACK (preview_item_update), item);
        nautilus_file_monitor_add (item->file, item,
                                   NAUTILUS_FILE_ATTRIBUTE_INFO |
                                   NAUTILUS_FILE_ATTRIBUTE_THUMBNAIL_INFO |
                                   NAUTILUS_FILE_ATTRIBUTE_THUMBNAIL_BUFFER);
        preview_item_update (item);
    }
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

/* Shows what is in @node's folder, in a popover at the node. */
static void
show_preview (NautilusGraph *self,
              Node          *node)
{
    GtkWidget *box, *header, *title, *count, *open, *close, *swin, *flow, *status;
    g_autoptr (GTask) task = NULL;

    close_preview (self);
    if (node == NULL)
    {
        return;
    }

    box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class (box, "graph-preview");
    header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    title = gtk_label_new (node->name);
    gtk_widget_add_css_class (title, "heading");
    gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_xalign (GTK_LABEL (title), 0);
    count = gtk_label_new ("");
    gtk_widget_add_css_class (count, "dim-label");
    gtk_widget_set_hexpand (count, TRUE);
    gtk_label_set_xalign (GTK_LABEL (count), 0);
    open = gtk_button_new_with_mnemonic (_("_Open"));
    gtk_widget_add_css_class (open, "flat");
    gtk_widget_set_tooltip_text (open, _("Go into the Folder (Ctrl+Double-click)"));
    g_signal_connect (open, "clicked", G_CALLBACK (on_preview_open), self);
    close = gtk_button_new_from_icon_name ("window-close-symbolic");
    gtk_widget_add_css_class (close, "flat");
    gtk_widget_add_css_class (close, "circular");
    gtk_widget_set_tooltip_text (close, _("Close Preview (Esc)"));
    g_signal_connect_swapped (close, "clicked", G_CALLBACK (close_preview), self);
    gtk_box_append (GTK_BOX (header), title);
    gtk_box_append (GTK_BOX (header), count);
    gtk_box_append (GTK_BOX (header), open);
    gtk_box_append (GTK_BOX (header), close);

    flow = gtk_flow_box_new ();
    gtk_flow_box_set_selection_mode (GTK_FLOW_BOX (flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_activate_on_single_click (GTK_FLOW_BOX (flow), FALSE);
    gtk_flow_box_set_homogeneous (GTK_FLOW_BOX (flow), TRUE);
    gtk_flow_box_set_min_children_per_line (GTK_FLOW_BOX (flow), 6);
    gtk_flow_box_set_max_children_per_line (GTK_FLOW_BOX (flow), 6);
    gtk_flow_box_set_row_spacing (GTK_FLOW_BOX (flow), 6);
    gtk_flow_box_set_column_spacing (GTK_FLOW_BOX (flow), 6);
    g_signal_connect (flow, "child-activated", G_CALLBACK (on_preview_activated), self);
    swin = gtk_scrolled_window_new ();
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (swin), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (swin), TRUE);
    gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (swin), 360);
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (swin), flow);
    status = gtk_label_new ("");
    gtk_widget_add_css_class (status, "dim-label");
    gtk_widget_set_visible (status, FALSE);

    gtk_box_append (GTK_BOX (box), header);
    gtk_box_append (GTK_BOX (box), swin);
    gtk_box_append (GTK_BOX (box), status);
    g_object_set_data (G_OBJECT (box), "flow", flow);
    g_object_set_data (G_OBJECT (box), "count", count);
    g_object_set_data (G_OBJECT (box), "status", status);

    self->preview = gtk_popover_new ();
    /* Stays while the canvas is moved; closes by its button, Esc or a
     * click on the canvas. */
    gtk_popover_set_autohide (GTK_POPOVER (self->preview), FALSE);
    gtk_popover_set_position (GTK_POPOVER (self->preview), GTK_POS_BOTTOM);
    gtk_popover_set_child (GTK_POPOVER (self->preview), box);
    gtk_widget_set_parent (self->preview, GTK_WIDGET (self));
    self->preview_uri = g_strdup (node->uri);
    self->preview_items = g_ptr_array_new_with_free_func ((GDestroyNotify) preview_item_free);
    self->preview_cancellable = g_cancellable_new ();

    task = g_task_new (node->location, self->preview_cancellable, on_preview_read, g_object_ref (self));
    g_task_run_in_thread (task, read_contents_thread);

    point_preview (self);
    gtk_widget_queue_allocate (GTK_WIDGET (self));
    gtk_popover_popup (GTK_POPOVER (self->preview));
}

/* Keeps the popover at its node as the canvas moves; gone with the node. */
static gboolean
point_preview (NautilusGraph *self)
{
    Node *node = self->preview_uri != NULL ? find_node (self, self->preview_uri) : NULL;
    Pos *pos;
    double wx, wy, w, h;

    if (node == NULL)
    {
        return FALSE;
    }
    pos = pos_of (self, node);
    to_widget (self, pos->x, pos->y, &wx, &wy);
    w = MAX (node->w * self->zoom, 1);
    h = MAX (node->h * self->zoom, 1);
    gtk_popover_set_pointing_to (GTK_POPOVER (self->preview),
                                 &(GdkRectangle) { (int) (wx - w / 2), (int) (wy - h / 2), (int) w, (int) h });
    return TRUE;
}

static void
close_preview_idle (gpointer data)
{
    g_autoptr (NautilusGraph) self = data;

    if (self->preview != NULL && (self->preview_uri == NULL || find_node (self, self->preview_uri) == NULL))
    {
        close_preview (self);
    }
}

/* ------------------------------------------------------------- Actions */

static void
action_arrange (GtkWidget  *widget,
                const char *action_name,
                GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);

    if (self->view == NULL)
    {
        return;
    }
    self->view->free = FALSE;
    store_save ();
    arrange (self);
}

static void
action_depth (GtkWidget  *widget,
              const char *action_name,
              GVariant   *parameter)
{
    int depth = CLAMP (store.depth + (g_str_equal (action_name, "graph.depth-up") ? 1 : -1), MIN_DEPTH, MAX_DEPTH);

    if (depth == store.depth)
    {
        return;
    }
    store.depth = depth;
    /* A new depth is a fresh start for the folds made by hand. */
    g_hash_table_remove_all (store.folds);
    store_save ();
    for (GList *l = store.graphs; l != NULL; l = l->next)
    {
        NautilusGraph *graph = l->data;

        sync_depth (graph);
        graph->view_moved = FALSE;
        graph->settled = FALSE;
    }
    store_rebuild_all ();
}

static void
action_fit (GtkWidget  *widget,
            const char *action_name,
            GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);

    /* The first press fits it all; the next one, readable again. */
    self->view_moved = FALSE;
    fit_view (self, g_str_equal (action_name, "graph.fit-readable"));
}

static void
action_open (GtkWidget  *widget,
             const char *action_name,
             GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);

    open_node (self, self->selected, g_str_equal (action_name, "graph.open-tab"));
}

static void
action_fold (GtkWidget  *widget,
             const char *action_name,
             GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);

    fold_node (self, self->selected, -1);
}

static void
action_card (GtkWidget  *widget,
             const char *action_name,
             GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);

    toggle_card (self, self->selected);
}

static void
action_preview (GtkWidget  *widget,
                const char *action_name,
                GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);

    show_preview (self, self->selected);
}

static void
action_bookmark (GtkWidget  *widget,
                 const char *action_name,
                 GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);
    GtkRoot *root = gtk_widget_get_root (widget);

    if (self->selected == NULL)
    {
        return;
    }
    if (!nautilus_bookmark_list_contains (self->bookmarks, self->selected->location))
    {
        nautilus_bookmark_list_add (self->bookmarks, self->selected->location, -1);
    }
    else if (NAUTILUS_IS_WINDOW (root))
    {
        nautilus_window_remove_bookmark (NAUTILUS_WINDOW (root), self->selected->location);
    }
}

/* Back to how the folder first looked: what is under it folded to the
 * graph's depth, no cards, and placed by the tidy tree again. */
static void
action_reset (GtkWidget  *widget,
              const char *action_name,
              GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);
    g_autofree char *prefix = NULL;
    GHashTableIter iter;
    gpointer key;

    if (self->selected == NULL || self->view == NULL)
    {
        return;
    }
    prefix = g_str_has_suffix (self->selected->uri, "/") ? g_strdup (self->selected->uri)
                                                         : g_strconcat (self->selected->uri, "/", NULL);
    g_hash_table_iter_init (&iter, store.folds);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        if (g_str_equal (key, self->selected->uri) || g_str_has_prefix (key, prefix))
        {
            g_hash_table_iter_remove (&iter);
        }
    }
    g_hash_table_iter_init (&iter, store.cards);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        if (g_str_equal (key, self->selected->uri) || g_str_has_prefix (key, prefix))
        {
            g_hash_table_iter_remove (&iter);
        }
    }
    /* What is under it comes back where the tree puts it. */
    g_hash_table_iter_init (&iter, self->view->positions);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        if (g_str_has_prefix (key, prefix))
        {
            g_hash_table_iter_remove (&iter);
        }
    }
    self->settled = TRUE;
    store_save ();
    store_rebuild_all ();
}

static void
action_unlink (GtkWidget  *widget,
               const char *action_name,
               GVariant   *parameter)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);
    gboolean changed = FALSE;

    if (self->selected == NULL)
    {
        return;
    }
    for (guint i = store.links->len; i > 0; i--)
    {
        Link *link = g_ptr_array_index (store.links, i - 1);

        if (g_str_equal (link->a, self->selected->uri) || g_str_equal (link->b, self->selected->uri))
        {
            g_ptr_array_remove_index (store.links, i - 1);
            changed = TRUE;
        }
    }
    if (changed)
    {
        store_save ();
        store_redraw_all ();
    }
}

/* ---------------------------------------------------------------- Menu */

static void
unparent_now (gpointer data)
{
    g_autoptr (GtkWidget) popover = data;

    if (gtk_widget_get_parent (popover) != NULL)
    {
        gtk_widget_unparent (popover);
    }
}

/* Not at once: the menu's action is looked up through its parent after
 * it closes. */
static void
unparent_later (GtkWidget *popover)
{
    g_idle_add_once (unparent_now, g_object_ref (popover));
}

static gboolean
has_links (Node *node)
{
    for (guint i = 0; i < store.links->len; i++)
    {
        Link *link = g_ptr_array_index (store.links, i);

        if (g_str_equal (link->a, node->uri) || g_str_equal (link->b, node->uri))
        {
            return TRUE;
        }
    }
    return FALSE;
}

static void
popup_menu (NautilusGraph *self,
            double         x,
            double         y)
{
    g_autoptr (GMenu) menu = g_menu_new ();
    g_autoptr (GMenu) node_section = g_menu_new ();
    g_autoptr (GMenu) edit_section = g_menu_new ();
    g_autoptr (GMenu) graph_section = g_menu_new ();
    Node *node = self->selected;
    GtkWidget *popover;

    if (node != NULL)
    {
        g_menu_append (node_section, _("_Go Into"), "graph.open");
        g_menu_append (node_section, _("Open in New _Tab"), "graph.open-tab");
        g_menu_append_section (menu, NULL, G_MENU_MODEL (node_section));
        if (node->level > 0)
        {
            g_menu_append (edit_section, node_open (node) ? _("_Hide Subfolders") : _("_Show Subfolders"),
                           "graph.fold");
        }
        g_menu_append (edit_section, node->card ? _("Close _Card") : _("Open as _Card"), "graph.card");
        g_menu_append (edit_section, _("_Preview"), "graph.preview");
        if (has_links (node))
        {
            g_menu_append (edit_section, _("Remove _Links"), "graph.unlink");
        }
        g_menu_append (edit_section, _("R_eset"), "graph.reset");
        g_menu_append (edit_section,
                       nautilus_bookmark_list_contains (self->bookmarks, node->location)
                       ? _("_Remove Bookmark") : _("_Bookmark"),
                       "graph.bookmark");
        g_menu_append_section (menu, NULL, G_MENU_MODEL (edit_section));
    }
    g_menu_append (graph_section, _("A_rrange"), "graph.arrange");
    g_menu_append (graph_section, _("_Fit to View"), "graph.fit");
    g_menu_append_section (menu, NULL, G_MENU_MODEL (graph_section));

    popover = gtk_popover_menu_new_from_model (G_MENU_MODEL (menu));
    gtk_widget_set_parent (popover, GTK_WIDGET (self));
    gtk_popover_set_has_arrow (GTK_POPOVER (popover), FALSE);
    gtk_widget_set_halign (popover, GTK_ALIGN_START);
    gtk_popover_set_pointing_to (GTK_POPOVER (popover), &(GdkRectangle) { (int) x, (int) y, 1, 1 });
    g_signal_connect (popover, "closed", G_CALLBACK (unparent_later), NULL);
    gtk_popover_popup (GTK_POPOVER (popover));
}

/* -------------------------------------------------------------- Input */

/* The tray behind @node's block of plain subfolders, in widget
 * coordinates; FALSE if it has none. */
static gboolean
tray_rect (NautilusGraph   *self,
           Node            *node,
           graphene_rect_t *rect)
{
    double x1 = G_MAXDOUBLE, y1 = G_MAXDOUBLE, x2 = -G_MAXDOUBLE, y2 = -G_MAXDOUBLE;
    double pad = 8 * self->zoom;
    gboolean any = FALSE;

    for (guint k = 0; k < node->kids->len; k++)
    {
        Node *kid = g_ptr_array_index (node->kids, k);
        double kx, ky, hw = kid->w / 2.0 * self->zoom, hh = kid->h / 2.0 * self->zoom;

        if (!kid->packed)
        {
            continue;
        }
        any = TRUE;
        to_widget (self, pos_of (self, kid)->x, pos_of (self, kid)->y, &kx, &ky);
        x1 = MIN (x1, kx - hw);
        x2 = MAX (x2, kx + hw);
        y1 = MIN (y1, ky - hh);
        y2 = MAX (y2, ky + hh);
    }
    if (any)
    {
        *rect = GRAPHENE_RECT_INIT (x1 - pad, y1 - pad, x2 - x1 + 2 * pad, y2 - y1 + 2 * pad);
    }
    return any;
}

static Node *
tray_at (NautilusGraph *self,
         double         x,
         double         y)
{
    for (guint i = self->nodes->len; i > 0; i--)
    {
        Node *node = g_ptr_array_index (self->nodes, i - 1);
        graphene_rect_t rect;

        if (tray_rect (self, node, &rect) && graphene_rect_contains_point (&rect, &GRAPHENE_POINT_INIT (x, y)))
        {
            return node;
        }
    }
    return NULL;
}

/* The card tile or the card's close button at (@x, @y), if any. */
static GtkWidget *
card_part_at (NautilusGraph *self,
              double         x,
              double         y,
              const char    *key)
{
    GtkWidget *picked = NULL;
    GtkWidget *child = node_child_at (self, x, y, &picked);

    for (GtkWidget *w = picked; w != NULL && w != child; w = gtk_widget_get_parent (w))
    {
        if (g_object_get_data (G_OBJECT (w), key) != NULL)
        {
            return w;
        }
    }
    return NULL;
}

/* A click on a file in a card: it is picked, in the column and the
 * inspector too. */
static void
pick_entry (NautilusGraph *self,
            Node          *node,
            GtkWidget     *tile)
{
    const char *name = g_object_get_data (G_OBJECT (tile), "graph-entry");
    g_autoptr (GFile) location = g_file_get_child (node->location, name);

    if (self->selected != node || g_hash_table_size (self->selection) != 1)
    {
        select_node (self, node);
    }
    g_free (self->selected_entry);
    self->selected_entry = g_file_get_uri (location);
    for (GtkWidget *w = gtk_widget_get_first_child (gtk_widget_get_parent (tile)); w != NULL;
         w = gtk_widget_get_next_sibling (w))
    {
        if (w == tile)
        {
            gtk_widget_add_css_class (w, "selected");
        }
        else
        {
            gtk_widget_remove_css_class (w, "selected");
        }
    }
    push_linked (self);
    notify_inspector (self);
}

static void
on_drag_begin (GtkGestureDrag *gesture,
               double          x,
               double          y,
               NautilusGraph  *self)
{
    GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (gesture));
    Node *node;

    if (in_chrome (self, x, y))
    {
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    if (card_part_at (self, x, y, "graph-close-card") != NULL)
    {
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    gtk_widget_grab_focus (GTK_WIDGET (self));
    node = node_at (self, x, y);
    self->moved = FALSE;
    self->drag_node = node;
    if (node == NULL && !(state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK)) &&
        (self->drag_node = tray_at (self, x, y)) != NULL)
    {
        /* The tray's background moves the block. */
        self->drag = DRAG_TRAY;
        self->tray_last_x = self->tray_last_y = 0;
        return;
    }
    if (node == NULL)
    {
        /* A selection box, adding to the selection with Shift or Ctrl. */
        self->drag = DRAG_BAND;
        self->band_x0 = self->band_x1 = x;
        self->band_y0 = self->band_y1 = y;
        g_clear_pointer (&self->band_base, g_hash_table_unref);
        self->band_base = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
        if (state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK))
        {
            GHashTableIter iter;
            gpointer uri;

            g_hash_table_iter_init (&iter, self->selection);
            while (g_hash_table_iter_next (&iter, &uri, NULL))
            {
                g_hash_table_add (self->band_base, g_strdup (uri));
            }
        }
        return;
    }
    if (state & GDK_SHIFT_MASK)
    {
        self->drag = DRAG_LINK;
        self->link_x = x;
        self->link_y = y;
        select_node (self, node);
        return;
    }
    if (state & GDK_CONTROL_MASK)
    {
        toggle_node (self, node);
        self->drag = DRAG_NONE;
        return;
    }
    {
        Pos *pos = pos_of (self, node);

        self->drag = DRAG_NODE;
        self->drag_from_x = pos->x;
        self->drag_from_y = pos->y;
    }
    {
        GtkWidget *tile = card_part_at (self, x, y, "graph-entry");

        if (tile != NULL)
        {
            pick_entry (self, node, tile);
            return;
        }
    }
    /* Grabbing one of several selected moves them all. */
    if (!is_selected (self, node))
    {
        select_node (self, node);
    }
    else
    {
        self->selected = node;
        sync_selection (self);
    }
}

/* Moves the selected nodes and the folders under them by (@dx, @dy). */
static void
move_selection (NautilusGraph *self,
                double         dx,
                double         dy)
{
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *other = g_ptr_array_index (self->nodes, i);

        for (Node *n = other; n != NULL; n = n->parent)
        {
            if (is_selected (self, n))
            {
                Pos *pos = pos_of (self, other);

                pos->x += dx;
                pos->y += dy;
                break;
            }
        }
    }
}

/* The selection box: every node it touches, on top of the base. */
static void
update_band (NautilusGraph *self)
{
    double x1 = MIN (self->band_x0, self->band_x1), x2 = MAX (self->band_x0, self->band_x1);
    double y1 = MIN (self->band_y0, self->band_y1), y2 = MAX (self->band_y0, self->band_y1);
    GHashTableIter iter;
    gpointer uri;
    Node *last = NULL;

    g_hash_table_remove_all (self->selection);
    g_hash_table_iter_init (&iter, self->band_base);
    while (g_hash_table_iter_next (&iter, &uri, NULL))
    {
        g_hash_table_add (self->selection, g_strdup (uri));
    }
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        Pos *pos = pos_of (self, node);
        double wx, wy, hw = node->w * self->zoom / 2, hh = node->h * self->zoom / 2;

        to_widget (self, pos->x, pos->y, &wx, &wy);
        if (wx + hw >= x1 && wx - hw <= x2 && wy + hh >= y1 && wy - hh <= y2)
        {
            g_hash_table_add (self->selection, g_strdup (node->uri));
            last = node;
        }
    }
    /* The column follows the selection only when the box lets go. */
    self->selected = last;
    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *n = g_ptr_array_index (self->nodes, i);

        if (is_selected (self, n))
        {
            gtk_widget_add_css_class (n->widget, "selected");
        }
        else
        {
            gtk_widget_remove_css_class (n->widget, "selected");
        }
    }
}

static void
on_drag_update (GtkGestureDrag *gesture,
                double          ox,
                double          oy,
                NautilusGraph  *self)
{
    double sx, sy;

    if (!self->moved && hypot (ox, oy) < 4)
    {
        return;
    }
    if (!self->moved && (self->drag == DRAG_NODE || self->drag == DRAG_TRAY) && self->tick_id != 0)
    {
        /* Grabbed while gliding: stop where it is. */
        gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->tick_id);
        self->tick_id = 0;
        self->drag_from_x = pos_of (self, self->drag_node)->x;
        self->drag_from_y = pos_of (self, self->drag_node)->y;
    }
    self->moved = TRUE;
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);

    switch (self->drag)
    {
        case DRAG_BAND:
        {
            gtk_gesture_drag_get_start_point (gesture, &sx, &sy);
            self->band_x1 = sx + ox;
            self->band_y1 = sy + oy;
            update_band (self);
            gtk_widget_queue_draw (GTK_WIDGET (self));
        }
        break;

        case DRAG_NODE:
        {
            Pos *pos = pos_of (self, self->drag_node);

            /* Folders take their subfolders along. */
            move_selection (self,
                            self->drag_from_x + ox / self->zoom - pos->x,
                            self->drag_from_y + oy / self->zoom - pos->y);
            store_redraw_all ();
        }
        break;

        case DRAG_TRAY:
        {
            double dx = (ox - self->tray_last_x) / self->zoom, dy = (oy - self->tray_last_y) / self->zoom;

            self->tray_last_x = ox;
            self->tray_last_y = oy;
            for (guint k = 0; k < self->drag_node->kids->len; k++)
            {
                Node *kid = g_ptr_array_index (self->drag_node->kids, k);

                if (kid->packed)
                {
                    pos_of (self, kid)->x += dx;
                    pos_of (self, kid)->y += dy;
                }
            }
            store_redraw_all ();
        }
        break;

        case DRAG_LINK:
        {
            gtk_gesture_drag_get_start_point (gesture, &sx, &sy);
            self->link_x = sx + ox;
            self->link_y = sy + oy;
            gtk_widget_queue_draw (GTK_WIDGET (self));
        }
        break;

        default:
        break;
    }
}

static void
on_drag_end (GtkGestureDrag *gesture,
             double          ox,
             double          oy,
             NautilusGraph  *self)
{
    if (self->drag == DRAG_TRAY && !self->moved)
    {
        /* A click on the tray: nothing selected. */
        select_node (self, NULL);
        close_preview (self);
    }
    else if ((self->drag == DRAG_NODE || self->drag == DRAG_TRAY) && self->moved)
    {
        /* Placed by hand: this graph stops arranging itself. */
        self->view->free = TRUE;
        store_save ();
    }
    else if (self->drag == DRAG_BAND && !self->moved)
    {
        /* A click on the canvas: nothing selected, no popover. */
        select_node (self, NULL);
        close_preview (self);
    }
    else if (self->drag == DRAG_BAND)
    {
        sync_selection (self);
    }
    else if (self->drag == DRAG_LINK && self->moved)
    {
        Node *target = node_at (self, self->link_x, self->link_y);

        if (target != NULL && target != self->drag_node)
        {
            int i = store_find_link (self->drag_node->uri, target->uri);

            /* Drawing a link again takes it away. */
            if (i >= 0)
            {
                g_ptr_array_remove_index (store.links, i);
            }
            else
            {
                Link *link = g_new0 (Link, 1);

                link->a = g_strdup (self->drag_node->uri);
                link->b = g_strdup (target->uri);
                g_ptr_array_add (store.links, link);
            }
            store_save ();
        }
        store_redraw_all ();
    }
    self->drag = DRAG_NONE;
    self->drag_node = NULL;
    g_clear_pointer (&self->band_base, g_hash_table_unref);
    gtk_widget_queue_draw (GTK_WIDGET (self));
}

/* Middle button: drag moves the canvas, a click opens a folder in a new
 * tab. */
static void
on_pan_begin (GtkGestureDrag *gesture,
              double          x,
              double          y,
              NautilusGraph  *self)
{
    if (in_chrome (self, x, y))
    {
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    self->pan_from_x = self->pan_x;
    self->pan_from_y = self->pan_y;
    self->panning = FALSE;
}

static void
on_pan_update (GtkGestureDrag *gesture,
               double          ox,
               double          oy,
               NautilusGraph  *self)
{
    if (!self->panning && hypot (ox, oy) < 4)
    {
        return;
    }
    self->panning = TRUE;
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    self->view_moved = TRUE;
    self->pan_x = self->pan_from_x + ox;
    self->pan_y = self->pan_from_y + oy;
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
on_pan_end (GtkGestureDrag *gesture,
            double          ox,
            double          oy,
            NautilusGraph  *self)
{
    double sx, sy;

    if (!self->panning && gtk_gesture_drag_get_start_point (gesture, &sx, &sy))
    {
        Node *node = node_at (self, sx, sy);

        if (node != NULL)
        {
            open_node (self, node, TRUE);
        }
    }
    self->panning = FALSE;
}

static void
on_click (GtkGestureClick *gesture,
          int              n_press,
          double           x,
          double           y,
          NautilusGraph   *self)
{
    guint button = gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
    GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (gesture));
    GtkWidget *picked = NULL;
    GtkWidget *child;
    Node *node;

    if (in_chrome (self, x, y))
    {
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    child = node_child_at (self, x, y, &picked);
    node = child != NULL ? g_object_get_data (G_OBJECT (child), "graph-node") : NULL;
    if (node != NULL && card_part_at (self, x, y, "graph-close-card") != NULL)
    {
        if (button == GDK_BUTTON_PRIMARY && n_press == 1)
        {
            toggle_card (self, node);
        }
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
        return;
    }

    if (button == GDK_BUTTON_PRIMARY && n_press == 2 && node != NULL)
    {
        /* A file in a card opens; so does a folder there. */
        for (GtkWidget *w = picked; w != NULL && w != child; w = gtk_widget_get_parent (w))
        {
            const char *name = g_object_get_data (G_OBJECT (w), "graph-entry");

            if (name != NULL)
            {
                open_child (self, node->location, name,
                            GPOINTER_TO_INT (g_object_get_data (G_OBJECT (w), "graph-entry-dir")));
                return;
            }
        }
        if (state & GDK_CONTROL_MASK)
        {
            open_node (self, node, FALSE);
        }
        else if (state & GDK_ALT_MASK)
        {
            show_preview (self, node);
        }
        else
        {
            toggle_card (self, node);
        }
    }
    else if (button == GDK_BUTTON_SECONDARY)
    {
        /* On one of several selected: they stay selected. */
        if (!is_selected (self, node))
        {
            select_node (self, node);
        }
        else
        {
            self->selected = node;
            sync_selection (self);
        }
        popup_menu (self, x, y);
    }
}

static gboolean
on_scroll (GtkEventControllerScroll *controller,
           double                    dx,
           double                    dy,
           NautilusGraph            *self)
{
    GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (controller));
    GdkScrollUnit unit = gtk_event_controller_scroll_get_unit (controller);

    if (in_chrome (self, self->pointer_x, self->pointer_y))
    {
        return GDK_EVENT_PROPAGATE;
    }
    if (unit == GDK_SCROLL_UNIT_SURFACE && !(state & GDK_CONTROL_MASK))
    {
        /* Touchpad: two fingers move the canvas, pinch zooms. */
        self->view_moved = TRUE;
        self->pan_x -= dx;
        self->pan_y -= dy;
        gtk_widget_queue_allocate (GTK_WIDGET (self));
    }
    else if (unit != GDK_SCROLL_UNIT_SURFACE && (state & GDK_SHIFT_MASK))
    {
        /* Shift+wheel: sideways. */
        self->view_moved = TRUE;
        self->pan_x -= (dy != 0 ? dy : dx) * 48;
        gtk_widget_queue_allocate (GTK_WIDGET (self));
    }
    else
    {
        double steps = unit == GDK_SCROLL_UNIT_SURFACE ? dy / 20.0 : dy;

        zoom_at (self, pow (1.15, -steps), self->pointer_x, self->pointer_y);
    }
    return GDK_EVENT_STOP;
}

static void
on_motion (GtkEventControllerMotion *controller,
           double                    x,
           double                    y,
           NautilusGraph            *self)
{
    self->pointer_x = x;
    self->pointer_y = y;
}

static void
on_zoom_begin (GtkGesture       *gesture,
               GdkEventSequence *sequence,
               NautilusGraph    *self)
{
    self->zoom_gesture_start = self->zoom;
}

static void
on_zoom_changed (GtkGestureZoom *gesture,
                 double          scale,
                 NautilusGraph  *self)
{
    double x, y;

    if (!gtk_gesture_get_bounding_box_center (GTK_GESTURE (gesture), &x, &y))
    {
        x = self->pointer_x;
        y = self->pointer_y;
    }
    zoom_at (self, self->zoom_gesture_start * scale / self->zoom, x, y);
}

static gboolean
on_key (GtkEventControllerKey *controller,
        guint                  keyval,
        guint                  keycode,
        GdkModifierType        state,
        NautilusGraph         *self)
{
    double cx = canvas_width (self) / 2.0;
    double cy = gtk_widget_get_height (GTK_WIDGET (self)) / 2.0;

    if (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK) )
    {
        return GDK_EVENT_PROPAGATE;
    }
    switch (keyval)
    {
        case GDK_KEY_Escape:
        {
            if (self->preview != NULL)
            {
                close_preview (self);
                return GDK_EVENT_STOP;
            }
            if (self->selected != NULL)
            {
                select_node (self, NULL);
                return GDK_EVENT_STOP;
            }
        }
        return GDK_EVENT_PROPAGATE;

        case GDK_KEY_Return:
        case GDK_KEY_KP_Enter:
        {
            open_node (self, self->selected, (state & GDK_SHIFT_MASK) != 0);
        }
        return GDK_EVENT_STOP;

        case GDK_KEY_Up:
        case GDK_KEY_Down:
        case GDK_KEY_Left:
        case GDK_KEY_Right:
        {
            /* Only Shift opens and closes: unfolds, folds, and up a folder
             * from the graph's own. */
            if ((state & GDK_SHIFT_MASK) && (keyval == GDK_KEY_Left || keyval == GDK_KEY_Right))
            {
                Node *node = self->selected;

                if (node == NULL)
                {
                    step (self, keyval);
                }
                else if (keyval == GDK_KEY_Left && node->level == 0)
                {
                    g_autoptr (GFile) up = g_file_get_parent (node->location);

                    if (up != NULL)
                    {
                        open_location (self, up, FALSE);
                    }
                }
                else if (keyval == GDK_KEY_Left && node->kids->len == 0 && node->parent != NULL)
                {
                    /* Nothing open under it: folds the folder it is in, and goes there. */
                    select_node (self, node->parent);
                    fold_node (self, node->parent, FALSE);
                }
                else
                {
                    fold_node (self, node, keyval == GDK_KEY_Right);
                }
            }
            else
            {
                step (self, keyval);
            }
        }
        return GDK_EVENT_STOP;

        case GDK_KEY_space:
        {
            toggle_card (self, self->selected);
        }
        return GDK_EVENT_STOP;

        case GDK_KEY_Tab:
        case GDK_KEY_ISO_Left_Tab:
        {
            focus_panel (self);
        }
        return GDK_EVENT_STOP;

        case GDK_KEY_Home:
        {
            if (self->nodes->len > 0)
            {
                Node *root = g_ptr_array_index (self->nodes, 0);

                select_node (self, root);
                show_node (self, root);
            }
        }
        return GDK_EVENT_STOP;

        case GDK_KEY_plus:
        case GDK_KEY_equal:
        case GDK_KEY_KP_Add:
        {
            zoom_at (self, 1.2, cx, cy);
        }
        return GDK_EVENT_STOP;

        case GDK_KEY_minus:
        case GDK_KEY_KP_Subtract:
        {
            zoom_at (self, 1 / 1.2, cx, cy);
        }
        return GDK_EVENT_STOP;

        case GDK_KEY_0:
        {
            self->view_moved = FALSE;
            fit_view (self, FALSE);
        }
        return GDK_EVENT_STOP;

        default:
        break;
    }
    if (!(state & GDK_SHIFT_MASK) || gdk_keyval_to_unicode (keyval) != 0)
    {
        return typeahead (self, keyval) ? GDK_EVENT_STOP : GDK_EVENT_PROPAGATE;
    }
    return GDK_EVENT_PROPAGATE;
}

/* ------------------------------------------------------------ Drawing */

static void
nautilus_graph_measure (GtkWidget      *widget,
                        GtkOrientation  orientation,
                        int             for_size,
                        int            *minimum,
                        int            *natural,
                        int            *minimum_baseline,
                        int            *natural_baseline)
{
    *minimum = *natural = 0;
}

static void
nautilus_graph_size_allocate (GtkWidget *widget,
                              int        width,
                              int        height,
                              int        baseline)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);
    double cw = width;
    int w, h;

    if (self->fit_pending)
    {
        fit_view (self, TRUE);
    }

    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        Pos *pos = pos_of (self, node);
        GskTransform *transform = NULL;
        double wx, wy;

        measure_node (node);
        to_widget (self, pos->x, pos->y, &wx, &wy);
        transform = gsk_transform_translate (transform, &GRAPHENE_POINT_INIT (wx, wy));
        transform = gsk_transform_scale (transform, self->zoom, self->zoom);
        transform = gsk_transform_translate (transform, &GRAPHENE_POINT_INIT (-node->w / 2.0, -node->h / 2.0));
        gtk_widget_allocate (node->widget, node->w, node->h, -1, transform);
    }

    gtk_widget_measure (self->toolbar, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &w, NULL, NULL);
    gtk_widget_measure (self->toolbar, GTK_ORIENTATION_VERTICAL, w, NULL, &h, NULL, NULL);
    gtk_widget_size_allocate (self->toolbar, &(GtkAllocation) { 12, 12, MAX (1, MIN (w, cw - 24)), h }, -1);

    if (gtk_widget_get_visible (self->empty))
    {
        gtk_widget_measure (self->empty, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &w, NULL, NULL);
        w = MAX (1, MIN (w, cw - 48));
        gtk_widget_measure (self->empty, GTK_ORIENTATION_VERTICAL, w, NULL, &h, NULL, NULL);
        gtk_widget_size_allocate (self->empty,
                                  &(GtkAllocation) { (cw - w) / 2, height * 2 / 3, w, h }, -1);
    }

    if (self->preview != NULL && !point_preview (self))
    {
        /* Its folder left the graph. Not while allocating: from an idle. */
        g_idle_add_once ((GSourceOnceFunc) close_preview_idle, g_object_ref (self));
    }

    /* The context menu and the preview. */
    for (GtkWidget *child = gtk_widget_get_first_child (widget);
         child != NULL;
         child = gtk_widget_get_next_sibling (child))
    {
        if (GTK_IS_POPOVER (child))
        {
            gtk_popover_present (GTK_POPOVER (child));
        }
    }
}

static void
stroke (GtkSnapshot    *snapshot,
        GskPathBuilder *builder,
        const GdkRGBA  *color,
        float           width,
        gboolean        dashed)
{
    g_autoptr (GskPath) path = gsk_path_builder_free_to_path (builder);
    g_autoptr (GskStroke) stroke = gsk_stroke_new (width);

    gsk_stroke_set_line_cap (stroke, GSK_LINE_CAP_ROUND);
    gsk_stroke_set_line_join (stroke, GSK_LINE_JOIN_ROUND);
    if (dashed)
    {
        gsk_stroke_set_dash (stroke, (float[]) { 5, 6 }, 2);
    }
    gtk_snapshot_append_stroke (snapshot, path, stroke, color);
}

/* From (@px, @py) right to the trunk at @tx, along it, and right again
 * to (@cx, @cy), with rounded corners. */
static void
elbow (GskPathBuilder *builder,
       double          px,
       double          py,
       double          tx,
       double          cx,
       double          cy,
       double          radius)
{
    double r = MIN (radius, fabs (cy - py) / 2);
    double dir = cy > py ? 1 : -1;

    gsk_path_builder_move_to (builder, px, py);
    if (r < 0.5)
    {
        gsk_path_builder_line_to (builder, cx, cy);
        return;
    }
    gsk_path_builder_line_to (builder, tx - r, py);
    gsk_path_builder_quad_to (builder, tx, py, tx, py + dir * r);
    gsk_path_builder_line_to (builder, tx, cy - dir * r);
    gsk_path_builder_quad_to (builder, tx, cy, tx + r, cy);
    gsk_path_builder_line_to (builder, cx, cy);
}

/* Whether @node is @leaf or a folder above it. */
static gboolean
leads_to (Node *node,
          Node *leaf)
{
    for (Node *n = leaf; n != NULL; n = n->parent)
    {
        if (n == node)
        {
            return TRUE;
        }
    }
    return FALSE;
}

/* The lines from each folder to what is under it: one trunk per folder,
 * a branch to each subfolder, one to each block of plain ones, which gets
 * a tray of its own. The way down to the selected folder in the accent
 * color. */
static void
draw_tree (NautilusGraph *self,
           GtkSnapshot   *snapshot,
           const GdkRGBA *fg,
           const GdkRGBA *accent)
{
    GskPathBuilder *tree = gsk_path_builder_new ();
    GskPathBuilder *lit = gsk_path_builder_new ();
    GdkRGBA line = *fg, tray = *fg, lit_line = *accent;
    double radius = 8 * self->zoom;

    line.alpha = 0.3;
    tray.alpha = 0.035;
    lit_line.alpha = 0.9;
    if (!graph_option ("graph-path"))
    {
        lit_line = line;
    }

    for (guint i = 0; i < self->nodes->len; i++)
    {
        Node *node = g_ptr_array_index (self->nodes, i);
        double px, py, pr, tx = G_MAXDOUBLE;
        double bx1 = G_MAXDOUBLE, by1 = G_MAXDOUBLE, bx2 = -G_MAXDOUBLE, by2 = -G_MAXDOUBLE;
        gboolean block = FALSE, block_lit = FALSE;

        if (node->kids->len == 0)
        {
            continue;
        }
        to_widget (self, pos_of (self, node)->x, pos_of (self, node)->y, &px, &py);
        pr = px + node->w / 2.0 * self->zoom;

        for (guint k = 0; k < node->kids->len; k++)
        {
            Node *kid = g_ptr_array_index (node->kids, k);
            double kx, ky, hw = kid->w / 2.0 * self->zoom, hh = kid->h / 2.0 * self->zoom;

            to_widget (self, pos_of (self, kid)->x, pos_of (self, kid)->y, &kx, &ky);
            tx = MIN (tx, kx - hw);
            if (kid->packed)
            {
                block = TRUE;
                block_lit |= self->selected != NULL && leads_to (kid, self->selected);
                bx1 = MIN (bx1, kx - hw);
                bx2 = MAX (bx2, kx + hw);
                by1 = MIN (by1, ky - hh);
                by2 = MAX (by2, ky + hh);
            }
        }
        if (block)
        {
            double pad = 8 * self->zoom;
            graphene_rect_t rect = GRAPHENE_RECT_INIT (bx1 - pad, by1 - pad, bx2 - bx1 + 2 * pad, by2 - by1 + 2 * pad);
            GskRoundedRect rounded;

            gsk_rounded_rect_init_from_rect (&rounded, &rect, 12 * self->zoom);
            gtk_snapshot_push_rounded_clip (snapshot, &rounded);
            gtk_snapshot_append_color (snapshot, &tray, &rect);
            gtk_snapshot_pop (snapshot);
            tx = MIN (tx, bx1 - pad);
        }

        /* The trunk halfway into the gap; straight lines if the folders
         * were dragged out of order. */
        tx = tx > pr + 12 * self->zoom ? pr + (tx - pr) / 2 : G_MAXDOUBLE;
        for (guint k = 0; k < node->kids->len; k++)
        {
            Node *kid = g_ptr_array_index (node->kids, k);
            GskPathBuilder *builder;
            double kx, ky;

            if (kid->packed)
            {
                continue;
            }
            builder = self->selected != NULL && leads_to (kid, self->selected) ? lit : tree;
            to_widget (self, pos_of (self, kid)->x, pos_of (self, kid)->y, &kx, &ky);
            kx -= kid->w / 2.0 * self->zoom;
            if (tx == G_MAXDOUBLE)
            {
                gsk_path_builder_move_to (builder, pr, py);
                gsk_path_builder_line_to (builder, kx, ky);
            }
            else
            {
                elbow (builder, pr, py, tx, kx, ky, radius);
            }
        }
        if (block)
        {
            GskPathBuilder *builder = block_lit ? lit : tree;
            double pad = 8 * self->zoom;
            double ky = CLAMP (py, by1, by2);

            if (tx == G_MAXDOUBLE)
            {
                gsk_path_builder_move_to (builder, pr, py);
                gsk_path_builder_line_to (builder, bx1 - pad, ky);
            }
            else
            {
                elbow (builder, pr, py, tx, bx1 - pad, ky, radius);
            }
        }
    }
    stroke (snapshot, tree, &line, 1.5 * MAX (self->zoom, 0.7), FALSE);
    stroke (snapshot, lit, &lit_line, 2.0 * MAX (self->zoom, 0.7), FALSE);
}

static void
nautilus_graph_snapshot (GtkWidget   *widget,
                         GtkSnapshot *snapshot)
{
    NautilusGraph *self = NAUTILUS_GRAPH (widget);
    double width = canvas_width (self);
    double height = gtk_widget_get_height (widget);
    AdwStyleManager *style = adw_style_manager_get_default ();
    g_autoptr (GdkRGBA) accent = adw_style_manager_get_accent_color_rgba (style);
    GdkRGBA fg, dot, link_line;

    gtk_widget_get_color (widget, &fg);
    dot = fg;
    dot.alpha = 0.07;
    link_line = *accent;
    link_line.alpha = 0.8;

    gtk_snapshot_push_clip (snapshot, &GRAPHENE_RECT_INIT (0, 0, width, height));

    /* A dot grid that moves and scales with the canvas. */
    {
        double step = 32 * self->zoom;

        while (step < 16)
        {
            step *= 2;
        }
        {
            double ox = fmod (width / 2 + self->pan_x, step) - step;
            double oy = fmod (height / 2 + self->pan_y, step) - step;
            float r = MAX (1.0, 1.2 * MIN (self->zoom, 1.5));

            gtk_snapshot_push_repeat (snapshot,
                                      &GRAPHENE_RECT_INIT (ox, oy, width + 2 * step, height + 2 * step),
                                      &GRAPHENE_RECT_INIT (ox, oy, step, step));
            gtk_snapshot_append_color (snapshot, &dot, &GRAPHENE_RECT_INIT (ox - r, oy - r, 2 * r, 2 * r));
            gtk_snapshot_pop (snapshot);
        }
    }

    draw_tree (self, snapshot, &fg, accent);

    /* Links of one's own, bowed so they stand apart from the tree. */
    for (guint l = 0; l < store.links->len; l++)
    {
        Link *link = g_ptr_array_index (store.links, l);
        Node *a = find_node (self, link->a);
        Node *b = find_node (self, link->b);
        GskPathBuilder *builder;
        double x1, y1, x2, y2;

        if (a == NULL || b == NULL)
        {
            continue;
        }
        to_widget (self, pos_of (self, a)->x, pos_of (self, a)->y, &x1, &y1);
        to_widget (self, pos_of (self, b)->x, pos_of (self, b)->y, &x2, &y2);
        builder = gsk_path_builder_new ();
        gsk_path_builder_move_to (builder, x1, y1);
        gsk_path_builder_quad_to (builder, (x1 + x2) / 2 - (y2 - y1) * 0.2, (y1 + y2) / 2 + (x2 - x1) * 0.2,
                                  x2, y2);
        stroke (snapshot, builder, &link_line, 2.0 * MAX (self->zoom, 0.6), TRUE);
    }

    if (self->drag == DRAG_LINK && self->moved && self->drag_node != NULL)
    {
        GskPathBuilder *builder = gsk_path_builder_new ();
        double x1, y1;

        to_widget (self, pos_of (self, self->drag_node)->x, pos_of (self, self->drag_node)->y, &x1, &y1);
        gsk_path_builder_move_to (builder, x1, y1);
        gsk_path_builder_line_to (builder, self->link_x, self->link_y);
        stroke (snapshot, builder, &link_line, 2.0, TRUE);
    }

    for (guint i = 0; i < self->nodes->len; i++)
    {
        gtk_widget_snapshot_child (widget, ((Node *) g_ptr_array_index (self->nodes, i))->widget, snapshot);
    }

    /* The selection box, over the nodes. */
    if (self->drag == DRAG_BAND && self->moved)
    {
        graphene_rect_t box = GRAPHENE_RECT_INIT (MIN (self->band_x0, self->band_x1),
                                                  MIN (self->band_y0, self->band_y1),
                                                  fabs (self->band_x1 - self->band_x0),
                                                  fabs (self->band_y1 - self->band_y0));
        GdkRGBA fill = *accent, edge = *accent;
        GskRoundedRect rounded;

        fill.alpha = 0.12;
        edge.alpha = 0.7;
        gsk_rounded_rect_init_from_rect (&rounded, &box, 4);
        gtk_snapshot_push_rounded_clip (snapshot, &rounded);
        gtk_snapshot_append_color (snapshot, &fill, &box);
        gtk_snapshot_pop (snapshot);
        gtk_snapshot_append_border (snapshot, &rounded, (float[4]) { 1, 1, 1, 1 },
                                    (GdkRGBA[4]) { edge, edge, edge, edge });
    }

    gtk_snapshot_pop (snapshot);

    /* Everything else (toolbar, empty note, column) over the canvas. */
    for (GtkWidget *child = gtk_widget_get_first_child (widget);
         child != NULL;
         child = gtk_widget_get_next_sibling (child))
    {
        if (g_object_get_data (G_OBJECT (child), "graph-node") == NULL)
        {
            gtk_widget_snapshot_child (widget, child, snapshot);
        }
    }
}

/* ------------------------------------------------------------- Object */

static void
nautilus_graph_dispose (GObject *object)
{
    NautilusGraph *self = NAUTILUS_GRAPH (object);

    store.graphs = g_list_remove (store.graphs, self);
    g_clear_handle_id (&self->linked_hide_id, g_source_remove);
    if (self->linked != NULL)
    {
        /* The graph's tab was closed: its tab beside goes too, but not
         * from within this. */
        g_idle_add (close_slot_later, g_object_ref (self->linked));
    }
    unlink_tab (self, FALSE);
    g_clear_handle_id (&self->rebuild_id, g_source_remove);
    close_preview (self);
    if (self->tick_id != 0)
    {
        gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->tick_id);
        self->tick_id = 0;
    }
    if (self->slot != NULL)
    {
        g_object_set_data (G_OBJECT (self->slot), "mako-graph", NULL);
    }
    g_clear_weak_pointer (&self->slot);
    self->selected = NULL;
    g_clear_pointer (&self->by_uri, g_hash_table_unref);
    g_clear_pointer (&self->selection, g_hash_table_unref);
    g_clear_pointer (&self->band_base, g_hash_table_unref);
    g_clear_pointer (&self->nodes, g_ptr_array_unref);
    g_clear_pointer (&self->toolbar, gtk_widget_unparent);
    g_clear_pointer (&self->empty, gtk_widget_unparent);
    /* A menu still open. */
    for (GtkWidget *child; (child = gtk_widget_get_first_child (GTK_WIDGET (self))) != NULL;)
    {
        gtk_widget_unparent (child);
    }
    g_clear_pointer (&self->selected_entry, g_free);
    g_clear_pointer (&self->pushed, g_free);
    if (self->typeahead != NULL)
    {
        g_string_free (self->typeahead, TRUE);
        self->typeahead = NULL;
    }
    g_clear_object (&self->root);
    g_clear_pointer (&self->root_uri, g_free);
    g_clear_pointer (&self->pending_select, g_free);
    g_clear_pointer (&self->reveal_uri, g_free);
    if (self->bookmarks != NULL)
    {
        g_signal_handlers_disconnect_by_data (self->bookmarks, self);
        g_clear_object (&self->bookmarks);
    }

    G_OBJECT_CLASS (nautilus_graph_parent_class)->dispose (object);
}

static void
nautilus_graph_class_init (NautilusGraphClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

    object_class->dispose = nautilus_graph_dispose;
    widget_class->measure = nautilus_graph_measure;
    widget_class->size_allocate = nautilus_graph_size_allocate;
    widget_class->snapshot = nautilus_graph_snapshot;

    gtk_widget_class_set_css_name (widget_class, "nautilus-graph");
    gtk_widget_class_install_action (widget_class, "graph.arrange", NULL, action_arrange);
    gtk_widget_class_install_action (widget_class, "graph.depth-up", NULL, action_depth);
    gtk_widget_class_install_action (widget_class, "graph.depth-down", NULL, action_depth);
    gtk_widget_class_install_action (widget_class, "graph.fit", NULL, action_fit);
    gtk_widget_class_install_action (widget_class, "graph.fit-readable", NULL, action_fit);
    gtk_widget_class_install_action (widget_class, "graph.open", NULL, action_open);
    gtk_widget_class_install_action (widget_class, "graph.open-tab", NULL, action_open);
    gtk_widget_class_install_action (widget_class, "graph.fold", NULL, action_fold);
    gtk_widget_class_install_action (widget_class, "graph.card", NULL, action_card);
    gtk_widget_class_install_action (widget_class, "graph.preview", NULL, action_preview);
    gtk_widget_class_install_action (widget_class, "graph.bookmark", NULL, action_bookmark);
    gtk_widget_class_install_action (widget_class, "graph.unlink", NULL, action_unlink);
    gtk_widget_class_install_action (widget_class, "graph.reset", NULL, action_reset);
    g_signal_connect (nautilus_flier_settings (), "changed", G_CALLBACK (on_graph_option), NULL);
}

static GtkWidget *
tool_button (const char *icon,
             const char *tooltip,
             const char *action)
{
    GtkWidget *button = gtk_button_new_from_icon_name (icon);

    gtk_widget_set_tooltip_text (button, tooltip);
    gtk_actionable_set_action_name (GTK_ACTIONABLE (button), action);
    gtk_widget_add_css_class (button, "flat");
    return button;
}

static void
nautilus_graph_init (NautilusGraph *self)
{
    GtkWidget *widget = GTK_WIDGET (self);
    GtkWidget *badge;
    GtkWidget *depth;
    GtkWidget *depth_title;
    GtkGesture *gesture;
    GtkEventController *controller;

    store_load ();
    store.graphs = g_list_prepend (store.graphs, self);
    g_signal_connect (self, "map", G_CALLBACK (on_graph_map), NULL);
    g_signal_connect (self, "unmap", G_CALLBACK (on_graph_unmap), NULL);

    self->zoom = 1.0;
    self->nodes = g_ptr_array_new_with_free_func ((GDestroyNotify) node_free);
    self->by_uri = g_hash_table_new (g_str_hash, g_str_equal);
    self->selection = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    self->view = store_view ("");
    self->typeahead = g_string_new (NULL);
    gtk_widget_set_focusable (widget, TRUE);
    gtk_widget_set_overflow (widget, GTK_OVERFLOW_HIDDEN);
    gtk_widget_set_hexpand (widget, TRUE);
    gtk_widget_set_vexpand (widget, TRUE);

    self->toolbar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_add_css_class (self->toolbar, "graph-toolbar");
    self->title = gtk_label_new ("");
    gtk_widget_add_css_class (self->title, "heading");
    gtk_widget_set_margin_start (self->title, 8);
    gtk_label_set_ellipsize (GTK_LABEL (self->title), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars (GTK_LABEL (self->title), 24);
    badge = gtk_label_new (_("Experimental"));
    gtk_widget_add_css_class (badge, "graph-badge");
    gtk_widget_set_margin_start (badge, 4);
    gtk_widget_set_margin_end (badge, 6);
    gtk_box_append (GTK_BOX (self->toolbar), self->title);
    gtk_box_append (GTK_BOX (self->toolbar), badge);

    depth = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class (depth, "graph-depth");
    gtk_widget_set_tooltip_text (depth, _("Levels of subfolders shown"));
    depth_title = gtk_label_new (_("Depth"));
    gtk_widget_set_margin_start (depth_title, 8);
    gtk_widget_set_margin_end (depth_title, 2);
    gtk_box_append (GTK_BOX (depth), depth_title);
    gtk_box_append (GTK_BOX (depth), tool_button ("list-remove-symbolic", _("Fewer Levels"), "graph.depth-down"));
    self->depth_label = gtk_label_new ("2");
    gtk_widget_add_css_class (self->depth_label, "numeric");
    gtk_box_append (GTK_BOX (depth), self->depth_label);
    gtk_box_append (GTK_BOX (depth), tool_button ("list-add-symbolic", _("More Levels"), "graph.depth-up"));
    gtk_box_append (GTK_BOX (self->toolbar), depth);

    {
        GtkWidget *columns = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
        GtkWidget *columns_title = gtk_label_new (_("Columns"));

        gtk_widget_add_css_class (columns, "graph-depth");
        gtk_widget_set_tooltip_text (columns, _("Columns of a big block of folders (with bento blocks: about how many in a row); Auto picks by their number"));
        gtk_widget_set_margin_start (columns_title, 8);
        gtk_box_append (GTK_BOX (columns), columns_title);
        self->columns_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0, 12, 1);
        gtk_scale_set_draw_value (GTK_SCALE (self->columns_scale), FALSE);
        gtk_range_set_round_digits (GTK_RANGE (self->columns_scale), 0);
        gtk_widget_set_size_request (self->columns_scale, 110, -1);
        gtk_widget_set_focus_on_click (self->columns_scale, FALSE);
        g_signal_connect (self->columns_scale, "value-changed", G_CALLBACK (on_columns_changed), self);
        gtk_box_append (GTK_BOX (columns), self->columns_scale);
        self->columns_label = gtk_label_new (NULL);
        gtk_widget_add_css_class (self->columns_label, "numeric");
        gtk_label_set_width_chars (GTK_LABEL (self->columns_label), 4);
        gtk_label_set_xalign (GTK_LABEL (self->columns_label), 0);
        gtk_widget_set_margin_end (self->columns_label, 6);
        gtk_box_append (GTK_BOX (columns), self->columns_label);
        gtk_box_append (GTK_BOX (self->toolbar), columns);
        sync_columns (self);
    }

    gtk_box_append (GTK_BOX (self->toolbar), tool_button ("view-grid-symbolic", _("Arrange"), "graph.arrange"));
    gtk_box_append (GTK_BOX (self->toolbar), tool_button ("zoom-fit-best-symbolic", _("Fit Everything (0)"), "graph.fit"));
    gtk_box_append (GTK_BOX (self->toolbar), tool_button ("zoom-original-symbolic", _("Readable Size"), "graph.fit-readable"));
    self->panel_toggle = gtk_toggle_button_new ();
    gtk_button_set_icon_name (GTK_BUTTON (self->panel_toggle), "sidebar-show-right-symbolic");
    gtk_widget_set_tooltip_text (self->panel_toggle, _("Contents Column"));
    gtk_widget_add_css_class (self->panel_toggle, "flat");
    g_signal_connect (self->panel_toggle, "toggled", G_CALLBACK (on_panel_toggled), self);
    gtk_box_append (GTK_BOX (self->toolbar), self->panel_toggle);
    gtk_widget_set_parent (self->toolbar, widget);

    self->empty = gtk_label_new (_("No subfolders here"));
    gtk_label_set_wrap (GTK_LABEL (self->empty), TRUE);
    gtk_label_set_justify (GTK_LABEL (self->empty), GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class (self->empty, "dim-label");
    gtk_widget_set_visible (self->empty, FALSE);
    gtk_widget_set_parent (self->empty, widget);


    gesture = gtk_gesture_drag_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), GDK_BUTTON_PRIMARY);
    g_signal_connect (gesture, "drag-begin", G_CALLBACK (on_drag_begin), self);
    g_signal_connect (gesture, "drag-update", G_CALLBACK (on_drag_update), self);
    g_signal_connect (gesture, "drag-end", G_CALLBACK (on_drag_end), self);
    gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (gesture));

    gesture = gtk_gesture_drag_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), GDK_BUTTON_MIDDLE);
    g_signal_connect (gesture, "drag-begin", G_CALLBACK (on_pan_begin), self);
    g_signal_connect (gesture, "drag-update", G_CALLBACK (on_pan_update), self);
    g_signal_connect (gesture, "drag-end", G_CALLBACK (on_pan_end), self);
    gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (gesture));

    gesture = gtk_gesture_click_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), 0);
    g_signal_connect (gesture, "pressed", G_CALLBACK (on_click), self);
    gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (gesture));

    gesture = gtk_gesture_zoom_new ();
    g_signal_connect (gesture, "begin", G_CALLBACK (on_zoom_begin), self);
    g_signal_connect (gesture, "scale-changed", G_CALLBACK (on_zoom_changed), self);
    gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (gesture));

    controller = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    g_signal_connect (controller, "scroll", G_CALLBACK (on_scroll), self);
    gtk_widget_add_controller (widget, controller);

    controller = gtk_event_controller_motion_new ();
    g_signal_connect (controller, "motion", G_CALLBACK (on_motion), self);
    gtk_widget_add_controller (widget, controller);

    controller = gtk_event_controller_key_new ();
    g_signal_connect (controller, "key-pressed", G_CALLBACK (on_key), self);
    gtk_widget_add_controller (widget, controller);

    self->bookmarks = g_object_ref (nautilus_application_get_bookmarks (NAUTILUS_APPLICATION (g_application_get_default ())));
    g_signal_connect_swapped (self->bookmarks, "changed", G_CALLBACK (queue_rebuild), self);

    select_node (self, NULL);
    sync_depth (self);
    sync_panel_shown (self);
}

/* -------------------------------------------------------------- Public */

/* The graph shows @location: read afresh, fitted anew. Going up a level
 * selects the folder come from. */
static void
set_root (NautilusGraph *self,
          GFile         *location)
{
    g_autofree char *old_uri = g_steal_pointer (&self->root_uri);

    close_preview (self);
    g_set_object (&self->root, location);
    self->root_uri = g_file_get_uri (location);
    self->view = store_view (self->root_uri);
    g_clear_pointer (&self->pending_select, g_free);
    if (old_uri != NULL)
    {
        g_autoptr (GFile) old = g_file_new_for_uri (old_uri);

        if (g_file_has_prefix (old, location))
        {
            /* The folder on the way down to it that is on the graph. */
            g_autoptr (GFile) step_down = g_object_ref (old);

            while (step_down != NULL)
            {
                g_autoptr (GFile) up = g_file_get_parent (step_down);

                if (up == NULL || g_file_equal (up, location))
                {
                    break;
                }
                g_set_object (&step_down, up);
            }
            if (step_down != NULL)
            {
                self->pending_select = g_file_get_uri (step_down);
            }
        }
    }
    g_hash_table_remove_all (self->selection);
    self->selected = NULL;
    g_clear_pointer (&self->selected_entry, g_free);
    g_clear_pointer (&self->reveal_uri, g_free);
    self->view_moved = FALSE;
    self->settled = FALSE;
    self->fit_pending = TRUE;
    sync_title (self);
    rebuild (self);
}

/* Shown while the tab is in the Graph view and in a local folder; a
 * search or a remote place shows the files instead. */
static void
sync_shown (NautilusGraph *self)
{
    GtkWidget *columns;
    GFile *location;
    gboolean show, was_shown;

    if (self->slot == NULL)
    {
        return;
    }
    columns = nautilus_window_slot_get_columns (self->slot);
    location = nautilus_window_slot_get_location (self->slot);
    show = self->active && location != NULL && g_file_is_native (location) &&
           g_object_get_data (G_OBJECT (self->slot), "mako-graph-follower") == NULL &&
           !nautilus_window_slot_get_search_visible (self->slot);
    was_shown = gtk_widget_get_visible (GTK_WIDGET (self));

    if (!show)
    {
        close_preview (self);
    }
    gtk_widget_set_visible (GTK_WIDGET (self), show);
    gtk_widget_set_visible (columns, !show);
    if (!show)
    {
        /* Another view: the tab beside goes; another tab: it stays. */
        sync_linked (self);
        return;
    }
    if (!was_shown)
    {
        /* Folders read afresh each time the graph comes up. */
        g_hash_table_remove_all (store.listings);
        g_hash_table_remove_all (store.contents);
        sync_depth (self);
    }
    if (!was_shown || self->root == NULL || !g_file_equal (self->root, location))
    {
        if (was_shown)
        {
            g_hash_table_remove (store.listings, self->root_uri);
        }
        set_root (self, location);
        gtk_widget_grab_focus (GTK_WIDGET (self));
    }
    if (!was_shown)
    {
        self->linked_dismissed = FALSE;
    }
    sync_linked (self);
}


void
nautilus_graph_set_active (NautilusWindowSlot *slot,
                           gboolean            active)
{
    NautilusGraph *self = g_object_get_data (G_OBJECT (slot), "mako-graph");

    if (self == NULL)
    {
        GtkWidget *columns = nautilus_window_slot_get_columns (slot);
        GtkWidget *parent = columns != NULL ? gtk_widget_get_parent (columns) : NULL;

        if (!active)
        {
            return;
        }
        if (!GTK_IS_BOX (parent))
        {
            g_warning ("The graph has no place in this tab");
            return;
        }
        self = g_object_new (NAUTILUS_TYPE_GRAPH, NULL);
        g_set_weak_pointer (&self->slot, slot);
        gtk_widget_set_visible (GTK_WIDGET (self), FALSE);
        gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);
        gtk_box_insert_child_after (GTK_BOX (parent), GTK_WIDGET (self), columns);
        g_object_set_data (G_OBJECT (slot), "mako-graph", self);
        g_signal_connect_object (slot, "notify::location", G_CALLBACK (sync_shown), self,
                                 G_CONNECT_SWAPPED);
        g_signal_connect_object (slot, "notify::search-visible", G_CALLBACK (sync_shown), self,
                                 G_CONNECT_SWAPPED);
    }
    if (self->active == active)
    {
        return;
    }
    self->active = active;
    sync_shown (self);
}

gboolean
nautilus_graph_enabled (void)
{
    return g_settings_get_boolean (nautilus_flier_settings (), "experimental-graph");
}

gboolean
nautilus_graph_is_shown (NautilusWindowSlot *slot)
{
    GtkWidget *self = g_object_get_data (G_OBJECT (slot), "mako-graph");

    return self != NULL && gtk_widget_get_visible (self);
}

GList *
nautilus_graph_get_selection (NautilusWindowSlot *slot)
{
    NautilusGraph *self = g_object_get_data (G_OBJECT (slot), "mako-graph");
    GList *files = NULL;

    if (self == NULL || !gtk_widget_get_visible (GTK_WIDGET (self)))
    {
        return NULL;
    }
    if (self->selected_entry != NULL)
    {
        /* A file picked in a card. */
        return g_list_prepend (NULL, nautilus_file_get_by_uri (self->selected_entry));
    }
    for (guint i = self->nodes->len; i > 0; i--)
    {
        Node *node = g_ptr_array_index (self->nodes, i - 1);

        if (is_selected (self, node))
        {
            files = g_list_prepend (files, nautilus_file_get (node->location));
        }
    }
    return files;
}
