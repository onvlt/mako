/*
 * nautilus-preview-formats.c: formats Quick Look shows by other means
 *
 * iWork documents (Keynote, Pages, Numbers) are zips with a picture of
 * the first page; icon files (.icns) hold PNG or JPEG 2000 images at
 * several sizes; camera raw files carry a camera-made JPEG next to the
 * sensor data, read here with LibRaw (opened at run time, so Mako runs
 * without it). The bytes go to glycin, which decodes them sandboxed like
 * any other picture.
 *
 * E-books (EPUB) give their cover picture, found through the package
 * file the way readers find it.
 *
 * Binary property lists become XML for the text preview.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nautilus-preview-formats.h"

#include <archive.h>
#include <archive_entry.h>
#include <gmodule.h>
#include <stdio.h>
#include <string.h>

#define MAX_EMBEDDED (256 * 1024 * 1024)

/* ------------------------------------------------------------ Kinds */

typedef enum
{
    KIND_NONE,
    KIND_IWORK,
    KIND_ICNS,
    KIND_RAW,
    KIND_EPUB,
} Kind;

static gboolean
name_has_suffix (const char *name,
                 const char *suffix)
{
    g_autofree char *folded = name != NULL ? g_ascii_strdown (name, -1) : NULL;

    return folded != NULL && g_str_has_suffix (folded, suffix);
}

static Kind
kind_of (const char *mime_type,
         const char *name)
{
    static const char *iwork[] =
    {
        "application/vnd.apple.keynote", "application/vnd.apple.pages", "application/vnd.apple.numbers",
        "application/x-iwork-keynote-sffkey", "application/x-iwork-pages-sffpages",
        "application/x-iwork-numbers-sffnumbers",
    };

    if (mime_type == NULL)
    {
        return KIND_NONE;
    }
    for (guint i = 0; i < G_N_ELEMENTS (iwork); i++)
    {
        if (g_content_type_is_a (mime_type, iwork[i]))
        {
            return KIND_IWORK;
        }
    }
    /* Zips by name, where the MIME database doesn't know iWork. */
    if (g_content_type_is_a (mime_type, "application/zip") &&
        (name_has_suffix (name, ".key") || name_has_suffix (name, ".pages") ||
         name_has_suffix (name, ".numbers")))
    {
        return KIND_IWORK;
    }
    if (g_content_type_equals (mime_type, "image/x-icns") || name_has_suffix (name, ".icns"))
    {
        return KIND_ICNS;
    }
    if (g_content_type_is_a (mime_type, "image/x-dcraw"))
    {
        return KIND_RAW;
    }
    if (g_content_type_is_a (mime_type, "application/epub+zip") ||
        (g_content_type_is_a (mime_type, "application/zip") && name_has_suffix (name, ".epub")))
    {
        return KIND_EPUB;
    }

    return KIND_NONE;
}

static gboolean raw_load (void);

gboolean
nautilus_preview_formats_embedded (const char *mime_type,
                                   const char *name)
{
    Kind kind = kind_of (mime_type, name);

    return kind == KIND_IWORK || kind == KIND_ICNS || kind == KIND_EPUB || (kind == KIND_RAW && raw_load ());
}

/* ------------------------------------------------------------ iWork */

static int
iwork_rank (const char *path)
{
    /* Best first: the full-size page, then the older and smaller ones. */
    static const char *names[] =
    {
        "preview.jpg", "quicklook/preview.jpg", "quicklook/thumbnail.jpg",
        "preview-web.jpg", "quicklook/thumbnail.png", "preview-micro.jpg",
    };
    g_autofree char *folded = g_ascii_strdown (path, -1);

    for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    {
        if (strcmp (folded, names[i]) == 0)
        {
            return i;
        }
    }

    return -1;
}

static GBytes *
iwork_extract (const char  *path,
               GError     **error)
{
    struct archive *zip = archive_read_new ();
    struct archive_entry *entry;
    g_autoptr (GBytes) best = NULL;
    int best_rank = G_MAXINT;

    archive_read_support_format_zip (zip);
    if (archive_read_open_filename (zip, path, 64 * 1024) != ARCHIVE_OK)
    {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", archive_error_string (zip));
        archive_read_free (zip);
        return NULL;
    }

    while (archive_read_next_header (zip, &entry) == ARCHIVE_OK)
    {
        int rank = iwork_rank (archive_entry_pathname (entry));
        gint64 size = archive_entry_size (entry);
        g_autoptr (GByteArray) data = NULL;
        char buffer[64 * 1024];
        la_ssize_t got;

        if (rank < 0 || rank >= best_rank || size > MAX_EMBEDDED)
        {
            continue;
        }

        data = g_byte_array_sized_new (size > 0 ? size : 64 * 1024);
        while ((got = archive_read_data (zip, buffer, sizeof buffer)) > 0 && data->len <= MAX_EMBEDDED)
        {
            g_byte_array_append (data, (guint8 *) buffer, got);
        }
        if (got == 0 && data->len > 0)
        {
            g_clear_pointer (&best, g_bytes_unref);
            best = g_byte_array_free_to_bytes (g_steal_pointer (&data));
            best_rank = rank;
        }
        if (best_rank == 0)
        {
            break;
        }
    }

    archive_read_free (zip);

    if (best == NULL)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No preview in the document");
    }

    return g_steal_pointer (&best);
}

/* ------------------------------------------------------------- Icons */

static guint
read_u16 (const guint8 *p,
          gboolean      big)
{
    return big ? (p[0] << 8) | p[1] : (p[1] << 8) | p[0];
}

static guint32
read_u32 (const guint8 *p,
          gboolean      big)
{
    return big ? ((guint32) p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]
               : ((guint32) p[3] << 24) | (p[2] << 16) | (p[1] << 8) | p[0];
}


static GBytes *
icns_extract (GBytes  *file,
              GError **error)
{
    gsize size;
    const guint8 *data = g_bytes_get_data (file, &size);
    gsize best_offset = 0, best_size = 0;

    if (size < 8 || memcmp (data, "icns", 4) != 0)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Not an icon file");
        return NULL;
    }

    /* Entries: four-letter type, big-endian length including this header,
     * then the image. The big sizes are PNG or JPEG 2000 files as is. */
    for (gsize at = 8; at + 8 <= size;)
    {
        guint32 length = read_u32 (data + at + 4, TRUE);
        const guint8 *image = data + at + 8;
        gsize image_size;

        if (length < 8 || length > size - at)
        {
            break;
        }
        image_size = length - 8;
        if (image_size > best_size && image_size >= 12 &&
            (memcmp (image, "\x89PNG", 4) == 0 || memcmp (image, "\0\0\0\x0cjP  ", 8) == 0))
        {
            best_offset = at + 8;
            best_size = image_size;
        }
        at += length;
    }

    if (best_size == 0)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No large image in the icon file");
        return NULL;
    }

    return g_bytes_new_from_bytes (file, best_offset, best_size);
}

/* --------------------------------------------------------------- Raw */

typedef struct
{
    int type;                  /* 1 JPEG, 2 bitmap */
    gushort height;
    gushort width;
    gushort colors;
    gushort bits;
    guint data_size;
    guint8 data[1];
} RawImage;                    /* libraw_processed_image_t */

static struct
{
    gboolean tried;
    gboolean ok;
    void *(*init) (unsigned int flags);
    int (*open_file) (void *raw, const char *path);
    int (*unpack_thumb) (void *raw);
    RawImage *(*make_mem_thumb) (void *raw, int *error);
    void (*clear_mem) (RawImage *image);
    void (*close) (void *raw);
} libraw;

static gboolean
raw_load (void)
{
    static GMutex lock;
    static const char *names[] =
    {
        "libraw_r.so.23", "libraw_r.so.24", "libraw_r.so.25", "libraw_r.so.22", "libraw_r.so.20",
    };
    GModule *module = NULL;
    g_autoptr (GMutexLocker) locker = g_mutex_locker_new (&lock);

    if (libraw.tried)
    {
        return libraw.ok;
    }
    libraw.tried = TRUE;

    for (guint i = 0; i < G_N_ELEMENTS (names) && module == NULL; i++)
    {
        module = g_module_open (names[i], G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
    }
    if (module == NULL)
    {
        g_debug ("No LibRaw: %s", g_module_error ());
        return FALSE;
    }

    libraw.ok = g_module_symbol (module, "libraw_init", (gpointer *) &libraw.init) &&
                g_module_symbol (module, "libraw_open_file", (gpointer *) &libraw.open_file) &&
                g_module_symbol (module, "libraw_unpack_thumb", (gpointer *) &libraw.unpack_thumb) &&
                g_module_symbol (module, "libraw_dcraw_make_mem_thumb", (gpointer *) &libraw.make_mem_thumb) &&
                g_module_symbol (module, "libraw_dcraw_clear_mem", (gpointer *) &libraw.clear_mem) &&
                g_module_symbol (module, "libraw_close", (gpointer *) &libraw.close);
    if (libraw.ok)
    {
        g_module_make_resident (module);
    }
    else
    {
        g_module_close (module);
    }

    return libraw.ok;
}

/* The Orientation tag of a TIFF structure's first directory, 0 if none.
 * Raw files are mostly TIFF underneath (Panasonic and Olympus with their
 * own magic numbers), and so is a JPEG's Exif block. */
static guint
tiff_orientation (const guint8 *data,
                  gsize         size)
{
    gboolean big;
    guint32 ifd;
    guint count;

    if (size < 8 || !((data[0] == 'I' && data[1] == 'I') || (data[0] == 'M' && data[1] == 'M')))
    {
        return 0;
    }
    big = data[0] == 'M';
    ifd = read_u32 (data + 4, big);
    if (ifd < 8 || ifd > size - 2)
    {
        return 0;
    }
    count = read_u16 (data + ifd, big);
    for (guint i = 0; i < count && ifd + 2 + 12 * (i + 1) <= size; i++)
    {
        const guint8 *tag = data + ifd + 2 + 12 * i;

        if (read_u16 (tag, big) == 0x0112)
        {
            guint value = read_u16 (tag + 8, big);

            return value >= 1 && value <= 8 ? value : 0;
        }
    }

    return 0;
}

/* The orientation a JPEG states itself, 0 if it says none. */
static guint
jpeg_orientation (const guint8 *data,
                  gsize         size)
{
    gsize at = 2;

    while (at + 4 <= size && data[at] == 0xff)
    {
        guint marker = data[at + 1];
        guint length = (data[at + 2] << 8) | data[at + 3];

        if (marker == 0xda || length < 2 || at + 2 + length > size)
        {
            break;
        }
        if (marker == 0xe1 && length > 8 && memcmp (data + at + 4, "Exif\0\0", 6) == 0)
        {
            return tiff_orientation (data + at + 10, length - 8);
        }
        at += 2 + length;
    }

    return 0;
}

/* The JPEG with a minimal Exif block stating the orientation, so glycin
 * turns the picture (and reports its turned size). */
static GBytes *
jpeg_with_orientation (const guint8 *data,
                       gsize         size,
                       guint         orientation)
{
    guint8 exif[36] =
    {
        0xff, 0xe1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
        'M', 'M', 0x00, 0x2a, 0x00, 0x00, 0x00, 0x08,
        0x00, 0x01,
        0x01, 0x12, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00, orientation, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
    };
    gsize at = 2;
    GByteArray *out = g_byte_array_sized_new (size + sizeof exif);

    /* After a JFIF header, where Exif readers expect it. */
    if (size > 6 && data[2] == 0xff && data[3] == 0xe0)
    {
        at = MIN (size, 4 + (gsize) ((data[4] << 8) | data[5]));
    }
    g_byte_array_append (out, data, at);
    g_byte_array_append (out, exif, sizeof exif);
    g_byte_array_append (out, data + at, size - at);

    return g_byte_array_free_to_bytes (out);
}

static GBytes *
raw_extract (const char  *path,
             GError     **error)
{
    void *raw;
    RawImage *image;
    int status = 0;
    GBytes *bytes = NULL;
    guint orientation = 0;

    if (!raw_load ())
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "LibRaw is not installed");
        return NULL;
    }

    /* The camera's orientation, from the file's own TIFF header. */
    {
        FILE *file = fopen (path, "rb");

        if (file != NULL)
        {
            g_autofree guint8 *head = g_malloc (1024 * 1024);
            gsize got = fread (head, 1, 1024 * 1024, file);

            fclose (file);
            if (got >= 4 && head[0] == 'I' && head[1] == 'I' && (head[2] == 0x55 || head[2] == 'R'))
            {
                head[2] = 42;          /* Panasonic RW2, Olympus ORF */
            }
            orientation = tiff_orientation (head, got);
        }
    }

    raw = libraw.init (0);
    if (raw == NULL)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "LibRaw failed to start");
        return NULL;
    }
    if (libraw.open_file (raw, path) != 0 || libraw.unpack_thumb (raw) != 0 ||
        (image = libraw.make_mem_thumb (raw, &status)) == NULL)
    {
        libraw.close (raw);
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No preview in the raw file");
        return NULL;
    }

    if (image->type == 1)
    {
        if (orientation > 1 && jpeg_orientation (image->data, image->data_size) == 0)
        {
            bytes = jpeg_with_orientation (image->data, image->data_size, orientation);
        }
        else
        {
            bytes = g_bytes_new (image->data, image->data_size);
        }
    }
    else if (image->type == 2 && image->bits == 8 && (image->colors == 3 || image->colors == 1) &&
             image->data_size >= (gsize) image->width * image->height * image->colors)
    {
        g_autofree char *header = g_strdup_printf ("P%c\n%u %u\n255\n", image->colors == 3 ? '6' : '5',
                                                   image->width, image->height);
        GByteArray *out = g_byte_array_sized_new (strlen (header) + image->data_size);

        g_byte_array_append (out, (guint8 *) header, strlen (header));
        g_byte_array_append (out, image->data, (gsize) image->width * image->height * image->colors);
        bytes = g_byte_array_free_to_bytes (out);
    }
    else
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Unsupported raw preview");
    }

    libraw.clear_mem (image);
    libraw.close (raw);

    return bytes;
}

/* ------------------------------------------------------------- E-books */

#define EPUB_TEXT_LIMIT (4 * 1024 * 1024)

/* The entries named in @wanted (path -> NULL), read in one pass over the
 * zip; their bytes replace the NULLs. With @names, every entry's path is
 * added to it too. */
static gboolean
zip_read_entries (const char  *path,
                  GHashTable  *wanted,
                  gboolean   (*also) (const char *name),
                  GHashTable  *names,
                  gsize        limit,
                  GError     **error)
{
    struct archive *zip = archive_read_new ();
    struct archive_entry *entry;

    archive_read_support_format_zip (zip);
    if (archive_read_open_filename (zip, path, 64 * 1024) != ARCHIVE_OK)
    {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", archive_error_string (zip));
        archive_read_free (zip);
        return FALSE;
    }

    while (archive_read_next_header (zip, &entry) == ARCHIVE_OK)
    {
        const char *name = archive_entry_pathname (entry);
        gint64 size = archive_entry_size (entry);
        g_autoptr (GByteArray) data = NULL;
        char buffer[64 * 1024];
        la_ssize_t got;

        if (name == NULL)
        {
            continue;
        }
        if (names != NULL)
        {
            g_hash_table_add (names, g_strdup (name));
        }
        if (!g_hash_table_contains (wanted, name) && (also == NULL || !also (name)))
        {
            continue;
        }
        if (size > (gint64) limit)
        {
            continue;
        }

        data = g_byte_array_sized_new (size > 0 ? size : 64 * 1024);
        while ((got = archive_read_data (zip, buffer, sizeof buffer)) > 0 && data->len <= limit)
        {
            g_byte_array_append (data, (guint8 *) buffer, got);
        }
        if (got == 0)
        {
            g_hash_table_insert (wanted, g_strdup (name), g_byte_array_free_to_bytes (g_steal_pointer (&data)));
        }
    }

    archive_read_free (zip);
    return TRUE;
}

static gboolean
is_package_file (const char *name)
{
    return g_str_has_suffix (name, ".opf") || strcmp (name, "META-INF/container.xml") == 0;
}

/* A link inside the book, made a path in the zip: relative to @base,
 * percent-decoded, without "." and "..", fragment dropped. */
static char *
epub_resolve (const char *base,
              const char *href)
{
    g_autofree char *plain = g_strndup (href, strcspn (href, "#?"));
    g_autofree char *decoded = g_uri_unescape_string (plain, NULL);
    g_autofree char *joined = NULL;
    g_auto (GStrv) parts = NULL;
    g_autoptr (GPtrArray) kept = g_ptr_array_new ();

    if (decoded == NULL)
    {
        decoded = g_strdup (plain);
    }
    joined = (decoded[0] == '/' || base == NULL || base[0] == '\0')
             ? g_strdup (decoded)
             : g_strconcat (base, "/", decoded, NULL);
    parts = g_strsplit (joined, "/", -1);
    for (guint i = 0; parts[i] != NULL; i++)
    {
        if (parts[i][0] == '\0' || strcmp (parts[i], ".") == 0)
        {
            continue;
        }
        if (strcmp (parts[i], "..") == 0)
        {
            if (kept->len > 0)
            {
                g_ptr_array_remove_index (kept, kept->len - 1);
            }
            continue;
        }
        g_ptr_array_add (kept, parts[i]);
    }
    g_ptr_array_add (kept, NULL);

    return g_strjoinv ("/", (char **) kept->pdata);
}

static char *
epub_folder_of (const char *path)
{
    const char *slash = strrchr (path, '/');

    return slash != NULL ? g_strndup (path, slash - path) : g_strdup ("");
}

typedef struct
{
    char *rootfile;
    char *cover_href;       /* manifest item with properties="cover-image" */
    char *cover_id;         /* <meta name="cover" content="ID"> */
    char *cover_page;       /* <reference type="cover"> in the guide */
    char *cover_named;      /* an image item called "cover" */
    GHashTable *items;      /* id -> href */
} EpubPackage;

static const char *
local_name (const char *name)
{
    const char *colon = strrchr (name, ':');

    return colon != NULL ? colon + 1 : name;
}

static const char *
attribute (const char  *wanted,
           const char **names,
           const char **values)
{
    for (guint i = 0; names[i] != NULL; i++)
    {
        if (g_ascii_strcasecmp (local_name (names[i]), wanted) == 0)
        {
            return values[i];
        }
    }
    return NULL;
}

static void
epub_start_element (GMarkupParseContext  *context,
                    const char           *element,
                    const char          **names,
                    const char          **values,
                    gpointer              user_data,
                    GError              **error)
{
    EpubPackage *package = user_data;
    const char *name = local_name (element);

    if (strcmp (name, "rootfile") == 0 && package->rootfile == NULL)
    {
        const char *full_path = attribute ("full-path", names, values);

        package->rootfile = full_path != NULL ? epub_resolve (NULL, full_path) : NULL;
    }
    else if (strcmp (name, "meta") == 0 && package->cover_id == NULL)
    {
        if (g_strcmp0 (attribute ("name", names, values), "cover") == 0)
        {
            package->cover_id = g_strdup (attribute ("content", names, values));
        }
    }
    else if (strcmp (name, "item") == 0)
    {
        const char *id = attribute ("id", names, values);
        const char *href = attribute ("href", names, values);
        const char *properties = attribute ("properties", names, values);
        const char *media_type = attribute ("media-type", names, values);

        if (id == NULL || href == NULL)
        {
            return;
        }
        g_hash_table_replace (package->items, g_strdup (id), g_strdup (href));
        if (properties != NULL && strstr (properties, "cover-image") != NULL && package->cover_href == NULL)
        {
            package->cover_href = g_strdup (href);
        }
        if (package->cover_named == NULL && media_type != NULL && g_str_has_prefix (media_type, "image/"))
        {
            g_autofree char *lower_id = g_ascii_strdown (id, -1);
            g_autofree char *lower_href = g_ascii_strdown (href, -1);

            if (strstr (lower_id, "cover") != NULL || strstr (lower_href, "cover") != NULL)
            {
                package->cover_named = g_strdup (href);
            }
        }
    }
    else if (strcmp (name, "reference") == 0 && package->cover_page == NULL)
    {
        if (g_strcmp0 (attribute ("type", names, values), "cover") == 0)
        {
            package->cover_page = g_strdup (attribute ("href", names, values));
        }
    }
}

/* Reads what it can: a malformed file keeps what came before the error. */
static void
epub_parse (GBytes      *bytes,
            EpubPackage *package)
{
    static const GMarkupParser parser = { epub_start_element, NULL, NULL, NULL, NULL };
    g_autoptr (GMarkupParseContext) context = NULL;
    gsize size;
    const char *data = g_bytes_get_data (bytes, &size);

    context = g_markup_parse_context_new (&parser, G_MARKUP_IGNORE_QUALIFIED, package, NULL);
    if (g_markup_parse_context_parse (context, data, size, NULL))
    {
        g_markup_parse_context_end_parse (context, NULL);
    }
}

/* The first picture on a cover page, found by looking at the markup
 * rather than parsing it (pages often use HTML entities XML refuses). */
static char *
epub_page_image (GBytes *bytes)
{
    gsize size;
    const char *data = g_bytes_get_data (bytes, &size);
    g_autofree char *text = g_strndup (data, size);
    g_autofree char *lower = g_ascii_strdown (text, -1);
    const char *tags[] = { "<img", "<image", "<svg:image" };

    for (const char *at = lower; at != NULL && *at != '\0';)
    {
        const char *found = NULL;

        for (guint i = 0; i < G_N_ELEMENTS (tags); i++)
        {
            const char *hit = strstr (at, tags[i]);

            if (hit != NULL && (found == NULL || hit < found))
            {
                found = hit;
            }
        }
        if (found == NULL)
        {
            break;
        }

        const char *end = strchr (found, '>');
        const char *attrs[] = { "src=", "xlink:href=", "href=" };

        for (guint i = 0; i < G_N_ELEMENTS (attrs) && end != NULL; i++)
        {
            const char *a = g_strstr_len (found, end - found, attrs[i]);

            if (a != NULL)
            {
                const char *value = a + strlen (attrs[i]);
                char quote = *value;

                if (quote == '"' || quote == '\'')
                {
                    const char *close = strchr (value + 1, quote);

                    if (close != NULL)
                    {
                        gsize offset = (value + 1) - lower;

                        return g_strndup (text + offset, close - (value + 1));
                    }
                }
            }
        }
        at = end;
    }
    return NULL;
}

static GBytes *
epub_extract (const char  *path,
              GError     **error)
{
    g_autoptr (GHashTable) entries = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                            (GDestroyNotify) g_bytes_unref);
    g_autoptr (GHashTable) names = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    g_autoptr (GHashTable) items = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
    EpubPackage package = { .items = items };
    g_autofree char *base = NULL;
    g_autofree char *cover = NULL;
    GBytes *bytes;
    GHashTableIter iter;
    gpointer key;

    /* First pass: the package files and the list of entries. */
    if (!zip_read_entries (path, entries, is_package_file, names, EPUB_TEXT_LIMIT, error))
    {
        return NULL;
    }

    bytes = g_hash_table_lookup (entries, "META-INF/container.xml");
    if (bytes != NULL)
    {
        epub_parse (bytes, &package);
    }
    if (package.rootfile == NULL || g_hash_table_lookup (entries, package.rootfile) == NULL)
    {
        g_clear_pointer (&package.rootfile, g_free);
        g_hash_table_iter_init (&iter, entries);
        while (g_hash_table_iter_next (&iter, &key, NULL))
        {
            if (g_str_has_suffix (key, ".opf"))
            {
                package.rootfile = g_strdup (key);
                break;
            }
        }
    }
    if (package.rootfile != NULL)
    {
        epub_parse (g_hash_table_lookup (entries, package.rootfile), &package);
        base = epub_folder_of (package.rootfile);
    }

    /* The cover, best source first. */
    if (package.cover_href != NULL)
    {
        cover = epub_resolve (base, package.cover_href);
    }
    if ((cover == NULL || !g_hash_table_contains (names, cover)) && package.cover_id != NULL)
    {
        const char *href = g_hash_table_lookup (items, package.cover_id);

        g_free (cover);
        cover = epub_resolve (base, href != NULL ? href : package.cover_id);
    }
    if ((cover == NULL || !g_hash_table_contains (names, cover)) && package.cover_page != NULL)
    {
        g_autofree char *page = epub_resolve (base, package.cover_page);
        g_autoptr (GHashTable) wanted = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                               (GDestroyNotify) g_bytes_unref);

        g_hash_table_insert (wanted, g_strdup (page), NULL);
        if (zip_read_entries (path, wanted, NULL, NULL, EPUB_TEXT_LIMIT, NULL) &&
            (bytes = g_hash_table_lookup (wanted, page)) != NULL)
        {
            g_autofree char *src = epub_page_image (bytes);
            g_autofree char *page_folder = epub_folder_of (page);

            if (src != NULL)
            {
                g_free (cover);
                cover = epub_resolve (page_folder, src);
            }
        }
    }
    if ((cover == NULL || !g_hash_table_contains (names, cover)) && package.cover_named != NULL)
    {
        g_free (cover);
        cover = epub_resolve (base, package.cover_named);
    }
    if (cover == NULL || !g_hash_table_contains (names, cover))
    {
        /* Last try: an image in the zip whose name says cover. */
        g_clear_pointer (&cover, g_free);
        g_hash_table_iter_init (&iter, names);
        while (g_hash_table_iter_next (&iter, &key, NULL))
        {
            g_autofree char *lower = g_ascii_strdown (key, -1);

            if (strstr (lower, "cover") != NULL &&
                (g_str_has_suffix (lower, ".jpg") || g_str_has_suffix (lower, ".jpeg") ||
                 g_str_has_suffix (lower, ".png") || g_str_has_suffix (lower, ".gif") ||
                 g_str_has_suffix (lower, ".webp")))
            {
                cover = g_strdup (key);
                break;
            }
        }
    }

    g_free (package.rootfile);
    g_free (package.cover_href);
    g_free (package.cover_id);
    g_free (package.cover_page);
    g_free (package.cover_named);

    if (cover == NULL)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No cover in the book");
        return NULL;
    }

    /* Second pass: the picture. */
    g_autoptr (GHashTable) wanted = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                           (GDestroyNotify) g_bytes_unref);

    g_hash_table_insert (wanted, g_strdup (cover), NULL);
    if (!zip_read_entries (path, wanted, NULL, NULL, MAX_EMBEDDED, error))
    {
        return NULL;
    }
    bytes = g_hash_table_lookup (wanted, cover);
    if (bytes == NULL)
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No cover in the book");
        return NULL;
    }

    return g_bytes_ref (bytes);
}

/* ------------------------------------------------------------ Extract */

GBytes *
nautilus_preview_formats_extract (const char  *path,
                                  const char  *mime_type,
                                  const char  *name,
                                  GError     **error)
{
    switch (kind_of (mime_type, name))
    {
        case KIND_IWORK:
        {
            return iwork_extract (path, error);
        }

        case KIND_ICNS:
        {
            g_autoptr (GMappedFile) mapped = g_mapped_file_new (path, FALSE, error);
            g_autoptr (GBytes) file = NULL;

            if (mapped == NULL)
            {
                return NULL;
            }
            file = g_mapped_file_get_bytes (mapped);

            return icns_extract (file, error);
        }

        case KIND_RAW:
        {
            return raw_extract (path, error);
        }

        case KIND_EPUB:
        {
            return epub_extract (path, error);
        }

        case KIND_NONE:
        default:
        {
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "No embedded picture");
            return NULL;
        }
    }
}

typedef struct
{
    char *path;
    char *mime_type;
    char *name;
} ExtractData;

static void
extract_data_free (ExtractData *data)
{
    g_free (data->path);
    g_free (data->mime_type);
    g_free (data->name);
    g_free (data);
}

static void
extract_thread (GTask        *task,
                gpointer      source,
                gpointer      task_data,
                GCancellable *cancellable)
{
    ExtractData *data = task_data;
    GError *error = NULL;
    GBytes *bytes = nautilus_preview_formats_extract (data->path, data->mime_type, data->name, &error);

    if (bytes != NULL)
    {
        g_task_return_pointer (task, bytes, (GDestroyNotify) g_bytes_unref);
    }
    else
    {
        g_task_return_error (task, error);
    }
}

void
nautilus_preview_formats_extract_async (GFile               *location,
                                        const char          *mime_type,
                                        const char          *name,
                                        GCancellable        *cancellable,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data)
{
    g_autoptr (GTask) task = g_task_new (location, cancellable, callback, user_data);
    ExtractData *data = g_new0 (ExtractData, 1);

    data->path = g_file_get_path (location);
    data->mime_type = g_strdup (mime_type);
    data->name = g_strdup (name);
    g_task_set_task_data (task, data, (GDestroyNotify) extract_data_free);

    if (data->path == NULL)
    {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not a local file");
        return;
    }

    g_task_run_in_thread (task, extract_thread);
}

GBytes *
nautilus_preview_formats_extract_finish (GAsyncResult  *result,
                                         GError       **error)
{
    return g_task_propagate_pointer (G_TASK (result), error);
}

/* -------------------------------------------------------- Plist kind */

gboolean
nautilus_preview_formats_is_plist (const char *mime_type,
                                   const char *name)
{
    return name_has_suffix (name, ".plist") || name_has_suffix (name, ".aae") ||
           (mime_type != NULL && (g_content_type_equals (mime_type, "application/x-bplist") ||
                                  g_content_type_equals (mime_type, "application/x-plist")));
}

/* ----------------------------------------------------- Binary plists */

typedef struct
{
    const guint8 *data;
    gsize size;
    guint offset_size;
    guint ref_size;
    guint64 count;
    guint64 table;
    GString *out;
} Plist;

static guint64
read_be (const guint8 *p,
         guint         bytes)
{
    guint64 value = 0;

    for (guint i = 0; i < bytes; i++)
    {
        value = (value << 8) | p[i];
    }

    return value;
}

static void
indent (Plist *plist,
        guint  depth)
{
    for (guint i = 0; i < depth; i++)
    {
        g_string_append (plist->out, "    ");
    }
}

static gboolean
object_offset (Plist   *plist,
               guint64  ref,
               gsize   *offset)
{
    gsize entry;

    if (ref >= plist->count)
    {
        return FALSE;
    }
    entry = plist->table + ref * plist->offset_size;
    if (entry + plist->offset_size > plist->size)
    {
        return FALSE;
    }
    *offset = read_be (plist->data + entry, plist->offset_size);

    return *offset < plist->size;
}

/* An object's length: the low nibble, or an integer object after it. */
static gboolean
object_length (Plist  *plist,
               gsize  *at,
               guint   low,
               gsize  *length)
{
    guint bytes;

    if (low != 0xf)
    {
        *length = low;
        return TRUE;
    }
    if (*at >= plist->size || (plist->data[*at] & 0xf0) != 0x10)
    {
        return FALSE;
    }
    bytes = 1u << (plist->data[*at] & 0x3);
    if (*at + 1 + bytes > plist->size)
    {
        return FALSE;
    }
    *length = read_be (plist->data + *at + 1, bytes);
    *at += 1 + bytes;

    return *length <= plist->size;
}

/* A string object's text (ASCII or UTF-16), NULL if it isn't one. */
static char *
object_text (Plist *plist,
             gsize  at)
{
    guint marker = plist->data[at++];
    gsize length;

    if ((marker >> 4) == 0x5)
    {
        if (!object_length (plist, &at, marker & 0xf, &length) || at + length > plist->size)
        {
            return NULL;
        }
        return g_utf8_make_valid ((const char *) plist->data + at, length);
    }
    if ((marker >> 4) == 0x6)
    {
        g_autofree gunichar2 *units = NULL;
        char *text;

        if (!object_length (plist, &at, marker & 0xf, &length) || length > plist->size / 2 ||
            at + 2 * length > plist->size)
        {
            return NULL;
        }
        units = g_new (gunichar2, length + 1);
        for (gsize i = 0; i < length; i++)
        {
            units[i] = read_be (plist->data + at + 2 * i, 2);
        }
        text = g_utf16_to_utf8 (units, length, NULL, NULL, NULL);

        return text != NULL ? text : g_strdup ("");
    }

    return NULL;
}

static gboolean write_object (Plist   *plist,
                              guint64  ref,
                              guint    depth);

static gboolean
write_refs (Plist *plist,
            gsize  at,
            gsize  length,
            guint  depth,
            gsize  stride)
{
    for (gsize i = 0; i < length; i++)
    {
        gsize ref_at = at + i * stride * plist->ref_size;

        if (ref_at + plist->ref_size > plist->size ||
            !write_object (plist, read_be (plist->data + ref_at, plist->ref_size), depth))
        {
            return FALSE;
        }
    }

    return TRUE;
}

static void
write_string (Plist      *plist,
              const char *tag,
              const char *text,
              gssize      length,
              guint       depth)
{
    g_autofree char *escaped = g_markup_escape_text (text, length);

    indent (plist, depth);
    g_string_append_printf (plist->out, "<%s>%s</%s>\n", tag, escaped, tag);
}

static gboolean
write_object (Plist   *plist,
              guint64  ref,
              guint    depth)
{
    gsize at, length;
    guint marker, high, low;

    if (depth > 64 || !object_offset (plist, ref, &at))
    {
        return FALSE;
    }
    marker = plist->data[at++];
    high = marker >> 4;
    low = marker & 0xf;

    switch (high)
    {
        case 0x0:
        {
            indent (plist, depth);
            g_string_append (plist->out, marker == 0x09 ? "<true/>\n" : marker == 0x08 ? "<false/>\n" : "<null/>\n");
        }
        break;

        case 0x1:
        {
            guint bytes = 1u << low;

            if (bytes > 16 || at + bytes > plist->size)
            {
                return FALSE;
            }
            indent (plist, depth);
            /* 16-byte integers: the low 8 bytes. */
            g_string_append_printf (plist->out, "<integer>%" G_GINT64_FORMAT "</integer>\n",
                                    bytes == 8 || bytes == 16
                                    ? (gint64) read_be (plist->data + at + bytes - 8, 8)
                                    : (gint64) read_be (plist->data + at, bytes));
        }
        break;

        case 0x2:
        case 0x3:
        {
            guint bytes = high == 0x3 ? 8 : 1u << low;
            guint64 bits;
            double value;

            if ((bytes != 4 && bytes != 8) || at + bytes > plist->size)
            {
                return FALSE;
            }
            bits = read_be (plist->data + at, bytes);
            if (bytes == 4)
            {
                guint32 b32 = bits;
                float f;

                memcpy (&f, &b32, 4);
                value = f;
            }
            else
            {
                memcpy (&value, &bits, 8);
            }
            indent (plist, depth);
            if (high == 0x3)
            {
                /* Seconds since 2001-01-01 UTC. */
                g_autoptr (GDateTime) date = g_date_time_new_from_unix_utc (978307200 + (gint64) value);
                g_autofree char *text = date != NULL ? g_date_time_format_iso8601 (date) : g_strdup ("?");

                g_string_append_printf (plist->out, "<date>%s</date>\n", text);
            }
            else
            {
                g_string_append_printf (plist->out, "<real>%.17g</real>\n", value);
            }
        }
        break;

        case 0x4:
        {
            g_autofree char *base64 = NULL;

            if (!object_length (plist, &at, low, &length) || at + length > plist->size)
            {
                return FALSE;
            }
            base64 = g_base64_encode (plist->data + at, MIN (length, 3 * 1024));
            indent (plist, depth);
            g_string_append_printf (plist->out, "<data>%s%s</data>\n", base64, length > 3 * 1024 ? "…" : "");
        }
        break;

        case 0x5:
        case 0x6:
        {
            g_autofree char *text = object_text (plist, at - 1);

            if (text == NULL)
            {
                return FALSE;
            }
            write_string (plist, "string", text, -1, depth);
        }
        break;

        case 0x8:
        {
            if (at + low + 1 > plist->size)
            {
                return FALSE;
            }
            indent (plist, depth);
            g_string_append_printf (plist->out, "<uid>%" G_GUINT64_FORMAT "</uid>\n",
                                    read_be (plist->data + at, low + 1));
        }
        break;

        case 0xa:
        case 0xc:
        {
            if (!object_length (plist, &at, low, &length))
            {
                return FALSE;
            }
            indent (plist, depth);
            g_string_append (plist->out, high == 0xa ? "<array>\n" : "<set>\n");
            if (!write_refs (plist, at, length, depth + 1, 1))
            {
                return FALSE;
            }
            indent (plist, depth);
            g_string_append (plist->out, high == 0xa ? "</array>\n" : "</set>\n");
        }
        break;

        case 0xd:
        {
            if (!object_length (plist, &at, low, &length))
            {
                return FALSE;
            }
            indent (plist, depth);
            g_string_append (plist->out, "<dict>\n");
            for (gsize i = 0; i < length; i++)
            {
                gsize key_at = at + i * plist->ref_size;
                gsize value_at = at + (length + i) * plist->ref_size;
                gsize key_offset;

                if (value_at + plist->ref_size > plist->size ||
                    !object_offset (plist, read_be (plist->data + key_at, plist->ref_size), &key_offset))
                {
                    return FALSE;
                }
                /* Keys are strings: written as <key>. */
                {
                    g_autofree char *text = object_text (plist, key_offset);

                    if (text != NULL)
                    {
                        write_string (plist, "key", text, -1, depth + 1);
                    }
                    else if (!write_object (plist, read_be (plist->data + key_at, plist->ref_size), depth + 1))
                    {
                        return FALSE;
                    }
                }
                if (!write_object (plist, read_be (plist->data + value_at, plist->ref_size), depth + 1))
                {
                    return FALSE;
                }
            }
            indent (plist, depth);
            g_string_append (plist->out, "</dict>\n");
        }
        break;

        default:
        {
            return FALSE;
        }
    }

    return plist->out->len < 4 * 1024 * 1024;
}

char *
nautilus_preview_formats_bplist_to_xml (const guint8 *data,
                                        gsize         size)
{
    Plist plist = { .data = data, .size = size };
    const guint8 *trailer;
    guint64 top;

    if (data == NULL || size < 8 + 32 + 1 || memcmp (data, "bplist0", 7) != 0)
    {
        return NULL;
    }

    trailer = data + size - 32;
    plist.offset_size = trailer[6];
    plist.ref_size = trailer[7];
    plist.count = read_be (trailer + 8, 8);
    top = read_be (trailer + 16, 8);
    plist.table = read_be (trailer + 24, 8);
    if (plist.offset_size < 1 || plist.offset_size > 8 || plist.ref_size < 1 || plist.ref_size > 8 ||
        plist.table >= size || plist.count > size)
    {
        return NULL;
    }

    plist.out = g_string_new ("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                              "<!-- binary property list, shown as XML -->\n"
                              "<plist version=\"1.0\">\n");
    if (!write_object (&plist, top, 0))
    {
        g_string_append (plist.out, "<!-- the rest could not be read -->\n");
    }
    g_string_append (plist.out, "</plist>\n");

    return g_string_free (plist.out, FALSE);
}
