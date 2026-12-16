/*
 * nautilus-convert.c: "Convert To" for pictures, videos, songs and documents
 *
 * The right-click menu offers the formats that fit all the selected files
 * (a picture to JPEG, PNG, WebP…; a video to MP4, WebM, GIF or just its
 * sound; a song to MP3, FLAC…; an office document to PDF). The work is
 * done by the programs people already have: ImageMagick, FFmpeg and
 * LibreOffice; a format whose program is missing isn't offered. The new
 * file goes next to the old one, under a free name, and the conversion
 * shows in the progress panel, where it can be cancelled.
 *
 * "Resize Image" makes a smaller copy of pictures (small, medium, big: the
 * longest side at most 640, 1280 or 1920 pixels; never larger), in the
 * same format, named "photo (small).jpg".
 *
 * Which formats show, and in what order, is set in Preferences > Menu
 * (keys convert-order and convert-hidden).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "nautilus-convert"

#include "nautilus-convert.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

#include "nautilus-context-menu.h"
#include "nautilus-file.h"
#include "nautilus-labels.h"
#include "nautilus-progress-info.h"
#include "nautilus-window.h"

typedef enum
{
    KIND_PICTURE,
    KIND_VIDEO,
    KIND_AUDIO,
    KIND_DOCUMENT,
    KIND_RESIZE,
    KIND_ROTATE,
} Kind;

typedef struct
{
    const char *id;
    Kind kind;
    const char *label;      /* in the menu */
    const char *extension;  /* NULL: the file's own */
    guint size;             /* resizing: the longest side, at most */
    const char *suffix;     /* resizing: added to the name */
} Target;

static const Target targets[] =
{
    { "picture-jpg", KIND_PICTURE, N_("JPEG"), "jpg", 0, NULL },
    { "picture-png", KIND_PICTURE, N_("PNG"), "png", 0, NULL },
    { "picture-webp", KIND_PICTURE, N_("WebP"), "webp", 0, NULL },
    { "picture-avif", KIND_PICTURE, N_("AVIF"), "avif", 0, NULL },
    { "picture-pdf", KIND_PICTURE, N_("PDF"), "pdf", 0, NULL },
    { "video-mp4", KIND_VIDEO, N_("MP4 (H.264)"), "mp4", 0, NULL },
    { "video-webm", KIND_VIDEO, N_("WebM (VP9)"), "webm", 0, NULL },
    { "video-gif", KIND_VIDEO, N_("Animated GIF"), "gif", 0, NULL },
    { "video-mp3", KIND_VIDEO, N_("MP3 (Sound Only)"), "mp3", 0, NULL },
    { "audio-mp3", KIND_AUDIO, N_("MP3"), "mp3", 0, NULL },
    { "audio-m4a", KIND_AUDIO, N_("AAC (M4A)"), "m4a", 0, NULL },
    { "audio-opus", KIND_AUDIO, N_("Opus"), "opus", 0, NULL },
    { "audio-flac", KIND_AUDIO, N_("FLAC"), "flac", 0, NULL },
    { "audio-wav", KIND_AUDIO, N_("WAV"), "wav", 0, NULL },
    { "document-pdf", KIND_DOCUMENT, N_("PDF"), "pdf", 0, NULL },
    { "resize-small", KIND_RESIZE, N_("Small (640 px)"), NULL, 640, N_("small") },
    { "resize-medium", KIND_RESIZE, N_("Medium (1280 px)"), NULL, 1280, N_("medium") },
    { "resize-big", KIND_RESIZE, N_("Big (1920 px)"), NULL, 1920, N_("big") },
    /* Turned in place; size is the turn, clockwise. */
    { "rotate-right", KIND_ROTATE, N_("Rotate Right"), NULL, 90, NULL },
    { "rotate-left", KIND_ROTATE, N_("Rotate Left"), NULL, 270, NULL },
    { "rotate-180", KIND_ROTATE, N_("Upside Down"), NULL, 180, NULL },
};

static const char *kind_names[] =
{
    N_("Picture"), N_("Video"), N_("Sound"), N_("Document"), N_("Resize"), N_("Rotate"),
};

static const Target *
find_target (const char *id)
{
    for (guint i = 0; i < G_N_ELEMENTS (targets); i++)
    {
        if (g_strcmp0 (targets[i].id, id) == 0)
        {
            return &targets[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ Programs */

static const char *
find_program (const char * const *names)
{
    for (guint i = 0; names[i] != NULL; i++)
    {
        g_autofree char *path = g_find_program_in_path (names[i]);

        if (path != NULL)
        {
            return names[i];
        }
    }
    return NULL;
}

static const char *
magick (void)
{
    static const char *names[] = { "magick", "convert", NULL };

    return find_program (names);
}

static const char *
ffmpeg (void)
{
    static const char *names[] = { "ffmpeg", NULL };

    return find_program (names);
}

static const char *
office (void)
{
    static const char *names[] = { "soffice", "libreoffice", NULL };

    return find_program (names);
}

/* The program a target would run, or NULL. */
static const char *
program_for (const Target *target)
{
    switch (target->kind)
    {
        case KIND_RESIZE:
        {
            return magick () != NULL ? magick () : ffmpeg ();
        }

        case KIND_ROTATE:
        {
            /* Pictures by ImageMagick when there is one, videos by FFmpeg;
             * which a file gets is up to rotate_program (). */
            return magick () != NULL ? magick () : ffmpeg ();
        }

        case KIND_PICTURE:
        {
            if (magick () != NULL)
            {
                return magick ();
            }
            /* FFmpeg writes the common ones, not PDF or AVIF. */
            return g_str_equal (target->extension, "pdf") || g_str_equal (target->extension, "avif")
                   ? NULL : ffmpeg ();
        }

        case KIND_VIDEO:
        case KIND_AUDIO:
        {
            return ffmpeg ();
        }

        case KIND_DOCUMENT:
        default:
        {
            return office ();
        }
    }
}

const char *
nautilus_convert_target_missing (const char *id)
{
    const Target *target = find_target (id);

    if (target == NULL || program_for (target) != NULL)
    {
        return NULL;
    }
    switch (target->kind)
    {
        case KIND_PICTURE:
        case KIND_RESIZE:
        case KIND_ROTATE:
        {
            return "ImageMagick";
        }

        case KIND_DOCUMENT:
        {
            return "LibreOffice";
        }

        default:
        {
            return "FFmpeg";
        }
    }
}

/* ------------------------------------------------------------- Targets */

static const char * const *
default_ids (void)
{
    static const char *ids[G_N_ELEMENTS (targets) + 1];

    if (ids[0] == NULL)
    {
        for (guint i = 0; i < G_N_ELEMENTS (targets); i++)
        {
            ids[i] = targets[i].id;
        }
    }
    return ids;
}

static GStrv
ordered_ids (void)
{
    return nautilus_context_menu_ordered (default_ids (), "convert-order");
}

guint
nautilus_convert_get_n_targets (void)
{
    return G_N_ELEMENTS (targets);
}

const char *
nautilus_convert_target_id (guint i)
{
    static GStrv ids = NULL;

    if (i == 0 || ids == NULL)
    {
        g_strfreev (ids);
        ids = ordered_ids ();
    }
    return i < g_strv_length (ids) ? ids[i] : NULL;
}

char *
nautilus_convert_target_title (const char *id)
{
    const Target *target = find_target (id);

    if (target == NULL)
    {
        return g_strdup (id);
    }
    /* Translators: a conversion, like "Picture → JPEG". */
    return g_strdup_printf (_("%s → %s"), _(kind_names[target->kind]), _(target->label));
}

static gboolean
is_document (const char *mime)
{
    static const char *prefixes[] =
    {
        "application/vnd.oasis.opendocument.", "application/vnd.openxmlformats-officedocument.",
        "application/msword", "application/vnd.ms-word", "application/vnd.ms-excel",
        "application/vnd.ms-powerpoint", "application/rtf", "text/rtf",
    };

    for (guint i = 0; i < G_N_ELEMENTS (prefixes); i++)
    {
        if (g_str_has_prefix (mime, prefixes[i]))
        {
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean
fits (const Target *target,
      NautilusFile *file)
{
    const char *mime = nautilus_file_get_mime_type (file);
    const char *name = nautilus_file_get_name (file);
    const char *dot = name != NULL ? strrchr (name, '.') : NULL;
    const char *extension = dot != NULL && dot != name ? dot + 1 : NULL;

    if (!nautilus_file_is_regular_file (file) || mime == NULL)
    {
        return FALSE;
    }
    if (target->kind == KIND_RESIZE)
    {
        return g_str_has_prefix (mime, "image/") && !g_str_has_prefix (mime, "image/svg") &&
               !g_str_has_prefix (mime, "image/vnd.djvu") && extension != NULL;
    }
    if (target->kind == KIND_ROTATE)
    {
        if (extension == NULL)
        {
            return FALSE;
        }
        if (g_str_has_prefix (mime, "video/"))
        {
            return ffmpeg () != NULL;
        }
        return g_str_has_prefix (mime, "image/") && !g_str_has_prefix (mime, "image/svg") &&
               !g_str_has_prefix (mime, "image/vnd.djvu") && !g_str_has_prefix (mime, "image/x-") &&
               (magick () != NULL || ffmpeg () != NULL);
    }
    /* Not to the format it already has. */
    if (extension != NULL && g_ascii_strcasecmp (extension, target->extension) == 0)
    {
        return FALSE;
    }
    if (g_str_equal (target->extension, "jpg") && extension != NULL &&
        g_ascii_strcasecmp (extension, "jpeg") == 0)
    {
        return FALSE;
    }

    switch (target->kind)
    {
        case KIND_PICTURE:
        {
            return g_str_has_prefix (mime, "image/") && !g_str_has_prefix (mime, "image/vnd.djvu");
        }

        case KIND_VIDEO:
        {
            return g_str_has_prefix (mime, "video/");
        }

        case KIND_AUDIO:
        {
            return g_str_has_prefix (mime, "audio/");
        }

        case KIND_DOCUMENT:
        default:
        {
            return is_document (mime);
        }
    }
}

gboolean
nautilus_convert_fill_menu (GMenu               *section,
                            GList               *files,
                            NautilusConvertMenu  which)
{
    g_auto (GStrv) ids = NULL;
    g_auto (GStrv) hidden = NULL;
    gboolean any = FALSE;

    g_menu_remove_all (section);
    if (files == NULL || !g_settings_get_boolean (nautilus_flier_settings (), "file-tools"))
    {
        return FALSE;
    }
    for (GList *l = files; l != NULL; l = l->next)
    {
        g_autoptr (GFile) location = nautilus_file_get_location (l->data);

        if (!g_file_is_native (location))
        {
            return FALSE;
        }
    }

    ids = ordered_ids ();
    hidden = g_settings_get_strv (nautilus_flier_settings (), "convert-hidden");
    for (guint i = 0; ids[i] != NULL; i++)
    {
        const Target *target = find_target (ids[i]);
        gboolean all = TRUE;

        NautilusConvertMenu menu = target == NULL ? NAUTILUS_CONVERT_MENU_CONVERT
                                   : target->kind == KIND_RESIZE ? NAUTILUS_CONVERT_MENU_RESIZE
                                   : target->kind == KIND_ROTATE ? NAUTILUS_CONVERT_MENU_ROTATE
                                   : NAUTILUS_CONVERT_MENU_CONVERT;

        if (target == NULL || menu != which ||
            g_strv_contains ((const char * const *) hidden, target->id) || program_for (target) == NULL)
        {
            continue;
        }
        for (GList *l = files; l != NULL && all; l = l->next)
        {
            all = fits (target, l->data);
        }
        if (all)
        {
            g_autoptr (GMenuItem) item = g_menu_item_new (_(target->label), NULL);

            g_menu_item_set_action_and_target (item, "view.convert", "s", target->id);
            g_menu_append_item (section, item);
            any = TRUE;
        }
    }
    return any;
}

/* ------------------------------------------------------------- Running */

typedef struct
{
    const Target *target;
    GList *files;               /* NautilusFile */
    GList *current;
    guint index;
    guint n;
    guint done;
    NautilusProgressInfo *info;
    GCancellable *cancellable;
    gulong cancelled_id;
    GCancellable *reading;      /* the output of the program running */
    GtkWidget *parent;          /* weak */
    NautilusConvertDone done_func; /* called with parent, if it is still there */

    GSubprocess *process;
    GDataInputStream *output;
    GFile *destination;         /* being written */
    char *temp_dir;             /* LibreOffice writes here first */
    double duration;            /* seconds, for FFmpeg's progress */
    GQueue *last_lines;         /* for the error */
    GString *errors;
} Job;

static void job_next (Job *job);

static void
job_free (Job *job)
{
    nautilus_file_list_free (job->files);
    g_clear_object (&job->info);
    g_cancellable_disconnect (job->cancellable, job->cancelled_id);
    g_clear_object (&job->cancellable);
    g_clear_object (&job->reading);
    g_clear_weak_pointer (&job->parent);
    g_clear_object (&job->process);
    g_clear_object (&job->output);
    g_clear_object (&job->destination);
    g_free (job->temp_dir);
    if (job->last_lines != NULL)
    {
        g_queue_free_full (job->last_lines, g_free);
    }
    g_string_free (job->errors, TRUE);
    g_free (job);
}

/* The new file's extension: the target's, or the file's own (resizing). */
static char *
extension_for (const Target *target,
               NautilusFile *file)
{
    const char *name = nautilus_file_get_name (file);
    const char *dot = strrchr (name, '.');

    if (target->extension != NULL)
    {
        return g_strdup (target->extension);
    }
    return dot != NULL && dot != name ? g_ascii_strdown (dot + 1, -1) : g_strdup ("png");
}

/* "photo.png" for "photo.jpg", or "photo (2).png" when that is taken;
 * with a suffix "photo (small).jpg", "photo (small) (2).jpg". */
static GFile *
free_destination (NautilusFile *file,
                  const char   *extension,
                  const char   *suffix)
{
    g_autoptr (GFile) location = nautilus_file_get_location (file);
    g_autoptr (GFile) parent = g_file_get_parent (location);
    g_autofree char *name = g_file_get_basename (location);
    char *dot = strrchr (name, '.');

    if (dot != NULL && dot != name)
    {
        *dot = '\0';
    }
    if (suffix != NULL)
    {
        char *with = g_strdup_printf ("%s (%s)", name, suffix);

        g_free (name);
        name = with;
    }

    for (guint n = 1; n < 1000; n++)
    {
        g_autofree char *candidate = n == 1 ? g_strdup_printf ("%s.%s", name, extension)
                                            : g_strdup_printf ("%s (%u).%s", name, n, extension);
        g_autoptr (GFile) child = g_file_get_child (parent, candidate);

        if (!g_file_query_exists (child, NULL))
        {
            return g_steal_pointer (&child);
        }
    }
    return NULL;
}

static gboolean
is_video (NautilusFile *file)
{
    const char *mime = nautilus_file_get_mime_type (file);

    return mime != NULL && g_str_has_prefix (mime, "video/");
}

/* Videos whose container keeps a rotation of its own: turned by changing
 * that, with nothing encoded again. */
static gboolean
keeps_rotation (const char *extension)
{
    static const char *kinds[] = { "mp4", "m4v", "mov", "3gp", "3g2" };

    for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
    {
        if (g_ascii_strcasecmp (extension, kinds[i]) == 0)
        {
            return TRUE;
        }
    }
    return FALSE;
}

/* The rotation a video already has, counter-clockwise as FFmpeg counts. */
static int
video_rotation (const char *input)
{
    g_autofree char *probe = g_find_program_in_path ("ffprobe");
    g_autofree char *out = NULL;
    const char *argv[] = { probe, "-v", "error", "-select_streams", "v:0",
                           "-show_entries", "stream_side_data=rotation", "-of", "csv=p=0", input, NULL };

    if (probe == NULL ||
        !g_spawn_sync (NULL, (char **) argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL, NULL) ||
        out == NULL)
    {
        return 0;
    }
    return (int) g_ascii_strtoll (g_strstrip (out), NULL, 10);
}

static const char *
transpose_for (guint clockwise)
{
    return clockwise == 90 ? "transpose=1" : clockwise == 270 ? "transpose=2" : "hflip,vflip";
}

static GPtrArray *
command_for (Job        *job,
             const char *input,
             const char *output)
{
    const Target *target = job->target;
    const char *program = program_for (target);
    GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
    g_autofree char *ext = extension_for (target, job->current->data);

#define ADD(...) G_STMT_START { const char *_a[] = { __VA_ARGS__ }; \
                                for (guint _i = 0; _i < G_N_ELEMENTS (_a); _i++) \
                                    g_ptr_array_add (argv, g_strdup (_a[_i])); } G_STMT_END

    if (target->kind == KIND_ROTATE && is_video (job->current->data))
    {
        ADD (ffmpeg (), "-hide_banner", "-nostdin", "-nostats", "-progress", "pipe:1");
        if (keeps_rotation (ext))
        {
            /* The display rotation only, counter-clockwise, on top of the
             * one it has. */
            int turn = ((video_rotation (input) - (int) target->size) % 360 + 360) % 360;
            g_autofree char *degrees = g_strdup_printf ("%d", turn > 180 ? turn - 360 : turn);

            ADD ("-display_rotation:v:0", degrees, "-i", input, "-map", "0", "-c", "copy",
                 "-map_metadata", "0", "-ignore_unknown");
            if (g_ascii_strcasecmp (ext, "mov") != 0)
            {
                ADD ("-movflags", "+faststart");
            }
        }
        else
        {
            ADD ("-i", input, "-vf", transpose_for (target->size), "-c:a", "copy");
            if (g_ascii_strcasecmp (ext, "webm") == 0)
            {
                ADD ("-c:v", "libvpx-vp9", "-crf", "30", "-b:v", "0", "-row-mt", "1");
            }
            else
            {
                ADD ("-c:v", "libx264", "-crf", "18", "-preset", "medium", "-pix_fmt", "yuv420p");
            }
        }
        ADD ("-y", output);
    }
    else if (target->kind == KIND_ROTATE && magick () != NULL)
    {
        /* Turned as the camera held it first, then turned; JPEGs keep
         * their quality. */
        g_autofree char *degrees = g_strdup_printf ("%u", target->size);

        ADD (magick (), input, "-auto-orient", "-rotate", degrees, output);
    }
    else if (target->kind == KIND_ROTATE)
    {
        ADD (ffmpeg (), "-hide_banner", "-nostdin", "-nostats", "-progress", "pipe:1", "-i", input,
             "-vf", transpose_for (target->size), "-frames:v", "1", "-update", "1", "-y", output);
    }
    else if (target->kind == KIND_RESIZE && g_strcmp0 (program, magick ()) == 0)
    {
        /* Only ever smaller ("\>"), every frame of an animation kept. */
        g_autofree char *geometry = g_strdup_printf ("%ux%u>", target->size, target->size);

        ADD (program, input, "-auto-orient", "-resize", geometry);
        if (g_str_equal (ext, "jpg") || g_str_equal (ext, "jpeg") || g_str_equal (ext, "webp") ||
            g_str_equal (ext, "avif") || g_str_equal (ext, "heic"))
        {
            ADD ("-quality", "90");
        }
        g_ptr_array_add (argv, g_strdup (output));
    }
    else if (target->kind == KIND_DOCUMENT)
    {
        ADD (program, "--headless", "--convert-to", ext, "--outdir", job->temp_dir, input);
    }
    else if (target->kind == KIND_PICTURE && g_strcmp0 (program, magick ()) == 0)
    {
        /* The first frame or page, turned as the camera held it; no
         * transparency in formats without it. */
        g_ptr_array_add (argv, g_strdup (program));
        g_ptr_array_add (argv, g_strdup_printf ("%s[0]", input));
        ADD ("-auto-orient");
        if (g_str_equal (ext, "jpg") || g_str_equal (ext, "pdf"))
        {
            ADD ("-background", "white", "-alpha", "remove", "-alpha", "off");
        }
        if (g_str_equal (ext, "jpg") || g_str_equal (ext, "webp") || g_str_equal (ext, "avif"))
        {
            ADD ("-quality", "90");
        }
        g_ptr_array_add (argv, g_strdup (output));
    }
    else
    {
        ADD (program, "-hide_banner", "-nostdin", "-nostats", "-progress", "pipe:1", "-i", input);
        if (target->kind == KIND_RESIZE)
        {
            g_autofree char *scale = g_strdup_printf ("scale='min(%u,iw)':'min(%u,ih)':force_original_aspect_ratio=decrease",
                                                      target->size, target->size);

            ADD ("-vf", scale, "-frames:v", "1", "-update", "1");
        }
        else if (target->kind == KIND_PICTURE)
        {
            ADD ("-frames:v", "1");
        }
        else if (g_str_equal (target->id, "video-mp4"))
        {
            ADD ("-c:v", "libx264", "-crf", "20", "-preset", "medium", "-pix_fmt", "yuv420p",
                 "-vf", "scale=trunc(iw/2)*2:trunc(ih/2)*2",
                 "-c:a", "aac", "-b:a", "192k", "-movflags", "+faststart");
        }
        else if (g_str_equal (target->id, "video-webm"))
        {
            ADD ("-c:v", "libvpx-vp9", "-crf", "32", "-b:v", "0", "-row-mt", "1", "-c:a", "libopus", "-b:a", "128k");
        }
        else if (g_str_equal (target->id, "video-gif"))
        {
            ADD ("-an", "-vf",
                 "fps=12,scale='min(720,iw)':-2:flags=lanczos,split[a][b];[a]palettegen[p];[b][p]paletteuse",
                 "-loop", "0");
        }
        else if (g_str_equal (ext, "mp3"))
        {
            ADD ("-vn", "-c:a", "libmp3lame", "-q:a", "2");
        }
        else if (g_str_equal (ext, "m4a"))
        {
            ADD ("-vn", "-c:a", "aac", "-b:a", "192k");
        }
        else if (g_str_equal (ext, "opus"))
        {
            ADD ("-vn", "-c:a", "libopus", "-b:a", "128k");
        }
        else if (g_str_equal (ext, "flac"))
        {
            ADD ("-vn", "-c:a", "flac");
        }
        else if (g_str_equal (ext, "wav"))
        {
            ADD ("-vn", "-c:a", "pcm_s16le");
        }
        /* The name is free (checked just now); don't ask. */
        ADD ("-n", output);
    }
#undef ADD

    g_ptr_array_add (argv, NULL);
    return argv;
}

static void
set_progress (Job    *job,
              double  fraction)
{
    nautilus_progress_info_set_progress (job->info, job->index + CLAMP (fraction, 0, 1), job->n);
}

static double
parse_time (const char *text)
{
    int h, m;
    double s;

    if (sscanf (text, "%d:%d:%lf", &h, &m, &s) == 3)
    {
        return h * 3600.0 + m * 60.0 + s;
    }
    return 0;
}

static void read_line (Job *job);

static void
on_line (GObject      *source,
         GAsyncResult *result,
         gpointer      user_data)
{
    g_autoptr (GError) error = NULL;
    g_autofree char *line = g_data_input_stream_read_line_finish (G_DATA_INPUT_STREAM (source), result, NULL, &error);
    Job *job = user_data;
    const char *found;

    /* Cancelled once the program ends: the job may be gone by now. */
    if (line == NULL || g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        return;
    }

    if ((found = strstr (line, "Duration: ")) != NULL && job->duration <= 0)
    {
        job->duration = parse_time (found + strlen ("Duration: "));
    }
    else if (g_str_has_prefix (line, "out_time_us=") && job->duration > 0)
    {
        double seconds = g_ascii_strtod (line + strlen ("out_time_us="), NULL) / 1e6;

        set_progress (job, seconds / job->duration);
    }
    else if (strchr (line, '=') == NULL || strchr (line, ' ') != NULL)
    {
        /* Not a progress line: keep it for the error message. */
        g_queue_push_tail (job->last_lines, g_strdup (line));
        while (g_queue_get_length (job->last_lines) > 4)
        {
            g_free (g_queue_pop_head (job->last_lines));
        }
    }

    read_line (job);
}

static void
read_line (Job *job)
{
    g_data_input_stream_read_line_async (job->output, G_PRIORITY_DEFAULT, job->reading, on_line, job);
}

static void
remove_temp_dir (Job *job)
{
    g_autoptr (GDir) dir = NULL;
    const char *name;

    if (job->temp_dir == NULL)
    {
        return;
    }
    dir = g_dir_open (job->temp_dir, 0, NULL);
    while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    {
        g_autofree char *path = g_build_filename (job->temp_dir, name, NULL);

        g_remove (path);
    }
    g_rmdir (job->temp_dir);
    g_clear_pointer (&job->temp_dir, g_free);
}

static void
note_error (Job          *job,
            NautilusFile *file,
            const char   *message)
{
    if (job->errors->len > 0)
    {
        g_string_append_c (job->errors, '\n');
    }
    g_string_append_printf (job->errors, "%s: %s", nautilus_file_get_display_name (file), message);
}

static void
on_process_done (GObject      *source,
                 GAsyncResult *result,
                 gpointer      user_data)
{
    Job *job = user_data;
    NautilusFile *file = job->current->data;
    g_autoptr (GError) error = NULL;
    gboolean ok = g_subprocess_wait_check_finish (G_SUBPROCESS (source), result, &error);

    if (ok && job->target->kind == KIND_DOCUMENT)
    {
        /* LibreOffice named it after the original, in the temporary folder. */
        g_autoptr (GFile) location = nautilus_file_get_location (file);
        g_autofree char *name = g_file_get_basename (location);
        char *dot = strrchr (name, '.');
        g_autofree char *written = NULL;
        g_autoptr (GFile) from = NULL;

        if (dot != NULL && dot != name)
        {
            *dot = '\0';
        }
        written = g_strdup_printf ("%s/%s.%s", job->temp_dir, name, job->target->extension);
        from = g_file_new_for_path (written);
        ok = g_file_move (from, job->destination, G_FILE_COPY_NONE, NULL, NULL, NULL, &error);
    }

    if (ok && job->target->kind == KIND_ROTATE)
    {
        g_autoptr (GFile) location = nautilus_file_get_location (file);

        ok = g_file_move (job->destination, location, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &error);
    }

    if (!ok)
    {
        /* Nothing half-written left behind. */
        if (job->target->kind != KIND_DOCUMENT)
        {
            g_file_delete (job->destination, NULL, NULL);
        }
        if (!g_cancellable_is_cancelled (job->cancellable))
        {
            const char *last = g_queue_peek_tail (job->last_lines);

            note_error (job, file, last != NULL ? last : (error != NULL ? error->message : _("Failed")));
        }
    }
    else
    {
        job->done++;
    }

    remove_temp_dir (job);
    g_cancellable_cancel (job->reading);
    g_clear_object (&job->reading);
    g_clear_object (&job->process);
    g_clear_object (&job->output);
    g_clear_object (&job->destination);
    job->current = job->current->next;
    job->index++;
    job_next (job);
}

static void
job_finish (Job *job)
{
    GtkRoot *root = job->parent != NULL ? gtk_widget_get_root (job->parent) : NULL;

    nautilus_progress_info_set_progress (job->info, 1, 1);
    nautilus_progress_info_finish (job->info);

    if (job->errors->len > 0 && root != NULL)
    {
        AdwDialog *dialog = adw_alert_dialog_new (_("Some Files Could Not Be Converted"), job->errors->str);

        adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "close", _("_Close"));
        adw_dialog_present (dialog, GTK_WIDGET (root));
    }
    else if (job->done > 0 && NAUTILUS_IS_WINDOW (root))
    {
        g_autofree char *title = job->target->kind == KIND_ROTATE
                                 ? g_strdup_printf (ngettext ("Rotated %u file", "Rotated %u files", job->done),
                                                    job->done)
                                 : g_strdup_printf (ngettext ("Converted %u file", "Converted %u files", job->done),
                                                    job->done);

        nautilus_window_show_toast (NAUTILUS_WINDOW (root), adw_toast_new (title));
    }

    if (job->done_func != NULL && job->parent != NULL && job->done > 0)
    {
        job->done_func (job->parent);
    }
    job_free (job);
}

static void
job_next (Job *job)
{
    NautilusFile *file;
    g_autoptr (GFile) location = NULL;
    g_autofree char *input = NULL;
    g_autofree char *output = NULL;
    g_autoptr (GPtrArray) argv = NULL;
    g_autoptr (GError) error = NULL;
    g_autoptr (GSubprocessLauncher) launcher = NULL;

    if (job->current == NULL || g_cancellable_is_cancelled (job->cancellable))
    {
        job_finish (job);
        return;
    }

    file = job->current->data;
    location = nautilus_file_get_location (file);
    input = g_file_get_path (location);
    {
        g_autofree char *extension = extension_for (job->target, file);

        if (job->target->kind == KIND_ROTATE)
        {
            /* Written beside, then put in the original's place. */
            g_autoptr (GFile) parent = g_file_get_parent (location);
            g_autofree char *name = g_file_get_basename (location);
            g_autofree char *temp = g_strdup_printf (".%s.mako-rotate-%u.%s", name, g_random_int (), extension);

            job->destination = g_file_get_child (parent, temp);
        }
        else
        {
            job->destination = free_destination (file, extension,
                                                 job->target->suffix != NULL ? _(job->target->suffix) : NULL);
        }
    }
    job->duration = 0;

    {
        gboolean resize = job->target->kind == KIND_RESIZE;
        gboolean rotate = job->target->kind == KIND_ROTATE;
        g_autofree char *extension = extension_for (job->target, file);
        g_autofree char *to = g_utf8_strup (extension, -1);
        g_autofree char *status = rotate
                                  ? g_strdup_printf (_("Rotating “%s”"), nautilus_file_get_display_name (file))
                                  : resize
                                  ? g_strdup_printf (_("Resizing “%s”"), nautilus_file_get_display_name (file))
                                  : g_strdup_printf (_("Converting “%s” to %s"),
                                                     nautilus_file_get_display_name (file), to);
        g_autofree char *details = g_strdup_printf (_("%u of %u"), job->index + 1, job->n);
        g_autofree char *short_status = rotate ? g_strdup (_("Rotating"))
                                        : resize ? g_strdup (_("Resizing pictures"))
                                        : g_strdup_printf (_("Converting to %s"), to);

        nautilus_progress_info_set_status (job->info, status, short_status);
        nautilus_progress_info_set_details (job->info, details);
        set_progress (job, 0);
    }

    if (input == NULL || job->destination == NULL)
    {
        note_error (job, file, _("No place for the new file"));
        g_clear_object (&job->destination);
        job->current = job->current->next;
        job->index++;
        job_next (job);
        return;
    }

    output = g_file_get_path (job->destination);
    if (job->target->kind == KIND_DOCUMENT)
    {
        job->temp_dir = g_dir_make_tmp ("mako-convert-XXXXXX", NULL);
    }
    argv = command_for (job, input, output);

    launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    job->process = g_subprocess_launcher_spawnv (launcher, (const char * const *) argv->pdata, &error);
    if (job->process == NULL)
    {
        note_error (job, file, error->message);
        g_clear_object (&job->destination);
        remove_temp_dir (job);
        job->current = job->current->next;
        job->index++;
        job_next (job);
        return;
    }

    job->output = g_data_input_stream_new (g_subprocess_get_stdout_pipe (job->process));
    job->reading = g_cancellable_new ();
    read_line (job);
    g_subprocess_wait_check_async (job->process, NULL, on_process_done, job);
}

static void
on_cancelled (GCancellable *cancellable,
              Job          *job)
{
    if (job->process != NULL)
    {
        g_subprocess_force_exit (job->process);
    }
}

void
nautilus_convert_run (GList      *files,
                      const char *id,
                      GtkWidget  *parent)
{
    nautilus_convert_run_full (files, id, parent, NULL);
}

void
nautilus_convert_run_full (GList              *files,
                           const char         *id,
                           GtkWidget          *parent,
                           NautilusConvertDone done)
{
    const Target *target = find_target (id);
    Job *job;

    if (target == NULL || files == NULL || program_for (target) == NULL)
    {
        return;
    }

    job = g_new0 (Job, 1);
    job->target = target;
    job->files = nautilus_file_list_copy (files);
    job->current = job->files;
    job->n = g_list_length (job->files);
    job->last_lines = g_queue_new ();
    job->errors = g_string_new (NULL);
    g_set_weak_pointer (&job->parent, parent);
    job->done_func = done;

    job->info = nautilus_progress_info_new ();
    job->cancellable = g_object_ref (nautilus_progress_info_get_cancellable (job->info));
    job->cancelled_id = g_cancellable_connect (job->cancellable, G_CALLBACK (on_cancelled), job, NULL);
    nautilus_progress_info_start (job->info);

    job_next (job);
}
