/*
 * nautilus-columns.c: Miller columns around a slot's list view
 *
 * Laid out like File Flier's: the folder being looked at stays the real
 * list view, with everything it can do, as the middle column. To its left
 * are the folders above it, each with the way down highlighted; to its
 * right, what's inside the selected folder. The columns sit on one strip
 * that starts at the leftmost folder; when it is wider than the view, it
 * slides left (animated, like Finder) so the right end stays in sight.
 * All columns look alike, so going into a folder reads as the selection
 * moving one column on. Clicking an item in a side column shows
 * it (its folder becomes the middle column, with it selected); a double
 * click goes into it or opens it. Left and Right in the list go up and
 * into the selected folder.
 *
 * Column edges can be dragged: a plain drag sets that column's width (kept
 * per depth for the tab), Alt+drag sets the width of every column (the
 * columns-width setting). A double click on an edge resets that column,
 * Alt+double click resets all of them. With columns-width at 0 the
 * columns share the window width equally instead.
 *
 * The side columns are light: a GtkDirectoryList each, with a few file
 * attributes, no thumbnails and no file monitoring beyond GIO's.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nautilus-columns.h"

#include <adwaita.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif
#include <glib/gi18n.h>

#include "nautilus-dnd.h"
#include "nautilus-file.h"
#include "nautilus-grouping.h"
#include "nautilus-files-view.h"
#include "nautilus-global-preferences.h"
#include "nautilus-grid-view.h"
#include "nautilus-graph.h"
#include "nautilus-enums.h"
#include "nautilus-icon-info.h"
#include "nautilus-image.h"
#include "nautilus-labels.h"
#include "nautilus-metadata.h"
#include "nautilus-mime-actions.h"
#include "nautilus-list-base.h"
#include "nautilus-list-base-private.h"
#include "nautilus-list-view.h"
#include "nautilus-query.h"
#include "nautilus-ui-utilities.h"
#include "nautilus-view-info.h"
#include "nautilus-window-slot.h"

#define COLUMN_WIDTH 220
#define MIN_COLUMN 120
#define MAX_HANDLES 32
#define HANDLE_WIDTH 16
#define INPUT_IS_OURS_US (1500 * G_TIME_SPAN_MILLISECOND)
#define ATTRIBUTES G_FILE_ATTRIBUTE_STANDARD_NAME "," \
    G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," \
    G_FILE_ATTRIBUTE_STANDARD_TYPE "," \
    G_FILE_ATTRIBUTE_STANDARD_ICON "," \
    "metadata::" NAUTILUS_METADATA_KEY_FOLDER_COLOR "," \
    G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN "," \
    G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP "," \
    /* For grouping like the middle column. */ \
    G_FILE_ATTRIBUTE_TIME_MODIFIED "," \
    G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE "," \
    "xattr::baloo.rating"

struct _NautilusColumns
{
    GtkWidget parent_instance;

    NautilusWindowSlot *slot;   /* weak */
    GtkWidget *content;

    GPtrArray *parents;         /* the side columns on the left, outermost first */
    GtkWidget *child_column;    /* the column on the right */
    GFile *child_shown;         /* the folder it lists, if it lists one */
    GFile *child_item;          /* what it shows */
    gint64 last_input;          /* when a click or key last went to the columns */

    GFile *shown_location;
    guint update_id;

    /* The leftmost column: the folder last opened from outside the columns
     * (sidebar, double-click, path bar, history). Moving within the columns
     * keeps it, unless you go above it. */
    GFile *root;
    gboolean moving_inside;   /* the next location change is ours */

    /* Columns mode, per tab. New tabs start the way the last one was set. */
    gboolean enabled;
    gboolean tree;
    gboolean graph;
    gboolean compact;       /* the grid as a horizontal list */
    guint mode;
    gboolean flat;
    double wheel_amount;
    gint64 wheel_quiet_until;
    gint64 density_quiet_until;

    /* Column widths. column_width 0: share the width equally. */
    int column_width;
    GArray *depth_widths;       /* int per depth from the leftmost column; 0 = column_width */
    GtkWidget *handles[MAX_HANDLES];
    GtkWidget *content_title;   /* the middle column's folder name */
    double scroll;              /* how far the strip is slid left */
    AdwAnimation *scroll_animation;
    GFile *laid_root;           /* the root the strip was last laid out from */
    gboolean dragging;
    GFile *previous_location;
    gboolean select_first;      /* went into a folder: select its first item once loaded */
    gboolean revealing;         /* going to a folder to select a clicked item there */
    int drag_depth;
    int drag_start;             /* the column's width when the drag began */
    double drag_left;           /* the column's left edge then */
    gboolean drag_all;

    /* Going up a level keeps everything where it is on screen: the strip
     * doesn't slide back (unless the folder went off the left edge), the
     * folder's side column covers the middle until the list view has
     * read it again, and the folder you were in comes back on the right
     * from a list read before. */
    gboolean going_up;
    GFile *expected_child;      /* going up: the folder you came from, selected once the list has read */
    gboolean scroll_held;       /* the strip stays at scroll, empty on the right if need be */
    int held_width;
    GtkWidget *cover;
    guint cover_timeout_id;
    guint cover_tick_id;
    GPtrArray *recent_lists;    /* GtkDirectoryList, most recent last */
    int built_icon_size;        /* the icon size the side columns were made with */
    GObject *watched_base;      /* weak: the list whose icon size we follow */
};

#define RECENT_LISTS 8
#define COVER_TIMEOUT_MS 600

enum
{
    PROP_0,
    PROP_MODE,
    PROP_FLAT,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void slide_from (NautilusColumns *self, double from);
static void hold_scroll (NautilusColumns *self, double from);
static void slide (NautilusColumns *self, double from, double to);
static double slide_target (NautilusColumns *self, int width);

G_DEFINE_TYPE (NautilusColumns, nautilus_columns, GTK_TYPE_WIDGET)

static gboolean
columns_on (NautilusColumns *self)
{
    NautilusFilesView *view;

    if (self->slot == NULL || !self->enabled)
    {
        return FALSE;
    }

    view = nautilus_window_slot_get_current_view (self->slot);

    return view != NULL && nautilus_files_view_get_view_id (view) == NAUTILUS_VIEW_LIST_ID &&
           nautilus_window_slot_get_location (self->slot) != NULL &&
           g_file_is_native (nautilus_window_slot_get_location (self->slot));
}

static gboolean
show_hidden (void)
{
    g_autoptr (GSettings) gtk = g_settings_new ("org.gtk.gtk4.Settings.FileChooser");

    return g_settings_get_boolean (gtk, "show-hidden");
}

/* ------------------------------------------------------------ A column */

typedef struct
{
    NautilusColumns *columns;
    GFile *directory;
    char *highlight;      /* name of the child on the way down, if any */
    GtkSingleSelection *selection;
    GtkDirectoryList *list;
    GtkSortListModel *sorted;
    GtkWidget *view;
    int icon_size;        /* the list view's, when the column was made */
    NautilusGroupBy group_by;
    guint hover_id;       /* dragging over a folder: going into it soon */
    GtkWidget *drop_row;  /* weak: the folder row a drop would go into */
} Column;

static void
column_free (Column *column)
{
    GPtrArray *recent = column->columns != NULL ? column->columns->recent_lists : NULL;

    g_signal_handlers_disconnect_by_data (column->list, column);
    g_clear_handle_id (&column->hover_id, g_source_remove);
    g_clear_weak_pointer (&column->drop_row);
    /* Kept for a while, read and monitored, so that the folder can come
     * back in a column at once. */
    if (recent != NULL && !gtk_directory_list_is_loading (column->list) &&
        gtk_directory_list_get_error (column->list) == NULL)
    {
        g_ptr_array_add (recent, g_steal_pointer (&column->list));
        if (recent->len > RECENT_LISTS)
        {
            g_ptr_array_remove_index (recent, 0);
        }
    }
    g_object_unref (column->directory);
    g_free (column->highlight);
    g_clear_object (&column->list);
    g_free (column);
}

static GtkDirectoryList *
take_recent_list (NautilusColumns *self,
                  GFile           *directory)
{
    for (guint i = self->recent_lists->len; i > 0; i--)
    {
        GtkDirectoryList *list = g_ptr_array_index (self->recent_lists, i - 1);

        if (g_file_equal (gtk_directory_list_get_file (list), directory))
        {
            return g_ptr_array_steal_index (self->recent_lists, i - 1);
        }
    }
    return NULL;
}

/* Sorted like the list view: by name as people read it ("file-2" before
 * "file-10"), so a folder keeps its order going from a side column to the
 * middle one and back. */
static const char *
collation_key (GFileInfo *info)
{
    static GQuark quark;
    const char *key;

    if (quark == 0)
    {
        quark = g_quark_from_static_string ("nautilus-columns-collation-key");
    }
    key = g_object_get_qdata (G_OBJECT (info), quark);
    if (key == NULL)
    {
        char *new_key = g_utf8_collate_key_for_filename (g_file_info_get_display_name (info), -1);

        g_object_set_qdata_full (G_OBJECT (info), quark, new_key, g_free);
        key = new_key;
    }
    return key;
}

static int
compare_infos (gconstpointer a,
               gconstpointer b,
               gpointer      user_data)
{
    GFileInfo *ia = G_FILE_INFO ((gpointer) a);
    GFileInfo *ib = G_FILE_INFO ((gpointer) b);
    gboolean da = g_file_info_get_file_type (ia) == G_FILE_TYPE_DIRECTORY;
    gboolean db = g_file_info_get_file_type (ib) == G_FILE_TYPE_DIRECTORY;

    if (da != db)
    {
        return da ? -1 : 1;
    }

    return strcmp (collation_key (ia), collation_key (ib));
}

static gboolean
filter_info (gpointer item,
             gpointer user_data)
{
    GFileInfo *info = item;

    return GPOINTER_TO_INT (user_data) ||
           (!g_file_info_get_is_hidden (info) && !g_file_info_get_is_backup (info));
}

static void on_row_pressed (GtkGestureClick *gesture, int n_press, double x, double y, GtkListItem *item);
static void on_row_released (GtkGestureClick *gesture, int n_press, double x, double y, GtkListItem *item);
static void setup_row_dnd (Column *column, GtkListItem *item, GtkWidget *box);

static void
setup_row (GtkSignalListItemFactory *factory,
           GtkListItem              *item,
           gpointer                  user_data)
{
    /* Like the list view's name cell (spacing, image), so a folder looks
     * the same here as once it is the middle column. */
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    Column *column = user_data;
    GtkWidget *icon = GTK_WIDGET (nautilus_image_new ());
    GtkWidget *label = gtk_label_new (NULL);

    GtkWidget *frame = gtk_center_box_new ();

    nautilus_image_set_size (NAUTILUS_IMAGE (icon), column->icon_size);
    gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
    /* A square the icon size, the thumbnail centred in it. */
    gtk_widget_set_size_request (frame, column->icon_size, column->icon_size);
    gtk_widget_set_valign (frame, GTK_ALIGN_CENTER);
    gtk_center_box_set_center_widget (GTK_CENTER_BOX (frame), icon);

    gtk_label_set_xalign (GTK_LABEL (label), 0);
    gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_hexpand (label, TRUE);
    gtk_box_append (GTK_BOX (box), frame);
    gtk_box_append (GTK_BOX (box), label);
    gtk_list_item_set_child (item, box);
    nautilus_stripe_track (G_OBJECT (item), box);

    GtkGesture *click = gtk_gesture_click_new ();

    g_object_set_data (G_OBJECT (click), "column", column);
    g_signal_connect (click, "pressed", G_CALLBACK (on_row_pressed), item);
    g_signal_connect (click, "released", G_CALLBACK (on_row_released), item);
    gtk_widget_add_controller (box, GTK_EVENT_CONTROLLER (click));

    setup_row_dnd (column, item, box);
}

/* Fills a row's box for @info at the column's icon size. */
static void
fill_row (Column    *column,
          GtkWidget *box,
          GFileInfo *info)
{
    GtkWidget *frame = gtk_widget_get_first_child (box);
    GtkWidget *icon = gtk_center_box_get_center_widget (GTK_CENTER_BOX (frame));
    GtkWidget *label = gtk_widget_get_next_sibling (frame);
    GIcon *gicon = g_file_info_get_icon (info);
    g_autoptr (GdkPaintable) paintable = NULL;

    /* Kept for resize_columns (): the density changes without rebuilding. */
    g_object_set_data_full (G_OBJECT (box), "info", g_object_ref (info), g_object_unref);
    nautilus_image_set_size (NAUTILUS_IMAGE (icon), column->icon_size);
    gtk_widget_set_size_request (frame, column->icon_size, column->icon_size);

    /* The same icons as the files: the theme's, in the folder's color. */
    if (gicon != NULL)
    {
        g_autoptr (NautilusIconInfo) icon_info = nautilus_icon_info_lookup (gicon, column->icon_size,
                                                                           gtk_widget_get_scale_factor (icon));
        const char *color = g_file_info_get_attribute_string (info, "metadata::" NAUTILUS_METADATA_KEY_FOLDER_COLOR);

        paintable = nautilus_icon_info_get_paintable (icon_info);
        if (paintable != NULL && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY &&
            color != NULL && color[0] >= '0' && color[0] <= '7' && color[1] == '\0')
        {
            GdkPaintable *tinted = nautilus_labels_tint_paintable (paintable, color[0] - '0');

            g_object_unref (paintable);
            paintable = tinted;
        }
    }
    nautilus_image_set_fallback (NAUTILUS_IMAGE (icon), paintable);
    /* Thumbnails for files, made or loaded the way the list view does. */
    if (g_file_info_get_file_type (info) == G_FILE_TYPE_REGULAR &&
        column->icon_size >= NAUTILUS_THUMBNAIL_MINIMUM_ICON_SIZE)
    {
        g_autoptr (GFile) location = g_file_get_child (column->directory, g_file_info_get_name (info));

        nautilus_image_set_source (NAUTILUS_IMAGE (icon), location);
    }
    else
    {
        nautilus_image_set_source (NAUTILUS_IMAGE (icon), NULL);
    }
    gtk_label_set_text (GTK_LABEL (label), g_file_info_get_display_name (info));
}

static void
bind_row (GtkSignalListItemFactory *factory,
          GtkListItem              *item,
          gpointer                  user_data)
{
    fill_row (user_data, gtk_list_item_get_child (item), gtk_list_item_get_item (item));
}

/* A column's rows again at @size, in place: no flicker, nothing scrolls. */
static void
resize_column (Column *column,
               int     size)
{
    if (column == NULL || column->icon_size == size)
    {
        return;
    }
    column->icon_size = size;
    for (GtkWidget *row = gtk_widget_get_first_child (column->view); row != NULL;
         row = gtk_widget_get_next_sibling (row))
    {
        GtkWidget *box = gtk_widget_get_first_child (row);
        GFileInfo *info = box != NULL ? g_object_get_data (G_OBJECT (box), "info") : NULL;

        if (info != NULL)
        {
            fill_row (column, box, info);
        }
    }
}

/* Shows the item: its folder becomes the middle column, with it selected. */
static void
reveal_info (Column    *column,
             GFileInfo *info)
{
    NautilusColumns *self = column->columns;
    g_autoptr (GFile) location = g_file_get_child (column->directory, g_file_info_get_name (info));
    g_autolist (NautilusFile) selection = g_list_prepend (NULL, nautilus_file_get (location));

    if (self->slot == NULL)
    {
        return;
    }

    self->moving_inside = TRUE;
    if (self->shown_location != NULL && g_file_equal (column->directory, self->shown_location))
    {
        nautilus_files_view_set_selection (nautilus_window_slot_get_current_view (self->slot), selection, FALSE);
        return;
    }
    /* The clicked item gets selected there, not the first one. */
    self->revealing = TRUE;
    nautilus_window_slot_open_location_full (self->slot, column->directory, selection);
}

/* Goes into a folder, opens a file. */
static void
open_info (Column    *column,
           GFileInfo *info)
{
    NautilusColumns *self = column->columns;
    g_autoptr (GFile) location = g_file_get_child (column->directory, g_file_info_get_name (info));

    if (self->slot == NULL)
    {
        return;
    }

    self->moving_inside = TRUE;
    if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
        nautilus_window_slot_open_location_full (self->slot, location, NULL);
    }
    else
    {
        g_autolist (NautilusFile) files = g_list_prepend (NULL, nautilus_file_get (location));
        g_autofree char *dir = g_file_get_path (column->directory);

        nautilus_mime_activate_files (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))), self->slot,
                                      files, dir, 0, TRUE);
    }
}

static GFileInfo *
row_info (GtkListItem *item)
{
    return gtk_list_item_get_item (item);
}

static void
on_row_pressed (GtkGestureClick *gesture,
                int              n_press,
                double           x,
                double           y,
                GtkListItem     *item)
{
    Column *column = g_object_get_data (G_OBJECT (gesture), "column");
    GFileInfo *info = row_info (item);

    if (info == NULL || column == NULL)
    {
        return;
    }

    if (n_press == 2)
    {
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
        open_info (column, info);
    }
    else if (n_press == 1)
    {
        /* Shown on release: a press may start a drag, which showing it
         * would end (the column itself can go away). */
        gtk_single_selection_set_selected (column->selection, gtk_list_item_get_position (item));
    }
}

static void
on_row_released (GtkGestureClick *gesture,
                 int              n_press,
                 double           x,
                 double           y,
                 GtkListItem     *item)
{
    Column *column = g_object_get_data (G_OBJECT (gesture), "column");
    GFileInfo *info = row_info (item);

    if (info == NULL || column == NULL || n_press != 1)
    {
        return;
    }
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    reveal_info (column, info);
}

/* ------------------------------------------------------------ Drag and drop
 *
 * Like the list view: rows drag out as files, folders take drops, and so does
 * a column's empty space (into its folder). Held over a folder for a moment
 * while dragging, a column goes into it. */

static NautilusFilesView *files_view (NautilusColumns *self);

static GFile *
info_location (Column    *column,
               GFileInfo *info)
{
    return g_file_get_child (column->directory, g_file_info_get_name (info));
}

static GdkContentProvider *
on_row_drag_prepare (GtkDragSource *source,
                     double         x,
                     double         y,
                     GtkListItem   *item)
{
    Column *column = g_object_get_data (G_OBJECT (source), "column");
    GFileInfo *info = row_info (item);
    g_autoslist (GFile) files = NULL;
    GIcon *gicon;

    if (info == NULL || column == NULL)
    {
        return NULL;
    }

    files = g_slist_prepend (NULL, info_location (column, info));
    gicon = g_file_info_get_icon (info);
    if (gicon != NULL)
    {
        GtkWidget *widget = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source));
        g_autoptr (NautilusIconInfo) icon_info = nautilus_icon_info_lookup (gicon, NAUTILUS_DRAG_SURFACE_ICON_SIZE,
                                                                           gtk_widget_get_scale_factor (widget));
        g_autoptr (GdkPaintable) paintable = nautilus_icon_info_get_paintable (icon_info);

        if (paintable != NULL)
        {
            gtk_drag_source_set_icon (source, paintable, 0, 0);
        }
    }
    gtk_drag_source_set_actions (source, GDK_ACTION_ALL | GDK_ACTION_ASK);

    return gdk_content_provider_new_typed (GDK_TYPE_FILE_LIST, files);
}

/* Nautilus decides from what it knows of the folder, and folders in the
 * right column usually haven't been read by it. Then GIO is asked, without
 * blocking (folders can be on slow or network mounts): until it answers,
 * a drop there copies. One answer is kept, for the last folder and file. */
typedef struct
{
    GFile *target;
    GFile *dropped;
    GdkDragAction action;
    gboolean done;
    GCancellable *cancellable;
} ActionQuery;

static ActionQuery action_query;

static void
on_dropped_info (GObject      *object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
    g_autoptr (GError) error = NULL;
    g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (object), result, &error);
    g_autofree char *target_fs = user_data;
    const char *fs = info != NULL ? g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM) : NULL;
    gboolean deletable = info == NULL ||
                         !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE) ||
                         g_file_info_get_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE);

    if (error != NULL && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        return;
    }
    /* Like Nautilus: move on the same file system if the file can go. */
    action_query.action = target_fs != NULL && g_strcmp0 (target_fs, fs) == 0 && deletable
                          ? GDK_ACTION_MOVE : GDK_ACTION_COPY;
    action_query.done = TRUE;
}

static void
on_target_info (GObject      *object,
                GAsyncResult *result,
                gpointer      user_data)
{
    g_autoptr (GError) error = NULL;
    g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (object), result, &error);

    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        return;
    }
    if (info == NULL || g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY ||
        (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE) &&
         !g_file_info_get_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE)))
    {
        action_query.action = 0;
        action_query.done = TRUE;
    }
    else if (action_query.dropped == NULL)
    {
        action_query.action = GDK_ACTION_COPY;
        action_query.done = TRUE;
    }
    else
    {
        g_file_query_info_async (action_query.dropped,
                                 G_FILE_ATTRIBUTE_ID_FILESYSTEM "," G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE,
                                 G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, action_query.cancellable,
                                 on_dropped_info,
                                 g_strdup (g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM)));
    }
}

static GdkDragAction
preferred_action (GFile *target,
                  GFile *dropped)
{
    g_autoptr (NautilusFile) file = nautilus_file_get (target);

    if (nautilus_file_check_if_ready (file, NAUTILUS_FILE_ATTRIBUTE_INFO))
    {
        return nautilus_dnd_get_preferred_action (file, dropped);
    }
    if (action_query.target == NULL || !g_file_equal (action_query.target, target) ||
        (dropped == NULL) != (action_query.dropped == NULL) ||
        (dropped != NULL && !g_file_equal (dropped, action_query.dropped)))
    {
        if (action_query.cancellable != NULL)
        {
            g_cancellable_cancel (action_query.cancellable);
        }
        g_clear_object (&action_query.cancellable);
        action_query.cancellable = g_cancellable_new ();
        g_set_object (&action_query.target, target);
        g_set_object (&action_query.dropped, dropped);
        action_query.done = FALSE;
        g_file_query_info_async (target, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE ","
                                 G_FILE_ATTRIBUTE_ID_FILESYSTEM, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT,
                                 action_query.cancellable, on_target_info, NULL);
        /* Next time Nautilus knows it itself. */
        nautilus_file_call_when_ready (file, NAUTILUS_FILE_ATTRIBUTE_INFO, NULL, NULL);
    }
    return action_query.done ? action_query.action : GDK_ACTION_COPY;
}

static void highlight (Column *column);

/* The press selected the dragged row: back to the way down. */
static void
on_row_drag_end (GtkDragSource *source,
                 GdkDrag       *drag,
                 gboolean       delete_data,
                 gpointer       user_data)
{
    Column *column = g_object_get_data (G_OBJECT (source), "column");

    /* GTK keeps the source until the drop is done; the column may be gone. */
    if (gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source)) == NULL || column == NULL)
    {
        return;
    }
    if (column->highlight != NULL)
    {
        highlight (column);
    }
    else
    {
        gtk_single_selection_set_selected (column->selection, GTK_INVALID_LIST_POSITION);
    }
}

/* What a drop of @value on @target would do, as the list view decides it. */
static GdkDragAction
drop_action (GFile        *target,
             const GValue *value)
{

    if (value != NULL && G_VALUE_HOLDS (value, GDK_TYPE_FILE_LIST))
    {
        GSList *dropped = g_value_get_boxed (value);

        for (GSList *l = dropped; l != NULL; l = l->next)
        {
            /* Not into itself or where it already is. */
            if (g_file_equal (l->data, target) || g_file_has_prefix (target, l->data))
            {
                return 0;
            }
        }
        return preferred_action (target, dropped != NULL ? dropped->data : NULL);
    }
    if (value != NULL && (G_VALUE_HOLDS (value, G_TYPE_STRING) || G_VALUE_HOLDS (value, GDK_TYPE_TEXTURE)))
    {
        return GDK_ACTION_COPY;
    }
    return preferred_action (target, NULL);
}

static gboolean
perform_drop (Column        *column,
              GtkDropTarget *target,
              const GValue  *value,
              GFile         *location)
{
    NautilusFilesView *view = files_view (column->columns);
    GdkDragAction actions = gdk_drop_get_actions (gtk_drop_target_get_current_drop (target));

#ifdef GDK_WINDOWING_X11
    if (GDK_IS_X11_DISPLAY (gtk_widget_get_display (column->view)))
    {
        /* As the list view does: on X11 the drop's actions aren't narrowed
         * down to the chosen one (GTK MR 4982). */
        GdkDrag *drag = gdk_drop_get_drag (gtk_drop_target_get_current_drop (target));

        actions = drag != NULL ? gdk_drag_get_selected_action (drag) : GDK_ACTION_COPY;
    }
#endif

    g_clear_handle_id (&column->hover_id, g_source_remove);
    if (view == NULL || location == NULL)
    {
        return FALSE;
    }
    return nautilus_dnd_perform_drop (view, value, actions, location);
}

#define SPRING_TIMEOUT 900     /* held still over a folder: go into it */
#define ROW_SLOP 6              /* px: the gaps between rows belong to the nearest row */

/* The row widget under @y in the column's list (gaps go to the nearest
 * row), and the file it shows. */
static GtkWidget *
row_at (Column     *column,
        double      y,
        GFileInfo **info_out)
{
    GtkWidget *best = NULL;
    double best_distance = ROW_SLOP + 1;

    *info_out = NULL;
    for (GtkWidget *row = gtk_widget_get_first_child (column->view); row != NULL;
         row = gtk_widget_get_next_sibling (row))
    {
        GtkWidget *box = gtk_widget_get_first_child (row);
        graphene_rect_t bounds;
        double distance;

        if (box == NULL || g_object_get_data (G_OBJECT (box), "info") == NULL ||
            !gtk_widget_get_child_visible (row) ||
            !gtk_widget_compute_bounds (row, column->view, &bounds))
        {
            continue;
        }
        if (y < bounds.origin.y)
        {
            distance = bounds.origin.y - y;
        }
        else if (y > bounds.origin.y + bounds.size.height)
        {
            distance = y - (bounds.origin.y + bounds.size.height);
        }
        else
        {
            distance = 0;
        }
        if (distance < best_distance)
        {
            best_distance = distance;
            best = row;
        }
    }
    if (best != NULL)
    {
        *info_out = g_object_get_data (G_OBJECT (gtk_widget_get_first_child (best)), "info");
    }
    return best;
}

static void
set_drop_row (Column    *column,
              GtkWidget *row)
{
    if (column->drop_row == row)
    {
        return;
    }
    if (column->drop_row != NULL)
    {
        gtk_widget_remove_css_class (column->drop_row, "drop-target");
    }
    g_clear_handle_id (&column->hover_id, g_source_remove);
    /* Weak: rows get recycled or go away. */
    g_set_weak_pointer (&column->drop_row, row);
    if (row != NULL)
    {
        gtk_widget_add_css_class (row, "drop-target");
    }
}

/* Held still over a folder: the columns go into it, so the drop can go deeper. */
static gboolean
on_spring_timeout (gpointer user_data)
{
    Column *column = user_data;
    GtkWidget *row = column->drop_row;
    GtkWidget *box = row != NULL ? gtk_widget_get_first_child (row) : NULL;
    GFileInfo *info = box != NULL ? g_object_get_data (G_OBJECT (box), "info") : NULL;

    column->hover_id = 0;
    if (info != NULL && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
        g_autoptr (GFileInfo) held = g_object_ref (info);
        g_autoptr (GFile) location = info_location (column, info);

        /* The folder on the way down is already the middle column. */
        if (column->columns->shown_location == NULL ||
            !g_file_equal (location, column->columns->shown_location))
        {
            open_info (column, held);
        }
    }
    return G_SOURCE_REMOVE;
}

/* Where a drop at @y goes: the folder under it, else the column's folder.
 * Lights up that folder's row, or the whole column. */
static GdkDragAction
track_drop (Column        *column,
            GtkDropTarget *target,
            double         y,
            GFile        **location_out)
{
    const GValue *value = gtk_drop_target_get_value (target);
    GFileInfo *info = NULL;
    GtkWidget *row = row_at (column, y, &info);
    GdkDragAction action = 0;

    if (row != NULL && info != NULL && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
        g_autoptr (GFile) folder = info_location (column, info);

        action = drop_action (folder, value);
        if (action != 0)
        {
            gboolean changed = column->drop_row != row;

            set_drop_row (column, row);
            gtk_widget_remove_css_class (column->view, "drop-into");
            if (changed)
            {
                column->hover_id = g_timeout_add (SPRING_TIMEOUT, on_spring_timeout, column);
            }
            if (location_out != NULL)
            {
                *location_out = g_steal_pointer (&folder);
            }
            return action;
        }
    }

    set_drop_row (column, NULL);
    action = drop_action (column->directory, value);
    if (action != 0)
    {
        gtk_widget_add_css_class (column->view, "drop-into");
        if (location_out != NULL)
        {
            *location_out = g_object_ref (column->directory);
        }
    }
    else
    {
        gtk_widget_remove_css_class (column->view, "drop-into");
    }
    return action;
}

static GdkDragAction
on_column_drop_motion (GtkDropTarget *target,
                       double         x,
                       double         y,
                       Column        *column)
{
    return track_drop (column, target, y, NULL);
}

static void
on_column_drop_leave (GtkDropTarget *target,
                      Column        *column)
{
    set_drop_row (column, NULL);
    gtk_widget_remove_css_class (column->view, "drop-into");
}

static gboolean
on_column_drop (GtkDropTarget *target,
                const GValue  *value,
                double         x,
                double         y,
                Column        *column)
{
    g_autoptr (GFile) location = NULL;
    GdkDragAction action = track_drop (column, target, y, &location);

    on_column_drop_leave (target, column);
    if (action == 0 || location == NULL)
    {
        return FALSE;
    }
    return perform_drop (column, target, value, location);
}

static void
setup_row_dnd (Column      *column,
               GtkListItem *item,
               GtkWidget   *box)
{
    GtkDragSource *source = gtk_drag_source_new ();

    g_object_set_data (G_OBJECT (source), "column", column);
    g_signal_connect (source, "prepare", G_CALLBACK (on_row_drag_prepare), item);
    g_signal_connect (source, "drag-end", G_CALLBACK (on_row_drag_end), NULL);
    gtk_widget_add_controller (box, GTK_EVENT_CONTROLLER (source));
}

/* One drop target for the whole column: it picks the row itself, so there
 * are no dead gaps between rows and the target follows the pointer at once. */
static void
setup_column_drop (Column *column)
{
    GtkDropTarget *drop = gtk_drop_target_new (G_TYPE_INVALID, GDK_ACTION_ALL | GDK_ACTION_ASK);

    gtk_drop_target_set_preload (drop, TRUE);
    gtk_drop_target_set_gtypes (drop, (GType[3]) { GDK_TYPE_TEXTURE, GDK_TYPE_FILE_LIST, G_TYPE_STRING }, 3);
    g_signal_connect (drop, "enter", G_CALLBACK (on_column_drop_motion), column);
    g_signal_connect (drop, "motion", G_CALLBACK (on_column_drop_motion), column);
    g_signal_connect (drop, "leave", G_CALLBACK (on_column_drop_leave), column);
    g_signal_connect (drop, "drop", G_CALLBACK (on_column_drop), column);
    gtk_widget_add_controller (column->view, GTK_EVENT_CONTROLLER (drop));
}

/* Enter on a row: as a double click. */
static void
on_activate (GtkListView *view,
             guint        position,
             Column      *column)
{
    g_autoptr (GFileInfo) info = g_list_model_get_item (gtk_single_selection_get_model (column->selection),
                                                        position);

    if (info != NULL)
    {
        open_info (column, info);
    }
}

/* Highlights the way down once the folder has been read. */
static void
highlight (Column *column)
{
    GListModel *model = gtk_single_selection_get_model (column->selection);
    guint n = g_list_model_get_n_items (model);

    if (column->highlight == NULL)
    {
        return;
    }

    for (guint i = 0; i < n; i++)
    {
        g_autoptr (GFileInfo) info = g_list_model_get_item (model, i);

        if (g_strcmp0 (g_file_info_get_name (info), column->highlight) == 0)
        {
            gtk_single_selection_set_selected (column->selection, i);
            gtk_list_view_scroll_to (GTK_LIST_VIEW (column->view), i, GTK_LIST_SCROLL_NONE, NULL);
            return;
        }
    }
}

static void
on_loading (GtkDirectoryList *list,
            GParamSpec       *pspec,
            Column           *column)
{
    if (!gtk_directory_list_is_loading (list))
    {
        highlight (column);
    }
}

/* The size of the list view's icons, so the columns match it. */
static int
list_icon_size (NautilusColumns *self)
{
    NautilusFilesView *view = self->slot != NULL ? nautilus_window_slot_get_current_view (self->slot) : NULL;

    int zoom;

    if (view != NULL && nautilus_files_view_get_view_id (view) == NAUTILUS_VIEW_LIST_ID)
    {
        zoom = nautilus_list_base_get_zoom_level (nautilus_files_view_get_private_list_base (view));
    }
    else
    {
        /* No list yet: the size it will open with, not always "small". */
        zoom = g_settings_get_enum (nautilus_list_view_preferences,
                                    NAUTILUS_PREFERENCES_LIST_VIEW_DEFAULT_ZOOM_LEVEL);
    }

    switch (zoom)
    {
        case NAUTILUS_LIST_ZOOM_LEVEL_MEDIUM:
        {
            return nautilus_density_icon_size (NAUTILUS_LIST_ICON_SIZE_MEDIUM);
        }

        case NAUTILUS_LIST_ZOOM_LEVEL_LARGE:
        {
            return nautilus_density_icon_size (NAUTILUS_LIST_ICON_SIZE_LARGE);
        }

        default:
        {
            return nautilus_density_icon_size (NAUTILUS_LIST_ICON_SIZE_SMALL);
        }
    }
}

/* ------------------------------------------------------------ Groups
 *
 * Column view groups every column the same way (columns-group-by, set with
 * Ctrl+G or the view menu while in column view), with headings like the
 * middle column's. Only the middle column folds its groups. */

static NautilusGroupBy
columns_group_by (void)
{
    g_autofree char *mode = g_settings_get_string (nautilus_flier_settings (), "columns-group-by");

    return nautilus_group_by_from_string (mode);
}

static void
setup_column_header (GtkSignalListItemFactory *factory,
                     GtkListHeader            *header,
                     gpointer                  user_data)
{
    GtkWidget *label = gtk_label_new (NULL);

    gtk_label_set_xalign (GTK_LABEL (label), 0);
    gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class (label, "miller-group-header");
    gtk_list_header_set_child (header, label);
}

static void
bind_column_header (GtkSignalListItemFactory *factory,
                    GtkListHeader            *header,
                    Column                   *column)
{
    GFileInfo *info = gtk_list_header_get_item (header);
    g_autofree char *label = NULL;
    g_autofree char *escaped = NULL;
    g_autofree char *text = NULL;

    if (info == NULL)
    {
        return;
    }
    label = nautilus_group_get_info_label (column->group_by, info);
    escaped = g_markup_escape_text (label != NULL ? label : "", -1);
    text = g_strdup_printf ("%s  <span weight='normal' alpha='55%%'>%u</span>",
                            escaped, gtk_list_header_get_n_items (header));
    gtk_label_set_markup (GTK_LABEL (gtk_list_header_get_child (header)), text);
}

static void
group_column (Column          *column,
              NautilusGroupBy  mode)
{
    g_autoptr (GtkSorter) sorter = NULL;
    g_autoptr (GtkListItemFactory) factory = NULL;

    if (column == NULL || column->group_by == mode)
    {
        return;
    }
    column->group_by = mode;
    sorter = nautilus_group_info_sorter_new (mode);
    gtk_sort_list_model_set_section_sorter (column->sorted, sorter);
    if (sorter != NULL)
    {
        factory = gtk_signal_list_item_factory_new ();
        g_signal_connect (factory, "setup", G_CALLBACK (setup_column_header), column);
        g_signal_connect (factory, "bind", G_CALLBACK (bind_column_header), column);
    }
    gtk_list_view_set_header_factory (GTK_LIST_VIEW (column->view), factory);
}

static char *
column_title (GFile *directory)
{
    g_autofree char *basename = g_file_get_basename (directory);
    g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());

    if (g_file_equal (directory, home))
    {
        return g_strdup (_("Home"));
    }
    return g_strdup (basename != NULL && g_utf8_validate (basename, -1, NULL) ? basename : "?");
}

static GtkWidget *
column_new (NautilusColumns *self,
            GFile           *directory,
            const char      *highlight_name)
{
    Column *column = g_new0 (Column, 1);
    GtkSorter *sorter = GTK_SORTER (gtk_custom_sorter_new (compare_infos, NULL, NULL));
    GtkFilter *filter = GTK_FILTER (gtk_custom_filter_new (filter_info, GINT_TO_POINTER (show_hidden ()), NULL));
    GtkSortListModel *sorted;
    GtkFilterListModel *filtered;
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
    GtkWidget *view;
    GtkWidget *scroller = gtk_scrolled_window_new ();
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    g_autofree char *title_text = column_title (directory);
    GtkWidget *title = gtk_label_new (title_text);

    column->columns = self;
    column->directory = g_object_ref (directory);
    column->highlight = g_strdup (highlight_name);
    column->list = take_recent_list (self, directory);
    if (column->list == NULL)
    {
        column->list = gtk_directory_list_new (ATTRIBUTES, directory);
        gtk_directory_list_set_monitored (column->list, TRUE);
    }
    g_object_ref (column->list);

    filtered = gtk_filter_list_model_new (G_LIST_MODEL (column->list), filter);
    sorted = gtk_sort_list_model_new (G_LIST_MODEL (filtered), sorter);
    column->sorted = sorted;
    column->selection = gtk_single_selection_new (G_LIST_MODEL (sorted));
    gtk_single_selection_set_autoselect (column->selection, FALSE);
    gtk_single_selection_set_can_unselect (column->selection, TRUE);
    gtk_single_selection_set_selected (column->selection, GTK_INVALID_LIST_POSITION);
    g_signal_connect (column->list, "notify::loading", G_CALLBACK (on_loading), column);

    column->icon_size = list_icon_size (self);
    self->built_icon_size = column->icon_size;
    g_signal_connect (factory, "setup", G_CALLBACK (setup_row), column);
    g_signal_connect (factory, "bind", G_CALLBACK (bind_row), column);
    view = gtk_list_view_new (GTK_SELECTION_MODEL (column->selection), factory);
    column->view = view;
    g_signal_connect (view, "activate", G_CALLBACK (on_activate), column);
    gtk_widget_add_css_class (view, "navigation-sidebar");
    gtk_widget_add_css_class (view, "miller-column");
    column->group_by = NAUTILUS_GROUP_BY_N_MODES;   /* none set yet */
    group_column (column, columns_group_by ());

    gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_xalign (GTK_LABEL (title), 0);
    gtk_widget_add_css_class (title, "heading");
    gtk_widget_add_css_class (title, "miller-column-title");

    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), view);
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand (scroller, TRUE);

    gtk_box_append (GTK_BOX (box), title);
    gtk_box_append (GTK_BOX (box), scroller);
    gtk_widget_add_css_class (box, "miller-column-box");

setup_column_drop (column);
    g_object_set_data_full (G_OBJECT (box), "column", column, (GDestroyNotify) column_free);

    /* Already read: no loading to wait for. */
    if (!gtk_directory_list_is_loading (column->list))
    {
        highlight (column);
    }

    return box;
}

/* ------------------------------------------------------------ Updating */

static void
clear_box (GtkWidget *box)
{
    GtkWidget *child;

    while ((child = gtk_widget_get_first_child (box)) != NULL)
    {
        gtk_box_remove (GTK_BOX (box), child);
    }
}

static void
clear_parents (NautilusColumns *self,
               guint            from)
{
    while (self->parents->len > from)
    {
        gtk_widget_unparent (g_ptr_array_steal_index (self->parents, self->parents->len - 1));
    }
}

static Column *
column_of (GtkWidget *box)
{
    return g_object_get_data (G_OBJECT (box), "column");
}

static int list_icon_size (NautilusColumns *self);

/* Every side column, the right one and the cover at the list's icon size. */
static void
resize_columns (NautilusColumns *self)
{
    int size = list_icon_size (self);

    for (guint i = 0; i < self->parents->len; i++)
    {
        resize_column (column_of (g_ptr_array_index (self->parents, i)), size);
    }
    for (GtkWidget *child = gtk_widget_get_first_child (self->child_column); child != NULL;
         child = gtk_widget_get_next_sibling (child))
    {
        resize_column (column_of (child), size);
    }
    if (self->cover != NULL)
    {
        resize_column (column_of (self->cover), size);
    }
    self->built_icon_size = size;
}

static void
on_columns_group_by_changed (NautilusColumns *self)
{
    NautilusGroupBy mode = columns_group_by ();

    for (guint i = 0; i < self->parents->len; i++)
    {
        group_column (column_of (g_ptr_array_index (self->parents, i)), mode);
    }
    for (GtkWidget *child = gtk_widget_get_first_child (self->child_column); child != NULL;
         child = gtk_widget_get_next_sibling (child))
    {
        group_column (column_of (child), mode);
    }
    if (self->cover != NULL)
    {
        group_column (column_of (self->cover), mode);
    }
}

static void
remove_cover (NautilusColumns *self)
{
    g_clear_handle_id (&self->cover_timeout_id, g_source_remove);
    if (self->cover_tick_id != 0)
    {
        gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->cover_tick_id);
        self->cover_tick_id = 0;
    }
    g_clear_pointer (&self->cover, gtk_widget_unparent);
}

static gboolean
on_cover_timeout (gpointer user_data)
{
    NautilusColumns *self = user_data;

    self->cover_timeout_id = 0;
    remove_cover (self);
    return G_SOURCE_REMOVE;
}

/* At the next frame, when the list view lays out what it read. */
static gboolean
on_cover_tick (GtkWidget     *widget,
               GdkFrameClock *clock,
               gpointer       user_data)
{
    NautilusColumns *self = NAUTILUS_COLUMNS (widget);

    self->cover_tick_id = 0;
    remove_cover (self);
    return G_SOURCE_REMOVE;
}

static void
on_content_loading (NautilusColumns *self)
{
    if (self->cover != NULL && self->cover_tick_id == 0 &&
        NAUTILUS_IS_FILES_VIEW (self->content) &&
        !nautilus_files_view_get_loading (NAUTILUS_FILES_VIEW (self->content)))
    {
        self->cover_tick_id = gtk_widget_add_tick_callback (GTK_WIDGET (self), on_cover_tick, NULL, NULL);
    }
}

/* The side column of the folder now in the middle stays on top of it. */
static void
set_cover (NautilusColumns *self,
           GtkWidget       *box)
{
    remove_cover (self);
    self->cover = box;
    gtk_widget_set_can_target (box, FALSE);
    gtk_widget_insert_before (box, GTK_WIDGET (self), NULL);
    self->cover_timeout_id = g_timeout_add (COVER_TIMEOUT_MS, on_cover_timeout, self);
}

static void
update_parents (NautilusColumns *self)
{
    GFile *location = nautilus_window_slot_get_location (self->slot);
    g_autoptr (GPtrArray) chain = g_ptr_array_new_with_free_func (g_object_unref);
    g_autoptr (GFile) child = g_object_ref (location);
    GFile *parent;
    guint keep = 0;

    if (self->shown_location != NULL && g_file_equal (self->shown_location, location))
    {
        return;
    }
    g_set_object (&self->shown_location, location);
    {
        g_autofree char *title = column_title (location);

        gtk_label_set_text (GTK_LABEL (self->content_title), title);
    }

    /* Up to the leftmost column's folder. */
    while (self->root != NULL && !g_file_equal (child, self->root) &&
           (parent = g_file_get_parent (child)) != NULL)
    {
        g_ptr_array_insert (chain, 0, g_object_ref (child));
        g_set_object (&child, parent);
        g_object_unref (parent);
    }

    /* chain: from the top's child down to the location; child: the top.
     * Columns that stay the same are kept, with where they were scrolled. */
    GFile *dir = child;

    for (guint i = 0; i < chain->len; i++)
    {
        g_autofree char *name = g_file_get_basename (g_ptr_array_index (chain, i));
        Column *column = i < self->parents->len ? column_of (g_ptr_array_index (self->parents, i)) : NULL;

        if (column != NULL && keep == i && g_file_equal (column->directory, dir) &&
            g_strcmp0 (column->highlight, name) == 0)
        {
            keep++;
        }
        else
        {
            if (keep == i)
            {
                clear_parents (self, i);
            }

            GtkWidget *box = column_new (self, dir, name);

            gtk_widget_add_css_class (box, "miller-parent");
            gtk_widget_insert_before (box, GTK_WIDGET (self),
                                      self->content != NULL ? self->content : self->child_column);
            g_ptr_array_add (self->parents, box);
        }
        dir = g_ptr_array_index (chain, i);
    }
    remove_cover (self);
    if (self->going_up && self->parents->len > chain->len &&
        NAUTILUS_IS_FILES_VIEW (self->content))
    {
        GtkWidget *box = g_ptr_array_index (self->parents, chain->len);

        if (g_file_equal (column_of (box)->directory, location))
        {
            g_ptr_array_remove_index (self->parents, chain->len);
            set_cover (self, box);
        }
    }
    clear_parents (self, chain->len);
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
update_child (NautilusColumns *self)
{
    GList *selection = nautilus_window_slot_get_selection (self->slot);
    NautilusFile *file = selection != NULL && selection->next == NULL ? selection->data : NULL;
    g_autoptr (GFile) item = file != NULL ? nautilus_file_get_location (file) : NULL;
    GFile *location = nautilus_window_slot_get_location (self->slot);

    /* Right after a new location, the selection can still be the old
     * folder's: no child column for it. */
    if (item != NULL && location != NULL && !g_file_has_parent (item, location))
    {
        g_clear_object (&item);
        file = NULL;
    }

    gboolean folder = file != NULL && nautilus_file_is_directory (file);

    /* Going up, the list view selects the folder you came from once it has
     * read the folder: show it on the right now, as it was on screen. */
    if (item == NULL && self->expected_child != NULL && location != NULL &&
        g_file_has_parent (self->expected_child, location))
    {
        item = g_object_ref (self->expected_child);
        folder = TRUE;
    }
    else if (item != NULL)
    {
        g_clear_object (&self->expected_child);
    }

    if ((item == NULL && self->child_item == NULL) ||
        (item != NULL && self->child_item != NULL && g_file_equal (item, self->child_item)))
    {
        return;
    }

    g_set_object (&self->child_item, item);
    g_clear_object (&self->child_shown);
    if (folder)
    {
        self->child_shown = g_object_ref (item);
    }
    clear_box (self->child_column);
    if (folder)
    {
        GtkWidget *column = column_new (self, item, NULL);

        gtk_widget_set_hexpand (column, TRUE);
        gtk_box_append (GTK_BOX (self->child_column), column);
    }
}

static NautilusFilesView *files_view (NautilusColumns *self);

static void
select_first_item (NautilusColumns *self)
{
    NautilusFilesView *view = files_view (self);
    NautilusListBase *base;
    GListModel *model;

    if (!self->select_first || view == NULL || !columns_on (self) ||
        nautilus_files_view_get_loading (view))
    {
        return;
    }
    self->select_first = FALSE;
    base = nautilus_files_view_get_private_list_base (view);
    model = base != NULL ? G_LIST_MODEL (nautilus_list_base_get_model (base)) : NULL;
    if (model == NULL || g_list_model_get_n_items (model) == 0 ||
        nautilus_window_slot_get_selection (self->slot) != NULL)
    {
        return;
    }
    nautilus_list_base_set_cursor (base, 0, TRUE, TRUE);
}

static gboolean
update (gpointer user_data)
{
    NautilusColumns *self = user_data;

    self->update_id = 0;

    if (!columns_on (self))
    {
        gtk_widget_remove_css_class (GTK_WIDGET (self), "columns-on");
        gtk_widget_set_visible (self->child_column, FALSE);
        g_clear_object (&self->shown_location);
        g_clear_object (&self->child_shown);
        g_clear_object (&self->child_item);
        clear_parents (self, 0);
        clear_box (self->child_column);
        gtk_widget_queue_allocate (GTK_WIDGET (self));
        return G_SOURCE_REMOVE;
    }

    double from = self->scroll;
    GFile *location = nautilus_window_slot_get_location (self->slot);
    gboolean new_location = self->shown_location == NULL || location == NULL ||
                            !g_file_equal (self->shown_location, location);
    gboolean same_root = self->laid_root != NULL && self->root != NULL &&
                         g_file_equal (self->laid_root, self->root);

    gtk_widget_add_css_class (GTK_WIDGET (self), "columns-on");
    gtk_widget_set_visible (self->child_column, TRUE);
    /* The middle list was zoomed (or made anew at another size): the side
     * columns follow, so a folder is as big on the left as in the middle. */
    if (self->built_icon_size != 0 && self->built_icon_size != list_icon_size (self))
    {
        resize_columns (self);
    }
    update_parents (self);
    select_first_item (self);
    update_child (self);
    g_set_object (&self->laid_root, self->root);
    /* Within the same strip, slide; a new one starts where it belongs.
     * Going up, the strip stays, unless the folder is off the left edge. */
    if (same_root && new_location && self->going_up)
    {
        hold_scroll (self, from);
    }
    else if (same_root && self->scroll_held && !new_location)
    {
        /* Still held: only as far as needed to show a column on the right. */
        int width = gtk_widget_get_width (GTK_WIDGET (self));

        if (width > 0)
        {
            slide (self, from, MAX (from, slide_target (self, width)));
        }
    }
    else if (same_root)
    {
        slide_from (self, from);
    }
    else
    {
        self->scroll_held = FALSE;
        adw_animation_reset (self->scroll_animation);
    }
    self->going_up = FALSE;

    return G_SOURCE_REMOVE;
}

static void
on_location_for_root (NautilusColumns *self)
{
    GFile *location = self->slot != NULL ? nautilus_window_slot_get_location (self->slot) : NULL;
    /* Ours: from the side columns, or a double click, Enter or Backspace in
     * the middle one. The sidebar, path bar and so on start a new chain. */
    gboolean inside = self->moving_inside ||
                      g_get_monotonic_time () - self->last_input < INPUT_IS_OURS_US;

    self->moving_inside = FALSE;
    self->last_input = 0;
    if (location == NULL)
    {
        return;
    }

    /* Going into a folder within the columns: like Finder, its first item
     * gets selected, so the highlight is there without pressing Down. */
    self->select_first = inside && !self->revealing && self->previous_location != NULL &&
                         g_file_has_parent (location, self->previous_location);
    self->going_up = inside && self->previous_location != NULL &&
                     g_file_has_prefix (self->previous_location, location);
    g_clear_object (&self->expected_child);
    if (self->going_up)
    {
        g_autoptr (GFile) step = g_object_ref (self->previous_location);

        while (step != NULL && !g_file_has_parent (step, location))
        {
            GFile *up = g_file_get_parent (step);

            g_object_unref (step);
            step = up;
        }
        self->expected_child = g_steal_pointer (&step);
    }
    self->revealing = FALSE;
    g_set_object (&self->previous_location, location);

    if (!inside || self->root == NULL ||
        !(g_file_equal (location, self->root) || g_file_has_prefix (location, self->root)))
    {
        g_set_object (&self->root, location);
    }
}

static void
schedule_update (NautilusColumns *self)
{
    if (self->update_id == 0)
    {
        self->update_id = g_timeout_add (60, update, self);
    }
}

/* A new location lays the columns out at once: waiting would show the new
 * folder's files for a moment under the old columns. */
static void
update_now (NautilusColumns *self)
{
    g_clear_handle_id (&self->update_id, g_source_remove);
    update (self);
}

static NautilusFilesView *
files_view (NautilusColumns *self)
{
    return self->slot != NULL ? nautilus_window_slot_get_current_view (self->slot) : NULL;
}

static guint
compute_mode (NautilusColumns *self)
{
    NautilusFilesView *view = files_view (self);

    if (view != NULL && nautilus_files_view_get_view_id (view) == NAUTILUS_VIEW_GRID_ID)
    {
        return self->compact ? NAUTILUS_COLUMNS_MODE_COMPACT : NAUTILUS_COLUMNS_MODE_GRID;
    }

    if (self->graph && self->slot != NULL &&
        g_object_get_data (G_OBJECT (self->slot), "mako-graph-follower") != NULL)
    {
        /* The tab beside a graph shows files. */
        self->graph = FALSE;
    }
    if (self->graph)
    {
        return NAUTILUS_COLUMNS_MODE_GRAPH;
    }

    if (self->enabled)
    {
        return NAUTILUS_COLUMNS_MODE_COLUMNS;
    }

    return self->tree ? NAUTILUS_COLUMNS_MODE_TREE : NAUTILUS_COLUMNS_MODE_LIST;
}

gboolean
nautilus_columns_get_names_only (NautilusColumns *self)
{
    return self->enabled;
}

gboolean
nautilus_columns_get_tree (NautilusColumns *self)
{
    return self->tree && !self->enabled;
}

static void
on_view_changed (NautilusColumns *self)
{
    NautilusFilesView *view = files_view (self);
    guint mode;

    /* Columns and tree go with the list: back from the grid is the plain list. */
    if (view != NULL && nautilus_files_view_get_view_id (view) == NAUTILUS_VIEW_GRID_ID)
    {
        self->enabled = FALSE;
        self->tree = FALSE;
        self->graph = FALSE;
    }

    mode = compute_mode (self);
    if (mode != self->mode)
    {
        self->mode = mode;
        g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_MODE]);
    }
    if (self->slot != NULL && view != NULL)
    {
        nautilus_graph_set_active (self->slot, self->mode == NAUTILUS_COLUMNS_MODE_GRAPH);
    }
    if (view != NULL)
    {
        nautilus_files_view_set_shared_group_by (view, self->mode == NAUTILUS_COLUMNS_MODE_COLUMNS);
    }
    if (view != NULL)
    {
        GObject *base = G_OBJECT (nautilus_files_view_get_private_list_base (view));

        if (NAUTILUS_IS_GRID_VIEW (base))
        {
            nautilus_grid_view_set_compact (NAUTILUS_GRID_VIEW (base), self->compact);
        }
        if (base != NULL && base != self->watched_base)
        {
            g_set_weak_pointer (&self->watched_base, base);
            g_signal_connect_object (base, "notify::icon-size",
                                     G_CALLBACK (schedule_update), self, G_CONNECT_SWAPPED);
        }
    }

    schedule_update (self);
}

guint
nautilus_columns_get_mode (NautilusColumns *self)
{
    return self->mode;
}

void
nautilus_columns_set_mode (NautilusColumns *self,
                           guint            mode)
{
    NautilusFilesView *view = files_view (self);
    guint view_id = mode == NAUTILUS_COLUMNS_MODE_GRID || mode == NAUTILUS_COLUMNS_MODE_COMPACT
                    ? NAUTILUS_VIEW_GRID_ID : NAUTILUS_VIEW_LIST_ID;

    g_return_if_fail (mode >= NAUTILUS_COLUMNS_MODE_LIST && mode <= NAUTILUS_COLUMNS_MODE_COMPACT);

    if (view == NULL)
    {
        return;
    }

    gboolean was_tree = nautilus_columns_get_tree (self);
    gboolean was_names_only = self->enabled;
    GSettings *flier = nautilus_flier_settings ();

    self->enabled = mode == NAUTILUS_COLUMNS_MODE_COLUMNS;
    self->tree = mode == NAUTILUS_COLUMNS_MODE_TREE;
    self->graph = mode == NAUTILUS_COLUMNS_MODE_GRAPH;
    self->compact = mode == NAUTILUS_COLUMNS_MODE_COMPACT;
    /* New tabs start this way. */
    if (g_settings_get_boolean (flier, "compact-view") != self->compact)
    {
        g_settings_set_boolean (flier, "compact-view", self->compact);
    }
    if (g_settings_get_boolean (flier, "graph-view") != self->graph)
    {
        g_settings_set_boolean (flier, "graph-view", self->graph);
    }
    if (g_settings_get_boolean (flier, "columns-view") != self->enabled)
    {
        g_settings_set_boolean (flier, "columns-view", self->enabled);
    }
    if (g_settings_get_boolean (flier, "tree-view") != self->tree)
    {
        g_settings_set_boolean (flier, "tree-view", self->tree);
    }

    g_clear_object (&self->shown_location);
    if (nautilus_files_view_get_view_id (view) != view_id)
    {
        /* Notifies the icon name, which lands in on_view_changed (). The new
         * list view asks for the tree as it sets up. */
        gtk_widget_activate_action (GTK_WIDGET (self->slot), "slot.files-view-mode", "u", view_id);
    }
    else if (was_tree != nautilus_columns_get_tree (self))
    {
        /* The list view takes the tree on when it loads the folder. */
        gtk_widget_activate_action (GTK_WIDGET (self->slot), "slot.reload", NULL);
    }
    on_view_changed (self);

    /* Columns mode shows names only in the list; back out, the others. */
    view = files_view (self);
    if (view != NULL && was_names_only != self->enabled &&
        NAUTILUS_IS_LIST_VIEW (nautilus_files_view_get_private_list_base (view)))
    {
        nautilus_list_view_refresh_visible_columns (NAUTILUS_LIST_VIEW (nautilus_files_view_get_private_list_base (view)));
    }
}

/* ---------------------------------------------------------------- Flat view */

static NautilusQuery *
search_query (NautilusColumns *self)
{
    NautilusFilesView *view = files_view (self);

    if (view == NULL || !nautilus_window_slot_get_search_visible (self->slot))
    {
        return NULL;
    }

    return nautilus_files_view_get_search_query (view);
}

static void
update_flat (NautilusColumns *self)
{
    NautilusQuery *query = search_query (self);
    gboolean flat = query != NULL && nautilus_query_get_flat (query);

    if (flat != self->flat)
    {
        self->flat = flat;
        g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_FLAT]);
    }
}

gboolean
nautilus_columns_get_flat (NautilusColumns *self)
{
    return self->flat;
}

void
nautilus_columns_set_flat (NautilusColumns *self,
                           gboolean         flat)
{
    NautilusQuery *current = search_query (self);
    g_autoptr (NautilusQuery) query = NULL;
    g_autoptr (GFile) folder = NULL;

    if (self->slot == NULL || flat == self->flat)
    {
        return;
    }

    if (flat && self->graph)
    {
        /* A flat list is a list. */
        nautilus_columns_set_mode (self, NAUTILUS_COLUMNS_MODE_LIST);
    }

    if (!flat)
    {
        /* Back to the folder. */
        g_object_set (self->slot, "search-visible", FALSE, NULL);
        return;
    }

    /* A search running already keeps its text, as the filter. */
    if (current != NULL)
    {
        query = nautilus_query_copy (current);
    }
    else
    {
        query = nautilus_query_new ();
        nautilus_query_set_location (query, nautilus_window_slot_get_location (self->slot));
    }

    folder = nautilus_query_get_location (query);
    if (folder == NULL)
    {
        /* Search everywhere has no folder to flatten. */
        return;
    }

    nautilus_query_set_flat (query, TRUE);
    nautilus_window_slot_search (self->slot, query);
    /* The search shows before the view has the query. */
    update_flat (self);
}

/* Every file under Home with @tag, as a flat view. */
void
nautilus_columns_show_tag (NautilusColumns *self,
                           const char      *tag)
{
    g_autoptr (NautilusQuery) query = nautilus_query_new ();
    g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());

    if (self->slot == NULL)
    {
        return;
    }

    nautilus_query_set_location (query, home);
    nautilus_query_set_flat (query, TRUE);
    nautilus_query_set_tag (query, tag);
    nautilus_window_slot_search (self->slot, query);
    update_flat (self);
}

/* Like the wheel: list, columns, grid, then bigger grid items; and back. */
void
nautilus_columns_step (NautilusColumns *self,
                       int              direction)
{
    NautilusFilesView *view = files_view (self);
    guint mode = self->mode;

    if (view == NULL || direction == 0)
    {
        return;
    }

    if (mode == NAUTILUS_COLUMNS_MODE_GRID)
    {
        NautilusListBase *base = nautilus_files_view_get_private_list_base (view);
        NautilusViewInfo info = nautilus_list_base_get_view_info (base);
        int zoom = nautilus_list_base_get_zoom_level (base);

        if (direction > 0 && zoom < info.zoom_level_max)
        {
            gtk_widget_activate_action (GTK_WIDGET (view), "view.zoom-in", NULL);
            return;
        }
        /* Smaller than standard stays with Ctrl+minus. */
        if (direction < 0 && zoom > info.zoom_level_standard)
        {
            gtk_widget_activate_action (GTK_WIDGET (view), "view.zoom-out", NULL);
            return;
        }
    }

    if (mode == NAUTILUS_COLUMNS_MODE_GRAPH || mode == NAUTILUS_COLUMNS_MODE_COMPACT)
    {
        return;
    }
    mode = CLAMP ((int) mode + (direction > 0 ? 1 : -1),
                  NAUTILUS_COLUMNS_MODE_LIST, NAUTILUS_COLUMNS_MODE_GRID);
    if (mode != self->mode)
    {
        nautilus_columns_set_mode (self, mode);
    }
}

/* The next or previous view of Alt+1 to 5, no zoom steps in between. */
static void
step_view (NautilusColumns *self,
           int              direction)
{
    /* In the order of their keys, Alt+1 to Alt+6; the graph only when it's on. */
    static const guint order[] = { NAUTILUS_COLUMNS_MODE_LIST, NAUTILUS_COLUMNS_MODE_TREE,
                                   NAUTILUS_COLUMNS_MODE_COLUMNS, NAUTILUS_COLUMNS_MODE_GRID,
                                   NAUTILUS_COLUMNS_MODE_COMPACT, NAUTILUS_COLUMNS_MODE_GRAPH };
    int last = nautilus_graph_enabled () ? G_N_ELEMENTS (order) - 1 : G_N_ELEMENTS (order) - 2;
    int index = 0;
    guint mode;

    for (guint i = 0; i < G_N_ELEMENTS (order); i++)
    {
        if (order[i] == self->mode)
        {
            index = i;
        }
    }
    mode = order[CLAMP (index + (direction > 0 ? 1 : -1), 0, last)];

    if (files_view (self) != NULL && mode != self->mode)
    {
        nautilus_columns_set_mode (self, mode);
    }
}

/* Ctrl+wheel: the density (spacing and icon size together), a quarter
 * of the way between two named densities a notch, touchpads smoothly;
 * it stops on each named one for a moment on the way through. */
static void
wheel_density (NautilusColumns          *self,
               GtkEventControllerScroll *controller,
               double                    dy)
{
    gboolean wheel = gtk_event_controller_scroll_get_unit (controller) == GDK_SCROLL_UNIT_WHEEL;
    gint64 now = g_get_monotonic_time ();
    double level = nautilus_density_level ();
    double next;

    if (now < self->density_quiet_until)
    {
        return;
    }
    /* Wheel up: roomier and bigger, as zooming in. */
    next = level + (wheel ? 0.25 * dy : dy / 80.0);
    for (int preset = 0; preset <= 3; preset++)
    {
        if (level != preset && (level - preset) * (next - preset) <= 0)
        {
            next = preset;
            if (!wheel)
            {
                self->density_quiet_until = now + 180 * G_TIME_SPAN_MILLISECOND;
            }
            break;
        }
    }
    next = CLAMP (round (next * 100) / 100, -3, 6);
    if (next != level)
    {
        g_settings_set_double (nautilus_flier_settings (), "density-level", next);
    }
}

/* Alt+wheel steps through the views in the order of Alt+1 to 5 (list,
 * tree, columns, grid, graph when on); Ctrl+wheel is the density, which
 * sizes the icons as zooming did. Ctrl+Shift+wheel is left to zoom. */
static gboolean
on_wheel (GtkEventControllerScroll *controller,
          double                    dx,
          double                    dy,
          NautilusColumns          *self)
{
    GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (controller));
    GdkModifierType mods = state & gtk_accelerator_get_default_mod_mask ();
    double threshold;
    gint64 now;

    if (files_view (self) == NULL)
    {
        return GDK_EVENT_PROPAGATE;
    }
    if (mods == GDK_CONTROL_MASK)
    {
        /* Some systems turn a wheel sideways with a modifier held. */
        wheel_density (self, controller, dy != 0 ? dy : dx);
        return GDK_EVENT_STOP;
    }
    if (mods != GDK_ALT_MASK)
    {
        return GDK_EVENT_PROPAGATE;
    }
    if (dy == 0)
    {
        dy = dx;
    }
    if (dy == 0)
    {
        return GDK_EVENT_STOP;
    }

    /* A notch is 1; touchpads send pixels. */
    threshold = gtk_event_controller_scroll_get_unit (controller) == GDK_SCROLL_UNIT_WHEEL ? 1.0 : 40.0;
    now = g_get_monotonic_time ();
    if (now < self->wheel_quiet_until)
    {
        return GDK_EVENT_STOP;
    }

    self->wheel_amount += dy;
    if (ABS (self->wheel_amount) >= threshold)
    {
        /* Wheel up: the next view, as in Alt+1 to 5. */
        step_view (self, self->wheel_amount < 0 ? 1 : -1);
        self->wheel_amount = 0;
        /* One step per notch, also for smoothed and fast wheels. */
        self->wheel_quiet_until = now + 220 * G_TIME_SPAN_MILLISECOND;
    }

    return GDK_EVENT_STOP;
}

static void
on_wheel_end (NautilusColumns *self)
{
    self->wheel_amount = 0;
}

/* ---------------------------------------------------------------- Keys */

static gboolean
on_key_pressed (GtkEventControllerKey *controller,
                guint                  keyval,
                guint                  keycode,
                GdkModifierType        state,
                NautilusColumns       *self)
{
    GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
    GtkWidget *focus = root != NULL ? gtk_root_get_focus (root) : NULL;

    if (focus != NULL && gtk_widget_is_ancestor (focus, GTK_WIDGET (self)) &&
        !GTK_IS_EDITABLE (focus))
    {
        self->last_input = g_get_monotonic_time ();
    }
    /* Keys move the selection under it. */
    remove_cover (self);

    if (!columns_on (self) || (state & gtk_accelerator_get_default_mod_mask ()) != 0 ||
        focus == NULL || GTK_IS_EDITABLE (focus) || GTK_IS_TEXT_VIEW (focus) ||
        self->content == NULL || !gtk_widget_is_ancestor (focus, self->content))
    {
        return GDK_EVENT_PROPAGATE;
    }

    if (keyval == GDK_KEY_Left)
    {
        self->moving_inside = TRUE;
        gtk_widget_activate_action (GTK_WIDGET (self->slot), "slot.up", NULL);
        return GDK_EVENT_STOP;
    }

    if (keyval == GDK_KEY_Right && self->child_shown != NULL)
    {
        self->moving_inside = TRUE;
        nautilus_window_slot_open_location_full (self->slot, self->child_shown, NULL);
        return GDK_EVENT_STOP;
    }

    return GDK_EVENT_PROPAGATE;
}

/* ------------------------------------------------------------- GObject */

void
nautilus_columns_set_content (NautilusColumns *self,
                              GtkWidget       *content)
{
    if (self->content != NULL)
    {
        gtk_widget_remove_css_class (self->content, "miller-content");
        g_signal_handlers_disconnect_by_data (self->content, self);
        gtk_widget_unparent (self->content);
    }

    self->content = content;

    if (content != NULL)
    {
        gtk_widget_add_css_class (content, "miller-content");
        if (NAUTILUS_IS_FILES_VIEW (content))
        {
            g_signal_connect_swapped (content, "notify::loading", G_CALLBACK (select_first_item), self);
            g_signal_connect_swapped (content, "notify::loading", G_CALLBACK (on_content_loading), self);
        }
        gtk_widget_insert_before (content, GTK_WIDGET (self), self->child_column);
        gtk_widget_set_hexpand (content, TRUE);
    }

    g_clear_object (&self->shown_location);
    remove_cover (self);
    clear_parents (self, 0);
    schedule_update (self);
}

static void
on_any_press (NautilusColumns *self)
{
    self->last_input = g_get_monotonic_time ();
    remove_cover (self);
}

static void
nautilus_columns_measure (GtkWidget      *widget,
                          GtkOrientation  orientation,
                          int             for_size,
                          int            *minimum,
                          int            *natural,
                          int            *minimum_baseline,
                          int            *natural_baseline)
{
    NautilusColumns *self = NAUTILUS_COLUMNS (widget);

    *minimum = *natural = 0;
    if (self->content != NULL && gtk_widget_get_visible (self->content))
    {
        gtk_widget_measure (self->content, orientation, -1, minimum, natural, NULL, NULL);
    }
    if (orientation == GTK_ORIENTATION_VERTICAL)
    {
        for (GtkWidget *child = gtk_widget_get_first_child (widget); child != NULL;
             child = gtk_widget_get_next_sibling (child))
        {
            int min = 0, nat = 0;

            if (child != self->content && gtk_widget_get_visible (child))
            {
                gtk_widget_measure (child, orientation, -1, &min, &nat, NULL, NULL);
                *minimum = MAX (*minimum, min);
                *natural = MAX (*natural, nat);
            }
        }
    }
}

static int
width_at (NautilusColumns *self,
          guint            depth)
{
    int w = depth < self->depth_widths->len ? g_array_index (self->depth_widths, int, depth) : 0;

    return w > 0 ? w : self->column_width;
}

/* The strip of columns for a view this wide: every column's width (equal,
 * or each depth's own), and how far it has to slide left to show its end. */
typedef struct
{
    int equal;      /* the width of every column, or 0 for each depth's own */
    int content;
    int child;
    int total;
} Layout;

#define LAYOUT_WIDTH(self, l, depth) ((l)->equal > 0 ? (l)->equal : width_at ((self), (depth)))

static void
compute_layout (NautilusColumns *self,
                int              width,
                Layout          *l)
{
    guint n_parents = self->parents->len;
    int content_min = 0;

    if (self->content != NULL && gtk_widget_get_visible (self->content))
    {
        gtk_widget_measure (self->content, GTK_ORIENTATION_HORIZONTAL, -1, &content_min, NULL, NULL, NULL);
    }
    l->equal = self->column_width > 0 ? 0 : MAX (COLUMN_WIDTH, width / (int) (n_parents + 2));
    l->content = MAX (LAYOUT_WIDTH (self, l, n_parents), content_min);
    l->child = LAYOUT_WIDTH (self, l, n_parents + 1);
    if (l->content + l->child > width)
    {
        l->child = MAX (MIN_COLUMN, width - l->content);
        l->content = MAX (0, MIN (l->content, width - l->child));
    }
    /* The right column only takes room while it lists a folder, so going
     * into a folder doesn't slide the strip for an empty column. */
    l->total = l->content + (self->child_shown != NULL ? l->child : 0);
    for (guint i = 0; i < n_parents; i++)
    {
        l->total += LAYOUT_WIDTH (self, l, i);
    }
    /* Equal widths fill the view. */
    if (l->equal > 0 && l->total < width)
    {
        l->child += width - l->total;
        l->total = width;
    }
}

static double
slide_target (NautilusColumns *self,
              int              width)
{
    Layout l;

    /* Only as far as needed, so the columns on the left stay in sight as
     * long as possible. */
    compute_layout (self, width, &l);
    return MAX (0, l.total - width);
}

static void
on_slide (double           value,
          NautilusColumns *self)
{
    self->scroll = value;
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
slide (NautilusColumns *self,
       double           from,
       double           to)
{
    if (G_APPROX_VALUE (from, to, 0.5))
    {
        self->scroll = to;
        return;
    }
    adw_animation_reset (self->scroll_animation);
    adw_timed_animation_set_value_from (ADW_TIMED_ANIMATION (self->scroll_animation), from);
    adw_timed_animation_set_value_to (ADW_TIMED_ANIMATION (self->scroll_animation), to);
    self->scroll = from;
    adw_animation_play (self->scroll_animation);
}

/* Where the middle column starts on the strip. */
static double
content_left (NautilusColumns *self,
              int              width)
{
    Layout l;
    double x = 0;

    compute_layout (self, width, &l);
    for (guint i = 0; i < self->parents->len; i++)
    {
        x += LAYOUT_WIDTH (self, &l, i);
    }
    return x;
}

/* Keeps the strip where it is, sliding only to bring the middle column
 * back from past the left edge. */
static void
hold_scroll (NautilusColumns *self,
             double           from)
{
    int width = gtk_widget_get_width (GTK_WIDGET (self));

    if (width <= 0 || !gtk_widget_get_mapped (GTK_WIDGET (self)))
    {
        return;
    }
    self->scroll_held = TRUE;
    self->held_width = width;
    slide (self, from, MAX (0, MIN (from, content_left (self, width))));
}

/* Slides the strip from where it was to where it now has to be. */
static void
slide_from (NautilusColumns *self,
            double           from)
{
    int width = gtk_widget_get_width (GTK_WIDGET (self));
    double to;

    self->scroll_held = FALSE;
    if (width <= 0 || !gtk_widget_get_mapped (GTK_WIDGET (self)))
    {
        return;
    }
    to = slide_target (self, width);
    if (G_APPROX_VALUE (from, to, 0.5))
    {
        return;
    }
    adw_animation_reset (self->scroll_animation);
    adw_timed_animation_set_value_from (ADW_TIMED_ANIMATION (self->scroll_animation), from);
    adw_timed_animation_set_value_to (ADW_TIMED_ANIMATION (self->scroll_animation), to);
    self->scroll = from;
    adw_animation_play (self->scroll_animation);
}

static void
place_handle (NautilusColumns *self,
              guint           *n_handles,
              int              x,
              int              width_of_view,
              int              height,
              guint            depth,
              int              width)
{
    GtkWidget *handle;

    if (*n_handles >= MAX_HANDLES || x <= 0 || x + HANDLE_WIDTH / 2 > width_of_view)
    {
        return;
    }
    handle = self->handles[(*n_handles)++];
    g_object_set_data (G_OBJECT (handle), "depth", GUINT_TO_POINTER (depth));
    g_object_set_data (G_OBJECT (handle), "width", GINT_TO_POINTER (width));
    gtk_widget_set_child_visible (handle, TRUE);
    gtk_widget_size_allocate (handle,
                              &(GtkAllocation) { x - HANDLE_WIDTH / 2, 0, HANDLE_WIDTH, height }, -1);
}

static void
place (GtkWidget *widget,
       int        x,
       int        y,
       int        w,
       int        h,
       int        width_of_view)
{
    gboolean shown = w > 0 && x + w > 0 && x < width_of_view;

    gtk_widget_set_child_visible (widget, shown);
    if (shown)
    {
        gtk_widget_size_allocate (widget, &(GtkAllocation) { x, y, w, h }, -1);
    }
}

static void
nautilus_columns_size_allocate (GtkWidget *widget,
                                int        width,
                                int        height,
                                int        baseline)
{
    NautilusColumns *self = NAUTILUS_COLUMNS (widget);
    gboolean has_content = self->content != NULL && gtk_widget_get_visible (self->content);
    gboolean side = gtk_widget_get_visible (self->child_column) && width >= 2 * MIN_COLUMN;
    guint n_parents = self->parents->len;
    guint n_handles = 0;
    Layout l;
    int x, title_h = 0;

    if (!side)
    {
        for (guint i = 0; i < n_parents; i++)
        {
            gtk_widget_set_child_visible (g_ptr_array_index (self->parents, i), FALSE);
        }
        gtk_widget_set_child_visible (self->content_title, FALSE);
        gtk_widget_set_child_visible (self->child_column, FALSE);
        if (self->cover != NULL)
        {
            gtk_widget_set_child_visible (self->cover, FALSE);
        }
        if (has_content)
        {
            gtk_widget_size_allocate (self->content, &(GtkAllocation) { 0, 0, width, height }, -1);
        }
        for (guint i = 0; i < MAX_HANDLES; i++)
        {
            gtk_widget_set_child_visible (self->handles[i], FALSE);
        }
        return;
    }

    compute_layout (self, width, &l);
    if (self->scroll_held && width != self->held_width)
    {
        self->scroll_held = FALSE;
    }
    if (!self->dragging && !self->scroll_held &&
        adw_animation_get_state (self->scroll_animation) != ADW_ANIMATION_PLAYING)
    {
        self->scroll = slide_target (self, width);
    }
    x = - (int) (self->scroll + 0.5);

    for (guint i = 0; i < n_parents; i++)
    {
        int w = LAYOUT_WIDTH (self, &l, i);

        place (g_ptr_array_index (self->parents, i), x, 0, w, height, width);
        x += w;
        place_handle (self, &n_handles, x, width, height, i, w);
    }

    gtk_widget_measure (self->content_title, GTK_ORIENTATION_VERTICAL, l.content, NULL, &title_h, NULL, NULL);
    place (self->content_title, x, 0, l.content, title_h, width);
    if (has_content)
    {
        place (self->content, x, title_h, l.content, height - title_h, width);
    }
    if (self->cover != NULL)
    {
        place (self->cover, x, 0, l.content, height, width);
    }
    x += l.content;
    place_handle (self, &n_handles, x, width, height, n_parents, l.content);

    place (self->child_column, x, 0, l.child, height, width);
    if (l.equal == 0)
    {
        place_handle (self, &n_handles, x + l.child, width, height, n_parents + 1, l.child);
    }

    for (guint i = n_handles; i < MAX_HANDLES; i++)
    {
        gtk_widget_set_child_visible (self->handles[i], FALSE);
    }
}

/* ------------------------------------------------------------ Resizing */

/* The gestures sit on the columns, not on the edge handles: a handle moves
 * with its edge while it is dragged, so offsets measured on it would feed
 * back into themselves and jitter. */
static GtkWidget *
handle_at (NautilusColumns *self,
           double           x,
           double           y)
{
    GtkWidget *picked = gtk_widget_pick (GTK_WIDGET (self), x, y, GTK_PICK_DEFAULT);

    for (guint i = 0; i < MAX_HANDLES; i++)
    {
        if (picked == self->handles[i])
        {
            return picked;
        }
    }
    return NULL;
}

static void
on_drag_begin (GtkGestureDrag  *gesture,
               double           x,
               double           y,
               NautilusColumns *self)
{
    GtkWidget *handle = handle_at (self, x, y);
    GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (gesture));
    graphene_point_t edge;

    if (handle == NULL ||
        !gtk_widget_compute_point (handle, GTK_WIDGET (self), &GRAPHENE_POINT_INIT (HANDLE_WIDTH / 2, 0), &edge))
    {
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }

    self->drag_depth = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (handle), "depth"));
    self->drag_start = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (handle), "width"));
    self->drag_all = (state & GDK_ALT_MASK) != 0;
    self->drag_left = edge.x - self->drag_start;
    if (self->column_width <= 0)
    {
        /* Leave equal sharing: every column keeps the width it has now. */
        self->column_width = self->drag_start;
    }
    /* The strip holds still while dragging, so the edge stays under the
     * pointer; it slides into place when the drag ends. */
    self->dragging = TRUE;
}

static void
on_drag_update (GtkGestureDrag  *gesture,
                double           offset_x,
                double           offset_y,
                NautilusColumns *self)
{
    int view = gtk_widget_get_width (GTK_WIDGET (self));
    /* Where the edge goes: it keeps its distance to the pointer, so it
     * doesn't jump when the press was a little off the line. */
    double edge = CLAMP (self->drag_left + self->drag_start + offset_x, 0, view - HANDLE_WIDTH / 2);
    int w;

    if (!self->dragging || offset_x == 0)
    {
        return;
    }
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    /* Alt can also come in once the drag is going. */
    if (gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (gesture)) & GDK_ALT_MASK)
    {
        self->drag_all = TRUE;
    }

    if (self->drag_all)
    {
        /* Every column from the leftmost one up to this edge has the new
         * width, so the edge is (depth + 1) widths from the strip's start. */
        w = (int) ((edge + self->scroll) / (self->drag_depth + 1) + 0.5);
        self->column_width = MAX (w, MIN_COLUMN);
        g_array_set_size (self->depth_widths, 0);
    }
    else
    {
        w = MAX ((int) (edge - self->drag_left + 0.5), MIN_COLUMN);
        if (self->depth_widths->len <= (guint) self->drag_depth)
        {
            g_array_set_size (self->depth_widths, self->drag_depth + 1);
        }
        g_array_index (self->depth_widths, int, self->drag_depth) = w;
    }
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

static void
on_drag_end (GtkGestureDrag  *gesture,
             double           offset_x,
             double           offset_y,
             NautilusColumns *self)
{
    if (!self->dragging)
    {
        return;
    }
    self->dragging = FALSE;
    if (self->drag_all && offset_x != 0)
    {
        g_settings_set_int (nautilus_flier_settings (), "columns-width", self->column_width);
    }
    slide_from (self, self->scroll);
}

static void
on_edge_pressed (GtkGestureClick *gesture,
                 int              n_press,
                 double           x,
                 double           y,
                 NautilusColumns *self)
{
    GtkWidget *handle = handle_at (self, x, y);
    GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (gesture));
    guint depth;

    if (handle == NULL || n_press != 2)
    {
        return;
    }
    depth = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (handle), "depth"));
    if (state & GDK_ALT_MASK)
    {
        g_settings_reset (nautilus_flier_settings (), "columns-width");
    }
    else if (depth < self->depth_widths->len)
    {
        g_array_index (self->depth_widths, int, depth) = 0;
    }
    gtk_widget_queue_allocate (GTK_WIDGET (self));
    slide_from (self, self->scroll);
}

static void
on_columns_width_changed (NautilusColumns *self)
{
    self->column_width = g_settings_get_int (nautilus_flier_settings (), "columns-width");
    g_array_set_size (self->depth_widths, 0);
    gtk_widget_queue_allocate (GTK_WIDGET (self));
}

/* The density changed the icon size: resize the columns' rows in place.
 * Rebuilding them (as before) flickered and slid the strip so that only
 * the last column showed. */
static void
on_density_changed (NautilusColumns *self)
{
    resize_columns (self);
}

static void
nautilus_columns_init (NautilusColumns *self)
{
    GtkEventController *controller;

    gtk_widget_add_css_class (GTK_WIDGET (self), "miller-columns");
    /* The strip slides left past the edge; don't draw it there. */
    gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_HIDDEN);

    self->parents = g_ptr_array_new ();
    self->recent_lists = g_ptr_array_new_with_free_func (g_object_unref);

    controller = GTK_EVENT_CONTROLLER (gtk_gesture_click_new ());
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (controller), 0);
    gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_CAPTURE);
    g_signal_connect_swapped (controller, "pressed", G_CALLBACK (on_any_press), self);
    gtk_widget_add_controller (GTK_WIDGET (self), controller);

    self->child_column = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class (self->child_column, "miller-child");
    gtk_widget_set_visible (self->child_column, FALSE);
    gtk_widget_set_parent (self->child_column, GTK_WIDGET (self));

    self->content_title = gtk_label_new (NULL);
    gtk_label_set_xalign (GTK_LABEL (self->content_title), 0);
    gtk_label_set_ellipsize (GTK_LABEL (self->content_title), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_add_css_class (self->content_title, "heading");
    gtk_widget_add_css_class (self->content_title, "miller-column-title");
    gtk_widget_add_css_class (self->content_title, "miller-content-title");
    gtk_widget_set_child_visible (self->content_title, FALSE);
    gtk_widget_set_parent (self->content_title, GTK_WIDGET (self));

    self->scroll_animation = adw_timed_animation_new (GTK_WIDGET (self), 0, 0, 120,
                                                      adw_callback_animation_target_new ((AdwAnimationTargetFunc) on_slide,
                                                                                         self, NULL));
    adw_timed_animation_set_easing (ADW_TIMED_ANIMATION (self->scroll_animation), ADW_EASE_OUT_CUBIC);

    /* Edge handles, after every column so they are on top. */
    for (guint i = 0; i < MAX_HANDLES; i++)
    {
        GtkWidget *handle = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);

        gtk_widget_add_css_class (handle, "miller-handle");
        gtk_widget_set_cursor_from_name (handle, "col-resize");
        gtk_widget_set_child_visible (handle, FALSE);
        gtk_widget_set_parent (handle, GTK_WIDGET (self));
        self->handles[i] = handle;
    }
    controller = GTK_EVENT_CONTROLLER (gtk_gesture_drag_new ());
    gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_CAPTURE);
    g_signal_connect (controller, "drag-begin", G_CALLBACK (on_drag_begin), self);
    g_signal_connect (controller, "drag-update", G_CALLBACK (on_drag_update), self);
    g_signal_connect (controller, "drag-end", G_CALLBACK (on_drag_end), self);
    gtk_widget_add_controller (GTK_WIDGET (self), controller);
    controller = GTK_EVENT_CONTROLLER (gtk_gesture_click_new ());
    gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_CAPTURE);
    g_signal_connect (controller, "pressed", G_CALLBACK (on_edge_pressed), self);
    gtk_widget_add_controller (GTK_WIDGET (self), controller);
    self->depth_widths = g_array_new (FALSE, TRUE, sizeof (int));
    self->column_width = g_settings_get_int (nautilus_flier_settings (), "columns-width");
    g_signal_connect_object (nautilus_flier_settings (), "changed::columns-width",
                             G_CALLBACK (on_columns_width_changed), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (nautilus_flier_settings (), "changed::columns-group-by",
                             G_CALLBACK (on_columns_group_by_changed), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (nautilus_labels_get (), "density-icons-changed",
                             G_CALLBACK (on_density_changed), self, G_CONNECT_SWAPPED);

    controller = gtk_event_controller_key_new ();
    gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_CAPTURE);
    g_signal_connect (controller, "key-pressed", G_CALLBACK (on_key_pressed), self);
    gtk_widget_add_controller (GTK_WIDGET (self), controller);

    controller = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_CAPTURE);
    g_signal_connect (controller, "scroll", G_CALLBACK (on_wheel), self);
    g_signal_connect_swapped (controller, "scroll-end", G_CALLBACK (on_wheel_end), self);
    gtk_widget_add_controller (GTK_WIDGET (self), controller);

    self->enabled = g_settings_get_boolean (nautilus_flier_settings (), "columns-view");
    self->tree = !self->enabled && g_settings_get_boolean (nautilus_flier_settings (), "tree-view");
    self->graph = !self->enabled && !self->tree && nautilus_graph_enabled () &&
                  g_settings_get_boolean (nautilus_flier_settings (), "graph-view");
    self->compact = g_settings_get_boolean (nautilus_flier_settings (), "compact-view");
    self->mode = self->graph ? NAUTILUS_COLUMNS_MODE_GRAPH : self->enabled ? NAUTILUS_COLUMNS_MODE_COLUMNS :
                 self->tree ? NAUTILUS_COLUMNS_MODE_TREE : NAUTILUS_COLUMNS_MODE_LIST;
}

static void
nautilus_columns_get_property (GObject    *object,
                               guint       prop_id,
                               GValue     *value,
                               GParamSpec *pspec)
{
    switch (prop_id)
    {
        case PROP_MODE:
        {
            g_value_set_uint (value, NAUTILUS_COLUMNS (object)->mode);
        }
        break;

        case PROP_FLAT:
        {
            g_value_set_boolean (value, NAUTILUS_COLUMNS (object)->flat);
        }
        break;

        default:
        {
            G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
        }
    }
}

static void
nautilus_columns_dispose (GObject *object)
{
    NautilusColumns *self = NAUTILUS_COLUMNS (object);
    GtkWidget *child;

    g_clear_handle_id (&self->update_id, g_source_remove);
    remove_cover (self);
    g_clear_weak_pointer (&self->slot);
    g_clear_weak_pointer (&self->watched_base);
    g_clear_object (&self->shown_location);
    g_clear_object (&self->child_shown);
    g_clear_object (&self->child_item);
    g_clear_object (&self->root);
    g_clear_object (&self->laid_root);
    g_clear_object (&self->previous_location);
    g_clear_object (&self->expected_child);
    if (self->content != NULL)
    {
        g_signal_handlers_disconnect_by_data (self->content, self);
    }
    g_clear_object (&self->scroll_animation);
    g_clear_pointer (&self->parents, g_ptr_array_unref);
    g_clear_pointer (&self->depth_widths, g_array_unref);
    self->content = NULL;
    while ((child = gtk_widget_get_first_child (GTK_WIDGET (object))) != NULL)
    {
        gtk_widget_unparent (child);
    }
    g_clear_pointer (&self->recent_lists, g_ptr_array_unref);

    G_OBJECT_CLASS (nautilus_columns_parent_class)->dispose (object);
}

static void
nautilus_columns_class_init (NautilusColumnsClass *klass)
{
    G_OBJECT_CLASS (klass)->dispose = nautilus_columns_dispose;
    G_OBJECT_CLASS (klass)->get_property = nautilus_columns_get_property;

    properties[PROP_MODE] = g_param_spec_uint ("mode", NULL, NULL,
                                               NAUTILUS_COLUMNS_MODE_LIST, NAUTILUS_COLUMNS_MODE_COMPACT,
                                               NAUTILUS_COLUMNS_MODE_LIST,
                                               G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
    properties[PROP_FLAT] = g_param_spec_boolean ("flat", NULL, NULL, FALSE,
                                                  G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
    g_object_class_install_properties (G_OBJECT_CLASS (klass), N_PROPS, properties);
    GTK_WIDGET_CLASS (klass)->measure = nautilus_columns_measure;
    GTK_WIDGET_CLASS (klass)->size_allocate = nautilus_columns_size_allocate;
    gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "nautilus-columns");
}

GtkWidget *
nautilus_columns_new (NautilusWindowSlot *slot)
{
    NautilusColumns *self = g_object_new (NAUTILUS_TYPE_COLUMNS, NULL);

    g_set_weak_pointer (&self->slot, slot);
    g_signal_connect_object (slot, "notify::location", G_CALLBACK (on_location_for_root), self,
                             G_CONNECT_SWAPPED);
    g_signal_connect_object (slot, "notify::location", G_CALLBACK (update_now), self,
                             G_CONNECT_SWAPPED);
    g_signal_connect_object (slot, "notify::location", G_CALLBACK (update_flat), self,
                             G_CONNECT_SWAPPED);
    g_signal_connect_object (slot, "notify::search-visible", G_CALLBACK (update_flat), self,
                             G_CONNECT_SWAPPED);
    g_signal_connect_object (slot, "notify::selection", G_CALLBACK (schedule_update), self,
                             G_CONNECT_SWAPPED);
    /* Switching between list and grid. */
    g_signal_connect_object (slot, "notify::icon-name", G_CALLBACK (on_view_changed), self,
                             G_CONNECT_SWAPPED);

    return GTK_WIDGET (self);
}
