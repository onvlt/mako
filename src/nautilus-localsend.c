/*
 * nautilus-localsend.c: "Send to Device…", to LocalSend apps on the network
 *
 * LocalSend (localsend.org) sends files between phones and computers on
 * the same network, with no account and no cloud. Mako speaks its
 * protocol (v2) as a sender only, and only while the dialog is open:
 *
 *  - it says hello to the multicast group 224.0.0.167:53317, saying it
 *    can be answered over plain HTTP on a port of its own, where a small
 *    server takes the answers (POST /api/localsend/v2/register); answers
 *    and hellos sent to the group itself are read too when the port is
 *    free to share;
 *  - the devices found are listed; picking one asks it to take the files
 *    (prepare-upload: the other side shows Accept / Decline, or asks for a
 *    PIN), then each file is uploaded over HTTPS (the devices' own
 *    certificates, which are self-signed, are accepted), with progress
 *    and a Cancel that tells the other side.
 *
 * Folders aren't sent; the menu item is off when one is selected.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "nautilus-localsend"

#include "nautilus-localsend.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include "nautilus-file.h"

#define GROUP "224.0.0.167"
#define PORT 53317
#define VERSION "2.0"
#define ANNOUNCE_EVERY_S 3

/* ------------------------------------------------------------ Devices */

typedef struct
{
    char *alias;
    char *model;
    char *type;
    char *fingerprint;
    char *host;
    guint port;
    gboolean https;
} Device;

static void
device_free (Device *device)
{
    g_free (device->alias);
    g_free (device->model);
    g_free (device->type);
    g_free (device->fingerprint);
    g_free (device->host);
    g_free (device);
}

static const char *
device_icon (Device *device)
{
    if (g_strcmp0 (device->type, "mobile") == 0)
    {
        return "phone-symbolic";
    }
    if (g_strcmp0 (device->type, "web") == 0)
    {
        return "web-browser-symbolic";
    }
    if (g_strcmp0 (device->type, "server") == 0 || g_strcmp0 (device->type, "headless") == 0)
    {
        return "network-server-symbolic";
    }
    return "computer-symbolic";
}

/* ------------------------------------------------------------- State */

typedef struct
{
    gboolean closed;
    AdwDialog *dialog;          /* weak */
    GList *files;               /* NautilusFile */
    guint64 total;
    char *fingerprint;
    char *alias;

    /* Finding devices */
    SoupServer *server;
    guint server_port;
    GSocket *sender;
    GSocket *listener;
    GSource *listen_source;
    guint announce_id;
    GHashTable *devices;        /* "host:port" -> Device */
    GtkListBox *list;
    GtkStack *pick_stack;       /* searching / list */

    /* Sending */
    SoupSession *session;
    GCancellable *cancellable;
    Device *target;             /* a copy */
    char *pin;
    char *session_id;
    GHashTable *tokens;         /* file id -> token */
    GList *upload;              /* the file being uploaded */
    guint upload_index;
    guint64 sent;
    gboolean done;

    GtkStack *stack;            /* pick / send */
    AdwStatusPage *status;
    GtkProgressBar *progress;
    GtkWidget *cancel_button;
    GtkWidget *close_button;
} Send;

static Send *
send_ref (Send *send)
{
    return g_rc_box_acquire (send);
}

static void
send_clear (Send *send)
{
    g_clear_list (&send->files, g_object_unref);
    g_free (send->fingerprint);
    g_free (send->alias);
    g_clear_object (&send->server);
    g_clear_object (&send->sender);
    g_clear_object (&send->listener);
    g_clear_pointer (&send->devices, g_hash_table_unref);
    g_clear_object (&send->session);
    g_clear_object (&send->cancellable);
    g_clear_pointer (&send->target, device_free);
    g_free (send->pin);
    g_free (send->session_id);
    g_clear_pointer (&send->tokens, g_hash_table_unref);
}

static void
send_unref (Send *send)
{
    g_rc_box_release_full (send, (GDestroyNotify) send_clear);
}

/* Our side, as LocalSend wants to know it. */
static JsonNode *
our_info (Send     *send,
          gboolean  announce)
{
    g_autoptr (JsonBuilder) builder = json_builder_new ();

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "alias");
    json_builder_add_string_value (builder, send->alias);
    json_builder_set_member_name (builder, "version");
    json_builder_add_string_value (builder, VERSION);
    json_builder_set_member_name (builder, "deviceModel");
    json_builder_add_string_value (builder, "Mako");
    json_builder_set_member_name (builder, "deviceType");
    json_builder_add_string_value (builder, "desktop");
    json_builder_set_member_name (builder, "fingerprint");
    json_builder_add_string_value (builder, send->fingerprint);
    json_builder_set_member_name (builder, "port");
    json_builder_add_int_value (builder, send->server_port);
    json_builder_set_member_name (builder, "protocol");
    json_builder_add_string_value (builder, "http");
    json_builder_set_member_name (builder, "download");
    json_builder_add_boolean_value (builder, FALSE);
    if (announce)
    {
        json_builder_set_member_name (builder, "announce");
        json_builder_add_boolean_value (builder, TRUE);
    }
    json_builder_end_object (builder);

    return json_builder_get_root (builder);
}

static char *
to_json (JsonNode *node,
         gsize    *length)
{
    g_autoptr (JsonGenerator) generator = json_generator_new ();

    json_generator_set_root (generator, node);
    return json_generator_to_data (generator, length);
}

/* --------------------------------------------------------- The list */

static void on_device_activated (GtkListBox    *list,
                                 GtkListBoxRow *row,
                                 Send          *send);

static void
show_devices (Send *send)
{
    GtkWidget *child;
    GHashTableIter iter;
    gpointer key, value;

    if (send->closed || send->list == NULL)
    {
        return;
    }
    while ((child = gtk_widget_get_first_child (GTK_WIDGET (send->list))) != NULL)
    {
        gtk_list_box_remove (send->list, child);
    }

    g_hash_table_iter_init (&iter, send->devices);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        Device *device = value;
        GtkWidget *row = adw_action_row_new ();
        GtkWidget *icon = gtk_image_new_from_icon_name (device_icon (device));
        GtkWidget *arrow = gtk_image_new_from_icon_name ("go-next-symbolic");
        g_autofree char *subtitle = device->model != NULL && device->model[0] != '\0'
                                    ? g_strdup_printf ("%s · %s", device->model, device->host)
                                    : g_strdup (device->host);

        adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
        adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), device->alias);
        adw_action_row_set_subtitle (ADW_ACTION_ROW (row), subtitle);
        gtk_image_set_pixel_size (GTK_IMAGE (icon), 24);
        adw_action_row_add_prefix (ADW_ACTION_ROW (row), icon);
        adw_action_row_add_suffix (ADW_ACTION_ROW (row), arrow);
        gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
        g_object_set_data_full (G_OBJECT (row), "key", g_strdup (key), g_free);
        gtk_list_box_append (send->list, row);
    }

    gtk_stack_set_visible_child_name (send->pick_stack,
                                      g_hash_table_size (send->devices) > 0 ? "list" : "searching");
}

static void
add_device (Send       *send,
            JsonObject *object,
            const char *host)
{
    Device *device;
    const char *fingerprint = json_object_get_string_member_with_default (object, "fingerprint", "");
    const char *protocol = json_object_get_string_member_with_default (object, "protocol", "https");
    g_autofree char *key = NULL;

    if (host == NULL || g_strcmp0 (fingerprint, send->fingerprint) == 0)
    {
        return;
    }
    /* IPv4 addresses come mapped into IPv6 to a dual-stack server. */
    if (g_str_has_prefix (host, "::ffff:"))
    {
        host += strlen ("::ffff:");
    }

    device = g_new0 (Device, 1);
    device->alias = g_strdup (json_object_get_string_member_with_default (object, "alias", _("Unknown Device")));
    device->model = g_strdup (json_object_get_string_member_with_default (object, "deviceModel", NULL));
    device->type = g_strdup (json_object_get_string_member_with_default (object, "deviceType", "desktop"));
    device->fingerprint = g_strdup (fingerprint);
    device->host = g_strdup (host);
    device->port = json_object_get_int_member_with_default (object, "port", PORT);
    device->https = g_strcmp0 (protocol, "http") != 0;

    key = g_strdup_printf ("%s:%u", device->host, device->port);
    if (g_hash_table_contains (send->devices, key))
    {
        device_free (device);
        return;
    }
    g_hash_table_insert (send->devices, g_steal_pointer (&key), device);
    show_devices (send);
}

/* -------------------------------------------------------- Discovery */

static void
on_register (SoupServer        *server,
             SoupServerMessage *message,
             const char        *path,
             GHashTable        *query,
             gpointer           user_data)
{
    Send *send = user_data;
    SoupMessageBody *body = soup_server_message_get_request_body (message);
    g_autoptr (GBytes) bytes = soup_message_body_flatten (body);
    g_autoptr (JsonParser) parser = json_parser_new ();
    g_autoptr (JsonNode) info = NULL;
    g_autofree char *reply = NULL;
    gsize length;

    if (soup_server_message_get_method (message) != SOUP_METHOD_POST ||
        !json_parser_load_from_data (parser, g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes), NULL) ||
        !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    {
        soup_server_message_set_status (message, SOUP_STATUS_BAD_REQUEST, NULL);
        return;
    }

    add_device (send, json_node_get_object (json_parser_get_root (parser)),
                soup_server_message_get_remote_host (message));

    info = our_info (send, FALSE);
    reply = to_json (info, &length);
    soup_server_message_set_status (message, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response (message, "application/json", SOUP_MEMORY_COPY, reply, length);
}

static gboolean
announce (gpointer data)
{
    Send *send = data;
    g_autoptr (GInetAddress) group = g_inet_address_new_from_string (GROUP);
    g_autoptr (GSocketAddress) address = g_inet_socket_address_new (group, PORT);
    g_autoptr (JsonNode) info = our_info (send, TRUE);
    g_autofree char *text = NULL;
    gsize length;

    if (send->sender == NULL)
    {
        return G_SOURCE_REMOVE;
    }
    text = to_json (info, &length);
    g_socket_send_to (send->sender, address, text, length, NULL, NULL);
    return G_SOURCE_CONTINUE;
}

/* Hellos and answers sent to the group, when we could join it. */
static gboolean
on_datagram (GSocket      *socket,
             GIOCondition  condition,
             gpointer      data)
{
    Send *send = data;
    char buffer[8192];
    g_autoptr (GSocketAddress) from = NULL;
    gssize got = g_socket_receive_from (socket, &from, buffer, sizeof buffer - 1, NULL, NULL);
    g_autoptr (JsonParser) parser = json_parser_new ();

    if (got <= 0 || !G_IS_INET_SOCKET_ADDRESS (from))
    {
        return G_SOURCE_CONTINUE;
    }
    buffer[got] = '\0';
    if (json_parser_load_from_data (parser, buffer, got, NULL) &&
        JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    {
        GInetAddress *inet = g_inet_socket_address_get_address (G_INET_SOCKET_ADDRESS (from));
        g_autofree char *host = g_inet_address_to_string (inet);

        add_device (send, json_node_get_object (json_parser_get_root (parser)), host);
    }
    return G_SOURCE_CONTINUE;
}

static void
start_discovery (Send *send)
{
    g_autoptr (GError) error = NULL;
    GSList *uris;

    send->server = soup_server_new (NULL, NULL);
    soup_server_add_handler (send->server, "/api/localsend/v2/register", on_register, send, NULL);
    if (!soup_server_listen_all (send->server, 0, 0, &error))
    {
        g_warning ("LocalSend: can't listen: %s", error->message);
        g_clear_error (&error);
    }
    uris = soup_server_get_uris (send->server);
    if (uris != NULL)
    {
        send->server_port = g_uri_get_port (uris->data);
    }
    g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

    send->sender = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, &error);
    if (send->sender != NULL)
    {
        g_socket_set_multicast_loopback (send->sender, TRUE);
        g_socket_set_multicast_ttl (send->sender, 1);
    }
    g_clear_error (&error);

    /* The group's own port, shared with a LocalSend app on this computer
     * if it allows that; without it, answers come by HTTP only. */
    send->listener = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, NULL);
    if (send->listener != NULL)
    {
        g_autoptr (GInetAddress) any = g_inet_address_new_any (G_SOCKET_FAMILY_IPV4);
        g_autoptr (GSocketAddress) address = g_inet_socket_address_new (any, PORT);
        g_autoptr (GInetAddress) group = g_inet_address_new_from_string (GROUP);

        if (g_socket_bind (send->listener, address, TRUE, NULL) &&
            g_socket_join_multicast_group (send->listener, group, FALSE, NULL, NULL))
        {
            g_socket_set_blocking (send->listener, FALSE);
            send->listen_source = g_socket_create_source (send->listener, G_IO_IN, NULL);
            g_source_set_callback (send->listen_source, (GSourceFunc) (GCallback) on_datagram, send, NULL);
            g_source_attach (send->listen_source, NULL);
        }
        else
        {
            g_clear_object (&send->listener);
        }
    }

    announce (send);
    send->announce_id = g_timeout_add_seconds (ANNOUNCE_EVERY_S, announce, send);
}

static void
stop_discovery (Send *send)
{
    g_clear_handle_id (&send->announce_id, g_source_remove);
    if (send->listen_source != NULL)
    {
        g_source_destroy (send->listen_source);
        g_clear_pointer (&send->listen_source, g_source_unref);
    }
    if (send->server != NULL)
    {
        soup_server_disconnect (send->server);
    }
}

/* ---------------------------------------------------------- Sending */

static void
set_state (Send       *send,
           const char *icon,
           const char *title,
           const char *description,
           gboolean    finished)
{
    if (send->closed)
    {
        return;
    }
    adw_status_page_set_icon_name (send->status, icon);
    adw_status_page_set_title (send->status, title);
    adw_status_page_set_description (send->status, description);
    gtk_widget_set_visible (send->cancel_button, !finished);
    gtk_widget_set_visible (send->close_button, finished);
    gtk_widget_set_visible (GTK_WIDGET (send->progress), !finished);
}

static void
fail (Send       *send,
      const char *title,
      const char *description)
{
    send->done = TRUE;
    set_state (send, "dialog-warning-symbolic", title, description, TRUE);
}

static char *
url_for (Send       *send,
         const char *path,
         const char *query)
{
    Device *device = send->target;
    gboolean v6 = strchr (device->host, ':') != NULL;

    return g_strdup_printf ("%s://%s%s%s:%u/api/localsend/v2/%s%s%s",
                            device->https ? "https" : "http",
                            v6 ? "[" : "", device->host, v6 ? "]" : "", device->port,
                            path, query != NULL ? "?" : "", query != NULL ? query : "");
}

static gboolean
accept_any_certificate (SoupMessage          *message,
                        GTlsCertificate      *certificate,
                        GTlsCertificateFlags  errors,
                        gpointer              data)
{
    /* LocalSend devices make their own certificates. */
    return TRUE;
}

static SoupMessage *
new_message (Send       *send,
             const char *path,
             const char *query)
{
    g_autofree char *url = url_for (send, path, query);
    SoupMessage *message = soup_message_new (SOUP_METHOD_POST, url);

    if (message != NULL)
    {
        g_signal_connect (message, "accept-certificate", G_CALLBACK (accept_any_certificate), NULL);
    }
    return message;
}

static void
update_progress (Send *send)
{
    if (!send->closed && send->total > 0)
    {
        gtk_progress_bar_set_fraction (send->progress, (double) send->sent / send->total);
    }
}

static void upload_next (Send *send);

static void
on_wrote_body_data (SoupMessage *message,
                    guint        chunk,
                    Send        *send)
{
    send->sent += chunk;
    update_progress (send);
}

static void
on_uploaded (GObject      *source,
             GAsyncResult *result,
             gpointer      data)
{
    Send *send = data;
    SoupMessage *message = soup_session_get_async_result_message (SOUP_SESSION (source), result);
    g_autoptr (GError) error = NULL;
    g_autoptr (GBytes) reply = soup_session_send_and_read_finish (SOUP_SESSION (source), result, &error);
    guint status = soup_message_get_status (message);

    if (!send->done)
    {
        if (reply == NULL || !SOUP_STATUS_IS_SUCCESSFUL (status))
        {
            g_autofree char *why = error != NULL ? g_strdup (error->message)
                                                 : g_strdup_printf (_("The device answered %u."), status);

            if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            {
                fail (send, _("Sending Stopped"), why);
            }
        }
        else
        {
            send->upload = send->upload->next;
            send->upload_index++;
            upload_next (send);
        }
    }
    send_unref (send);
}

static void
upload_next (Send *send)
{
    NautilusFile *file;
    g_autofree char *id = NULL;
    const char *token;
    g_autoptr (GFile) location = NULL;
    g_autoptr (GFileInputStream) stream = NULL;
    g_autoptr (GError) error = NULL;
    g_autoptr (SoupMessage) message = NULL;
    g_autofree char *query = NULL;
    g_autofree char *escaped_session = NULL;
    g_autofree char *escaped_token = NULL;

    /* Files the other side already has get no token: skip them. */
    while (send->upload != NULL)
    {
        g_free (id);
        id = g_strdup_printf ("f%u", send->upload_index);
        if (g_hash_table_contains (send->tokens, id))
        {
            break;
        }
        send->sent += nautilus_file_get_size (send->upload->data);
        send->upload = send->upload->next;
        send->upload_index++;
    }

    if (send->upload == NULL)
    {
        g_autofree char *description = g_strdup_printf (_("Everything arrived on “%s”."), send->target->alias);

        send->done = TRUE;
        set_state (send, "object-select-symbolic", _("Sent"), description, TRUE);
        return;
    }

    file = send->upload->data;
    token = g_hash_table_lookup (send->tokens, id);
    location = nautilus_file_get_location (file);
    stream = g_file_read (location, send->cancellable, &error);
    if (stream == NULL)
    {
        fail (send, _("Sending Stopped"), error->message);
        return;
    }

    {
        g_autofree char *description = g_strdup_printf (_("“%s” (%u of %u)"), nautilus_file_get_display_name (file),
                                                        send->upload_index + 1, g_list_length (send->files));

        set_state (send, "send-to-symbolic", _("Sending…"), description, FALSE);
    }

    escaped_session = g_uri_escape_string (send->session_id, NULL, FALSE);
    escaped_token = g_uri_escape_string (token, NULL, FALSE);
    query = g_strdup_printf ("sessionId=%s&fileId=%s&token=%s", escaped_session, id, escaped_token);
    message = new_message (send, "upload", query);
    soup_message_set_request_body (message, "application/octet-stream", G_INPUT_STREAM (stream),
                                   nautilus_file_get_size (file));
    g_signal_connect (message, "wrote-body-data", G_CALLBACK (on_wrote_body_data), send);
    soup_session_send_and_read_async (send->session, message, G_PRIORITY_DEFAULT, send->cancellable,
                                      on_uploaded, send_ref (send));
}

static void ask_pin (Send *send);

static void
on_prepared (GObject      *source,
             GAsyncResult *result,
             gpointer      data)
{
    Send *send = data;
    SoupMessage *message = soup_session_get_async_result_message (SOUP_SESSION (source), result);
    g_autoptr (GError) error = NULL;
    g_autoptr (GBytes) reply = soup_session_send_and_read_finish (SOUP_SESSION (source), result, &error);
    guint status = soup_message_get_status (message);

    if (send->done || g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        send_unref (send);
        return;
    }

    if (reply == NULL)
    {
        fail (send, _("Can't Reach the Device"), error->message);
    }
    else if (status == SOUP_STATUS_NO_CONTENT)
    {
        send->done = TRUE;
        set_state (send, "object-select-symbolic", _("Sent"), _("The device already had these files."), TRUE);
    }
    else if (status == SOUP_STATUS_UNAUTHORIZED)
    {
        ask_pin (send);
    }
    else if (status == SOUP_STATUS_FORBIDDEN)
    {
        g_autofree char *description = g_strdup_printf (_("“%s” said no."), send->target->alias);

        fail (send, _("Declined"), description);
    }
    else if (status == SOUP_STATUS_CONFLICT || status == 429)
    {
        fail (send, _("The Device Is Busy"), _("It is taking files from someone else. Try again in a moment."));
    }
    else if (!SOUP_STATUS_IS_SUCCESSFUL (status))
    {
        g_autofree char *description = g_strdup_printf (_("The device answered %u."), status);

        fail (send, _("Sending Failed"), description);
    }
    else
    {
        g_autoptr (JsonParser) parser = json_parser_new ();
        JsonObject *object = NULL;
        JsonObject *files = NULL;

        if (json_parser_load_from_data (parser, g_bytes_get_data (reply, NULL), g_bytes_get_size (reply), NULL) &&
            JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
        {
            object = json_node_get_object (json_parser_get_root (parser));
            files = json_object_get_object_member (object, "files");
        }
        if (object == NULL || files == NULL || !json_object_has_member (object, "sessionId"))
        {
            fail (send, _("Sending Failed"), _("The device's answer made no sense."));
        }
        else
        {
            g_autoptr (GList) ids = json_object_get_members (files);

            send->session_id = g_strdup (json_object_get_string_member (object, "sessionId"));
            send->tokens = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
            for (GList *l = ids; l != NULL; l = l->next)
            {
                g_hash_table_insert (send->tokens, g_strdup (l->data),
                                     g_strdup (json_object_get_string_member (files, l->data)));
            }
            send->upload = send->files;
            send->upload_index = 0;
            upload_next (send);
        }
    }
    send_unref (send);
}

static char *
iso_time (guint64 seconds)
{
    g_autoptr (GDateTime) time = g_date_time_new_from_unix_utc (seconds);

    return time != NULL ? g_date_time_format_iso8601 (time) : NULL;
}

static void
prepare (Send *send)
{
    g_autoptr (JsonBuilder) builder = json_builder_new ();
    g_autoptr (JsonNode) root = NULL;
    g_autoptr (SoupMessage) message = NULL;
    g_autoptr (GBytes) body = NULL;
    g_autofree char *text = NULL;
    g_autofree char *query = NULL;
    g_autofree char *description = NULL;
    gsize length;
    guint i = 0;

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "info");
    json_builder_add_value (builder, our_info (send, FALSE));
    json_builder_set_member_name (builder, "files");
    json_builder_begin_object (builder);
    for (GList *l = send->files; l != NULL; l = l->next, i++)
    {
        NautilusFile *file = l->data;
        g_autofree char *id = g_strdup_printf ("f%u", i);
        g_autofree char *modified = iso_time (nautilus_file_get_mtime (file));

        json_builder_set_member_name (builder, id);
        json_builder_begin_object (builder);
        json_builder_set_member_name (builder, "id");
        json_builder_add_string_value (builder, id);
        json_builder_set_member_name (builder, "fileName");
        json_builder_add_string_value (builder, nautilus_file_get_display_name (file));
        json_builder_set_member_name (builder, "size");
        json_builder_add_int_value (builder, nautilus_file_get_size (file));
        json_builder_set_member_name (builder, "fileType");
        json_builder_add_string_value (builder, nautilus_file_get_mime_type (file));
        if (modified != NULL)
        {
            json_builder_set_member_name (builder, "metadata");
            json_builder_begin_object (builder);
            json_builder_set_member_name (builder, "modified");
            json_builder_add_string_value (builder, modified);
            json_builder_end_object (builder);
        }
        json_builder_end_object (builder);
    }
    json_builder_end_object (builder);
    json_builder_end_object (builder);

    root = json_builder_get_root (builder);
    text = to_json (root, &length);
    body = g_bytes_new_take (g_steal_pointer (&text), length);

    if (send->pin != NULL)
    {
        g_autofree char *escaped = g_uri_escape_string (send->pin, NULL, FALSE);

        query = g_strdup_printf ("pin=%s", escaped);
    }
    message = new_message (send, "prepare-upload", query);
    if (message == NULL)
    {
        fail (send, _("Can't Reach the Device"), send->target->host);
        return;
    }
    soup_message_set_request_body_from_bytes (message, "application/json", body);

    description = g_strdup_printf (_("Accept the files on “%s”."), send->target->alias);
    set_state (send, "send-to-symbolic", _("Waiting…"), description, FALSE);
    gtk_progress_bar_set_fraction (send->progress, 0);
    soup_session_send_and_read_async (send->session, message, G_PRIORITY_DEFAULT, send->cancellable,
                                      on_prepared, send_ref (send));
}

static void
on_pin_response (AdwAlertDialog *dialog,
                 const char     *response,
                 Send           *send)
{
    GtkEditable *entry = g_object_get_data (G_OBJECT (dialog), "entry");

    if (!send->closed && g_str_equal (response, "send"))
    {
        g_free (send->pin);
        send->pin = g_strdup (gtk_editable_get_text (entry));
        prepare (send);
    }
    else if (!send->closed)
    {
        fail (send, _("Not Sent"), _("The device wants a PIN."));
    }
}

static void
ask_pin (Send *send)
{
    AdwDialog *dialog;
    GtkWidget *entry;

    if (send->closed || send->dialog == NULL)
    {
        return;
    }
    dialog = adw_alert_dialog_new (_("PIN"), send->pin != NULL ? _("That PIN was wrong. Try again.")
                                                               : _("The device asks for its PIN."));
    entry = gtk_password_entry_new ();
    gtk_password_entry_set_show_peek_icon (GTK_PASSWORD_ENTRY (entry), TRUE);
    adw_alert_dialog_set_extra_child (ADW_ALERT_DIALOG (dialog), entry);
    adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", _("_Cancel"), "send", _("_Send"), NULL);
    adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "send", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "send");
    g_object_set_data (G_OBJECT (dialog), "entry", entry);
    g_object_set (entry, "activates-default", TRUE, NULL);
    g_signal_connect_data (dialog, "response", G_CALLBACK (on_pin_response), send_ref (send),
                           (GClosureNotify) (void (*) (void)) send_unref, 0);
    adw_dialog_present (dialog, GTK_WIDGET (send->dialog));
}

static void
on_device_activated (GtkListBox    *list,
                     GtkListBoxRow *row,
                     Send          *send)
{
    const char *key = g_object_get_data (G_OBJECT (row), "key");
    Device *device = g_hash_table_lookup (send->devices, key);

    if (device == NULL)
    {
        return;
    }
    g_clear_pointer (&send->target, device_free);
    send->target = g_new0 (Device, 1);
    send->target->alias = g_strdup (device->alias);
    send->target->host = g_strdup (device->host);
    send->target->port = device->port;
    send->target->https = device->https;
    send->done = FALSE;
    send->sent = 0;
    g_clear_pointer (&send->session_id, g_free);
    g_clear_pointer (&send->tokens, g_hash_table_unref);
    g_clear_pointer (&send->pin, g_free);
    g_set_object (&send->cancellable, g_cancellable_new ());

    gtk_stack_set_visible_child_name (send->stack, "send");
    prepare (send);
}

static void
tell_cancelled (Send *send)
{
    g_autofree char *escaped = NULL;
    g_autofree char *query = NULL;
    g_autoptr (SoupMessage) message = NULL;

    if (send->session_id == NULL || send->target == NULL)
    {
        return;
    }
    escaped = g_uri_escape_string (send->session_id, NULL, FALSE);
    query = g_strdup_printf ("sessionId=%s", escaped);
    message = new_message (send, "cancel", query);
    if (message != NULL)
    {
        soup_session_send_async (send->session, message, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
    }
}

static void
on_cancel_clicked (Send *send)
{
    if (!send->done)
    {
        send->done = TRUE;
        g_cancellable_cancel (send->cancellable);
        tell_cancelled (send);
    }
    gtk_stack_set_visible_child_name (send->stack, "pick");
}

static void
on_dialog_closed (AdwDialog *dialog,
                  Send      *send)
{
    if (!send->done && send->cancellable != NULL)
    {
        send->done = TRUE;
        g_cancellable_cancel (send->cancellable);
        tell_cancelled (send);
    }
    send->closed = TRUE;
    send->list = NULL;
    stop_discovery (send);
    send_unref (send);
}

/* ------------------------------------------------------------- Dialog */

gboolean
nautilus_localsend_can_send (GList *files)
{
    if (files == NULL)
    {
        return FALSE;
    }
    for (GList *l = files; l != NULL; l = l->next)
    {
        g_autoptr (GFile) location = nautilus_file_get_location (l->data);

        if (!g_file_is_native (location) || !nautilus_file_is_regular_file (l->data))
        {
            return FALSE;
        }
    }
    return TRUE;
}

static GtkWidget *
build_pick_page (Send *send)
{
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget *what = gtk_label_new (NULL);
    GtkWidget *searching = adw_status_page_new ();
    GtkWidget *list_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget *scroller = gtk_scrolled_window_new ();
    GtkWidget *hint = gtk_label_new (_("Devices show up when LocalSend is open on them, on the same network."));
    g_autofree char *size = g_format_size (send->total);
    guint n = g_list_length (send->files);
    g_autofree char *files = g_strdup_printf (ngettext ("%u file · %s", "%u files · %s", n), n, size);

    gtk_widget_set_margin_start (box, 18);
    gtk_widget_set_margin_end (box, 18);
    gtk_widget_set_margin_bottom (box, 18);

    gtk_label_set_text (GTK_LABEL (what), files);
    gtk_widget_add_css_class (what, "dim-label");
    gtk_box_append (GTK_BOX (box), what);

    send->pick_stack = GTK_STACK (gtk_stack_new ());
    gtk_stack_set_transition_type (send->pick_stack, GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_widget_set_vexpand (GTK_WIDGET (send->pick_stack), TRUE);

    adw_status_page_set_paintable (ADW_STATUS_PAGE (searching), GDK_PAINTABLE (adw_spinner_paintable_new (searching)));
    adw_status_page_set_title (ADW_STATUS_PAGE (searching), _("Looking for Devices"));
    adw_status_page_set_description (ADW_STATUS_PAGE (searching),
                                     _("Open LocalSend on the phone or computer to send to."));
    gtk_widget_add_css_class (searching, "compact");
    gtk_stack_add_named (send->pick_stack, searching, "searching");

    send->list = GTK_LIST_BOX (gtk_list_box_new ());
    gtk_list_box_set_selection_mode (send->list, GTK_SELECTION_NONE);
    gtk_widget_add_css_class (GTK_WIDGET (send->list), "boxed-list");
    gtk_widget_set_valign (GTK_WIDGET (send->list), GTK_ALIGN_START);
    g_signal_connect (send->list, "row-activated", G_CALLBACK (on_device_activated), send);
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), GTK_WIDGET (send->list));
    gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroller), TRUE);
    gtk_box_append (GTK_BOX (list_box), scroller);
    gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
    gtk_widget_add_css_class (hint, "dim-label");
    gtk_widget_add_css_class (hint, "caption");
    gtk_box_append (GTK_BOX (list_box), hint);
    gtk_stack_add_named (send->pick_stack, list_box, "list");

    gtk_box_append (GTK_BOX (box), GTK_WIDGET (send->pick_stack));
    return box;
}

static GtkWidget *
build_send_page (Send *send)
{
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);

    gtk_widget_set_margin_start (box, 18);
    gtk_widget_set_margin_end (box, 18);
    gtk_widget_set_margin_bottom (box, 18);

    send->status = ADW_STATUS_PAGE (adw_status_page_new ());
    gtk_widget_add_css_class (GTK_WIDGET (send->status), "compact");
    gtk_widget_set_vexpand (GTK_WIDGET (send->status), TRUE);
    gtk_box_append (GTK_BOX (box), GTK_WIDGET (send->status));

    send->progress = GTK_PROGRESS_BAR (gtk_progress_bar_new ());
    gtk_box_append (GTK_BOX (box), GTK_WIDGET (send->progress));

    gtk_widget_set_halign (buttons, GTK_ALIGN_CENTER);
    send->cancel_button = gtk_button_new_with_mnemonic (_("_Cancel"));
    gtk_widget_add_css_class (send->cancel_button, "pill");
    g_signal_connect_swapped (send->cancel_button, "clicked", G_CALLBACK (on_cancel_clicked), send);
    gtk_box_append (GTK_BOX (buttons), send->cancel_button);
    send->close_button = gtk_button_new_with_mnemonic (_("_Done"));
    gtk_widget_add_css_class (send->close_button, "pill");
    gtk_widget_add_css_class (send->close_button, "suggested-action");
    gtk_box_append (GTK_BOX (buttons), send->close_button);
    gtk_box_append (GTK_BOX (box), buttons);

    return box;
}

void
nautilus_localsend_present (GList     *files,
                            GtkWidget *parent)
{
    Send *send;
    AdwDialog *dialog;
    GtkWidget *toolbar = adw_toolbar_view_new ();
    GtkWidget *header = adw_header_bar_new ();

    if (!nautilus_localsend_can_send (files))
    {
        return;
    }

    send = g_rc_box_new0 (Send);
    send->files = nautilus_file_list_copy (files);
    for (GList *l = send->files; l != NULL; l = l->next)
    {
        send->total += nautilus_file_get_size (l->data);
    }
    send->fingerprint = g_uuid_string_random ();
    /* Translators: how this computer shows on other devices; %s is its name. */
    send->alias = g_strdup_printf (_("Mako on %s"), g_get_host_name ());
    send->devices = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) device_free);
    send->session = soup_session_new ();
    /* Waiting for the other side to accept can take a while. */
    soup_session_set_timeout (send->session, 0);
    soup_session_set_idle_timeout (send->session, 0);
    send->cancellable = g_cancellable_new ();
    send->done = TRUE;

    dialog = adw_dialog_new ();
    send->dialog = dialog;
    g_object_add_weak_pointer (G_OBJECT (dialog), (gpointer *) &send->dialog);
    adw_dialog_set_title (dialog, _("Send to Device"));
    adw_dialog_set_content_width (dialog, 420);
    adw_dialog_set_content_height (dialog, 440);

    send->stack = GTK_STACK (gtk_stack_new ());
    gtk_stack_set_transition_type (send->stack, GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
    gtk_stack_add_named (send->stack, build_pick_page (send), "pick");
    gtk_stack_add_named (send->stack, build_send_page (send), "send");
    g_signal_connect_swapped (send->close_button, "clicked", G_CALLBACK (adw_dialog_close), dialog);

    adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);
    adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), GTK_WIDGET (send->stack));
    adw_dialog_set_child (dialog, toolbar);
    g_signal_connect (dialog, "closed", G_CALLBACK (on_dialog_closed), send);

    start_discovery (send);
    show_devices (send);
    adw_dialog_present (dialog, parent);
}
