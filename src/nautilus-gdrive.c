/*
 * nautilus-gdrive.c: Google Drive, a local folder synced both ways
 *
 * The mako-gdrive helper (src/mako-gdrive.py) keeps ~/Google Drive and
 * the Drive in step with rclone bisync, as a systemd user service, and
 * writes what it is doing to ~/.cache/mako/gdrive/status.json. This file
 * watches that file and turns it into the sidebar place's icon, a cloud
 * emblem on online-only folders, their page, and the Google Drive menu.
 * Everything that changes the Drive goes through the helper.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "nautilus-gdrive"

#include "nautilus-gdrive.h"

#include <glib/gi18n.h>
#include <json-glib/json-glib.h>

#include <config.h>

#include "nautilus-directory-notify.h"
#include "nautilus-file.h"
#include "nautilus-labels.h"
#include "nautilus-window.h"

#define CLOUD_ICON "weather-overcast-symbolic"

struct _NautilusGdrive
{
    GObject parent_instance;

    char *status_path;
    GFileMonitor *monitor;
    guint reload_id;

    char *folder;               /* local folder, absolute */
    char *state;                /* setup, idle, syncing, offline, error, stopped; NULL = never set up */
    char *message;
    gint64 last_sync;
    GHashTable *online;         /* absolute paths of online-only folders */
    GHashTable *downloading;    /* absolute paths being kept */
};

G_DEFINE_FINAL_TYPE (NautilusGdrive, nautilus_gdrive, G_TYPE_OBJECT)

enum
{
    CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static NautilusGdrive *the_hub;

/* ------------------------------------------------------------ helper */

static char *
helper_path (void)
{
    const char *env = g_getenv ("MAKO_GDRIVE_HELPER");
    g_autofree char *installed = g_build_filename (MAKO_LIBEXECDIR, "mako-gdrive", NULL);

    if (env != NULL && *env != '\0')
    {
        return g_strdup (env);
    }
    if (g_file_test (installed, G_FILE_TEST_IS_EXECUTABLE))
    {
        return g_steal_pointer (&installed);
    }
    return g_find_program_in_path ("mako-gdrive");
}

typedef void (*HelperDone) (gboolean    ok,
                            const char *out,
                            const char *err,
                            gpointer    data);

typedef struct
{
    HelperDone done;
    gpointer data;
} HelperCall;

static void
on_helper_done (GObject      *object,
                GAsyncResult *result,
                gpointer      user_data)
{
    HelperCall *call = user_data;
    g_autofree char *out = NULL;
    g_autofree char *err = NULL;
    g_autoptr (GError) error = NULL;
    gboolean ok;

    ok = g_subprocess_communicate_utf8_finish (G_SUBPROCESS (object), result, &out, &err, &error) &&
         g_subprocess_get_successful (G_SUBPROCESS (object));
    if (error != NULL)
    {
        g_free (err);
        err = g_strdup (error->message);
    }
    if (call->done != NULL)
    {
        g_strstrip (out != NULL ? out : (out = g_strdup ("")));
        g_strstrip (err != NULL ? err : (err = g_strdup ("")));
        call->done (ok, out, err, call->data);
    }
    g_free (call);
}

/* Runs the helper with @args; @done gets its output. */
static void
run_helper (const char * const *args,
            HelperDone          done,
            gpointer            data)
{
    g_autofree char *helper = helper_path ();
    g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();
    g_auto (GStrv) argv = NULL;
    g_autoptr (GSubprocess) process = NULL;
    g_autoptr (GError) error = NULL;
    HelperCall *call;

    if (helper == NULL)
    {
        if (done != NULL)
        {
            done (FALSE, "", _("The mako-gdrive helper is not installed"), data);
        }
        return;
    }
    g_strv_builder_add (builder, helper);
    g_strv_builder_addv (builder, (const char **) args);
    argv = g_strv_builder_end (builder);

    process = g_subprocess_newv ((const char * const *) argv,
                                 G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                 &error);
    if (process == NULL)
    {
        if (done != NULL)
        {
            done (FALSE, "", error->message, data);
        }
        return;
    }
    call = g_new0 (HelperCall, 1);
    call->done = done;
    call->data = data;
    g_subprocess_communicate_utf8_async (process, NULL, NULL, on_helper_done, call);
}

static void
run_helper_with_paths (const char  *command,
                       const char **paths,
                       HelperDone   done,
                       gpointer     data)
{
    g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();
    g_auto (GStrv) args = NULL;

    g_strv_builder_add (builder, command);
    g_strv_builder_add (builder, "--");
    g_strv_builder_addv (builder, paths);
    args = g_strv_builder_end (builder);
    run_helper ((const char * const *) args, done, data);
}

static void
toast (const char *text)
{
    GtkApplication *app = GTK_APPLICATION (g_application_get_default ());
    GtkWindow *window = app != NULL ? gtk_application_get_active_window (app) : NULL;

    if (window != NULL && NAUTILUS_IS_WINDOW (window))
    {
        AdwToast *t = adw_toast_new (text);

        adw_toast_set_timeout (t, 4);
        nautilus_window_show_toast (NAUTILUS_WINDOW (window), t);
    }
}

static void
toast_error (const char *what,
             const char *err)
{
    g_autofree char *text = NULL;
    const char *line = err;
    const char *last = strrchr (err, '\n');

    if (last != NULL)
    {
        line = last + 1;
    }
    if (g_str_has_prefix (line, "mako-gdrive: "))
    {
        line += strlen ("mako-gdrive: ");
    }
    text = g_strdup_printf ("%s: %s", what, *line != '\0' ? line : _("unknown error"));
    toast (text);
}

/* ------------------------------------------------------------ status */

static GHashTable *
path_set_from (NautilusGdrive *self,
               JsonObject     *object,
               const char     *member)
{
    GHashTable *set = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    JsonArray *array;

    if (object == NULL || !json_object_has_member (object, member))
    {
        return set;
    }
    array = json_object_get_array_member (object, member);
    for (guint i = 0; array != NULL && i < json_array_get_length (array); i++)
    {
        const char *rel = json_array_get_string_element (array, i);

        if (rel != NULL && *rel != '\0')
        {
            g_hash_table_add (set, g_build_filename (self->folder, rel, NULL));
        }
    }
    return set;
}

/* Lets the views redraw the emblems of folders that changed state. */
static void
notify_differences (GHashTable *before,
                    GHashTable *after)
{
    GHashTableIter iter;
    const char *path;

    for (guint pass = 0; pass < 2; pass++)
    {
        GHashTable *a = pass == 0 ? before : after;
        GHashTable *b = pass == 0 ? after : before;

        g_hash_table_iter_init (&iter, a);
        while (g_hash_table_iter_next (&iter, (gpointer *) &path, NULL))
        {
            if (!g_hash_table_contains (b, path))
            {
                g_autoptr (GFile) location = g_file_new_for_path (path);
                g_autoptr (NautilusFile) file = nautilus_file_get_existing (location);

                if (file != NULL)
                {
                    nautilus_file_changed (file);
                }
            }
        }
    }
}

static const char *
string_member (JsonObject *object,
               const char *member)
{
    if (object == NULL || !json_object_has_member (object, member))
    {
        return NULL;
    }
    return json_object_get_string_member_with_default (object, member, NULL);
}

static void
reload (NautilusGdrive *self)
{
    g_autoptr (JsonParser) parser = json_parser_new ();
    JsonObject *object = NULL;
    g_autoptr (GHashTable) old_online = g_steal_pointer (&self->online);
    g_autoptr (GHashTable) old_downloading = g_steal_pointer (&self->downloading);
    const char *folder;

    if (json_parser_load_from_file (parser, self->status_path, NULL) &&
        JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    {
        object = json_node_get_object (json_parser_get_root (parser));
    }

    folder = string_member (object, "folder");
    g_free (self->folder);
    self->folder = folder != NULL ? g_strdup (folder)
                                  : g_build_filename (g_get_home_dir (), "Google Drive", NULL);
    g_free (self->state);
    self->state = g_strdup (string_member (object, "state"));
    g_free (self->message);
    self->message = g_strdup (string_member (object, "message"));
    self->last_sync = object != NULL && json_object_has_member (object, "last_sync")
                      ? json_object_get_int_member (object, "last_sync") : 0;
    self->online = path_set_from (self, object, "online_only");
    self->downloading = path_set_from (self, object, "downloading");

    if (old_online != NULL)
    {
        notify_differences (old_online, self->online);
        notify_differences (old_downloading, self->downloading);
    }
    g_signal_emit (self, signals[CHANGED], 0);
}

static gboolean
reload_idle (gpointer user_data)
{
    NautilusGdrive *self = user_data;

    self->reload_id = 0;
    reload (self);
    return G_SOURCE_REMOVE;
}

static void
on_status_dir_changed (GFileMonitor      *monitor,
                       GFile             *file,
                       GFile             *other,
                       GFileMonitorEvent  event,
                       gpointer           user_data)
{
    NautilusGdrive *self = user_data;
    g_autofree char *name = g_file_get_basename (file);
    g_autofree char *other_name = other != NULL ? g_file_get_basename (other) : NULL;

    if (g_strcmp0 (name, "status.json") != 0 && g_strcmp0 (other_name, "status.json") != 0)
    {
        return;
    }
    if (self->reload_id == 0)
    {
        self->reload_id = g_timeout_add (150, reload_idle, self);
    }
}

/* ----------------------------------------------------------- actions */

static void
on_copied (gboolean    ok,
           const char *out,
           const char *err,
           gpointer    data)
{
    const char *done_text = data;

    if (!ok || *out == '\0')
    {
        toast_error (_("Could not get the link"), err);
        return;
    }
    gdk_clipboard_set_text (gdk_display_get_clipboard (gdk_display_get_default ()), out);
    toast (done_text);
}

static void
on_reported (gboolean    ok,
             const char *out,
             const char *err,
             gpointer    data)
{
    if (!ok)
    {
        toast_error (data, err);
    }
}

static void
action_open_web (GSimpleAction *action,
                 GVariant      *parameter,
                 gpointer       user_data)
{
    const char *paths[] = { g_variant_get_string (parameter, NULL), NULL };

    run_helper_with_paths ("open", paths, on_reported, (gpointer) _("Could not open Google Drive"));
}

static void
action_copy_link (GSimpleAction *action,
                  GVariant      *parameter,
                  gpointer       user_data)
{
    const char *paths[] = { g_variant_get_string (parameter, NULL), NULL };

    run_helper_with_paths ("url", paths, on_copied,
                           (gpointer) _("Link copied. It works for people the file is shared with."));
}

static void
action_share (GSimpleAction *action,
              GVariant      *parameter,
              gpointer       user_data)
{
    const char *paths[] = { g_variant_get_string (parameter, NULL), NULL };

    run_helper_with_paths ("share", paths, on_copied,
                           (gpointer) _("Anyone with the link can now view it. Link copied."));
}

static void
action_keep (GSimpleAction *action,
             GVariant      *parameter,
             gpointer       user_data)
{
    g_autofree const char **paths = g_variant_get_strv (parameter, NULL);
    NautilusGdrive *self = user_data;

    /* Show it at once; the helper's status follows. */
    for (guint i = 0; paths[i] != NULL; i++)
    {
        g_hash_table_add (self->downloading, g_strdup (paths[i]));
    }
    g_signal_emit (self, signals[CHANGED], 0);
    run_helper_with_paths ("keep", paths, on_reported, (gpointer) _("Could not keep it on this computer"));
}

static void
on_freed (gboolean    ok,
          const char *out,
          const char *err,
          gpointer    data)
{
    if (ok)
    {
        toast (_("Space freed. The files are still on Google Drive."));
    }
    else
    {
        toast_error (_("Could not free the space"), err);
    }
}

static void
action_online_only (GSimpleAction *action,
                    GVariant      *parameter,
                    gpointer       user_data)
{
    g_autofree const char **paths = g_variant_get_strv (parameter, NULL);

    toast (_("Uploading anything new, then freeing the space…"));
    run_helper_with_paths ("online-only", paths, on_freed, NULL);
}

static void
action_sync (GSimpleAction *action,
             GVariant      *parameter,
             gpointer       user_data)
{
    const char *args[] = { "sync", NULL };

    run_helper (args, on_reported, (gpointer) _("Could not sync"));
}

static void
on_connected (gboolean    ok,
              const char *out,
              const char *err,
              gpointer    data)
{
    if (ok)
    {
        toast (_("Google Drive is connected and syncing"));
    }
    else
    {
        toast_error (_("Could not connect Google Drive"), err);
    }
}

static void
action_connect (GSimpleAction *action,
                GVariant      *parameter,
                gpointer       user_data)
{
    const char *args[] = { "setup", NULL };

    if (!nautilus_gdrive_enabled ())
    {
        /* Turning it on connects (on_enabled_changed). */
        g_settings_set_boolean (nautilus_flier_settings (), "gdrive", TRUE);
        return;
    }
    toast (_("Sign in to Google in your browser…"));
    run_helper (args, on_connected, NULL);
}

static const GActionEntry action_entries[] =
{
    { .name = "gdrive-open-web", .activate = action_open_web, .parameter_type = "s" },
    { .name = "gdrive-copy-link", .activate = action_copy_link, .parameter_type = "s" },
    { .name = "gdrive-share", .activate = action_share, .parameter_type = "s" },
    { .name = "gdrive-keep", .activate = action_keep, .parameter_type = "as" },
    { .name = "gdrive-online-only", .activate = action_online_only, .parameter_type = "as" },
    { .name = "gdrive-sync", .activate = action_sync },
    { .name = "gdrive-connect", .activate = action_connect },
};

static void
on_enabled_changed (NautilusGdrive *self)
{
    if (nautilus_gdrive_enabled ())
    {
        const char *args[] = { "setup", NULL };

        g_mkdir_with_parents (self->folder, 0755);
        toast (_("Connecting Google Drive. Sign in in your browser if it asks."));
        run_helper (args, on_connected, NULL);
    }
    else
    {
        const char *args[] = { "disconnect", NULL };

        run_helper (args, NULL, NULL);
    }
    g_signal_emit (self, signals[CHANGED], 0);
}

/* ---------------------------------------------------------- object */

static void
nautilus_gdrive_finalize (GObject *object)
{
    NautilusGdrive *self = NAUTILUS_GDRIVE (object);

    g_clear_handle_id (&self->reload_id, g_source_remove);
    g_clear_object (&self->monitor);
    g_free (self->status_path);
    g_free (self->folder);
    g_free (self->state);
    g_free (self->message);
    g_clear_pointer (&self->online, g_hash_table_unref);
    g_clear_pointer (&self->downloading, g_hash_table_unref);

    G_OBJECT_CLASS (nautilus_gdrive_parent_class)->finalize (object);
}

static void
nautilus_gdrive_class_init (NautilusGdriveClass *klass)
{
    G_OBJECT_CLASS (klass)->finalize = nautilus_gdrive_finalize;

    signals[CHANGED] = g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                     0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
nautilus_gdrive_init (NautilusGdrive *self)
{
    g_autofree char *dir = g_build_filename (g_get_user_cache_dir (), "mako", "gdrive", NULL);
    g_autoptr (GFile) dir_file = NULL;

    g_mkdir_with_parents (dir, 0700);
    self->status_path = g_build_filename (dir, "status.json", NULL);
    dir_file = g_file_new_for_path (dir);
    self->monitor = g_file_monitor_directory (dir_file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (self->monitor != NULL)
    {
        g_signal_connect (self->monitor, "changed", G_CALLBACK (on_status_dir_changed), self);
    }
    reload (self);
}

NautilusGdrive *
nautilus_gdrive_get (void)
{
    if (the_hub == NULL)
    {
        GApplication *app = g_application_get_default ();

        the_hub = g_object_new (NAUTILUS_TYPE_GDRIVE, NULL);
        if (nautilus_gdrive_enabled ())
        {
            g_mkdir_with_parents (the_hub->folder, 0755);
        }
        if (app != NULL)
        {
            g_action_map_add_action_entries (G_ACTION_MAP (app), action_entries,
                                             G_N_ELEMENTS (action_entries), the_hub);
        }
        g_signal_connect_object (nautilus_flier_settings (), "changed::gdrive",
                                 G_CALLBACK (on_enabled_changed), the_hub, G_CONNECT_SWAPPED);
    }
    return the_hub;
}

/* ------------------------------------------------------------ queries */

static int enabled_cache = -1;

static void
on_gdrive_setting (void)
{
    enabled_cache = g_settings_get_boolean (nautilus_flier_settings (), "gdrive");
}

/* Asked for every folder's emblems: kept in step, not read each time. */
gboolean
nautilus_gdrive_enabled (void)
{
    if (enabled_cache < 0)
    {
        g_signal_connect (nautilus_flier_settings (), "changed::gdrive",
                          G_CALLBACK (on_gdrive_setting), NULL);
        on_gdrive_setting ();
    }
    return enabled_cache;
}

GFile *
nautilus_gdrive_get_folder (void)
{
    return g_file_new_for_path (nautilus_gdrive_get ()->folder);
}

static char *
native_path (GFile *location)
{
    return location != NULL && g_file_is_native (location) ? g_file_get_path (location) : NULL;
}

gboolean
nautilus_gdrive_is_root (GFile *location)
{
    g_autofree char *path = NULL;

    if (!nautilus_gdrive_enabled ())
    {
        return FALSE;
    }
    path = native_path (location);
    return path != NULL && g_str_equal (path, nautilus_gdrive_get ()->folder);
}

gboolean
nautilus_gdrive_contains (GFile *location)
{
    g_autofree char *path = NULL;
    const char *folder;
    gsize len;

    if (!nautilus_gdrive_enabled ())
    {
        return FALSE;
    }
    path = native_path (location);
    folder = nautilus_gdrive_get ()->folder;
    len = strlen (folder);
    return path != NULL && strncmp (path, folder, len) == 0 && path[len] == '/' && path[len + 1] != '\0';
}

static gboolean
in_set (GHashTable *set,
        GFile      *location)
{
    g_autofree char *path = NULL;

    if (set == NULL || g_hash_table_size (set) == 0 || !nautilus_gdrive_enabled ())
    {
        return FALSE;
    }
    path = native_path (location);
    return path != NULL && g_hash_table_contains (set, path);
}

gboolean
nautilus_gdrive_is_online_only (GFile *location)
{
    NautilusGdrive *self = nautilus_gdrive_get ();

    return in_set (self->online, location) && !in_set (self->downloading, location);
}

gboolean
nautilus_gdrive_is_downloading (GFile *location)
{
    return in_set (nautilus_gdrive_get ()->downloading, location);
}

GIcon *
nautilus_gdrive_get_state_icon (void)
{
    const char *state = nautilus_gdrive_get ()->state;
    const char *name = CLOUD_ICON;

    if (g_strcmp0 (state, "syncing") == 0)
    {
        name = "emblem-synchronizing-symbolic";
    }
    else if (g_strcmp0 (state, "offline") == 0)
    {
        name = "network-offline-symbolic";
    }
    else if (g_strcmp0 (state, "error") == 0)
    {
        name = "dialog-warning-symbolic";
    }
    return g_themed_icon_new (name);
}

static char *
ago (gint64 when)
{
    gint64 seconds = g_get_real_time () / G_USEC_PER_SEC - when;

    if (seconds < 60)
    {
        return g_strdup (_("just now"));
    }
    if (seconds < 3600)
    {
        return g_strdup_printf (ngettext ("%d minute ago", "%d minutes ago", seconds / 60), (int) (seconds / 60));
    }
    if (seconds < 86400)
    {
        return g_strdup_printf (ngettext ("%d hour ago", "%d hours ago", seconds / 3600), (int) (seconds / 3600));
    }
    return g_strdup_printf (ngettext ("%d day ago", "%d days ago", seconds / 86400), (int) (seconds / 86400));
}

char *
nautilus_gdrive_get_state_tooltip (void)
{
    NautilusGdrive *self = nautilus_gdrive_get ();
    const char *state = self->state;
    g_autofree char *when = self->last_sync > 0 ? ago (self->last_sync) : NULL;

    if (state == NULL || g_str_equal (state, "setup"))
    {
        return g_strdup (self->message != NULL && *self->message != '\0'
                         ? self->message : _("Google Drive is not connected yet"));
    }
    if (g_str_equal (state, "syncing"))
    {
        return g_strdup (_("Google Drive: syncing…"));
    }
    if (g_str_equal (state, "offline"))
    {
        return g_strdup (_("Google Drive: offline. Changes sync when you are back online."));
    }
    if (g_str_equal (state, "error"))
    {
        return g_strdup_printf (_("Google Drive: %s"), self->message != NULL ? self->message : _("sync failed"));
    }
    if (g_str_equal (state, "stopped"))
    {
        return g_strdup (_("Google Drive: syncing is stopped"));
    }
    if (when != NULL)
    {
        return g_strdup_printf (_("Google Drive: synced %s"), when);
    }
    return g_strdup (_("Google Drive"));
}

/* -------------------------------------------------------------- menus */

static void
append_path_item (GMenu      *section,
                  const char *label,
                  const char *action,
                  const char *path)
{
    g_autoptr (GMenuItem) item = g_menu_item_new (label, NULL);

    g_menu_item_set_action_and_target_value (item, action, g_variant_new_string (path));
    g_menu_append_item (section, item);
}

static void
append_paths_item (GMenu      *section,
                   const char *label,
                   const char *action,
                   GPtrArray  *paths)
{
    g_autoptr (GMenuItem) item = g_menu_item_new (label, NULL);

    g_menu_item_set_action_and_target_value (item, action,
                                             g_variant_new_strv ((const char * const *) paths->pdata,
                                                                 paths->len));
    g_menu_append_item (section, item);
}

gboolean
nautilus_gdrive_fill_menu (GMenu *section,
                           GList *selection)
{
    g_autoptr (GPtrArray) online = g_ptr_array_new_with_free_func (g_free);
    g_autoptr (GPtrArray) kept = g_ptr_array_new_with_free_func (g_free);
    g_autofree char *single = NULL;
    g_autoptr (GMenu) web = g_menu_new ();
    g_autoptr (GMenu) space = g_menu_new ();
    g_autoptr (GMenu) sync = g_menu_new ();
    guint n = 0;

    g_menu_remove_all (section);
    if (!nautilus_gdrive_enabled () || selection == NULL)
    {
        return FALSE;
    }
    for (GList *l = selection; l != NULL; l = l->next)
    {
        g_autoptr (GFile) location = nautilus_file_get_location (l->data);
        char *path;

        if (!nautilus_gdrive_contains (location))
        {
            return FALSE;
        }
        path = g_file_get_path (location);
        n++;
        if (single == NULL)
        {
            single = g_strdup (path);
        }
        if (nautilus_gdrive_is_online_only (location))
        {
            g_ptr_array_add (online, path);
        }
        else if (nautilus_file_is_directory (l->data) && !nautilus_gdrive_is_downloading (location))
        {
            g_ptr_array_add (kept, path);
        }
        else
        {
            g_free (path);
        }
    }

    if (n == 1)
    {
        append_path_item (web, _("Open in _Google Drive"), "app.gdrive-open-web", single);
        append_path_item (web, _("Copy _Link"), "app.gdrive-copy-link", single);
        append_path_item (web, _("Share With _Anyone Who Has the Link"), "app.gdrive-share", single);
        g_menu_append_section (section, NULL, G_MENU_MODEL (web));
    }
    if (online->len > 0)
    {
        append_paths_item (space, _("_Keep on This Computer"), "app.gdrive-keep", online);
    }
    if (kept->len > 0)
    {
        append_paths_item (space, _("_Free Up Space (Online Only)"), "app.gdrive-online-only", kept);
    }
    if (g_menu_model_get_n_items (G_MENU_MODEL (space)) > 0)
    {
        g_menu_append_section (section, NULL, G_MENU_MODEL (space));
    }
    g_menu_append (sync, _("_Sync Now"), "app.gdrive-sync");
    g_menu_append_section (section, NULL, G_MENU_MODEL (sync));
    return TRUE;
}

GMenuModel *
nautilus_gdrive_place_menu (void)
{
    NautilusGdrive *self = nautilus_gdrive_get ();
    GMenu *section = g_menu_new ();
    g_autofree char *tooltip = nautilus_gdrive_get_state_tooltip ();

    if (self->state == NULL || g_str_equal (self->state, "setup") || g_str_equal (self->state, "stopped"))
    {
        g_menu_append (section, _("_Connect Google Drive…"), "app.gdrive-connect");
    }
    else
    {
        g_menu_append (section, _("_Sync Now"), "app.gdrive-sync");
        append_path_item (section, _("Open in _Google Drive"), "app.gdrive-open-web", self->folder);
    }
    /* Not an action: shows as a dimmed line saying how things are. */
    g_menu_append (section, tooltip, NULL);
    return G_MENU_MODEL (section);
}

/* -------------------------------------------------------- status page */

static GtkWidget *
page_button (const char *label,
             const char *action,
             GVariant   *target,
             gboolean    suggested)
{
    GtkWidget *button = gtk_button_new_with_mnemonic (label);

    gtk_widget_set_halign (button, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class (button, "pill");
    if (suggested)
    {
        gtk_widget_add_css_class (button, "suggested-action");
    }
    gtk_actionable_set_action_name (GTK_ACTIONABLE (button), action);
    if (target != NULL)
    {
        gtk_actionable_set_action_target_value (GTK_ACTIONABLE (button), target);
    }
    return button;
}

gboolean
nautilus_gdrive_fill_status_page (AdwStatusPage *page,
                                  GFile         *location)
{
    NautilusGdrive *self;
    g_autofree char *path = NULL;
    g_autofree char *name = NULL;
    g_autofree char *description = NULL;
    GtkWidget *box;

    if (!nautilus_gdrive_enabled () || location == NULL)
    {
        return FALSE;
    }
    self = nautilus_gdrive_get ();
    path = native_path (location);

    if (nautilus_gdrive_is_root (location) &&
        (self->state == NULL || g_str_equal (self->state, "setup") || g_str_equal (self->state, "stopped")))
    {
        adw_status_page_set_icon_name (page, CLOUD_ICON);
        adw_status_page_set_title (page, _("Google Drive"));
        adw_status_page_set_description (page,
                                         self->message != NULL && *self->message != '\0'
                                         ? self->message
                                         : _("Connect your Google account to keep this folder and your Drive in sync."));
        adw_status_page_set_child (page, page_button (_("_Connect Google Drive…"), "app.gdrive-connect",
                                                      NULL, TRUE));
        return TRUE;
    }

    if (path == NULL || (!nautilus_gdrive_is_downloading (location) && !nautilus_gdrive_is_online_only (location)))
    {
        return FALSE;
    }

    name = g_path_get_basename (path);
    if (nautilus_gdrive_is_downloading (location))
    {
        adw_status_page_set_icon_name (page, "folder-download-symbolic");
        adw_status_page_set_title (page, _("Downloading…"));
        description = g_strdup_printf (_("“%s” is coming down from Google Drive. It will stay on this computer."), name);
        adw_status_page_set_description (page, description);
        adw_status_page_set_child (page, adw_spinner_new ());
        return TRUE;
    }

    adw_status_page_set_icon_name (page, CLOUD_ICON);
    adw_status_page_set_title (page, _("Online Only"));
    description = g_strdup_printf (_("“%s” is on Google Drive, but not on this computer."), name);
    adw_status_page_set_description (page, description);
    box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    {
        const char *paths[] = { path, NULL };

        gtk_box_append (GTK_BOX (box), page_button (_("_Keep on This Computer"), "app.gdrive-keep",
                                                    g_variant_new_strv (paths, 1), TRUE));
    }
    gtk_box_append (GTK_BOX (box), page_button (_("Open in _Google Drive"), "app.gdrive-open-web",
                                                g_variant_new_string (path), FALSE));
    adw_status_page_set_child (page, box);
    return TRUE;
}
