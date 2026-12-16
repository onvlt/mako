/*
 * nautilus-group-directory.c: a sidebar group as a folder
 *
 * Clicking a group's icon in the sidebar (Bookmarks, Places, Recent
 * Folders, Storage, Cloud) opens mako-group://ID/ in a tab: the places that
 * group holds, as items of a folder, like Starred shows starred files. The
 * sidebar tells what each group holds (nautilus_group_directory_publish)
 * whenever it rebuilds, and open folders follow.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nautilus-group-directory.h"

#include <glib/gi18n.h>

#include "nautilus-directory-private.h"
#include "nautilus-file-private.h"
#include "nautilus-file-utilities.h"
#include "nautilus-internal-place-file.h"

typedef struct
{
    char *title;
    char *icon;
    GPtrArray *uris;    /* char * */
} Group;

/* id → Group; filled by the sidebar. */
static GHashTable *groups;
/* Every NautilusGroupDirectory, to update. */
static GList *instances;

struct _NautilusGroupDirectory
{
    NautilusDirectory parent_instance;

    char *id;
    GList *files;          /* NautilusFile */
    GList *monitor_list;   /* Monitor */
};

typedef struct
{
    NautilusFileAttributes attributes;
    gconstpointer client;
} Monitor;

G_DEFINE_TYPE_WITH_CODE (NautilusGroupDirectory, nautilus_group_directory, NAUTILUS_TYPE_DIRECTORY,
                         nautilus_ensure_extension_points ();
                         g_io_extension_point_implement (NAUTILUS_DIRECTORY_PROVIDER_EXTENSION_POINT_NAME,
                                                         g_define_type_id,
                                                         NAUTILUS_GROUP_DIRECTORY_PROVIDER_NAME,
                                                         0));

static void
group_free (Group *group)
{
    g_free (group->title);
    g_free (group->icon);
    g_ptr_array_unref (group->uris);
    g_free (group);
}

/* "bookmarks" of mako-group://bookmarks/, newly allocated, or NULL. The
 * group is the host, so the location has no parent and is a place of its
 * own, like starred:///. */
static char *
id_of (GFile *location)
{
    g_autofree char *uri = NULL;
    g_autofree char *host = NULL;

    if (location == NULL || !g_file_has_uri_scheme (location, SCHEME_GROUP))
    {
        return NULL;
    }
    uri = g_file_get_uri (location);
    if (!g_uri_split (uri, G_URI_FLAGS_NONE, NULL, NULL, &host, NULL, NULL, NULL, NULL, NULL) ||
        host == NULL || *host == '\0')
    {
        return NULL;
    }
    return g_steal_pointer (&host);
}

static Group *
group_of (GFile *location)
{
    g_autofree char *id = id_of (location);

    return id != NULL && groups != NULL ? g_hash_table_lookup (groups, id) : NULL;
}

GFile *
nautilus_group_directory_location_for (const char *id)
{
    g_autofree char *uri = g_strconcat (SCHEME_GROUP "://", id, "/", NULL);

    return g_file_new_for_uri (uri);
}

gboolean
nautilus_group_directory_is_location (GFile *location)
{
    return location != NULL && g_file_has_uri_scheme (location, SCHEME_GROUP);
}

const char *
nautilus_group_directory_title_for (GFile *location)
{
    Group *group = group_of (location);

    return group != NULL ? group->title : NULL;
}

const char *
nautilus_group_directory_icon_for (GFile *location)
{
    Group *group = group_of (location);

    return group != NULL ? group->icon : NULL;
}

/* ------------------------------------------------------------ Files */

static void
file_changed (NautilusFile           *file,
              NautilusGroupDirectory *self)
{
    nautilus_directory_emit_files_changed (NAUTILUS_DIRECTORY (self), &(NautilusFileList) { .data = file });
}

static void
watch_file (NautilusGroupDirectory *self,
            NautilusFile           *file)
{
    g_signal_connect (file, "changed", G_CALLBACK (file_changed), self);
    for (GList *m = self->monitor_list; m != NULL; m = m->next)
    {
        Monitor *monitor = m->data;

        nautilus_file_monitor_add (file, monitor, monitor->attributes);
    }
}

static void
unwatch_file (NautilusGroupDirectory *self,
              NautilusFile           *file)
{
    g_signal_handlers_disconnect_by_func (file, file_changed, self);
    for (GList *m = self->monitor_list; m != NULL; m = m->next)
    {
        nautilus_file_monitor_remove (file, m->data);
    }
}

static gboolean
holds_uri (NautilusGroupDirectory *self,
           const char             *uri)
{
    Group *group = self->id != NULL && groups != NULL ? g_hash_table_lookup (groups, self->id) : NULL;

    return group != NULL && g_ptr_array_find_with_equal_func (group->uris, uri, g_str_equal, NULL);
}

/* Brings the files in line with what the group holds now. */
static void
update_files (NautilusGroupDirectory *self)
{
    Group *group = self->id != NULL && groups != NULL ? g_hash_table_lookup (groups, self->id) : NULL;
    g_autoptr (GHashTable) had = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    g_autolist (NautilusFile) added = NULL;
    g_autolist (NautilusFile) removed = NULL;

    for (GList *l = self->files; l != NULL;)
    {
        GList *next = l->next;
        NautilusFile *file = l->data;
        g_autofree char *uri = nautilus_file_get_uri (file);

        if (holds_uri (self, uri))
        {
            g_hash_table_add (had, g_steal_pointer (&uri));
        }
        else
        {
            unwatch_file (self, file);
            self->files = g_list_delete_link (self->files, l);
            removed = g_list_prepend (removed, file);
        }
        l = next;
    }

    for (guint i = 0; group != NULL && i < group->uris->len; i++)
    {
        const char *uri = g_ptr_array_index (group->uris, i);
        NautilusFile *file;

        if (g_hash_table_contains (had, uri))
        {
            continue;
        }
        g_hash_table_add (had, g_strdup (uri));
        file = nautilus_file_get_by_uri (uri);
        watch_file (self, file);
        self->files = g_list_append (self->files, file);
        added = g_list_prepend (added, nautilus_file_ref (file));
    }

    if (added != NULL)
    {
        nautilus_directory_emit_files_added (NAUTILUS_DIRECTORY (self), added);
    }
    if (removed != NULL)
    {
        /* The view asks contains_file () and drops them. */
        nautilus_directory_emit_files_changed (NAUTILUS_DIRECTORY (self), removed);
    }
}

void
nautilus_group_directory_publish (const char *id,
                                  const char *title,
                                  const char *icon,
                                  GPtrArray  *uris)
{
    Group *old;
    Group *group;

    if (groups == NULL)
    {
        groups = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) group_free);
    }

    old = g_hash_table_lookup (groups, id);
    if (old != NULL && g_strcmp0 (old->title, title) == 0 && g_strcmp0 (old->icon, icon) == 0 &&
        old->uris->len == uris->len)
    {
        gboolean same = TRUE;

        for (guint i = 0; same && i < uris->len; i++)
        {
            same = g_str_equal (g_ptr_array_index (old->uris, i), g_ptr_array_index (uris, i));
        }
        if (same)
        {
            return;
        }
    }

    group = g_new0 (Group, 1);
    group->title = g_strdup (title);
    group->icon = g_strdup (icon);
    group->uris = g_ptr_array_new_with_free_func (g_free);
    for (guint i = 0; i < uris->len; i++)
    {
        g_ptr_array_add (group->uris, g_strdup (g_ptr_array_index (uris, i)));
    }
    g_hash_table_replace (groups, g_strdup (id), group);

    for (GList *l = instances; l != NULL; l = l->next)
    {
        NautilusGroupDirectory *self = l->data;

        if (g_strcmp0 (self->id, id) == 0)
        {
            NautilusFile *as_file = nautilus_directory_get_existing_corresponding_file (NAUTILUS_DIRECTORY (self));

            if (as_file != NULL)
            {
                nautilus_file_set_display_name (as_file, title, NULL, TRUE);
                nautilus_file_emit_changed (as_file);
                nautilus_file_unref (as_file);
            }
            update_files (self);
        }
    }
}

/* ------------------------------------------------- NautilusDirectory */

static NautilusFile *
real_new_as_file (NautilusDirectory *directory)
{
    NautilusFile *file = g_object_new (NAUTILUS_TYPE_INTERNAL_PLACE_FILE, "directory", directory, NULL);
    g_autoptr (GFile) location = nautilus_directory_get_location (directory);
    const char *title = nautilus_group_directory_title_for (location);

    if (title != NULL)
    {
        nautilus_file_set_display_name (file, title, NULL, TRUE);
    }
    return file;
}

static gboolean
real_handles_location (GFile *location)
{
    return nautilus_group_directory_is_location (location);
}

static gboolean
real_contains_file (NautilusDirectory *directory,
                    NautilusFile      *file)
{
    g_autofree char *uri = nautilus_file_get_uri (file);

    return holds_uri (NAUTILUS_GROUP_DIRECTORY (directory), uri);
}

static gboolean
real_is_editable (NautilusDirectory *directory)
{
    return FALSE;
}

static gboolean
real_are_all_files_seen (NautilusDirectory *directory)
{
    return TRUE;
}

static void
real_call_when_ready (NautilusDirectory         *directory,
                      NautilusFileAttributes     file_attributes,
                      gboolean                   wait_for_file_list,
                      NautilusDirectoryCallback  callback,
                      gpointer                   callback_data)
{
    NautilusGroupDirectory *self = NAUTILUS_GROUP_DIRECTORY (directory);
    g_autolist (NautilusFile) files = nautilus_file_list_copy (self->files);

    callback (directory, files, callback_data);
}

static void
real_cancel_callback (NautilusDirectory         *directory,
                      NautilusDirectoryCallback  callback,
                      gpointer                   callback_data)
{
    /* call_when_ready answers at once: nothing is ever pending. */
}

static void
real_file_monitor_add (NautilusDirectory         *directory,
                       gconstpointer              client,
                       gboolean                   monitor_hidden_files,
                       NautilusFileAttributes     file_attributes,
                       NautilusDirectoryCallback  callback,
                       gpointer                   callback_data)
{
    NautilusGroupDirectory *self = NAUTILUS_GROUP_DIRECTORY (directory);
    Monitor *monitor = g_new0 (Monitor, 1);

    monitor->attributes = file_attributes;
    monitor->client = client;
    self->monitor_list = g_list_prepend (self->monitor_list, monitor);

    if (callback != NULL)
    {
        callback (directory, self->files, callback_data);
    }
    for (GList *l = self->files; l != NULL; l = l->next)
    {
        nautilus_file_monitor_add (l->data, monitor, file_attributes);
    }
}

static void
real_file_monitor_remove (NautilusDirectory *directory,
                          gconstpointer      client)
{
    NautilusGroupDirectory *self = NAUTILUS_GROUP_DIRECTORY (directory);

    for (GList *l = self->monitor_list; l != NULL; l = l->next)
    {
        Monitor *monitor = l->data;

        if (monitor->client == client)
        {
            for (GList *f = self->files; f != NULL; f = f->next)
            {
                nautilus_file_monitor_remove (f->data, monitor);
            }
            self->monitor_list = g_list_delete_link (self->monitor_list, l);
            g_free (monitor);
            return;
        }
    }
}

static GList *
real_get_file_list (NautilusDirectory *directory)
{
    return nautilus_file_list_copy (NAUTILUS_GROUP_DIRECTORY (directory)->files);
}

static void
real_force_reload (NautilusDirectory *directory)
{
    NautilusGroupDirectory *self = NAUTILUS_GROUP_DIRECTORY (directory);

    for (GList *l = self->files; l != NULL; l = l->next)
    {
        unwatch_file (self, l->data);
    }
    g_clear_list (&self->files, (GDestroyNotify) nautilus_file_unref);
    update_files (self);
}

static void
nautilus_group_directory_constructed (GObject *object)
{
    G_OBJECT_CLASS (nautilus_group_directory_parent_class)->constructed (object);

    NautilusGroupDirectory *self = NAUTILUS_GROUP_DIRECTORY (object);

    g_autoptr (GFile) location = nautilus_directory_get_location (NAUTILUS_DIRECTORY (self));

    self->id = id_of (location);
    instances = g_list_prepend (instances, self);
    update_files (self);
}

static void
nautilus_group_directory_dispose (GObject *object)
{
    NautilusGroupDirectory *self = NAUTILUS_GROUP_DIRECTORY (object);

    for (GList *l = self->files; l != NULL; l = l->next)
    {
        unwatch_file (self, l->data);
    }
    g_clear_list (&self->monitor_list, g_free);

    G_OBJECT_CLASS (nautilus_group_directory_parent_class)->dispose (object);
}

static void
nautilus_group_directory_finalize (GObject *object)
{
    NautilusGroupDirectory *self = NAUTILUS_GROUP_DIRECTORY (object);

    instances = g_list_remove (instances, self);
    g_clear_list (&self->files, (GDestroyNotify) nautilus_file_unref);
    g_free (self->id);

    G_OBJECT_CLASS (nautilus_group_directory_parent_class)->finalize (object);
}

static void
nautilus_group_directory_init (NautilusGroupDirectory *self)
{
}

static void
nautilus_group_directory_class_init (NautilusGroupDirectoryClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    NautilusDirectoryClass *directory_class = NAUTILUS_DIRECTORY_CLASS (klass);

    object_class->constructed = nautilus_group_directory_constructed;
    object_class->dispose = nautilus_group_directory_dispose;
    object_class->finalize = nautilus_group_directory_finalize;

    directory_class->new_as_file = real_new_as_file;
    directory_class->handles_location = real_handles_location;
    directory_class->contains_file = real_contains_file;
    directory_class->is_editable = real_is_editable;
    directory_class->force_reload = real_force_reload;
    directory_class->call_when_ready = real_call_when_ready;
    directory_class->are_all_files_seen = real_are_all_files_seen;
    directory_class->file_monitor_add = real_file_monitor_add;
    directory_class->file_monitor_remove = real_file_monitor_remove;
    directory_class->cancel_callback = real_cancel_callback;
    directory_class->get_file_list = real_get_file_list;
}
