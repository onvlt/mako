/*
 * nautilus-quick-look.c: the built-in Quick Look, a card over the window
 *
 * Space shows the selection: one picture to zoom into, a video or song to
 * play, a text file with line numbers, or a big thumbnail and the details
 * of anything else. Several selected items are laid out on a canvas to
 * zoom around, rate and tag. Everything works from the left hand:
 *
 *   Space, Esc        close (Esc first goes back from an item to the canvas)
 *   1-5, `            rate the item under the pointer (or all), clear
 *   W, S / + -, Q     zoom in, out, fit   (also scroll and pinch)
 *   A, D / arrows     previous, next item
 *   K  J L  E F  M    play/pause, back/ahead 5 s, next/previous frame, mute
 *   N, T              names, ratings and tags on the canvas
 *   C                 write a comment on the item (Enter saves, Esc leaves)
 *   Enter, Ctrl+O     open
 *   Tab               fullscreen
 *
 * It lives in the window rather than in a window of its own, so it opens
 * and closes as fast as we like, not at the speed of the shell's animation.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "nautilus-quick-look"

#include "nautilus-quick-look.h"

#include <adwaita.h>
#include <glib/gi18n.h>

#include "nautilus-convert.h"
#include "nautilus-file.h"
#include "nautilus-files-view.h"
#include "nautilus-image.h"
#include "nautilus-labels.h"
#include "nautilus-labels-ui.h"
#include "nautilus-mime-actions.h"
#include "nautilus-epub-preview.h"
#include "nautilus-pdf-preview.h"
#include "nautilus-preview-formats.h"
#include "nautilus-ql-canvas.h"
#include "nautilus-text-preview.h"
#include "nautilus-view-info.h"

/* Text files are shown up to this much. */
#define TEXT_LIMIT (512 * 1024)
#define FRAME_USEC (G_USEC_PER_SEC / 30)

#define NAUTILUS_TYPE_QUICK_LOOK (nautilus_quick_look_get_type ())
G_DECLARE_FINAL_TYPE (NautilusQuickLook, nautilus_quick_look, NAUTILUS, QUICK_LOOK, AdwBin)

struct _NautilusQuickLook
{
    AdwBin parent_instance;

    GtkWidget *card;
    AdwAnimation *fade;
    gboolean shown;            /* open, or opening */
    gboolean made_fullscreen;  /* the window, by Tab */

    NautilusFilesView *view;   /* weak */
    GList *files;              /* the selection shown */
    NautilusFile *alone;       /* one of several, looked at alone */

    AdwWindowTitle *title;
    GtkWidget *rating_box;
    GtkWidget *stars[5];
    GtkWidget *canvas_buttons;
    GtkWidget *pdf_buttons;
    GtkWidget *rotate_buttons;
    GtkWidget *open_button;
    GtkStack *stack;

    NautilusQlCanvas *canvas;

    GtkWidget *media_picture;
    GtkWidget *media_cover;
    GtkMediaControls *media_controls;
    GtkMediaStream *media;

    NautilusTextPreview *text;
    NautilusPdfPreview *pdf;
    NautilusEpubPreview *epub;

    GtkWidget *info_image;
    GtkLabel *info_name;
    GtkLabel *info_details;
    GtkWidget *keys_bar;       /* the key hints, at the bottom */
    AdwWrapBox *keys_box;
    const struct _Hint *hints; /* the ones shown in keys_box */
    time_t shown_mtime;        /* of the file shown alone, to reload it when it changes */

    GtkWidget *comment_row;
    GtkTextView *comment;
    NautilusFile *comment_file;
    gboolean comment_dirty;
    gboolean comment_loading;
};

G_DEFINE_TYPE (NautilusQuickLook, nautilus_quick_look, ADW_TYPE_BIN)

/* Twice as fast as the shell's dialog animation. */
#define FADE_IN_MS 80
#define FADE_OUT_MS 60

static void ql_hide (NautilusQuickLook *self);
static gboolean ql_is_fullscreen (NautilusQuickLook *self);
static void ql_set_fullscreen (NautilusQuickLook *self,
                               gboolean           fullscreen);

static NautilusQuickLook *quick_look = NULL;
/* Ctrl+Space: Quick Look in a window of its own, as big as the screen
 * allows rather than the file manager window. */
static GtkWidget *ql_window = NULL;

static void show_current (NautilusQuickLook *self);

/* The one item shown alone, if any. */
static NautilusFile *
shown_file (NautilusQuickLook *self)
{
    if (self->alone != NULL)
    {
        return self->alone;
    }

    return self->files != NULL && self->files->next == NULL ? self->files->data : NULL;
}

/* ---------------------------------------------------------- Details */

static char *
file_details (NautilusFile *file,
              int           width,
              int           height)
{
    g_autoptr (GPtrArray) parts = g_ptr_array_new_with_free_func (g_free);
    g_autofree char *type = nautilus_file_get_string_attribute (file, "type");
    g_autofree char *size = nautilus_file_get_string_attribute (file, "size");
    g_autofree char *date = nautilus_file_get_string_attribute (file, "date_modified");

    if (type != NULL && *type != '\0')
    {
        g_ptr_array_add (parts, g_steal_pointer (&type));
    }
    if (size != NULL && *size != '\0' && g_strcmp0 (size, "—") != 0)
    {
        g_ptr_array_add (parts, g_steal_pointer (&size));
    }
    if (width > 0 && height > 0)
    {
        g_ptr_array_add (parts, g_strdup_printf ("%d × %d", width, height));
    }
    if (date != NULL && *date != '\0' && g_strcmp0 (date, "—") != 0)
    {
        g_ptr_array_add (parts, g_steal_pointer (&date));
    }
    g_ptr_array_add (parts, NULL);

    return g_strjoinv ("  ·  ", (char **) parts->pdata);
}

static char *
selection_details (GList *files)
{
    guint folders = 0, others = 0;
    goffset total = 0;
    g_autofree char *counts = NULL;

    for (GList *l = files; l != NULL; l = l->next)
    {
        if (nautilus_file_is_directory (l->data))
        {
            folders++;
        }
        else
        {
            others++;
            total += nautilus_file_get_size (l->data);
        }
    }

    if (folders > 0 && others > 0)
    {
        g_autofree char *f = g_strdup_printf (ngettext ("%u folder", "%u folders", folders), folders);
        g_autofree char *o = g_strdup_printf (ngettext ("%u file", "%u files", others), others);

        counts = g_strdup_printf ("%s, %s", f, o);
    }
    else if (folders > 0)
    {
        counts = g_strdup_printf (ngettext ("%u folder", "%u folders", folders), folders);
    }
    else
    {
        counts = g_strdup_printf (ngettext ("%u file", "%u files", others), others);
    }

    if (total > 0)
    {
        g_autofree char *size = g_format_size (total);

        return g_strdup_printf ("%s  ·  %s", counts, size);
    }

    return g_steal_pointer (&counts);
}

static void
update_title (NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);

    if (file != NULL)
    {
        int w = 0, h = 0;
        g_autofree char *details = NULL;

        nautilus_ql_canvas_get_picture_size (self->canvas, &w, &h);
        details = file_details (file, w, h);
        adw_window_title_set_title (self->title, nautilus_file_get_display_name (file));
        adw_window_title_set_subtitle (self->title, details);
    }
    else
    {
        guint n = g_list_length (self->files);
        g_autofree char *title = g_strdup_printf (ngettext ("%u Item", "%u Items", n), n);
        g_autofree char *details = selection_details (self->files);

        adw_window_title_set_title (self->title, title);
        adw_window_title_set_subtitle (self->title, details);
    }
}

static void
update_rating (NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);
    gboolean ratings = g_settings_get_boolean (nautilus_flier_settings (), "ratings");
    guint rating = file != NULL ? nautilus_file_get_rating (file) : 0;

    gtk_widget_set_visible (self->rating_box, ratings && file != NULL &&
                            nautilus_file_can_write (file));
    gtk_widget_set_visible (self->canvas_buttons, file == NULL);

    for (guint i = 0; i < 5; i++)
    {
        gtk_button_set_icon_name (GTK_BUTTON (self->stars[i]),
                                  i < rating ? "starred-symbolic" : "non-starred-symbolic");
        if (i < rating)
        {
            gtk_widget_add_css_class (self->stars[i], "rated");
        }
        else
        {
            gtk_widget_remove_css_class (self->stars[i], "rated");
        }
    }
}

/* ------------------------------------------------------------ Comment */

static void
save_comment (NautilusQuickLook *self)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer (self->comment);
    GtkTextIter start, end;
    g_autofree char *text = NULL;

    if (!self->comment_dirty || self->comment_file == NULL)
    {
        return;
    }
    self->comment_dirty = FALSE;
    gtk_text_buffer_get_bounds (buffer, &start, &end);
    text = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
    nautilus_labels_set_comment (self->comment_file, text);
}

static gboolean
can_comment (NautilusFile *file)
{
    g_autoptr (GFile) location = NULL;

    if (file == NULL || !g_settings_get_boolean (nautilus_flier_settings (), "comments"))
    {
        return FALSE;
    }
    location = nautilus_file_get_location (file);
    return g_file_is_native (location) && nautilus_file_can_write (file);
}

/* The comment line shows under the item shown alone when it has one, or
 * while one is being written. */
static void
update_comment (NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);
    gboolean editing = gtk_widget_has_focus (GTK_WIDGET (self->comment));
    const char *comment;

    if (!can_comment (file))
    {
        file = NULL;
    }
    if (file != self->comment_file)
    {
        save_comment (self);
        g_set_object (&self->comment_file, file);
        editing = FALSE;
    }
    comment = file != NULL ? nautilus_file_get_comment (file) : NULL;

    if (!editing && !self->comment_dirty)
    {
        self->comment_loading = TRUE;
        gtk_text_buffer_set_text (gtk_text_view_get_buffer (self->comment), comment != NULL ? comment : "", -1);
        self->comment_loading = FALSE;
    }
    gtk_widget_set_visible (self->comment_row, file != NULL && (comment != NULL || editing));
}

static void
on_comment_changed (NautilusQuickLook *self)
{
    if (!self->comment_loading)
    {
        self->comment_dirty = TRUE;
    }
}

static void
start_comment (NautilusQuickLook *self)
{
    if (self->comment_file == NULL)
    {
        return;
    }
    gtk_widget_set_visible (self->comment_row, TRUE);
    gtk_widget_grab_focus (GTK_WIDGET (self->comment));
}

static void
end_comment (NautilusQuickLook *self,
             gboolean           keep)
{
    if (keep)
    {
        save_comment (self);
    }
    else
    {
        self->comment_dirty = FALSE;
    }
    gtk_widget_grab_focus (GTK_WIDGET (self));
    update_comment (self);
}

/* ------------------------------------------------------------- Rating */

static void
rate (NautilusQuickLook *self,
      guint              stars)
{
    NautilusFile *target = shown_file (self);

    if (!g_settings_get_boolean (nautilus_flier_settings (), "ratings"))
    {
        return;
    }

    if (target == NULL)
    {
        target = nautilus_ql_canvas_get_hovered (self->canvas);
    }

    if (target != NULL)
    {
        nautilus_labels_set_rating (&(GList){ .data = target }, stars);
    }
    else
    {
        /* Nothing under the pointer: the whole selection. */
        nautilus_labels_set_rating (self->files, stars);
    }
}

static void
on_star_clicked (GtkButton         *button,
                 NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);
    guint stars = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "stars"));

    if (file != NULL)
    {
        rate (self, stars == nautilus_file_get_rating (file) ? 0 : stars);
    }
}

/* -------------------------------------------------------------- Media */

static void
stop_media (NautilusQuickLook *self)
{
    if (self->media != NULL)
    {
        gtk_media_stream_pause (self->media);
        gtk_media_controls_set_media_stream (self->media_controls, NULL);
        gtk_picture_set_paintable (GTK_PICTURE (self->media_picture), NULL);
        g_clear_object (&self->media);
    }
}

static void
show_media (NautilusQuickLook *self,
            NautilusFile      *file,
            gboolean           audio)
{
    g_autoptr (GFile) location = nautilus_file_get_location (file);
    gboolean muted = self->media != NULL && gtk_media_stream_get_muted (self->media);

    stop_media (self);

    self->media = gtk_media_file_new_for_file (location);
    gtk_media_stream_set_muted (self->media, muted);
    gtk_media_controls_set_media_stream (self->media_controls, self->media);
    gtk_picture_set_paintable (GTK_PICTURE (self->media_picture), GDK_PAINTABLE (self->media));
    gtk_widget_set_visible (self->media_picture, !audio);
    gtk_widget_set_visible (self->media_cover, audio);

    if (audio)
    {
        /* Album art, if there's a thumbnail for it. */
        g_autoptr (GdkPaintable) icon = nautilus_file_get_icon_paintable (file, 256,
                                                                          gtk_widget_get_scale_factor (GTK_WIDGET (self)),
                                                                          NAUTILUS_FILE_ICON_FLAGS_NONE);

        nautilus_image_set_fallback (NAUTILUS_IMAGE (self->media_cover), icon);
        nautilus_image_set_source (NAUTILUS_IMAGE (self->media_cover), location);
    }

    gtk_media_stream_play (self->media);
    gtk_stack_set_visible_child_name (self->stack, "media");
}

static void
seek_by (NautilusQuickLook *self,
         gint64             usec)
{
    gint64 to;

    if (self->media == NULL || !gtk_media_stream_is_seekable (self->media))
    {
        return;
    }

    to = CLAMP (gtk_media_stream_get_timestamp (self->media) + usec, 0,
                MAX (gtk_media_stream_get_duration (self->media), 0));
    gtk_media_stream_seek (self->media, to);
}

static void
step_frame (NautilusQuickLook *self,
            int                frames)
{
    if (self->media != NULL)
    {
        gtk_media_stream_pause (self->media);
        seek_by (self, frames * FRAME_USEC);
    }
}

/* --------------------------------------------------------------- Info */

static void
show_info (NautilusQuickLook *self,
           NautilusFile      *file)
{
    g_autoptr (GFile) location = nautilus_file_get_location (file);
    g_autoptr (GdkPaintable) icon = nautilus_file_get_icon_paintable (file, 256,
                                                                      gtk_widget_get_scale_factor (GTK_WIDGET (self)),
                                                                      NAUTILUS_FILE_ICON_FLAGS_NONE);
    g_autofree char *details = file_details (file, 0, 0);

    /* Documents, fonts and the like have thumbnails worth seeing big. */
    nautilus_image_set_fallback (NAUTILUS_IMAGE (self->info_image), icon);
    nautilus_image_set_source (NAUTILUS_IMAGE (self->info_image),
                               nautilus_file_is_regular_file (file) ? location : NULL);
    gtk_label_set_text (self->info_name, nautilus_file_get_display_name (file));
    gtk_label_set_text (self->info_details, details);
    gtk_stack_set_visible_child_name (self->stack, "info");
}

/* ------------------------------------------------------------ Showing */

/* The keys that work for what's shown, in a bar at the bottom of the card:
 * each key in a chip, then what it does. Several chips for one thing are
 * separated by spaces in @keys. */
typedef struct _Hint
{
    const char *keys;
    const char *what;
} Hint;

static const Hint media_hints[] =
{
    { "K", N_("play") }, { "J/L", N_("−5/+5 s") }, { "Shift+A/D ,/.", N_("frame") }, { "M", N_("mute") },
    { "A/D", N_("previous/next") }, { "Tab", N_("full screen") }, { "Space", N_("close") }, { "H", N_("hide keys") },
    { NULL, NULL }
};
static const Hint selection_hints[] =
{
    { "W/S", N_("zoom") }, { "Q", N_("fit") }, { "Z", N_("actual size") }, { "←↑↓→", N_("move") },
    { "N", N_("names") }, { "T", N_("marks") }, { "Enter", N_("open") }, { "Tab", N_("full screen") },
    { "Space", N_("close") }, { "H", N_("hide keys") }, { NULL, NULL }
};
static const Hint reading_hints[] =
{
    { "↑/↓", N_("scroll") }, { "PgUp/PgDn", N_("pages") }, { ",/.", N_("sections") }, { "R", N_("cover") },
    { "A/D", N_("previous/next") }, { "1–5", N_("rate") }, { "C", N_("comment") }, { "Enter", N_("open") },
    { "Space", N_("close") }, { "H", N_("hide keys") }, { NULL, NULL }
};
static const Hint epub_hints[] =
{
    { "R", N_("read") }, { "A/D", N_("previous/next") }, { "1–5", N_("rate") }, { "C", N_("comment") },
    { "Enter", N_("open") }, { "Tab", N_("full screen") }, { "Space", N_("close") }, { "H", N_("hide keys") },
    { NULL, NULL }
};
static const Hint pdf_hints[] =
{
    { "←/→ ↑/↓", N_("pages") }, { "P", N_("two pages") }, { "W/S Ctrl+scroll", N_("zoom") }, { "Q", N_("whole page") },
    { "Z", N_("actual size") }, { "A/D", N_("previous/next") }, { "1–5", N_("rate") }, { "C", N_("comment") },
    { "Enter", N_("open") }, { "Space", N_("close") }, { "H", N_("hide keys") }, { NULL, NULL }
};
static const Hint picture_hints[] =
{
    { "W/S", N_("zoom") }, { "Q", N_("fit") }, { "Z", N_("actual size") }, { "A/D", N_("previous/next") },
    { "1–5", N_("rate") }, { "C", N_("comment") }, { "Enter", N_("open") }, { "Tab", N_("full screen") },
    { "Space", N_("close") }, { "H", N_("hide keys") }, { NULL, NULL }
};
static const Hint other_hints[] =
{
    { "A/D", N_("previous/next") }, { "1–5", N_("rate") }, { "C", N_("comment") }, { "Enter Ctrl+O", N_("open") },
    { "Tab", N_("full screen") }, { "Space", N_("close") }, { "H", N_("hide keys") }, { NULL, NULL }
};

static void
set_hints (NautilusQuickLook *self,
           const Hint        *hints)
{
    if (self->hints == hints)
    {
        return;
    }
    self->hints = hints;
    adw_wrap_box_remove_all (self->keys_box);

    for (const Hint *h = hints; h->keys != NULL; h++)
    {
        GtkWidget *item = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
        g_auto (GStrv) keys = g_strsplit (h->keys, " ", -1);
        GtkWidget *what = gtk_label_new (_(h->what));

        for (guint i = 0; keys[i] != NULL; i++)
        {
            GtkWidget *chip = gtk_label_new (keys[i]);

            gtk_widget_add_css_class (chip, "quick-look-key");
            gtk_box_append (GTK_BOX (item), chip);
        }
        gtk_box_append (GTK_BOX (item), what);
        adw_wrap_box_append (self->keys_box, item);
    }
}

static void
update_keys_hint (NautilusQuickLook *self)
{
    const char *page = gtk_stack_get_visible_child_name (self->stack);
    const Hint *hints;

    gtk_widget_set_visible (self->pdf_buttons, g_strcmp0 (page, "pdf") == 0);

    if (g_strcmp0 (page, "media") == 0)
    {
        hints = media_hints;
    }
    else if (shown_file (self) == NULL)
    {
        hints = selection_hints;
    }
    else if (g_strcmp0 (page, "epub") == 0 && nautilus_epub_preview_is_reading (self->epub))
    {
        hints = reading_hints;
    }
    else if (g_strcmp0 (page, "epub") == 0)
    {
        hints = epub_hints;
    }
    else if (g_strcmp0 (page, "pdf") == 0)
    {
        hints = pdf_hints;
    }
    else if (g_strcmp0 (page, "canvas") == 0)
    {
        hints = picture_hints;
    }
    else
    {
        hints = other_hints;
    }
    set_hints (self, hints);
}

/* Rotate Left / Right, for a picture or video shown alone, when the
 * right-click Rotate offers it (the tool is installed and not turned off). */
static gboolean
can_rotate (NautilusFile *file)
{
    g_autoptr (GMenu) menu = g_menu_new ();

    return file != NULL &&
           nautilus_convert_fill_menu (menu, &(GList){ .data = file }, NAUTILUS_CONVERT_MENU_ROTATE);
}

static void show_current (NautilusQuickLook *self);
static void watch_files (NautilusQuickLook *self,
                         gboolean           watch);

/* Swaps the file shown for the one now at its place. */
static void
replace_shown (NautilusQuickLook *self,
               NautilusFile      *old,
               NautilusFile      *fresh)
{
    if (old == fresh)
    {
        return;
    }
    watch_files (self, FALSE);
    for (GList *l = self->files; l != NULL; l = l->next)
    {
        if (l->data == old)
        {
            nautilus_file_unref (l->data);
            l->data = nautilus_file_ref (fresh);
        }
    }
    if (self->alone == old)
    {
        g_set_object (&self->alone, fresh);
    }
    watch_files (self, TRUE);
}

static void
on_rotated_ready (NautilusFile *fresh,
                  gpointer      user_data)
{
    GWeakRef *ref = user_data;
    g_autoptr (NautilusQuickLook) self = g_weak_ref_get (ref);
    NautilusFile *file;

    g_weak_ref_clear (ref);
    g_free (ref);
    file = self != NULL ? shown_file (self) : NULL;
    if (file == NULL)
    {
        return;
    }
    {
        g_autoptr (GFile) shown = nautilus_file_get_location (file);
        g_autoptr (GFile) location = nautilus_file_get_location (fresh);

        if (!g_file_equal (shown, location))
        {
            return; /* moved on to another file meanwhile */
        }
    }
    replace_shown (self, file, fresh);
    show_current (self);
}

/* The rotated file was written next to the original and moved over it, so
 * the NautilusFile shown may be the old, now gone one, and its "changed"
 * may not come at all: read the file at that place again and show it. */
static void
on_rotated (GtkWidget *parent)
{
    NautilusQuickLook *self = NAUTILUS_QUICK_LOOK (parent);
    NautilusFile *file = shown_file (self);
    g_autoptr (GFile) location = NULL;
    g_autoptr (NautilusFile) fresh = NULL;
    GWeakRef *ref;

    if (file == NULL)
    {
        return;
    }
    location = nautilus_file_get_location (file);
    fresh = nautilus_file_get (location);
    nautilus_file_invalidate_attributes (fresh, NAUTILUS_FILE_ATTRIBUTE_INFO);
    ref = g_new0 (GWeakRef, 1);
    g_weak_ref_init (ref, self);
    nautilus_file_call_when_ready (fresh, NAUTILUS_FILE_ATTRIBUTE_INFO, on_rotated_ready, ref);
}

static void
on_rotate_clicked (GtkButton         *button,
                   NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);

    if (file != NULL)
    {
        nautilus_convert_run_full (&(GList){ .data = file },
                                   g_object_get_data (G_OBJECT (button), "target"),
                                   GTK_WIDGET (self), on_rotated);
    }
}

static void
show_current (NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);

    nautilus_text_preview_set_file (self->text, NULL);
    nautilus_pdf_preview_set_file (self->pdf, NULL);
    nautilus_epub_preview_set_file (self->epub, NULL);

    if (file == NULL)
    {
        stop_media (self);
        nautilus_ql_canvas_set_files (self->canvas, self->files);
        gtk_stack_set_visible_child_name (self->stack, "canvas");
    }
    else
    {
        const char *mime = nautilus_file_get_mime_type (file);
        const char *name = nautilus_file_get_name (file);
        gboolean regular = nautilus_file_is_regular_file (file);

        if (nautilus_ql_canvas_shows (file))
        {
            stop_media (self);
            nautilus_ql_canvas_set_files (self->canvas, &(GList){ .data = file });
            gtk_stack_set_visible_child_name (self->stack, "canvas");
        }
        else if (regular && (g_str_has_prefix (mime, "video/") || g_str_has_prefix (mime, "audio/")))
        {
            show_media (self, file, g_str_has_prefix (mime, "audio/"));
        }
        else if (regular && nautilus_epub_preview_handles (mime))
        {
            stop_media (self);
            nautilus_epub_preview_set_file (self->epub, file);
            gtk_stack_set_visible_child_name (self->stack, "epub");
        }
        else if (regular && nautilus_pdf_preview_handles (mime))
        {
            stop_media (self);
            nautilus_pdf_preview_set_file (self->pdf, file);
            gtk_stack_set_visible_child_name (self->stack, "pdf");
        }
        else if (regular && (nautilus_text_preview_handles (mime) ||
                             nautilus_preview_formats_is_plist (mime, name)))
        {
            stop_media (self);
            nautilus_text_preview_set_file (self->text, file);
            gtk_stack_set_visible_child_name (self->stack, "text");
        }
        else
        {
            stop_media (self);
            show_info (self, file);
        }
    }

    update_title (self);
    update_rating (self);
    update_comment (self);
    update_keys_hint (self);
    gtk_widget_set_visible (self->rotate_buttons, can_rotate (file));
    self->shown_mtime = file != NULL ? nautilus_file_get_mtime (file) : 0;
}

static void
on_item_activated (NautilusQlCanvas  *canvas,
                   NautilusFile      *file,
                   NautilusQuickLook *self)
{
    g_set_object (&self->alone, file);
    show_current (self);
}

static void
on_file_changed (NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);

    /* Its contents changed (turned by Rotate, say): show it again. */
    if (file != NULL && self->shown_mtime != 0 && !nautilus_file_is_gone (file) &&
        nautilus_file_get_mtime (file) != self->shown_mtime)
    {
        show_current (self);
        return;
    }
    update_rating (self);
    update_comment (self);
    update_title (self);
}

static void
watch_files (NautilusQuickLook *self,
             gboolean           watch)
{
    for (GList *l = self->files; l != NULL; l = l->next)
    {
        if (watch)
        {
            g_signal_connect_object (l->data, "changed", G_CALLBACK (on_file_changed), self,
                                     G_CONNECT_SWAPPED);
        }
        else
        {
            g_signal_handlers_disconnect_by_func (l->data, on_file_changed, self);
        }
    }
}

static void
set_files (NautilusQuickLook *self,
           GList             *files)
{
    watch_files (self, FALSE);
    g_clear_object (&self->alone);
    g_clear_list (&self->files, g_object_unref);
    self->files = nautilus_file_list_copy (files);
    watch_files (self, TRUE);
    show_current (self);
}

/* ---------------------------------------------------------- Actions */

static void
open_shown (NautilusQuickLook *self)
{
    NautilusFile *file = shown_file (self);

    if (self->view == NULL)
    {
        return;
    }

    /* On the canvas: the highlighted item, else the whole selection. */
    if (file == NULL)
    {
        file = nautilus_ql_canvas_get_hovered (self->canvas);
    }

    if (file != NULL)
    {
        nautilus_files_view_activate_file (self->view, file, 0);
    }
    else
    {
        nautilus_files_view_activate_selection (self->view, FALSE);
    }
    ql_hide (self);
}

static void
move_selection (NautilusQuickLook *self,
                GtkDirectionType   direction)
{
    if (self->view != NULL && self->alone == NULL && shown_file (self) != NULL)
    {
        nautilus_files_view_preview_selection_event (self->view, direction);
        /* Moving the cursor focuses the item in the files; the keys stay
         * here while shown. */
        if (self->shown)
        {
            gtk_widget_grab_focus (GTK_WIDGET (self));
        }
    }
}

/* The arrows on the canvas of several files: from item to item while it
 * shows them all (in two dimensions when opened from the grid view), around
 * it when zoomed in. */
static void
move_on_canvas (NautilusQuickLook *self,
                GtkDirectionType   direction,
                double             dx,
                double             dy)
{
    if (!nautilus_ql_canvas_get_at_fit (self->canvas))
    {
        nautilus_ql_canvas_pan (self->canvas, dx, dy);
        return;
    }

    gboolean spatial = self->view == NULL ||
                       nautilus_files_view_get_view_id (self->view) == NAUTILUS_VIEW_GRID_ID;

    nautilus_ql_canvas_move_hovered (self->canvas, direction, spatial);
}

static void
toggle_setting (const char *key)
{
    GSettings *settings = nautilus_flier_settings ();

    g_settings_set_boolean (settings, key, !g_settings_get_boolean (settings, key));
}

static gboolean
on_key_pressed (GtkEventControllerKey *controller,
                guint                  keyval,
                guint                  keycode,
                GdkModifierType        state,
                NautilusQuickLook     *self)
{
    GdkModifierType mods = state & gtk_accelerator_get_default_mod_mask ();
    gboolean on_text = g_strcmp0 (gtk_stack_get_visible_child_name (self->stack), "text") == 0;
    gboolean on_pdf = g_strcmp0 (gtk_stack_get_visible_child_name (self->stack), "pdf") == 0;
    gboolean on_epub = g_strcmp0 (gtk_stack_get_visible_child_name (self->stack), "epub") == 0;
    gboolean reading = on_epub && nautilus_epub_preview_is_reading (self->epub);
    guint key = gdk_keyval_to_lower (keyval);

    /* Writing a comment: the keys are the text's. */
    if (gtk_widget_has_focus (GTK_WIDGET (self->comment)))
    {
        if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) && (mods & GDK_SHIFT_MASK) == 0)
        {
            end_comment (self, TRUE);
            return GDK_EVENT_STOP;
        }
        if (keyval == GDK_KEY_Escape)
        {
            end_comment (self, FALSE);
            return GDK_EVENT_STOP;
        }
        return GDK_EVENT_PROPAGATE;
    }

    if (mods == 0 && key == GDK_KEY_h)
    {
        toggle_setting ("quick-look-keys");
        return GDK_EVENT_STOP;
    }

    if (mods == 0 && key == GDK_KEY_c && self->comment_file != NULL)
    {
        start_comment (self);
        return GDK_EVENT_STOP;
    }

    if (mods == GDK_CONTROL_MASK && key == GDK_KEY_o)
    {
        open_shown (self);
        return GDK_EVENT_STOP;
    }
    if (mods == GDK_CONTROL_MASK && key == GDK_KEY_space)
    {
        ql_hide (self);
        return GDK_EVENT_STOP;
    }

    if ((mods & ~GDK_SHIFT_MASK) != 0)
    {
        return GDK_EVENT_PROPAGATE;
    }

    /* Frame by frame: Shift+A/D (or Shift+arrows), comma and period. */
    if (self->media != NULL)
    {
        int frames = 0;

        if (mods == GDK_SHIFT_MASK && (key == GDK_KEY_a || key == GDK_KEY_Left))
        {
            frames = -1;
        }
        else if (mods == GDK_SHIFT_MASK && (key == GDK_KEY_d || key == GDK_KEY_Right))
        {
            frames = 1;
        }
        else if (keyval == GDK_KEY_comma || keyval == GDK_KEY_less)
        {
            frames = -1;
        }
        else if (keyval == GDK_KEY_period || keyval == GDK_KEY_greater)
        {
            frames = 1;
        }
        if (frames != 0)
        {
            step_frame (self, frames);
            return GDK_EVENT_STOP;
        }
    }

    /* An e-book: R between the cover and the text, which scrolls. */
    if (on_epub && mods == 0 && key == GDK_KEY_r)
    {
        nautilus_epub_preview_toggle_read (self->epub);
        update_keys_hint (self);
        return GDK_EVENT_STOP;
    }
    if (reading && mods == 0)
    {
        switch (keyval)
        {
            case GDK_KEY_Up: nautilus_epub_preview_scroll (self->epub, -60); return GDK_EVENT_STOP;
            case GDK_KEY_Down: nautilus_epub_preview_scroll (self->epub, 60); return GDK_EVENT_STOP;
            case GDK_KEY_Page_Up: nautilus_epub_preview_page (self->epub, -1); return GDK_EVENT_STOP;
            case GDK_KEY_Page_Down: nautilus_epub_preview_page (self->epub, 1); return GDK_EVENT_STOP;
            case GDK_KEY_Home: nautilus_epub_preview_scroll (self->epub, -G_MAXINT / 2); return GDK_EVENT_STOP;
            case GDK_KEY_End: nautilus_epub_preview_scroll (self->epub, G_MAXINT / 2); return GDK_EVENT_STOP;
            case GDK_KEY_comma: nautilus_epub_preview_chapter (self->epub, -1); return GDK_EVENT_STOP;
            case GDK_KEY_period: nautilus_epub_preview_chapter (self->epub, 1); return GDK_EVENT_STOP;
            default: break;
        }
    }

    /* Scrolling through a document; left and right only when it's wider
     * than the view, otherwise they go to the previous or next item. */
    /* A document: the arrows turn pages while a whole page is in view,
     * left and right going on to the previous or next item past the first
     * or last; zoomed in, they scroll. */
    if (on_pdf && mods == 0)
    {
        double dx = 0, dy = 0;
        int pages = 0;
        gboolean fits = nautilus_pdf_preview_fits (self->pdf);

        switch (keyval)
        {
            case GDK_KEY_Up:
            {
                if (fits)
                {
                    pages = -1;
                }
                else
                {
                    dy = -80;
                }
            }
            break;

            case GDK_KEY_Down:
            {
                if (fits)
                {
                    pages = 1;
                }
                else
                {
                    dy = 80;
                }
            }
            break;

            case GDK_KEY_Left: dx = -80; break;
            case GDK_KEY_Right: dx = 80; break;
            case GDK_KEY_Page_Up: pages = -1; break;
            case GDK_KEY_Page_Down: pages = 1; break;
            case GDK_KEY_Home: dy = -G_MAXINT / 2; break;
            case GDK_KEY_End: dy = G_MAXINT / 2; break;
            default: break;
        }
        if (dx != 0 && !nautilus_pdf_preview_is_wider (self->pdf))
        {
            if (nautilus_pdf_preview_step (self->pdf, dx < 0 ? -1 : 1))
            {
                return GDK_EVENT_STOP;
            }
        }
        else if (pages != 0)
        {
            nautilus_pdf_preview_step (self->pdf, pages);
            return GDK_EVENT_STOP;
        }
        else if (dx != 0 || dy != 0)
        {
            nautilus_pdf_preview_scroll (self->pdf, dx, dy);
            return GDK_EVENT_STOP;
        }
    }

    switch (key)
    {
        case GDK_KEY_space:
        {
            ql_hide (self);
        }
        break;

        case GDK_KEY_Escape:
        {
            if (self->alone != NULL)
            {
                g_clear_object (&self->alone);
                show_current (self);
            }
            else if (ql_is_fullscreen (self))
            {
                ql_set_fullscreen (self, FALSE);
            }
            else
            {
                ql_hide (self);
            }
        }
        break;

        case GDK_KEY_Return:
        case GDK_KEY_KP_Enter:
        {
            open_shown (self);
        }
        break;

        case GDK_KEY_Tab:
        case GDK_KEY_F11:
        {
            ql_set_fullscreen (self, !ql_is_fullscreen (self));
        }
        break;

        case GDK_KEY_1:
        case GDK_KEY_2:
        case GDK_KEY_3:
        case GDK_KEY_4:
        case GDK_KEY_5:
        {
            rate (self, key - GDK_KEY_0);
        }
        break;

        case GDK_KEY_grave:
        case GDK_KEY_0:
        {
            rate (self, 0);
        }
        break;

        /* Zoom */
        case GDK_KEY_w:
        case GDK_KEY_plus:
        case GDK_KEY_equal:
        case GDK_KEY_KP_Add:
        {
            if (on_pdf)
            {
                nautilus_pdf_preview_zoom (self->pdf, 1.25);
            }
            else
            {
                nautilus_ql_canvas_zoom (self->canvas, 1.25);
            }
        }
        break;

        case GDK_KEY_s:
        case GDK_KEY_minus:
        case GDK_KEY_KP_Subtract:
        {
            if (on_pdf)
            {
                nautilus_pdf_preview_zoom (self->pdf, 0.8);
            }
            else
            {
                nautilus_ql_canvas_zoom (self->canvas, 0.8);
            }
        }
        break;

        case GDK_KEY_q:
        {
            if (on_pdf)
            {
                nautilus_pdf_preview_fit (self->pdf);
            }
            else
            {
                nautilus_ql_canvas_fit (self->canvas);
            }
        }
        break;

        case GDK_KEY_z:
        {
            if (on_pdf)
            {
                nautilus_pdf_preview_actual_size (self->pdf);
            }
            else
            {
                nautilus_ql_canvas_actual_size (self->canvas);
            }
        }
        break;

        /* Moving between items, or around the canvas */
        case GDK_KEY_a:
        case GDK_KEY_Left:
        {
            if (shown_file (self) != NULL)
            {
                move_selection (self, GTK_DIR_LEFT);
            }
            else
            {
                move_on_canvas (self, GTK_DIR_LEFT, 80, 0);
            }
        }
        break;

        case GDK_KEY_d:
        case GDK_KEY_Right:
        {
            if (shown_file (self) != NULL)
            {
                move_selection (self, GTK_DIR_RIGHT);
            }
            else
            {
                move_on_canvas (self, GTK_DIR_RIGHT, -80, 0);
            }
        }
        break;

        case GDK_KEY_Up:
        case GDK_KEY_Down:
        {
            if (on_text)
            {
                return GDK_EVENT_PROPAGATE;
            }
            if (shown_file (self) != NULL)
            {
                move_selection (self, key == GDK_KEY_Up ? GTK_DIR_UP : GTK_DIR_DOWN);
            }
            else
            {
                move_on_canvas (self, key == GDK_KEY_Up ? GTK_DIR_UP : GTK_DIR_DOWN,
                                0, key == GDK_KEY_Up ? 80 : -80);
            }
        }
        break;

        /* Playing */
        case GDK_KEY_k:
        {
            if (self->media != NULL)
            {
                gtk_media_stream_set_playing (self->media, !gtk_media_stream_get_playing (self->media));
            }
        }
        break;

        case GDK_KEY_j:
        {
            seek_by (self, -5 * G_USEC_PER_SEC);
        }
        break;

        case GDK_KEY_l:
        {
            seek_by (self, 5 * G_USEC_PER_SEC);
        }
        break;

        case GDK_KEY_e:
        {
            step_frame (self, 1);
        }
        break;

        case GDK_KEY_f:
        {
            step_frame (self, -1);
        }
        break;

        case GDK_KEY_m:
        {
            if (self->media != NULL)
            {
                gtk_media_stream_set_muted (self->media, !gtk_media_stream_get_muted (self->media));
            }
        }
        break;

        /* The canvas */
        case GDK_KEY_p:
        {
            if (on_pdf)
            {
                GSettings *flier = nautilus_flier_settings ();

                g_settings_set_boolean (flier, "quick-look-pdf-dual",
                                        !g_settings_get_boolean (flier, "quick-look-pdf-dual"));
            }
        }
        break;

        case GDK_KEY_n:
        {
            toggle_setting ("quick-look-names");
        }
        break;

        case GDK_KEY_t:
        {
            toggle_setting ("quick-look-marks");
        }
        break;

        default:
        {
            /* Typing mustn't reach the files behind (and start a search),
             * except into the text preview. */
            if (!on_text && gdk_keyval_to_unicode (keyval) != 0)
            {
                return GDK_EVENT_STOP;
            }
            return GDK_EVENT_PROPAGATE;
        }
    }

    return GDK_EVENT_STOP;
}

/* ------------------------------------------------- Showing, hiding */

static gboolean
ql_is_fullscreen (NautilusQuickLook *self)
{
    return gtk_widget_has_css_class (GTK_WIDGET (self), "fullscreen");
}

static void
ql_set_fullscreen (NautilusQuickLook *self,
                   gboolean           fullscreen)
{
    GtkWindow *window = GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self)));

    if (fullscreen)
    {
        gtk_widget_add_css_class (GTK_WIDGET (self), "fullscreen");
        if (window != NULL && !gtk_window_is_fullscreen (window))
        {
            self->made_fullscreen = TRUE;
            gtk_window_fullscreen (window);
        }
    }
    else
    {
        gtk_widget_remove_css_class (GTK_WIDGET (self), "fullscreen");
        if (window != NULL && self->made_fullscreen)
        {
            gtk_window_unfullscreen (window);
        }
        self->made_fullscreen = FALSE;
    }
}

static void
set_opacity (double             value,
             NautilusQuickLook *self)
{
    gtk_widget_set_opacity (GTK_WIDGET (self), value);
}

static void
on_fade_done (NautilusQuickLook *self)
{
    if (self->shown)
    {
        return;
    }

    /* Let go of everything; the card stays, to come back quickly. */
    gtk_widget_set_visible (GTK_WIDGET (self), FALSE);
    if (ql_window != NULL && gtk_widget_get_root (GTK_WIDGET (self)) == GTK_ROOT (ql_window))
    {
        gtk_widget_set_visible (ql_window, FALSE);
    }
    stop_media (self);
    nautilus_text_preview_set_file (self->text, NULL);
    nautilus_epub_preview_set_file (self->epub, NULL);
    watch_files (self, FALSE);
    g_clear_object (&self->alone);
    g_clear_list (&self->files, g_object_unref);
    nautilus_ql_canvas_set_files (self->canvas, NULL);
}

static void
fade_to (NautilusQuickLook *self,
         double             to,
         guint              ms)
{
    adw_timed_animation_set_value_from (ADW_TIMED_ANIMATION (self->fade),
                                        gtk_widget_get_opacity (GTK_WIDGET (self)));
    adw_timed_animation_set_value_to (ADW_TIMED_ANIMATION (self->fade), to);
    adw_timed_animation_set_duration (ADW_TIMED_ANIMATION (self->fade), ms);
    adw_animation_play (self->fade);
}

static void
ql_show (NautilusQuickLook *self)
{
    if (!self->shown)
    {
        self->shown = TRUE;
        if (!gtk_widget_get_visible (GTK_WIDGET (self)))
        {
            gtk_widget_set_opacity (GTK_WIDGET (self), 0);
            gtk_widget_set_visible (GTK_WIDGET (self), TRUE);
        }
        fade_to (self, 1, FADE_IN_MS);
    }
    gtk_widget_grab_focus (GTK_WIDGET (self));
}

static void
ql_hide (NautilusQuickLook *self)
{
    if (!self->shown)
    {
        return;
    }

    self->shown = FALSE;
    save_comment (self);
    stop_media (self);
    if (ql_is_fullscreen (self))
    {
        ql_set_fullscreen (self, FALSE);
    }
    fade_to (self, 0, FADE_OUT_MS);

    /* The keys go back to the files. */
    if (self->view != NULL)
    {
        gtk_widget_grab_focus (GTK_WIDGET (self->view));
    }
}

/* A click on the dimmed window around the card closes. */
static void
on_backdrop_pressed (GtkGestureClick   *gesture,
                     int                n_press,
                     double             x,
                     double             y,
                     NautilusQuickLook *self)
{
    if (gtk_widget_pick (GTK_WIDGET (self), x, y, GTK_PICK_DEFAULT) == GTK_WIDGET (self))
    {
        gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
        ql_hide (self);
    }
}

/* --------------------------------------------------------- Building */

static void
on_pdf_fit (NautilusQuickLook *self)
{
    nautilus_pdf_preview_fit (self->pdf);
}

static GtkWidget *
build_header (NautilusQuickLook *self)
{
    GtkWidget *header = adw_header_bar_new ();
    GtkWidget *button;

    self->title = ADW_WINDOW_TITLE (adw_window_title_new ("", ""));
    adw_header_bar_set_title_widget (ADW_HEADER_BAR (header), GTK_WIDGET (self->title));
    adw_header_bar_set_show_start_title_buttons (ADW_HEADER_BAR (header), FALSE);
    adw_header_bar_set_show_end_title_buttons (ADW_HEADER_BAR (header), FALSE);

    button = gtk_button_new_from_icon_name ("window-close-symbolic");
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_add_css_class (button, "circular");
    gtk_widget_set_tooltip_text (button, _("Close (Space)"));
    gtk_widget_set_focus_on_click (button, FALSE);
    g_signal_connect_swapped (button, "clicked", G_CALLBACK (ql_hide), self);
    adw_header_bar_pack_end (ADW_HEADER_BAR (header), button);

    /* Stars of the item shown alone. */
    self->rating_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class (self->rating_box, "quick-look-rating");
    for (guint i = 0; i < 5; i++)
    {
        g_autofree char *tooltip = g_strdup_printf (ngettext ("%u Star (%u)", "%u Stars (%u)", i + 1), i + 1, i + 1);

        self->stars[i] = gtk_button_new_from_icon_name ("non-starred-symbolic");
        gtk_widget_add_css_class (self->stars[i], "flat");
        gtk_widget_add_css_class (self->stars[i], "star");
        gtk_widget_set_tooltip_text (self->stars[i], tooltip);
        gtk_widget_set_focus_on_click (self->stars[i], FALSE);
        g_object_set_data (G_OBJECT (self->stars[i]), "stars", GUINT_TO_POINTER (i + 1));
        g_signal_connect (self->stars[i], "clicked", G_CALLBACK (on_star_clicked), self);
        gtk_box_append (GTK_BOX (self->rating_box), self->stars[i]);
    }
    adw_header_bar_pack_start (ADW_HEADER_BAR (header), self->rating_box);

    /* Switches of the canvas. */
    self->canvas_buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);

    button = gtk_toggle_button_new ();
    gtk_button_set_icon_name (GTK_BUTTON (button), "text-x-generic-symbolic");
    gtk_widget_set_tooltip_text (button, _("Show Names (N)"));
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_focus_on_click (button, FALSE);
    g_settings_bind (nautilus_flier_settings (), "quick-look-names", button, "active", G_SETTINGS_BIND_DEFAULT);
    gtk_box_append (GTK_BOX (self->canvas_buttons), button);

    button = gtk_toggle_button_new ();
    gtk_button_set_icon_name (GTK_BUTTON (button), "starred-symbolic");
    gtk_widget_set_tooltip_text (button, _("Show Ratings and Tags (T)"));
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_focus_on_click (button, FALSE);
    g_settings_bind (nautilus_flier_settings (), "quick-look-marks", button, "active", G_SETTINGS_BIND_DEFAULT);
    gtk_box_append (GTK_BOX (self->canvas_buttons), button);

    button = gtk_button_new_from_icon_name ("zoom-fit-best-symbolic");
    gtk_widget_set_tooltip_text (button, _("Show Everything (Q)"));
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_focus_on_click (button, FALSE);
    g_signal_connect_swapped (button, "clicked", G_CALLBACK (nautilus_ql_canvas_fit), self->canvas);
    gtk_box_append (GTK_BOX (self->canvas_buttons), button);

    adw_header_bar_pack_start (ADW_HEADER_BAR (header), self->canvas_buttons);

    /* Switches of a document. */
    self->pdf_buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
    button = gtk_toggle_button_new ();
    gtk_button_set_icon_name (GTK_BUTTON (button), "view-dual-symbolic");
    gtk_widget_set_tooltip_text (button, _("Two Pages Side by Side (P)"));
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_focus_on_click (button, FALSE);
    g_settings_bind (nautilus_flier_settings (), "quick-look-pdf-dual", button, "active", G_SETTINGS_BIND_DEFAULT);
    gtk_box_append (GTK_BOX (self->pdf_buttons), button);
    button = gtk_button_new_from_icon_name ("zoom-fit-best-symbolic");
    gtk_widget_set_tooltip_text (button, _("Whole Page (Q)"));
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_focus_on_click (button, FALSE);
    g_signal_connect_swapped (button, "clicked", G_CALLBACK (on_pdf_fit), self);
    gtk_box_append (GTK_BOX (self->pdf_buttons), button);
    gtk_widget_set_visible (self->pdf_buttons, FALSE);
    adw_header_bar_pack_start (ADW_HEADER_BAR (header), self->pdf_buttons);

    /* Turning a picture or video. */
    self->rotate_buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
    {
        static const struct { const char *icon, *tooltip, *target; } rotate[] =
        {
            { "object-rotate-left-symbolic", N_("Rotate Left"), "rotate-left" },
            { "object-rotate-right-symbolic", N_("Rotate Right"), "rotate-right" },
        };

        for (guint i = 0; i < G_N_ELEMENTS (rotate); i++)
        {
            button = gtk_button_new_from_icon_name (rotate[i].icon);
            gtk_widget_set_tooltip_text (button, _(rotate[i].tooltip));
            gtk_widget_add_css_class (button, "flat");
            gtk_widget_set_focus_on_click (button, FALSE);
            g_object_set_data (G_OBJECT (button), "target", (gpointer) rotate[i].target);
            g_signal_connect (button, "clicked", G_CALLBACK (on_rotate_clicked), self);
            gtk_box_append (GTK_BOX (self->rotate_buttons), button);
        }
    }
    gtk_widget_set_visible (self->rotate_buttons, FALSE);
    adw_header_bar_pack_start (ADW_HEADER_BAR (header), self->rotate_buttons);

    self->open_button = gtk_button_new_with_mnemonic (_("_Open"));
    gtk_widget_add_css_class (self->open_button, "suggested-action");
    gtk_widget_set_tooltip_text (self->open_button, _("Open (Enter)"));
    gtk_widget_set_focus_on_click (self->open_button, FALSE);
    g_signal_connect_swapped (self->open_button, "clicked", G_CALLBACK (open_shown), self);
    adw_header_bar_pack_end (ADW_HEADER_BAR (header), self->open_button);

    button = gtk_toggle_button_new ();
    gtk_button_set_icon_name (GTK_BUTTON (button), "input-keyboard-symbolic");
    gtk_widget_set_tooltip_text (button, _("Show Keys (H)"));
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_focus_on_click (button, FALSE);
    g_settings_bind (nautilus_flier_settings (), "quick-look-keys", button, "active", G_SETTINGS_BIND_DEFAULT);
    adw_header_bar_pack_end (ADW_HEADER_BAR (header), button);

    return header;
}

static GtkWidget *
build_media_page (NautilusQuickLook *self)
{
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);

    self->media_picture = gtk_picture_new ();
    gtk_picture_set_content_fit (GTK_PICTURE (self->media_picture), GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_vexpand (self->media_picture, TRUE);
    gtk_box_append (GTK_BOX (box), self->media_picture);

    self->media_cover = GTK_WIDGET (nautilus_image_new ());
    nautilus_image_set_size (NAUTILUS_IMAGE (self->media_cover), 256);
    gtk_widget_set_halign (self->media_cover, GTK_ALIGN_CENTER);
    gtk_widget_set_valign (self->media_cover, GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand (self->media_cover, TRUE);
    gtk_box_append (GTK_BOX (box), self->media_cover);

    self->media_controls = GTK_MEDIA_CONTROLS (gtk_media_controls_new (NULL));
    gtk_widget_add_css_class (GTK_WIDGET (self->media_controls), "toolbar");
    gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->media_controls));

    return box;
}

static GtkWidget *
build_info_page (NautilusQuickLook *self)
{
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);

    gtk_widget_set_valign (box, GTK_ALIGN_CENTER);
    gtk_widget_set_halign (box, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start (box, 24);
    gtk_widget_set_margin_end (box, 24);

    self->info_image = GTK_WIDGET (nautilus_image_new ());
    nautilus_image_set_size (NAUTILUS_IMAGE (self->info_image), 384);
    gtk_widget_set_halign (self->info_image, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (box), self->info_image);

    self->info_name = GTK_LABEL (gtk_label_new (NULL));
    gtk_label_set_wrap (self->info_name, TRUE);
    gtk_label_set_justify (self->info_name, GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class (GTK_WIDGET (self->info_name), "title-2");
    gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->info_name));

    self->info_details = GTK_LABEL (gtk_label_new (NULL));
    gtk_label_set_wrap (self->info_details, TRUE);
    gtk_label_set_justify (self->info_details, GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class (GTK_WIDGET (self->info_details), "dim-label");
    gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->info_details));

    return box;
}

static void
nautilus_quick_look_init (NautilusQuickLook *self)
{
    GtkWidget *toolbar = adw_toolbar_view_new ();
    GtkEventController *keys;

    GtkGesture *click;

    gtk_widget_add_css_class (GTK_WIDGET (self), "quick-look");
    gtk_widget_set_focusable (GTK_WIDGET (self), TRUE);
    gtk_widget_set_visible (GTK_WIDGET (self), FALSE);

    self->canvas = NAUTILUS_QL_CANVAS (nautilus_ql_canvas_new ());
    g_signal_connect (self->canvas, "item-activated", G_CALLBACK (on_item_activated), self);
    g_signal_connect_swapped (self->canvas, "picture-loaded", G_CALLBACK (update_title), self);
    g_settings_bind (nautilus_flier_settings (), "quick-look-names", self->canvas, "show-names",
                     G_SETTINGS_BIND_GET);
    g_settings_bind (nautilus_flier_settings (), "quick-look-marks", self->canvas, "show-marks",
                     G_SETTINGS_BIND_GET);

    adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), build_header (self));

    /* The key hints: a bar like the one under the files, hidden with H. */
    /* A wrap box, not a flow box: each wrapped line is centred too. */
    self->keys_box = ADW_WRAP_BOX (adw_wrap_box_new ());
    adw_wrap_box_set_child_spacing (self->keys_box, 18);
    adw_wrap_box_set_line_spacing (self->keys_box, 4);
    adw_wrap_box_set_align (self->keys_box, 0.5);
    gtk_widget_set_can_target (GTK_WIDGET (self->keys_box), FALSE);
    self->keys_bar = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class (self->keys_bar, "quick-look-keys");
    gtk_box_append (GTK_BOX (self->keys_bar), GTK_WIDGET (self->keys_box));
    g_settings_bind (nautilus_flier_settings (), "quick-look-keys", self->keys_bar, "visible",
                     G_SETTINGS_BIND_GET);
    /* The item's comment, above the key hints. */
    {
        GtkEventController *focus = gtk_event_controller_focus_new ();
        GtkWidget *icon = gtk_image_new_from_icon_name ("chat-bubble-text-symbolic");

        self->comment_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class (self->comment_row, "quick-look-comment-row");
        gtk_widget_set_halign (self->comment_row, GTK_ALIGN_CENTER);
        gtk_widget_set_valign (icon, GTK_ALIGN_START);
        gtk_widget_add_css_class (icon, "dim-label");
        gtk_box_append (GTK_BOX (self->comment_row), icon);
        self->comment = GTK_TEXT_VIEW (gtk_text_view_new ());
        gtk_text_view_set_wrap_mode (self->comment, GTK_WRAP_WORD_CHAR);
        gtk_text_view_set_accepts_tab (self->comment, FALSE);
        gtk_widget_set_size_request (GTK_WIDGET (self->comment), 360, -1);
        gtk_widget_add_css_class (GTK_WIDGET (self->comment), "quick-look-comment");
        gtk_widget_set_tooltip_text (GTK_WIDGET (self->comment), _("Comment (C) · Enter saves · Shift+Enter new line · Esc cancels"));
        gtk_accessible_update_property (GTK_ACCESSIBLE (self->comment),
                                        GTK_ACCESSIBLE_PROPERTY_LABEL, _("Comment"), -1);
        g_signal_connect_swapped (gtk_text_view_get_buffer (self->comment), "changed",
                                  G_CALLBACK (on_comment_changed), self);
        g_signal_connect_swapped (focus, "leave", G_CALLBACK (save_comment), self);
        gtk_widget_add_controller (GTK_WIDGET (self->comment), focus);
        gtk_box_append (GTK_BOX (self->comment_row), GTK_WIDGET (self->comment));
        gtk_widget_set_visible (self->comment_row, FALSE);

        GtkWidget *bottom = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);

        gtk_box_append (GTK_BOX (bottom), self->comment_row);
        gtk_box_append (GTK_BOX (bottom), self->keys_bar);
        adw_toolbar_view_add_bottom_bar (ADW_TOOLBAR_VIEW (toolbar), bottom);
    }

    self->stack = GTK_STACK (gtk_stack_new ());
    gtk_stack_add_named (self->stack, GTK_WIDGET (self->canvas), "canvas");
    gtk_stack_add_named (self->stack, build_media_page (self), "media");
    self->text = NAUTILUS_TEXT_PREVIEW (nautilus_text_preview_new (TEXT_LIMIT));
    gtk_stack_add_named (self->stack, GTK_WIDGET (self->text), "text");
    self->pdf = NAUTILUS_PDF_PREVIEW (nautilus_pdf_preview_new ());
    gtk_stack_add_named (self->stack, GTK_WIDGET (self->pdf), "pdf");
    self->epub = NAUTILUS_EPUB_PREVIEW (nautilus_epub_preview_new ());
    gtk_stack_add_named (self->stack, GTK_WIDGET (self->epub), "epub");
    gtk_stack_add_named (self->stack, build_info_page (self), "info");
    adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), GTK_WIDGET (self->stack));
    self->card = toolbar;
    gtk_widget_add_css_class (self->card, "quick-look-card");
    gtk_widget_set_overflow (self->card, GTK_OVERFLOW_HIDDEN);
    adw_bin_set_child (ADW_BIN (self), toolbar);

    click = gtk_gesture_click_new ();
    g_signal_connect (click, "pressed", G_CALLBACK (on_backdrop_pressed), self);
    gtk_widget_add_controller (GTK_WIDGET (self), GTK_EVENT_CONTROLLER (click));

    self->fade = adw_timed_animation_new (GTK_WIDGET (self), 0, 1, FADE_IN_MS,
                                          adw_callback_animation_target_new ((AdwAnimationTargetFunc) set_opacity,
                                                                             self, NULL));
    adw_timed_animation_set_easing (ADW_TIMED_ANIMATION (self->fade), ADW_EASE_OUT_CUBIC);
    g_signal_connect_swapped (self->fade, "done", G_CALLBACK (on_fade_done), self);

    keys = gtk_event_controller_key_new ();
    gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
    g_signal_connect (keys, "key-pressed", G_CALLBACK (on_key_pressed), self);
    gtk_widget_add_controller (GTK_WIDGET (self), keys);

    g_signal_connect_object (nautilus_flier_settings (), "changed::ratings",
                             G_CALLBACK (update_rating), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (nautilus_flier_settings (), "changed::comments",
                             G_CALLBACK (update_comment), self, G_CONNECT_SWAPPED);
}

static void
nautilus_quick_look_dispose (GObject *object)
{
    NautilusQuickLook *self = NAUTILUS_QUICK_LOOK (object);

    stop_media (self);
    if (self->comment != NULL)
    {
        save_comment (self);
    }
    g_clear_object (&self->comment_file);
    watch_files (self, FALSE);
    g_clear_object (&self->alone);
    g_clear_list (&self->files, g_object_unref);
    g_clear_weak_pointer (&self->view);
    g_clear_object (&self->fade);

    G_OBJECT_CLASS (nautilus_quick_look_parent_class)->dispose (object);
}

static void
nautilus_quick_look_class_init (NautilusQuickLookClass *klass)
{
    G_OBJECT_CLASS (klass)->dispose = nautilus_quick_look_dispose;
}

/* --------------------------------------------------------------- API */

gboolean
nautilus_quick_look_enabled (void)
{
    return g_settings_get_boolean (nautilus_flier_settings (), "own-quick-look");
}

gboolean
nautilus_quick_look_is_visible (void)
{
    return quick_look != NULL && quick_look->shown;
}

gboolean
nautilus_quick_look_has_keys (GtkWindow *window)
{
    return nautilus_quick_look_is_visible () &&
           gtk_widget_get_root (GTK_WIDGET (quick_look)) == GTK_ROOT (window);
}

void
nautilus_quick_look_close (void)
{
    if (quick_look != NULL)
    {
        ql_hide (quick_look);
    }
}

void
nautilus_quick_look_attach (GtkWindow *window)
{
    /* The file windows, and the open/save dialogs (an AdwWindow). */
    gboolean app_window = ADW_IS_APPLICATION_WINDOW (window);
    GtkWidget *content = app_window
                         ? adw_application_window_get_content (ADW_APPLICATION_WINDOW (window))
                         : adw_window_get_content (ADW_WINDOW (window));
    GtkWidget *overlay = gtk_overlay_new ();

    g_object_ref (content);
    if (app_window)
    {
        adw_application_window_set_content (ADW_APPLICATION_WINDOW (window), overlay);
    }
    else
    {
        adw_window_set_content (ADW_WINDOW (window), overlay);
    }
    gtk_overlay_set_child (GTK_OVERLAY (overlay), content);
    g_object_unref (content);

    g_object_set_data (G_OBJECT (window), "quick-look-overlay", overlay);
}

static gboolean
on_ql_window_close (GtkWindow *window)
{
    if (quick_look != NULL)
    {
        ql_hide (quick_look);
    }
    return TRUE;    /* hidden at the end of the fade */
}

static void
ensure_ql_window (void)
{
    if (ql_window != NULL)
    {
        return;
    }
    ql_window = adw_window_new ();
    g_object_add_weak_pointer (G_OBJECT (ql_window), (gpointer *) &ql_window);
    gtk_window_set_title (GTK_WINDOW (ql_window), _("Quick Look"));
    gtk_widget_add_css_class (ql_window, "quick-look-window");
    g_signal_connect (ql_window, "close-request", G_CALLBACK (on_ql_window_close), NULL);
}

/* Most of the screen @parent is on. */
static void
size_ql_window (GtkWindow *parent)
{
    GdkSurface *surface = parent != NULL ? gtk_native_get_surface (GTK_NATIVE (parent)) : NULL;
    GdkMonitor *monitor = surface != NULL
                          ? gdk_display_get_monitor_at_surface (gdk_surface_get_display (surface), surface)
                          : NULL;
    GdkRectangle area = { 0, 0, 1600, 1000 };

    if (monitor != NULL)
    {
        gdk_monitor_get_geometry (monitor, &area);
    }
    gtk_window_set_default_size (GTK_WINDOW (ql_window), area.width * 0.85, area.height * 0.85);
}

/* Takes Quick Look out of wherever it is. */
static void
detach_quick_look (void)
{
    GtkWidget *parent = gtk_widget_get_parent (GTK_WIDGET (quick_look));

    if (parent == NULL)
    {
        return;
    }
    if (GTK_IS_OVERLAY (parent))
    {
        gtk_overlay_remove_overlay (GTK_OVERLAY (parent), GTK_WIDGET (quick_look));
    }
    else if (ql_window != NULL && gtk_widget_get_root (GTK_WIDGET (quick_look)) == GTK_ROOT (ql_window))
    {
        adw_window_set_content (ADW_WINDOW (ql_window), NULL);
    }
}

static void
show_quick_look (NautilusFilesView *view,
                 GList             *selection,
                 gboolean           in_window)
{
    GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (view));
    GtkWidget *overlay = root != NULL ? g_object_get_data (G_OBJECT (root), "quick-look-overlay") : NULL;
    GtkWidget *target;
    gboolean was_in_window = quick_look != NULL && ql_window != NULL &&
                             gtk_widget_get_root (GTK_WIDGET (quick_look)) == GTK_ROOT (ql_window);

    if (nautilus_quick_look_is_visible () && was_in_window == in_window)
    {
        nautilus_quick_look_close ();
        return;
    }

    if (selection == NULL || overlay == NULL)
    {
        return;
    }

    if (quick_look == NULL)
    {
        quick_look = g_object_new (NAUTILUS_TYPE_QUICK_LOOK, NULL);
        g_object_add_weak_pointer (G_OBJECT (quick_look), (gpointer *) &quick_look);
    }

    if (in_window)
    {
        ensure_ql_window ();
        target = ql_window;
    }
    else
    {
        /* Over the window it was opened from, going away with it. */
        target = overlay;
    }

    if (in_window ? !was_in_window : gtk_widget_get_parent (GTK_WIDGET (quick_look)) != target)
    {
        g_object_ref (quick_look);
        detach_quick_look ();
        if (in_window)
        {
            adw_window_set_content (ADW_WINDOW (ql_window), GTK_WIDGET (quick_look));
        }
        else
        {
            gtk_overlay_add_overlay (GTK_OVERLAY (overlay), GTK_WIDGET (quick_look));
        }
        g_object_unref (quick_look);
        if (was_in_window && !in_window)
        {
            gtk_widget_set_visible (ql_window, FALSE);
        }
    }
    if (in_window)
    {
        gtk_widget_add_css_class (GTK_WIDGET (quick_look), "in-window");
    }
    else
    {
        gtk_widget_remove_css_class (GTK_WIDGET (quick_look), "in-window");
    }
    g_set_weak_pointer (&quick_look->view, view);

    set_files (quick_look, selection);
    if (in_window && !gtk_widget_get_visible (ql_window))
    {
        /* Not transient: GNOME centers a transient window over its parent,
         * which puts Quick Look off to the side when the file window is
         * tiled or small. A plain window is centered on the screen. */
        size_ql_window (GTK_WINDOW (root));
        gtk_window_present (GTK_WINDOW (ql_window));
    }
    ql_show (quick_look);
}

void
nautilus_quick_look_toggle (NautilusFilesView *view,
                            GList             *selection)
{
    show_quick_look (view, selection, FALSE);
}

void
nautilus_quick_look_toggle_window (NautilusFilesView *view,
                                   GList             *selection)
{
    show_quick_look (view, selection, TRUE);
}

void
nautilus_quick_look_update (NautilusFilesView *view,
                            GList             *selection)
{
    if (!nautilus_quick_look_is_visible () || quick_look->view != view || selection == NULL)
    {
        return;
    }

    /* The same items again (a file of them changed): nothing to redo. */
    GList *a = selection, *b = quick_look->files;

    for (; a != NULL && b != NULL && a->data == b->data; a = a->next, b = b->next)
    {
    }
    if (a == NULL && b == NULL)
    {
        return;
    }

    set_files (quick_look, selection);
}
