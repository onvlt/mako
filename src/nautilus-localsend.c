/*
 * nautilus-localsend.c: LocalSend, sending files to devices nearby
 *
 * LocalSend (localsend.org) sends files between phones and computers on
 * the same network, with no account and no cloud. Mako speaks its
 * protocol (v2) as a sender only, and only while something shows the
 * devices (the LocalSend place in a tab, or the dialog):
 *
 *  - it says hello to the multicast group 224.0.0.167:53317, saying it
 *    can be answered over plain HTTP on a port of its own, where a small
 *    server takes the answers (POST /api/localsend/v2/register); answers
 *    and hellos sent to the group itself are read too when the port is
 *    free to share. Devices that stop answering drop off the list;
 *  - files go to a device by asking it to take them (prepare-upload: the
 *    other side shows Accept / Decline, or asks for a PIN), then each one
 *    is uploaded over HTTPS (the devices' own certificates, which are
 *    self-signed, are accepted). Folders go as the files in them, named
 *    with their paths. Several devices can be sent to at once, each with
 *    its own progress on its card; sending goes on when the devices are
 *    no longer shown.
 *
 * This computer always shows, at the bottom. When LocalSend itself runs here
 * too, that card is it, and files can be dropped on it like on any other.
 * Showing the devices starts LocalSend here, hidden in the background, if
 * it is installed and not running, so that this computer can receive too.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "nautilus-localsend"

#include "nautilus-localsend.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <dlfcn.h>
#include <gio/gdesktopappinfo.h>
#include <glib/gstdio.h>
#include <ifaddrs.h>
#include <math.h>
#include <netdb.h>
#include <sys/socket.h>

#include "nautilus-bottom-bar.h"
#include "nautilus-file.h"
#include "nautilus-labels.h"
#include "nautilus-window-slot.h"
#include "qrcodegen.h"

#define GROUP "224.0.0.167"
#define PORT 53317
#define VERSION "2.0"
#define ANNOUNCE_EVERY_S 3
#define FORGET_AFTER_US (12 * G_USEC_PER_SEC)
#define MAX_DEPTH 32
#define SELF_KEY "self"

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
    gboolean here;              /* LocalSend on this computer */
    gint64 seen;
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

static Device *
device_copy (Device *device)
{
    Device *copy = g_memdup2 (device, sizeof *device);

    copy->alias = g_strdup (device->alias);
    copy->model = g_strdup (device->model);
    copy->type = g_strdup (device->type);
    copy->fingerprint = g_strdup (device->fingerprint);
    copy->host = g_strdup (device->host);
    return copy;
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

/* ----------------------------------------------------- Our certificate */

/* LocalSend apps (1.17 on) take files only from senders that show a
 * certificate, any certificate: one is made once, with GnuTLS (loaded when
 * needed, as GLib's TLS already has it), and kept in the config folder.
 * Its SHA-256 is our fingerprint, as for LocalSend itself. */

typedef struct
{
    unsigned char *data;
    unsigned int size;
} Datum;

static char *
make_pem (void)
{
    void *gnutls = dlopen ("libgnutls.so.30", RTLD_NOW | RTLD_LOCAL);
    int (*privkey_init) (void **);
    int (*privkey_generate) (void *, int, unsigned int, unsigned int);
    int (*privkey_export2) (void *, int, Datum *);
    int (*crt_init) (void **);
    int (*crt_set_version) (void *, unsigned int);
    int (*crt_set_serial) (void *, const void *, size_t);
    int (*crt_set_activation_time) (void *, time_t);
    int (*crt_set_expiration_time) (void *, time_t);
    int (*crt_set_dn) (void *, const char *, const char **);
    int (*crt_set_key) (void *, void *);
    int (*crt_sign2) (void *, void *, void *, int, unsigned int);
    int (*crt_export2) (void *, int, Datum *);
    void *key = NULL;
    void *crt = NULL;
    Datum key_pem = { 0 };
    Datum crt_pem = { 0 };
    guint32 serial[2] = { g_random_int (), g_random_int () };
    time_t now = time (NULL);

    if (gnutls == NULL)
    {
        g_warning ("LocalSend: no GnuTLS to make a certificate with: %s", dlerror ());
        return NULL;
    }
#define LOAD(var, name) if ((*(void **) &var = dlsym (gnutls, name)) == NULL) { return NULL; }
    LOAD (privkey_init, "gnutls_x509_privkey_init");
    LOAD (privkey_generate, "gnutls_x509_privkey_generate");
    LOAD (privkey_export2, "gnutls_x509_privkey_export2");
    LOAD (crt_init, "gnutls_x509_crt_init");
    LOAD (crt_set_version, "gnutls_x509_crt_set_version");
    LOAD (crt_set_serial, "gnutls_x509_crt_set_serial");
    LOAD (crt_set_activation_time, "gnutls_x509_crt_set_activation_time");
    LOAD (crt_set_expiration_time, "gnutls_x509_crt_set_expiration_time");
    LOAD (crt_set_dn, "gnutls_x509_crt_set_dn");
    LOAD (crt_set_key, "gnutls_x509_crt_set_key");
    LOAD (crt_sign2, "gnutls_x509_crt_sign2");
    LOAD (crt_export2, "gnutls_x509_crt_export2");
#undef LOAD

    serial[0] &= 0x7fffffff;            /* positive */
    /* RSA = 1, SHA-256 = 6, PEM = 1 in GnuTLS's enums. */
    if (privkey_init (&key) < 0 || privkey_generate (key, 1, 2048, 0) < 0 ||
        crt_init (&crt) < 0 || crt_set_version (crt, 3) < 0 ||
        crt_set_serial (crt, serial, sizeof serial) < 0 ||
        crt_set_activation_time (crt, now - 24 * 3600) < 0 ||
        crt_set_expiration_time (crt, now + (time_t) 20 * 365 * 24 * 3600) < 0 ||
        crt_set_dn (crt, "CN=Mako", NULL) < 0 || crt_set_key (crt, key) < 0 ||
        crt_sign2 (crt, crt, key, 6, 0) < 0 ||
        crt_export2 (crt, 1, &crt_pem) < 0 || privkey_export2 (key, 1, &key_pem) < 0)
    {
        g_warning ("LocalSend: couldn't make a certificate");
        return NULL;
    }
    /* The few bytes GnuTLS gave are left to it: this happens once. */
    return g_strdup_printf ("%.*s%.*s", (int) crt_pem.size, crt_pem.data, (int) key_pem.size, key_pem.data);
}

static GTlsCertificate *
our_certificate (void)
{
    static GTlsCertificate *certificate = NULL;
    static gboolean tried = FALSE;
    g_autofree char *path = NULL;
    g_autofree char *pem = NULL;
    g_autoptr (GError) error = NULL;

    if (tried)
    {
        return certificate;
    }
    tried = TRUE;
    path = g_build_filename (g_get_user_config_dir (), "mako", "localsend.pem", NULL);
    if (g_file_get_contents (path, &pem, NULL, NULL))
    {
        certificate = g_tls_certificate_new_from_pem (pem, -1, NULL);
    }
    if (certificate == NULL)
    {
        g_free (pem);
        pem = make_pem ();
        if (pem != NULL)
        {
            g_autofree char *folder = g_path_get_dirname (path);

            certificate = g_tls_certificate_new_from_pem (pem, -1, &error);
            if (certificate == NULL)
            {
                g_warning ("LocalSend: the certificate made doesn't load: %s", error->message);
            }
            else if (g_mkdir_with_parents (folder, 0700) != 0 ||
                     !g_file_set_contents_full (path, pem, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL))
            {
                g_warning ("LocalSend: couldn't keep the certificate in %s", path);
            }
        }
    }
    return certificate;
}

static char *
certificate_fingerprint (GTlsCertificate *certificate)
{
    g_autoptr (GByteArray) der = NULL;
    g_autofree char *hex = NULL;

    g_object_get (certificate, "certificate", &der, NULL);
    if (der == NULL)
    {
        return NULL;
    }
    hex = g_compute_checksum_for_data (G_CHECKSUM_SHA256, der->data, der->len);
    return g_ascii_strup (hex, -1);
}

/* ------------------------------------------------------- Files to send */

typedef struct
{
    GFile *file;
    char *name;                 /* with the folders it is in, if any */
    guint64 size;
    char *mime;
    guint64 modified;
} Item;

static void
item_free (Item *item)
{
    g_object_unref (item->file);
    g_free (item->name);
    g_free (item->mime);
    g_free (item);
}

static void
add_items (GPtrArray  *items,
           GFile      *file,
           const char *folder,
           guint       depth)
{
    g_autoptr (GFileInfo) info = NULL;
    g_autofree char *name = NULL;
    const char *display;

    info = g_file_query_info (file,
                              G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                              G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
                              G_FILE_ATTRIBUTE_STANDARD_SIZE ","
                              G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
                              G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
                              G_FILE_ATTRIBUTE_TIME_MODIFIED,
                              G_FILE_QUERY_INFO_NONE, NULL, NULL);
    if (info == NULL)
    {
        return;
    }
    display = g_file_info_get_display_name (info);
    name = folder != NULL ? g_strconcat (folder, "/", display, NULL) : g_strdup (display);

    switch (g_file_info_get_file_type (info))
    {
        case G_FILE_TYPE_DIRECTORY:
        {
            g_autoptr (GFileEnumerator) children = NULL;
            GFileInfo *child_info;
            GFile *child;

            if (depth >= MAX_DEPTH)
            {
                return;
            }
            children = g_file_enumerate_children (file, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
            while (children != NULL &&
                   g_file_enumerator_iterate (children, &child_info, &child, NULL, NULL) &&
                   child_info != NULL)
            {
                add_items (items, child, name, depth + 1);
            }
        }
        break;

        case G_FILE_TYPE_REGULAR:
        {
            Item *item = g_new0 (Item, 1);
            const char *type = g_file_info_get_content_type (info);
            g_autofree char *mime = type != NULL ? g_content_type_get_mime_type (type) : NULL;

            item->file = g_object_ref (file);
            item->name = g_steal_pointer (&name);
            item->size = g_file_info_get_size (info);
            item->mime = mime != NULL ? g_steal_pointer (&mime) : g_strdup ("application/octet-stream");
            if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED))
            {
                item->modified = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
            }
            g_ptr_array_add (items, item);
        }
        break;

        default:
        {
        }
        break;
    }
}

/* Every file in @locations (GFile), folders opened. */
static GPtrArray *
items_for (GList *locations)
{
    GPtrArray *items = g_ptr_array_new_with_free_func ((GDestroyNotify) item_free);

    for (GList *l = locations; l != NULL; l = l->next)
    {
        add_items (items, l->data, NULL, 0);
    }
    return items;
}

static guint64
items_size (GPtrArray *items)
{
    guint64 total = 0;

    for (guint i = 0; i < items->len; i++)
    {
        total += ((Item *) g_ptr_array_index (items, i))->size;
    }
    return total;
}

/* ------------------------------------------------------------ The hub */

/* Shared by everything showing devices: who is out there, and what is
 * being sent where. */

typedef enum
{
    STATE_WAITING,
    STATE_PIN,
    STATE_SENDING,
    STATE_SENT,
    STATE_FAILED,
    STATE_CANCELLED,
} State;

typedef struct
{
    guint serial;               /* how answers find it, if it still is */
    char *key;                  /* the device's */
    Device *target;
    GPtrArray *items;
    guint64 total;
    guint64 sent;
    guint index;

    SoupSession *session;
    GCancellable *cancellable;
    char *pin;
    char *session_id;
    GHashTable *tokens;         /* file id -> token */

    State state;
    char *message;              /* why it failed */
    GtkWidget *parent;          /* weak; where to ask for a PIN */
    gint64 notified;
} Transfer;

struct _NautilusLocalSendHub
{
    GObject parent_instance;

    guint users;
    char *fingerprint;
    char *alias;
    GPtrArray *addresses;       /* this computer's */

    SoupServer *server;
    guint server_port;
    GSocket *sender;
    GSocket *listener;
    GSource *listen_source;
    guint announce_id;
    guint forget_id;

    GHashTable *devices;        /* key -> Device */
    GHashTable *transfers;      /* key -> Transfer, the latest one */
    GHashTable *serials;        /* serial -> Transfer */
    guint last_serial;
};

#define NAUTILUS_TYPE_LOCALSEND_HUB (nautilus_localsend_hub_get_type ())
G_DECLARE_FINAL_TYPE (NautilusLocalSendHub, nautilus_localsend_hub, NAUTILUS, LOCALSEND_HUB, GObject)
G_DEFINE_FINAL_TYPE (NautilusLocalSendHub, nautilus_localsend_hub, G_TYPE_OBJECT)

enum
{
    DEVICES_CHANGED,
    TRANSFER_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static void transfer_free (Transfer *transfer);

static void
nautilus_localsend_hub_class_init (NautilusLocalSendHubClass *klass)
{
    signals[DEVICES_CHANGED] = g_signal_new ("devices-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                             0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    signals[TRANSFER_CHANGED] = g_signal_new ("transfer-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                              0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
nautilus_localsend_hub_init (NautilusLocalSendHub *self)
{
    {
        GTlsCertificate *certificate = our_certificate ();

        self->fingerprint = certificate != NULL ? certificate_fingerprint (certificate) : NULL;
        if (self->fingerprint == NULL)
        {
            self->fingerprint = g_uuid_string_random ();
        }
    }
    /* Translators: how this computer shows on other devices; %s is its name. */
    self->alias = g_strdup_printf (_("Mako on %s"), g_get_host_name ());
    self->addresses = g_ptr_array_new_with_free_func (g_free);
    self->devices = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) device_free);
    self->transfers = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify) transfer_free);
    self->serials = g_hash_table_new (NULL, NULL);
}

static NautilusLocalSendHub *
hub_get (void)
{
    static NautilusLocalSendHub *hub = NULL;

    if (hub == NULL)
    {
        hub = g_object_new (NAUTILUS_TYPE_LOCALSEND_HUB, NULL);
    }
    return hub;
}

/* Our side, as LocalSend wants to know it. */
static JsonNode *
our_info (gboolean announce)
{
    NautilusLocalSendHub *hub = hub_get ();
    g_autoptr (JsonBuilder) builder = json_builder_new ();

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "alias");
    json_builder_add_string_value (builder, hub->alias);
    json_builder_set_member_name (builder, "version");
    json_builder_add_string_value (builder, VERSION);
    json_builder_set_member_name (builder, "deviceModel");
    json_builder_add_string_value (builder, "Mako");
    json_builder_set_member_name (builder, "deviceType");
    json_builder_add_string_value (builder, "desktop");
    json_builder_set_member_name (builder, "fingerprint");
    json_builder_add_string_value (builder, hub->fingerprint);
    json_builder_set_member_name (builder, "port");
    json_builder_add_int_value (builder, hub->server_port);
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

static char *
strip_mapped (const char *host)
{
    /* IPv4 addresses come mapped into IPv6 to a dual-stack server. */
    if (g_str_has_prefix (host, "::ffff:"))
    {
        host += strlen ("::ffff:");
    }
    return g_strndup (host, strcspn (host, "%"));
}

static void
read_addresses (NautilusLocalSendHub *hub)
{
    struct ifaddrs *list = NULL;

    g_ptr_array_set_size (hub->addresses, 0);
    if (getifaddrs (&list) != 0)
    {
        return;
    }
    /* IPv4 first: that is what the card shows. */
    for (int family = 0; family < 2; family++)
    {
        for (struct ifaddrs *a = list; a != NULL; a = a->ifa_next)
        {
            char host[NI_MAXHOST];
            socklen_t length;

            if (a->ifa_addr == NULL ||
                a->ifa_addr->sa_family != (family == 0 ? AF_INET : AF_INET6))
            {
                continue;
            }
            length = family == 0 ? sizeof (struct sockaddr_in) : sizeof (struct sockaddr_in6);
            if (getnameinfo (a->ifa_addr, length, host, sizeof host, NULL, 0, NI_NUMERICHOST) == 0)
            {
                g_ptr_array_add (hub->addresses, strip_mapped (host));
            }
        }
    }
    freeifaddrs (list);
}

static gboolean
is_here (NautilusLocalSendHub *hub,
         const char           *host)
{
    for (guint i = 0; i < hub->addresses->len; i++)
    {
        if (g_str_equal (g_ptr_array_index (hub->addresses, i), host))
        {
            return TRUE;
        }
    }
    return FALSE;
}

/* The address other devices most likely know us by. */
static const char *
our_address (NautilusLocalSendHub *hub)
{
    for (guint i = 0; i < hub->addresses->len; i++)
    {
        const char *address = g_ptr_array_index (hub->addresses, i);

        if (!g_str_has_prefix (address, "127.") && strchr (address, ':') == NULL)
        {
            return address;
        }
    }
    return NULL;
}

static void
add_device (NautilusLocalSendHub *hub,
            JsonObject           *object,
            const char           *from)
{
    const char *fingerprint = json_object_get_string_member_with_default (object, "fingerprint", "");
    const char *protocol = json_object_get_string_member_with_default (object, "protocol", "https");
    guint port = json_object_get_int_member_with_default (object, "port", PORT);
    g_autofree char *host = NULL;
    g_autofree char *key = NULL;
    Device *device;
    gboolean known;

    if (from == NULL || g_strcmp0 (fingerprint, hub->fingerprint) == 0)
    {
        return;
    }
    host = strip_mapped (from);
    /* One card per device, however many ways it answers. */
    key = fingerprint[0] != '\0' ? g_strdup (fingerprint) : g_strdup_printf ("%s:%u", host, port);

    device = g_hash_table_lookup (hub->devices, key);
    known = device != NULL;
    if (known)
    {
        device->seen = g_get_monotonic_time ();
        /* Keep the address it was first found at, unless that is
         * loopback and a real one turns up. */
        if (!g_str_has_prefix (device->host, "127.") || g_str_has_prefix (host, "127."))
        {
            return;
        }
        g_free (device->host);
        device->host = g_steal_pointer (&host);
        g_signal_emit (hub, signals[DEVICES_CHANGED], 0);
        return;
    }

    device = g_new0 (Device, 1);
    device->alias = g_strdup (json_object_get_string_member_with_default (object, "alias", _("Unknown Device")));
    device->model = g_strdup (json_object_get_string_member_with_default (object, "deviceModel", NULL));
    device->type = g_strdup (json_object_get_string_member_with_default (object, "deviceType", "desktop"));
    device->fingerprint = g_strdup (fingerprint);
    device->host = g_steal_pointer (&host);
    device->port = port;
    device->https = g_strcmp0 (protocol, "http") != 0;
    device->here = is_here (hub, device->host);
    device->seen = g_get_monotonic_time ();
    g_hash_table_insert (hub->devices, g_steal_pointer (&key), device);
    g_signal_emit (hub, signals[DEVICES_CHANGED], 0);
}

static void
on_register (SoupServer        *server,
             SoupServerMessage *message,
             const char        *path,
             GHashTable        *query,
             gpointer           user_data)
{
    NautilusLocalSendHub *hub = user_data;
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

    add_device (hub, json_node_get_object (json_parser_get_root (parser)),
                soup_server_message_get_remote_host (message));

    info = our_info (FALSE);
    reply = to_json (info, &length);
    soup_server_message_set_status (message, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response (message, "application/json", SOUP_MEMORY_COPY, reply, length);
}

static gboolean
announce (gpointer data)
{
    NautilusLocalSendHub *hub = data;
    g_autoptr (GInetAddress) group = g_inet_address_new_from_string (GROUP);
    g_autoptr (GSocketAddress) address = g_inet_socket_address_new (group, PORT);
    g_autoptr (JsonNode) info = our_info (TRUE);
    g_autofree char *text = NULL;
    gsize length;

    if (hub->sender == NULL)
    {
        return G_SOURCE_REMOVE;
    }
    text = to_json (info, &length);
    g_socket_send_to (hub->sender, address, text, length, NULL, NULL);
    return G_SOURCE_CONTINUE;
}

static gboolean
is_busy (NautilusLocalSendHub *hub,
         const char           *key)
{
    Transfer *transfer = g_hash_table_lookup (hub->transfers, key);

    return transfer != NULL && transfer->state <= STATE_SENDING;
}

/* Devices answer every hello; the ones that stopped were closed. */
static gboolean
forget_gone (gpointer data)
{
    NautilusLocalSendHub *hub = data;
    gint64 now = g_get_monotonic_time ();
    GHashTableIter iter;
    gpointer key, value;
    gboolean changed = FALSE;

    g_hash_table_iter_init (&iter, hub->devices);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        Device *device = value;

        if (now - device->seen > FORGET_AFTER_US && !is_busy (hub, key))
        {
            g_hash_table_iter_remove (&iter);
            changed = TRUE;
        }
    }
    if (changed)
    {
        g_signal_emit (hub, signals[DEVICES_CHANGED], 0);
    }
    return G_SOURCE_CONTINUE;
}

/* Hellos and answers sent to the group, when we could join it. */
static gboolean
on_datagram (GSocket      *socket,
             GIOCondition  condition,
             gpointer      data)
{
    NautilusLocalSendHub *hub = data;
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

        add_device (hub, json_node_get_object (json_parser_get_root (parser)), host);
    }
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------- LocalSend on this computer */

static const char * const app_ids[] =
{
    "org.localsend.localsend_app.desktop",
    "localsend_app.desktop",
    "localsend.desktop",
    "LocalSend.desktop",
};

/* Its launcher's command, without the places for files, and --hidden. */
static gchar **
app_argv (void)
{
    for (guint i = 0; i < G_N_ELEMENTS (app_ids); i++)
    {
        g_autoptr (GDesktopAppInfo) info = g_desktop_app_info_new (app_ids[i]);
        g_auto (GStrv) argv = NULL;
        g_autoptr (GStrvBuilder) builder = NULL;
        const char *exec = info != NULL ? g_app_info_get_commandline (G_APP_INFO (info)) : NULL;

        if (exec == NULL || !g_shell_parse_argv (exec, NULL, &argv, NULL))
        {
            continue;
        }
        builder = g_strv_builder_new ();
        for (guint j = 0; argv[j] != NULL; j++)
        {
            /* %U and the like, and flatpak's @@u … @@ around them */
            if (argv[j][0] == '%' || g_str_has_prefix (argv[j], "@@"))
            {
                continue;
            }
            g_strv_builder_add (builder, argv[j]);
        }
        g_strv_builder_add (builder, "--hidden");
        return g_strv_builder_end (builder);
    }
    return NULL;
}

static void
on_probed (GObject      *source,
           GAsyncResult *result,
           gpointer      data)
{
    g_autoptr (GSocketConnection) connection = NULL;
    g_auto (GStrv) argv = NULL;
    g_autoptr (GError) error = NULL;

    connection = g_socket_client_connect_finish (G_SOCKET_CLIENT (source), result, NULL);
    if (connection != NULL)
    {
        /* Already running. */
        return;
    }
    argv = app_argv ();
    if (argv == NULL)
    {
        return;
    }
    if (g_file_test ("/.flatpak-info", G_FILE_TEST_EXISTS))
    {
        /* From inside Mako's sandbox it has to start outside. */
        g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();

        g_strv_builder_add_many (builder, "flatpak-spawn", "--host", NULL);
        g_strv_builder_addv (builder, (const char **) argv);
        g_strfreev (argv);
        argv = g_strv_builder_end (builder);
    }
    if (!g_spawn_async (NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                        G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, &error))
    {
        g_debug ("LocalSend: couldn't start it here: %s", error->message);
    }
}

/* Starts LocalSend here in the background, unless something already
 * listens on its port. */
static void
start_app_here (void)
{
    g_autoptr (GSocketClient) client = g_socket_client_new ();

    g_socket_client_set_timeout (client, 2);
    g_socket_client_connect_to_host_async (client, "127.0.0.1", PORT, NULL, on_probed, NULL);
}

static void
start_discovery (NautilusLocalSendHub *hub)
{
    g_autoptr (GError) error = NULL;
    GSList *uris;

    read_addresses (hub);
    start_app_here ();

    hub->server = soup_server_new (NULL, NULL);
    soup_server_add_handler (hub->server, "/api/localsend/v2/register", on_register, hub, NULL);
    if (!soup_server_listen_all (hub->server, 0, 0, &error))
    {
        g_warning ("LocalSend: can't listen: %s", error->message);
        g_clear_error (&error);
    }
    uris = soup_server_get_uris (hub->server);
    if (uris != NULL)
    {
        hub->server_port = g_uri_get_port (uris->data);
    }
    g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

    hub->sender = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, &error);
    if (hub->sender != NULL)
    {
        g_socket_set_multicast_loopback (hub->sender, TRUE);
        g_socket_set_multicast_ttl (hub->sender, 1);
    }
    g_clear_error (&error);

    /* The group's own port, shared with a LocalSend app on this computer
     * if it allows that; without it, answers come by HTTP only. */
    hub->listener = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, NULL);
    if (hub->listener != NULL)
    {
        g_autoptr (GInetAddress) any = g_inet_address_new_any (G_SOCKET_FAMILY_IPV4);
        g_autoptr (GSocketAddress) address = g_inet_socket_address_new (any, PORT);
        g_autoptr (GInetAddress) group = g_inet_address_new_from_string (GROUP);

        if (g_socket_bind (hub->listener, address, TRUE, NULL) &&
            g_socket_join_multicast_group (hub->listener, group, FALSE, NULL, NULL))
        {
            g_socket_set_blocking (hub->listener, FALSE);
            hub->listen_source = g_socket_create_source (hub->listener, G_IO_IN, NULL);
            g_source_set_callback (hub->listen_source, (GSourceFunc) (GCallback) on_datagram, hub, NULL);
            g_source_attach (hub->listen_source, NULL);
        }
        else
        {
            g_clear_object (&hub->listener);
        }
    }

    announce (hub);
    hub->announce_id = g_timeout_add_seconds (ANNOUNCE_EVERY_S, announce, hub);
    hub->forget_id = g_timeout_add_seconds (2, forget_gone, hub);
}

static void
stop_discovery (NautilusLocalSendHub *hub)
{
    g_clear_handle_id (&hub->announce_id, g_source_remove);
    g_clear_handle_id (&hub->forget_id, g_source_remove);
    if (hub->listen_source != NULL)
    {
        g_source_destroy (hub->listen_source);
        g_clear_pointer (&hub->listen_source, g_source_unref);
    }
    if (hub->server != NULL)
    {
        soup_server_disconnect (hub->server);
    }
    g_clear_object (&hub->server);
    g_clear_object (&hub->sender);
    g_clear_object (&hub->listener);
    hub->server_port = 0;
    g_hash_table_remove_all (hub->devices);
}

static void
hub_use (void)
{
    NautilusLocalSendHub *hub = hub_get ();

    if (hub->users++ == 0)
    {
        start_discovery (hub);
    }
}

static void
hub_unuse (void)
{
    NautilusLocalSendHub *hub = hub_get ();

    g_return_if_fail (hub->users > 0);
    if (--hub->users == 0)
    {
        stop_discovery (hub);
    }
}

/* ---------------------------------------------------------- Sending */

static void
transfer_free (Transfer *transfer)
{
    g_hash_table_remove (hub_get ()->serials, GUINT_TO_POINTER (transfer->serial));
    g_free (transfer->key);
    g_clear_pointer (&transfer->target, device_free);
    g_clear_pointer (&transfer->items, g_ptr_array_unref);
    g_clear_object (&transfer->session);
    g_clear_object (&transfer->cancellable);
    g_free (transfer->pin);
    g_free (transfer->session_id);
    g_clear_pointer (&transfer->tokens, g_hash_table_unref);
    g_free (transfer->message);
    g_clear_weak_pointer (&transfer->parent);
    g_free (transfer);
}

/* Answers come back to a transfer that may have been replaced by then:
 * they carry its serial, and find NULL if it went. */
static Transfer *
transfer_find (gpointer serial)
{
    return g_hash_table_lookup (hub_get ()->serials, serial);
}

#define SERIAL(transfer) GUINT_TO_POINTER ((transfer)->serial)

static void
transfer_notify (Transfer *transfer,
                 gboolean  always)
{
    gint64 now = g_get_monotonic_time ();

    if (!always && now - transfer->notified < 80 * 1000)
    {
        return;
    }
    transfer->notified = now;
    g_signal_emit (hub_get (), signals[TRANSFER_CHANGED], 0, transfer->key);
}

static void
transfer_set_state (Transfer   *transfer,
                    State       state,
                    const char *message)
{
    transfer->state = state;
    g_free (transfer->message);
    transfer->message = g_strdup (message);
    transfer_notify (transfer, TRUE);
}

static char *
url_for (Transfer   *transfer,
         const char *path,
         const char *query)
{
    Device *device = transfer->target;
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
new_message (Transfer   *transfer,
             const char *path,
             const char *query)
{
    g_autofree char *url = url_for (transfer, path, query);
    SoupMessage *message = soup_message_new (SOUP_METHOD_POST, url);

    if (message != NULL)
    {
        g_signal_connect (message, "accept-certificate", G_CALLBACK (accept_any_certificate), NULL);
        soup_message_set_tls_client_certificate (message, our_certificate ());
    }
    return message;
}

static void upload_next (Transfer *transfer);

static void
on_wrote_body_data (SoupMessage *message,
                    guint        chunk,
                    gpointer     serial)
{
    Transfer *transfer = transfer_find (serial);

    if (transfer != NULL)
    {
        transfer->sent += chunk;
        transfer_notify (transfer, FALSE);
    }
}

static void
on_uploaded (GObject      *source,
             GAsyncResult *result,
             gpointer      data)
{
    Transfer *transfer = transfer_find (data);
    SoupMessage *message = soup_session_get_async_result_message (SOUP_SESSION (source), result);
    g_autoptr (GError) error = NULL;
    g_autoptr (GBytes) reply = soup_session_send_and_read_finish (SOUP_SESSION (source), result, &error);
    guint status = soup_message_get_status (message);

    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || transfer == NULL ||
        transfer->state != STATE_SENDING)
    {
        return;
    }
    if (reply == NULL || !SOUP_STATUS_IS_SUCCESSFUL (status))
    {
        g_autofree char *why = error != NULL ? g_strdup (error->message)
                                             : g_strdup_printf (_("The device answered %u."), status);

        transfer_set_state (transfer, STATE_FAILED, why);
        return;
    }
    transfer->index++;
    upload_next (transfer);
}

static void
upload_next (Transfer *transfer)
{
    Item *item = NULL;
    g_autofree char *id = NULL;
    const char *token;
    g_autoptr (GFileInputStream) stream = NULL;
    g_autoptr (GError) error = NULL;
    g_autoptr (SoupMessage) message = NULL;
    g_autofree char *query = NULL;
    g_autofree char *escaped_session = NULL;
    g_autofree char *escaped_token = NULL;

    /* Files the other side already has get no token: skip them. */
    while (transfer->index < transfer->items->len)
    {
        g_free (id);
        id = g_strdup_printf ("f%u", transfer->index);
        item = g_ptr_array_index (transfer->items, transfer->index);
        if (g_hash_table_contains (transfer->tokens, id))
        {
            break;
        }
        transfer->sent += item->size;
        transfer->index++;
    }

    if (transfer->index >= transfer->items->len)
    {
        transfer_set_state (transfer, STATE_SENT, NULL);
        return;
    }

    token = g_hash_table_lookup (transfer->tokens, id);
    stream = g_file_read (item->file, transfer->cancellable, &error);
    if (stream == NULL)
    {
        transfer_set_state (transfer, STATE_FAILED, error->message);
        return;
    }
    if (transfer->state != STATE_SENDING)
    {
        transfer_set_state (transfer, STATE_SENDING, NULL);
    }
    else
    {
        transfer_notify (transfer, TRUE);
    }

    escaped_session = g_uri_escape_string (transfer->session_id, NULL, FALSE);
    escaped_token = g_uri_escape_string (token, NULL, FALSE);
    query = g_strdup_printf ("sessionId=%s&fileId=%s&token=%s", escaped_session, id, escaped_token);
    message = new_message (transfer, "upload", query);
    if (message == NULL)
    {
        transfer_set_state (transfer, STATE_FAILED, transfer->target->host);
        return;
    }
    soup_message_set_request_body (message, "application/octet-stream", G_INPUT_STREAM (stream), item->size);
    g_signal_connect (message, "wrote-body-data", G_CALLBACK (on_wrote_body_data), SERIAL (transfer));
    soup_session_send_and_read_async (transfer->session, message, G_PRIORITY_DEFAULT, transfer->cancellable,
                                      on_uploaded, SERIAL (transfer));
}

static void ask_pin (Transfer *transfer);

static void
on_prepared (GObject      *source,
             GAsyncResult *result,
             gpointer      data)
{
    Transfer *transfer = transfer_find (data);
    SoupMessage *message = soup_session_get_async_result_message (SOUP_SESSION (source), result);
    g_autoptr (GError) error = NULL;
    g_autoptr (GBytes) reply = soup_session_send_and_read_finish (SOUP_SESSION (source), result, &error);
    guint status = soup_message_get_status (message);

    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || transfer == NULL ||
        transfer->state != STATE_WAITING)
    {
        return;
    }

    if (reply == NULL)
    {
        transfer_set_state (transfer, STATE_FAILED, error->message);
    }
    else if (status == SOUP_STATUS_NO_CONTENT)
    {
        transfer->sent = transfer->total;
        transfer_set_state (transfer, STATE_SENT, _("It already had these files"));
    }
    else if (status == SOUP_STATUS_UNAUTHORIZED)
    {
        ask_pin (transfer);
    }
    else if (status == SOUP_STATUS_FORBIDDEN)
    {
        transfer_set_state (transfer, STATE_FAILED, _("Declined"));
    }
    else if (status == SOUP_STATUS_CONFLICT || status == 429)
    {
        transfer_set_state (transfer, STATE_FAILED, _("Busy with someone else's files"));
    }
    else if (!SOUP_STATUS_IS_SUCCESSFUL (status))
    {
        g_autofree char *why = g_strdup_printf (_("The device answered %u."), status);

        transfer_set_state (transfer, STATE_FAILED, why);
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
            transfer_set_state (transfer, STATE_FAILED, _("The device's answer made no sense."));
        }
        else
        {
            g_autoptr (GList) ids = json_object_get_members (files);

            transfer->session_id = g_strdup (json_object_get_string_member (object, "sessionId"));
            transfer->tokens = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
            for (GList *l = ids; l != NULL; l = l->next)
            {
                g_hash_table_insert (transfer->tokens, g_strdup (l->data),
                                     g_strdup (json_object_get_string_member (files, l->data)));
            }
            transfer->index = 0;
            transfer->sent = 0;
            transfer->state = STATE_SENDING;
            upload_next (transfer);
        }
    }
}

static char *
iso_time (guint64 seconds)
{
    g_autoptr (GDateTime) time = g_date_time_new_from_unix_utc (seconds);

    return time != NULL ? g_date_time_format_iso8601 (time) : NULL;
}

static void
prepare (Transfer *transfer)
{
    g_autoptr (JsonBuilder) builder = json_builder_new ();
    g_autoptr (JsonNode) root = NULL;
    g_autoptr (SoupMessage) message = NULL;
    g_autoptr (GBytes) body = NULL;
    g_autofree char *text = NULL;
    g_autofree char *query = NULL;
    gsize length;

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "info");
    json_builder_add_value (builder, our_info (FALSE));
    json_builder_set_member_name (builder, "files");
    json_builder_begin_object (builder);
    for (guint i = 0; i < transfer->items->len; i++)
    {
        Item *item = g_ptr_array_index (transfer->items, i);
        g_autofree char *id = g_strdup_printf ("f%u", i);
        g_autofree char *modified = item->modified != 0 ? iso_time (item->modified) : NULL;

        json_builder_set_member_name (builder, id);
        json_builder_begin_object (builder);
        json_builder_set_member_name (builder, "id");
        json_builder_add_string_value (builder, id);
        json_builder_set_member_name (builder, "fileName");
        json_builder_add_string_value (builder, item->name);
        json_builder_set_member_name (builder, "size");
        json_builder_add_int_value (builder, item->size);
        json_builder_set_member_name (builder, "fileType");
        json_builder_add_string_value (builder, item->mime);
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

    if (transfer->pin != NULL)
    {
        g_autofree char *escaped = g_uri_escape_string (transfer->pin, NULL, FALSE);

        query = g_strdup_printf ("pin=%s", escaped);
    }
    message = new_message (transfer, "prepare-upload", query);
    if (message == NULL)
    {
        transfer_set_state (transfer, STATE_FAILED, transfer->target->host);
        return;
    }
    soup_message_set_request_body_from_bytes (message, "application/json", body);

    transfer_set_state (transfer, STATE_WAITING, NULL);
    soup_session_send_and_read_async (transfer->session, message, G_PRIORITY_DEFAULT, transfer->cancellable,
                                      on_prepared, SERIAL (transfer));
}

static void
on_pin_response (AdwAlertDialog *dialog,
                 const char     *response,
                 gpointer        serial)
{
    GtkEditable *entry = g_object_get_data (G_OBJECT (dialog), "entry");
    Transfer *transfer = transfer_find (serial);

    if (transfer == NULL || transfer->state != STATE_PIN)
    {
        return;
    }
    if (g_str_equal (response, "send"))
    {
        g_free (transfer->pin);
        transfer->pin = g_strdup (gtk_editable_get_text (entry));
        prepare (transfer);
    }
    else
    {
        transfer_set_state (transfer, STATE_CANCELLED, NULL);
    }
}

static GtkWidget *
some_window (void)
{
    GtkApplication *application = GTK_APPLICATION (g_application_get_default ());
    GtkWindow *window = application != NULL ? gtk_application_get_active_window (application) : NULL;

    return window != NULL ? GTK_WIDGET (window) : NULL;
}

static void
ask_pin (Transfer *transfer)
{
    AdwDialog *dialog;
    GtkWidget *entry;
    GtkWidget *parent = transfer->parent != NULL && gtk_widget_get_root (transfer->parent) != NULL
                        ? transfer->parent : some_window ();
    g_autofree char *body = NULL;

    transfer_set_state (transfer, STATE_PIN, NULL);
    if (parent == NULL)
    {
        transfer_set_state (transfer, STATE_FAILED, _("It wants a PIN"));
        return;
    }
    body = transfer->pin != NULL
           ? g_strdup_printf (_("That PIN was wrong. Try again for “%s”."), transfer->target->alias)
           : g_strdup_printf (_("“%s” asks for its PIN."), transfer->target->alias);
    dialog = adw_alert_dialog_new (_("PIN"), body);
    entry = gtk_password_entry_new ();
    gtk_password_entry_set_show_peek_icon (GTK_PASSWORD_ENTRY (entry), TRUE);
    adw_alert_dialog_set_extra_child (ADW_ALERT_DIALOG (dialog), entry);
    adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", _("_Cancel"), "send", _("_Send"), NULL);
    adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "send", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "send");
    g_object_set_data (G_OBJECT (dialog), "entry", entry);
    g_object_set (entry, "activates-default", TRUE, NULL);
    g_signal_connect (dialog, "response", G_CALLBACK (on_pin_response), SERIAL (transfer));
    adw_dialog_present (dialog, parent);
}

static void
transfer_cancel (Transfer *transfer)
{
    g_autofree char *escaped = NULL;
    g_autofree char *query = NULL;
    g_autoptr (SoupMessage) message = NULL;

    if (transfer->state > STATE_SENDING)
    {
        return;
    }
    g_cancellable_cancel (transfer->cancellable);
    if (transfer->session_id != NULL)
    {
        escaped = g_uri_escape_string (transfer->session_id, NULL, FALSE);
        query = g_strdup_printf ("sessionId=%s", escaped);
        message = new_message (transfer, "cancel", query);
        if (message != NULL)
        {
            soup_session_send_async (transfer->session, message, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
        }
    }
    transfer_set_state (transfer, STATE_CANCELLED, NULL);
}

/* Sends @items to the device @key; FALSE if it is busy with ours. */
static gboolean
transfer_start (const char *key,
                GPtrArray  *items,
                GtkWidget  *parent)
{
    NautilusLocalSendHub *hub = hub_get ();
    Device *device = g_hash_table_lookup (hub->devices, key);
    Transfer *transfer;

    if (device == NULL || is_busy (hub, key))
    {
        return FALSE;
    }
    transfer = g_new0 (Transfer, 1);
    transfer->serial = ++hub->last_serial;
    g_hash_table_insert (hub->serials, SERIAL (transfer), transfer);
    transfer->key = g_strdup (key);
    transfer->target = device_copy (device);
    transfer->items = g_ptr_array_ref (items);
    transfer->total = items_size (items);
    transfer->session = soup_session_new ();
    /* Waiting for the other side to accept can take a while. */
    soup_session_set_timeout (transfer->session, 0);
    soup_session_set_idle_timeout (transfer->session, 0);
    transfer->cancellable = g_cancellable_new ();
    g_set_weak_pointer (&transfer->parent, parent);

    /* The key lives as long as the transfer, which owns it. */
    g_hash_table_replace (hub->transfers, transfer->key, transfer);
    prepare (transfer);
    return TRUE;
}

/* --------------------------------------------------------- The cards */

/* Looks like AirDrop: devices are round, coloured faces over rings that
 * spread from this computer, which sits at the bottom. Clicking a face
 * picks it (or unpicks it), so that several can be sent to at once;
 * double-click or Enter sends to just that one. Files dropped on a picked
 * face go to all the picked ones. Sending shows as a ring filling up
 * round the face. In a dialog, the files to send are given; in a tab, a
 * file chooser asks. */

#define AVATAR 84
#define SELF_AVATAR 64
#define RING 5

typedef struct
{
    GtkWidget *root;            /* the toast overlay; owns this */
    GPtrArray *preset;          /* Items, in a dialog */

    GtkFlowBox *flow;
    GtkWidget *radar;
    GHashTable *cards;          /* key -> card; SELF_KEY is this computer */
    char *here_key;             /* LocalSend on this computer, if found */
    GHashTable *picked;         /* keys */
    GtkWidget *searching;
    GtkWidget *hint;
    GtkWidget *clear_button;
    GtkWidget *send_button;
    GtkWidget *bar;             /* ref: phone, hint, send; in the tab's bottom bar on a page */
    GtkWidget *phone_hint;      /* in the QR popover */
    gulong devices_id;
    gulong transfer_id;
    guint radar_tick;
    gint64 radar_start;
} View;

/* What a face draws. */
typedef struct
{
    gboolean picked;
    gboolean unavailable;
    int state;                  /* State, or -1 for nothing sent */
    double fraction;
    guint tick;
    gint64 spin_start;
} Face;


static void view_sync (View *view);

static void
view_free (View *view)
{
    NautilusLocalSendHub *hub = hub_get ();

    g_clear_signal_handler (&view->devices_id, hub);
    g_clear_signal_handler (&view->transfer_id, hub);
    if (view->bar != NULL)
    {
        GtkWidget *parent = gtk_widget_get_parent (view->bar);

        /* Lent to a bottom bar: its callbacks point here, take it back. */
        if (NAUTILUS_IS_BOTTOM_BAR (parent))
        {
            nautilus_bottom_bar_set_page_bar (NAUTILUS_BOTTOM_BAR (parent), NULL);
        }
        g_clear_object (&view->bar);
    }
    if (view->radar_tick != 0 && view->radar != NULL)
    {
        gtk_widget_remove_tick_callback (view->radar, view->radar_tick);
    }
    g_clear_pointer (&view->preset, g_ptr_array_unref);
    g_clear_pointer (&view->cards, g_hash_table_unref);
    g_clear_pointer (&view->picked, g_hash_table_unref);
    g_free (view->here_key);
    g_free (view);
    hub_unuse ();
}

static void
toast (View       *view,
       const char *text)
{
    adw_toast_overlay_add_toast (ADW_TOAST_OVERLAY (view->root), adw_toast_new (text));
}

/* The device a card stands for, NULL for this computer without LocalSend. */
static const char *
card_device (View      *view,
             GtkWidget *card)
{
    const char *key = g_object_get_data (G_OBJECT (card), "key");

    if (g_strcmp0 (key, SELF_KEY) == 0)
    {
        return view->here_key;
    }
    return key;
}

static GtkWidget *
card_part (GtkWidget  *card,
           const char *name)
{
    return g_object_get_data (G_OBJECT (card), name);
}

static Face *
card_face (GtkWidget *card)
{
    return g_object_get_data (G_OBJECT (card), "face");
}

/* ------------------------------------------------------------- Drawing */

/* The accent as the window's style has it (Mako's colour themes set their
 * own): @widget's CSS makes its colour the accent. */
static GdkRGBA
accent (GtkWidget *widget)
{
    GdkRGBA rgba;

    gtk_widget_get_color (widget, &rgba);
    return rgba;
}

static void
draw_face (GtkDrawingArea *area,
           cairo_t        *cr,
           int             width,
           int             height,
           gpointer        data)
{
    GtkWidget *card = data;
    Face *face = card_face (card);
    GdkRGBA fill, color, ring = accent (GTK_WIDGET (area));
    double cx = width / 2.0;
    double cy = height / 2.0;
    double r = MIN (width, height) / 2.0 - RING - 3;
    gboolean dropping = (gtk_widget_get_state_flags (card) & GTK_STATE_FLAG_DROP_ACTIVE) != 0;

    gtk_widget_get_color (card_part (card, "title"), &color);
    /* The accent colour the desktop is set to */
    if (face->unavailable)
    {
        gdk_rgba_parse (&fill, "#9a9996");
    }
    else
    {
        fill = ring;
    }
    if (dropping)
    {
        r += 3;
    }

    /* The face */
    cairo_arc (cr, cx, cy, r, 0, 2 * G_PI);
    gdk_cairo_set_source_rgba (cr, &fill);
    cairo_fill (cr);

    /* Picked, or files held over it */
    if (face->picked || dropping)
    {
        cairo_set_line_width (cr, 2.5);
        cairo_set_source_rgba (cr, ring.red, ring.green, ring.blue, 1);
        cairo_arc (cr, cx, cy, r + RING + 0.5, 0, 2 * G_PI);
        cairo_stroke (cr);
    }

    /* Sending: a track, and the part done; waiting: a turning arc */
    if (face->state == STATE_WAITING || face->state == STATE_PIN || face->state == STATE_SENDING)
    {
        double start = -G_PI / 2;
        double end;

        cairo_set_line_width (cr, 3.5);
        cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_source_rgba (cr, color.red, color.green, color.blue, 0.12);
        cairo_arc (cr, cx, cy, r + RING, 0, 2 * G_PI);
        cairo_stroke (cr);

        if (face->state == STATE_SENDING)
        {
            end = start + MAX (0.02, face->fraction) * 2 * G_PI;
        }
        else
        {
            double t = (g_get_monotonic_time () - face->spin_start) / (double) G_USEC_PER_SEC;

            start += t * 2 * G_PI * 0.8;
            end = start + G_PI / 2;
        }
        cairo_set_source_rgba (cr, ring.red, ring.green, ring.blue, 1);
        cairo_arc (cr, cx, cy, r + RING, start, end);
        cairo_stroke (cr);
    }
}

static gboolean
spin (GtkWidget     *widget,
      GdkFrameClock *clock,
      gpointer       data)
{
    gtk_widget_queue_draw (widget);
    return G_SOURCE_CONTINUE;
}

static void
face_changed (GtkWidget *card)
{
    Face *face = card_face (card);
    GtkWidget *avatar = card_part (card, "avatar");
    gboolean spinning = face->state == STATE_WAITING || face->state == STATE_PIN;

    if (spinning && face->tick == 0)
    {
        face->spin_start = g_get_monotonic_time ();
        face->tick = gtk_widget_add_tick_callback (avatar, spin, NULL, NULL);
    }
    else if (!spinning && face->tick != 0)
    {
        gtk_widget_remove_tick_callback (avatar, face->tick);
        face->tick = 0;
    }
    gtk_widget_queue_draw (avatar);
}

/* Rings spreading from this computer, at the bottom; while nobody is
 * found, a wave goes out every few seconds. */
static void
draw_radar (GtkDrawingArea *area,
            cairo_t        *cr,
            int             width,
            int             height,
            gpointer        data)
{
    View *view = data;
    GdkRGBA color, ring = accent (GTK_WIDGET (area));
    GtkWidget *self_card = g_hash_table_lookup (view->cards, SELF_KEY);
    GtkWidget *avatar = self_card != NULL ? card_part (self_card, "avatar") : NULL;
    graphene_point_t centre = GRAPHENE_POINT_INIT (width / 2.0, height - SELF_AVATAR);
    double cx, cy;
    double first = 150;         /* round this computer, with room */
    double step = 120;
    double far;

    if (avatar != NULL &&
        !gtk_widget_compute_point (avatar, GTK_WIDGET (area),
                                   &GRAPHENE_POINT_INIT (gtk_widget_get_width (avatar) / 2.0,
                                                         gtk_widget_get_height (avatar) / 2.0),
                                   &centre))
    {
        centre = GRAPHENE_POINT_INIT (width / 2.0, height - SELF_AVATAR);
    }
    cx = centre.x;
    cy = centre.y;
    far = hypot (MAX (cx, width - cx), MAX (cy, height - cy));

    gtk_widget_get_color (view->hint, &color);
    cairo_set_line_width (cr, 1);
    for (double r = first; r < far; r += step)
    {
        double fade = 1.0 - r / far;

        cairo_set_source_rgba (cr, color.red, color.green, color.blue, 0.10 * fade + 0.02);
        cairo_arc (cr, cx, cy, r, 0, 2 * G_PI);
        cairo_stroke (cr);
    }

    /* A wave going out: every few seconds while looking, now and then
     * once devices are there. */
    {
        double every = gtk_widget_get_visible (view->searching) ? 3.0 : 10.0;
        double t = fmod ((g_get_monotonic_time () - view->radar_start) / (double) G_USEC_PER_SEC, every) / 3.0;
        double r = SELF_AVATAR / 2.0 + t * far;

        if (t >= 1.0)
        {
            return;
        }

        cairo_set_line_width (cr, 2);
        cairo_set_source_rgba (cr, ring.red, ring.green, ring.blue, 0.35 * (1.0 - t));
        cairo_arc (cr, cx, cy, r, 0, 2 * G_PI);
        cairo_stroke (cr);
    }
}

static void
set_searching (View     *view,
               gboolean  searching)
{
    if (gtk_widget_get_visible (view->searching) != searching)
    {
        /* A wave right away, then the new pace. */
        view->radar_start = g_get_monotonic_time ();
    }
    gtk_widget_set_visible (view->searching, searching);
    if (view->radar_tick == 0)
    {
        view->radar_start = g_get_monotonic_time ();
        view->radar_tick = gtk_widget_add_tick_callback (view->radar, spin, NULL, NULL);
    }
}

/* ------------------------------------------------------------ Picking */

static void
sync_buttons (View *view)
{
    guint n = g_hash_table_size (view->picked);

    gtk_widget_set_visible (view->clear_button, n > 0);
    gtk_widget_set_sensitive (view->send_button, n > 0);
    if (view->preset != NULL)
    {
        g_autofree char *label = n > 1 ? g_strdup_printf (ngettext ("_Send to %u Device", "_Send to %u Devices", n), n)
                                       : g_strdup (_("_Send"));

        gtk_button_set_label (GTK_BUTTON (view->send_button), label);
    }
    else
    {
        gtk_button_set_label (GTK_BUTTON (view->send_button),
                              n > 1 ? _("_Send Files to Picked Devices…") : _("_Send Files…"));
    }
    if (n > 0)
    {
        g_autofree char *text = g_strdup_printf (ngettext ("%u device picked", "%u devices picked", n), n);

        gtk_label_set_text (GTK_LABEL (view->hint), text);
    }
    else
    {
        gtk_label_set_text (GTK_LABEL (view->hint),
                            view->preset != NULL ? _("Double-click a device to send, or pick several")
                                                 : _("Drop files on a device, or click to pick several"));
    }
}

static void
set_picked (View      *view,
            GtkWidget *card,
            gboolean   picked)
{
    const char *key = card_device (view, card);

    if (key == NULL)
    {
        picked = FALSE;
    }
    else if (picked)
    {
        g_hash_table_add (view->picked, g_strdup (key));
    }
    else
    {
        g_hash_table_remove (view->picked, key);
    }
    card_face (card)->picked = picked;
    gtk_widget_set_visible (card_part (card, "check"), picked);
    face_changed (card);
    sync_buttons (view);
}

static void
update_card_transfer (View       *view,
                      GtkWidget  *card,
                      const char *key)
{
    Transfer *transfer = key != NULL ? g_hash_table_lookup (hub_get ()->transfers, key) : NULL;
    Face *face = card_face (card);
    GtkWidget *status = card_part (card, "status");
    GtkWidget *cancel = card_part (card, "cancel");
    g_autofree char *text = NULL;
    gboolean running = transfer != NULL && transfer->state <= STATE_SENDING;

    gtk_widget_remove_css_class (status, "error");
    gtk_widget_remove_css_class (status, "success");
    gtk_widget_remove_css_class (status, "accent");
    face->state = transfer != NULL ? (int) transfer->state : -1;
    face->fraction = transfer != NULL && transfer->total > 0
                     ? MIN (1.0, (double) transfer->sent / transfer->total) : 0;

    if (transfer == NULL)
    {
        text = g_strdup (g_object_get_data (G_OBJECT (card), "idle"));
    }
    else
    {
        switch (transfer->state)
        {
            case STATE_WAITING:
            {
                text = g_strdup (_("Waiting…"));
                gtk_widget_add_css_class (status, "accent");
            }
            break;

            case STATE_PIN:
            {
                text = g_strdup (_("Asks for a PIN"));
                gtk_widget_add_css_class (status, "accent");
            }
            break;

            case STATE_SENDING:
            {
                text = g_strdup_printf (_("Sending… %d %%"), (int) (face->fraction * 100));
                gtk_widget_add_css_class (status, "accent");
            }
            break;

            case STATE_SENT:
            {
                text = g_strdup (transfer->message != NULL ? transfer->message : _("Sent"));
                gtk_widget_add_css_class (status, "success");
            }
            break;

            case STATE_FAILED:
            {
                text = g_strdup (transfer->message != NULL ? transfer->message : _("Not sent"));
                gtk_widget_add_css_class (status, "error");
            }
            break;

            case STATE_CANCELLED:
            {
                text = g_strdup (_("Cancelled"));
            }
            break;
        }
    }

    gtk_label_set_text (GTK_LABEL (status), text != NULL ? text : "");
    gtk_widget_set_visible (status, text != NULL && text[0] != '\0');
    gtk_widget_set_tooltip_text (status, text);
    gtk_widget_set_visible (cancel, running);
    face_changed (card);
}

static void
send_items (View      *view,
            GPtrArray *items,
            GList     *keys)
{
    guint busy = 0;

    if (items->len == 0)
    {
        toast (view, _("There is nothing to send in that"));
        return;
    }
    for (GList *l = keys; l != NULL; l = l->next)
    {
        if (!transfer_start (l->data, items, view->root))
        {
            busy++;
        }
    }
    if (busy > 0)
    {
        toast (view, _("Still sending to that device"));
    }
}

/* Where to send: all the picked devices if @card is one of them. */
static GList *
targets_for (View      *view,
             GtkWidget *card)
{
    const char *key = card != NULL ? card_device (view, card) : NULL;

    if (key != NULL && !g_hash_table_contains (view->picked, key))
    {
        return g_list_prepend (NULL, g_strdup (key));
    }
    {
        g_autoptr (GList) picked = g_hash_table_get_keys (view->picked);

        return g_list_copy_deep (picked, (GCopyFunc) (GCallback) g_strdup, NULL);
    }
}

static void
on_files_chosen (GObject      *source,
                 GAsyncResult *result,
                 gpointer      data)
{
    GList *keys = data;
    g_autoptr (GListModel) files = gtk_file_dialog_open_multiple_finish (GTK_FILE_DIALOG (source), result, NULL);
    View *view = g_object_get_data (source, "view");

    if (files != NULL && view != NULL)
    {
        g_autolist (GFile) locations = NULL;
        g_autoptr (GPtrArray) items = NULL;

        for (guint i = g_list_model_get_n_items (files); i > 0; i--)
        {
            locations = g_list_prepend (locations, g_list_model_get_item (files, i - 1));
        }
        items = items_for (locations);
        send_items (view, items, keys);
    }
    g_list_free_full (keys, g_free);
}

static void
on_view_gone (gpointer  data,
              GObject  *where_the_object_was)
{
    g_object_set_data (G_OBJECT (data), "view", NULL);
    g_object_unref (data);
}

/* Sends to @keys (taken): the given files, or the ones a chooser asks for. */
static void
send_to (View  *view,
         GList *keys)
{
    if (keys == NULL)
    {
        return;
    }
    if (view->preset != NULL)
    {
        send_items (view, view->preset, keys);
        g_list_free_full (keys, g_free);
    }
    else
    {
        GtkFileDialog *chooser = gtk_file_dialog_new ();
        GtkRoot *root = gtk_widget_get_root (view->root);

        gtk_file_dialog_set_title (chooser, _("Send Files"));
        gtk_file_dialog_set_accept_label (chooser, _("_Send"));
        /* The view may go while the chooser is open. */
        g_object_set_data (G_OBJECT (chooser), "view", view);
        g_object_weak_ref (G_OBJECT (view->root), on_view_gone, g_object_ref (chooser));
        gtk_file_dialog_open_multiple (chooser, GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL, NULL,
                                       on_files_chosen, keys);
        g_object_unref (chooser);
    }
}

static void
on_send_clicked (View *view)
{
    send_to (view, targets_for (view, NULL));
}

static void
on_clear_clicked (View *view)
{
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init (&iter, view->cards);
    while (g_hash_table_iter_next (&iter, NULL, &value))
    {
        set_picked (view, value, FALSE);
    }
}

static void
not_here (View *view)
{
    toast (view, _("LocalSend isn't running on this computer"));
}

static void
on_card_pressed (GtkGestureClick *gesture,
                 int              n_press,
                 double           x,
                 double           y,
                 View            *view)
{
    GtkWidget *card = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
    const char *key = card_device (view, card);

    if (key == NULL)
    {
        if (n_press == 1)
        {
            not_here (view);
        }
        return;
    }
    if (n_press == 1)
    {
        set_picked (view, card, !g_hash_table_contains (view->picked, key));
    }
    else if (n_press == 2 && !GTK_IS_FLOW_BOX_CHILD (card))
    {
        /* This computer isn't in the grid, where double-clicks activate. */
        send_to (view, g_list_prepend (NULL, g_strdup (key)));
    }
}

static void
on_card_activated (GtkFlowBox      *flow,
                   GtkFlowBoxChild *card,
                   View            *view)
{
    const char *key = card_device (view, GTK_WIDGET (card));

    if (key == NULL)
    {
        not_here (view);
        return;
    }
    send_to (view, g_list_prepend (NULL, g_strdup (key)));
}

static void
on_cancel_clicked (GtkButton *button,
                   View      *view)
{
    GtkWidget *card = g_object_get_data (G_OBJECT (button), "card");
    const char *key = card_device (view, card);
    Transfer *transfer = key != NULL ? g_hash_table_lookup (hub_get ()->transfers, key) : NULL;

    if (transfer != NULL)
    {
        transfer_cancel (transfer);
    }
}

static gboolean
on_flow_key (GtkEventControllerKey *controller,
             guint                  keyval,
             guint                  keycode,
             GdkModifierType        state,
             View                  *view)
{
    GtkWidget *focus;

    if (keyval != GDK_KEY_space || (state & GDK_MODIFIER_MASK) != 0)
    {
        return FALSE;
    }
    focus = gtk_root_get_focus (gtk_widget_get_root (GTK_WIDGET (view->flow)));
    while (focus != NULL && !GTK_IS_FLOW_BOX_CHILD (focus))
    {
        focus = gtk_widget_get_parent (focus);
    }
    if (focus == NULL)
    {
        return FALSE;
    }
    if (card_device (view, focus) == NULL)
    {
        not_here (view);
    }
    else
    {
        set_picked (view, focus, !g_hash_table_contains (view->picked, card_device (view, focus)));
    }
    return TRUE;
}

static GList *
dropped_locations (const GValue *value)
{
    GSList *files = g_value_get_boxed (value);
    GList *locations = NULL;

    for (GSList *l = files; l != NULL; l = l->next)
    {
        locations = g_list_prepend (locations, g_object_ref (l->data));
    }
    return g_list_reverse (locations);
}

static gboolean
on_card_drop (GtkDropTarget *target,
              const GValue  *value,
              double         x,
              double         y,
              View          *view)
{
    GtkWidget *card = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (target));
    g_autolist (GFile) locations = NULL;
    g_autoptr (GPtrArray) items = NULL;
    GList *keys;

    if (card_device (view, card) == NULL)
    {
        not_here (view);
        return FALSE;
    }
    locations = dropped_locations (value);
    items = items_for (locations);
    keys = targets_for (view, card);
    send_items (view, items, keys);
    g_list_free_full (keys, g_free);
    return TRUE;
}

/* Dropped beside the faces: to the picked devices. */
static gboolean
on_view_drop (GtkDropTarget *target,
              const GValue  *value,
              double         x,
              double         y,
              View          *view)
{
    g_autolist (GFile) locations = NULL;
    g_autoptr (GPtrArray) items = NULL;
    GList *keys;

    if (g_hash_table_size (view->picked) == 0)
    {
        toast (view, _("Drop the files on a device"));
        return FALSE;
    }
    locations = dropped_locations (value);
    items = items_for (locations);
    keys = targets_for (view, NULL);
    send_items (view, items, keys);
    g_list_free_full (keys, g_free);
    return TRUE;
}

static void
on_card_state (GtkWidget     *card,
               GtkStateFlags  previous)
{
    if (((previous ^ gtk_widget_get_state_flags (card)) & GTK_STATE_FLAG_DROP_ACTIVE) != 0)
    {
        gtk_widget_queue_draw (card_part (card, "avatar"));
    }
}

static void
face_free (Face *face)
{
    g_free (face);
}

/* A face with a name under it; in the grid, or this computer's. */
static GtkWidget *
new_card (View       *view,
          const char *key,
          gboolean    in_grid)
{
    int size = in_grid ? AVATAR : SELF_AVATAR;
    GtkWidget *card = in_grid ? gtk_flow_box_child_new () : gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *overlay = gtk_overlay_new ();
    GtkWidget *avatar = gtk_drawing_area_new ();
    GtkWidget *icon = gtk_image_new ();
    GtkWidget *title = gtk_label_new (NULL);
    GtkWidget *subtitle = gtk_label_new (NULL);
    GtkWidget *status = gtk_label_new (NULL);
    GtkWidget *check = gtk_image_new_from_icon_name ("object-select-symbolic");
    GtkWidget *cancel = gtk_button_new_from_icon_name ("window-close-symbolic");
    GtkGesture *click = gtk_gesture_click_new ();
    GtkDropTarget *drop = gtk_drop_target_new (GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
    Face *face = g_new0 (Face, 1);

    face->state = -1;
    g_object_set_data_full (G_OBJECT (card), "face", face, (GDestroyNotify) face_free);
    g_object_set_data_full (G_OBJECT (card), "key", g_strdup (key), g_free);
    gtk_widget_add_css_class (card, "localsend-card");

    gtk_widget_set_size_request (avatar, size + 2 * (RING + 3), size + 2 * (RING + 3));
    gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (avatar), draw_face, card, NULL);
    gtk_widget_add_css_class (avatar, "localsend-accent");
    gtk_widget_set_halign (overlay, GTK_ALIGN_CENTER);
    gtk_overlay_set_child (GTK_OVERLAY (overlay), avatar);

    gtk_image_set_pixel_size (GTK_IMAGE (icon), size * 4 / 10);
    gtk_widget_add_css_class (icon, "localsend-icon");
    gtk_widget_set_halign (icon, GTK_ALIGN_CENTER);
    gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
    gtk_widget_set_can_target (icon, FALSE);
    gtk_overlay_add_overlay (GTK_OVERLAY (overlay), icon);

    gtk_widget_add_css_class (check, "localsend-check");
    gtk_widget_set_halign (check, GTK_ALIGN_END);
    gtk_widget_set_valign (check, GTK_ALIGN_END);
    gtk_widget_set_margin_end (check, 6);
    gtk_widget_set_margin_bottom (check, 6);
    gtk_widget_set_visible (check, FALSE);
    gtk_widget_set_can_target (check, FALSE);
    gtk_overlay_add_overlay (GTK_OVERLAY (overlay), check);

    gtk_widget_add_css_class (cancel, "localsend-cancel");
    gtk_widget_add_css_class (cancel, "circular");
    gtk_widget_set_tooltip_text (cancel, _("Stop Sending"));
    gtk_widget_set_halign (cancel, GTK_ALIGN_END);
    gtk_widget_set_valign (cancel, GTK_ALIGN_START);
    gtk_widget_set_visible (cancel, FALSE);
    g_object_set_data (G_OBJECT (cancel), "card", card);
    g_signal_connect (cancel, "clicked", G_CALLBACK (on_cancel_clicked), view);
    gtk_overlay_add_overlay (GTK_OVERLAY (overlay), cancel);

    gtk_box_append (GTK_BOX (box), overlay);

    gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars (GTK_LABEL (title), 16);
    gtk_label_set_justify (GTK_LABEL (title), GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class (title, "localsend-name");
    gtk_widget_set_margin_top (title, 2);
    gtk_box_append (GTK_BOX (box), title);

    gtk_label_set_ellipsize (GTK_LABEL (subtitle), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars (GTK_LABEL (subtitle), 20);
    gtk_widget_add_css_class (subtitle, "dim-label");
    gtk_widget_add_css_class (subtitle, "caption");
    gtk_box_append (GTK_BOX (box), subtitle);

    gtk_label_set_ellipsize (GTK_LABEL (status), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars (GTK_LABEL (status), 18);
    gtk_widget_add_css_class (status, "caption");
    gtk_widget_add_css_class (status, "localsend-status");
    gtk_widget_set_visible (status, FALSE);
    gtk_box_append (GTK_BOX (box), status);

    if (in_grid)
    {
        gtk_flow_box_child_set_child (GTK_FLOW_BOX_CHILD (card), box);
    }
    else
    {
        gtk_box_append (GTK_BOX (card), box);
    }

    g_object_set_data (G_OBJECT (card), "avatar", avatar);
    g_object_set_data (G_OBJECT (card), "icon", icon);
    g_object_set_data (G_OBJECT (card), "title", title);
    g_object_set_data (G_OBJECT (card), "subtitle", subtitle);
    g_object_set_data (G_OBJECT (card), "status", status);
    g_object_set_data (G_OBJECT (card), "check", check);
    g_object_set_data (G_OBJECT (card), "cancel", cancel);

    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), GDK_BUTTON_PRIMARY);
    g_signal_connect (click, "pressed", G_CALLBACK (on_card_pressed), view);
    gtk_widget_add_controller (card, GTK_EVENT_CONTROLLER (click));

    g_signal_connect (drop, "drop", G_CALLBACK (on_card_drop), view);
    gtk_widget_add_controller (card, GTK_EVENT_CONTROLLER (drop));
    g_signal_connect (card, "state-flags-changed", G_CALLBACK (on_card_state), NULL);

    return card;
}

static void
fill_card (GtkWidget  *card,
           const char *icon,
           const char *title,
           const char *subtitle,
           const char *idle)
{
    gtk_image_set_from_icon_name (GTK_IMAGE (card_part (card, "icon")), icon);
    gtk_label_set_text (GTK_LABEL (card_part (card, "title")), title);
    gtk_widget_set_tooltip_text (card_part (card, "title"), title);
    gtk_label_set_text (GTK_LABEL (card_part (card, "subtitle")), subtitle != NULL ? subtitle : "");
    gtk_widget_set_tooltip_text (card_part (card, "subtitle"), subtitle);
    g_object_set_data_full (G_OBJECT (card), "idle", g_strdup (idle), g_free);
}

/* Faces in the order devices were found. */
static int
sort_cards (GtkFlowBoxChild *a,
            GtkFlowBoxChild *b,
            gpointer         data)
{
    gsize a_order = GPOINTER_TO_SIZE (g_object_get_data (G_OBJECT (a), "order"));
    gsize b_order = GPOINTER_TO_SIZE (g_object_get_data (G_OBJECT (b), "order"));

    return a_order < b_order ? -1 : a_order > b_order;
}

/* The name this computer goes by: GNOME's device name, if set. */
static char *
computer_name (void)
{
    g_autofree char *info = NULL;

    if (g_file_get_contents ("/etc/machine-info", &info, NULL, NULL))
    {
        g_auto (GStrv) lines = g_strsplit (info, "\n", -1);

        for (guint i = 0; lines[i] != NULL; i++)
        {
            if (g_str_has_prefix (lines[i], "PRETTY_HOSTNAME="))
            {
                g_autofree char *quoted = g_strstrip (g_strdup (lines[i] + strlen ("PRETTY_HOSTNAME=")));
                g_autofree char *name = g_shell_unquote (quoted, NULL);

                if (name != NULL && name[0] != '\0')
                {
                    return g_steal_pointer (&name);
                }
            }
        }
    }
    return g_strdup (g_get_host_name ());
}

/* ------------------------------------------------------------ Phone QR */

/* Where a phone camera goes: LocalSend's download page, which sends it
 * on to its app store (or opens the app's page if it is installed). */
#define LOCALSEND_PHONE_URL "https://localsend.org/download"

static void
draw_qr (GtkDrawingArea *area,
         cairo_t        *cr,
         int             width,
         int             height,
         gpointer        data)
{
    const guint8 *qr = data;
    int size = qrcodegen_getSize (qr);
    int quiet = 3;
    int modules = size + 2 * quiet;
    double cell = floor (MIN (width, height) / (double) modules);
    double x0 = floor ((width - cell * modules) / 2);
    double y0 = floor ((height - cell * modules) / 2);
    double side = cell * modules;
    double r = cell * 1.5;

    /* Always dark on white: phones read that best, in dark mode too */
    cairo_new_sub_path (cr);
    cairo_arc (cr, x0 + side - r, y0 + r, r, -G_PI / 2, 0);
    cairo_arc (cr, x0 + side - r, y0 + side - r, r, 0, G_PI / 2);
    cairo_arc (cr, x0 + r, y0 + side - r, r, G_PI / 2, G_PI);
    cairo_arc (cr, x0 + r, y0 + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path (cr);
    cairo_set_source_rgb (cr, 1, 1, 1);
    cairo_fill (cr);

    cairo_set_source_rgb (cr, 0, 0, 0);
    for (int y = 0; y < size; y++)
    {
        for (int x = 0; x < size; x++)
        {
            if (qrcodegen_getModule (qr, x, y))
            {
                cairo_rectangle (cr, x0 + (x + quiet) * cell, y0 + (y + quiet) * cell, cell, cell);
            }
        }
    }
    cairo_fill (cr);
}

static GtkWidget *
new_qr_area (const char *text)
{
    guint8 *qr = g_malloc (qrcodegen_BUFFER_LEN_MAX);
    g_autofree guint8 *temp = g_malloc (qrcodegen_BUFFER_LEN_MAX);
    GtkWidget *area = gtk_drawing_area_new ();

    if (!qrcodegen_encodeText (text, temp, qr, qrcodegen_Ecc_MEDIUM,
                               qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                               qrcodegen_Mask_AUTO, TRUE))
    {
        g_free (qr);
        return area;
    }
    gtk_drawing_area_set_content_width (GTK_DRAWING_AREA (area), 216);
    gtk_drawing_area_set_content_height (GTK_DRAWING_AREA (area), 216);
    gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (area), draw_qr, qr, g_free);
    gtk_widget_set_halign (area, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class (area, "localsend-qr");
    return area;
}

/* A button that shows a code to scan with a phone, to get LocalSend
 * there quickly. */
static GtkWidget *
new_phone_button (View *view)
{
    const char *icons[] = { "qr-code-symbolic", "phone-symbolic", NULL };
    g_autoptr (GIcon) icon = g_themed_icon_new_from_names ((char **) icons, -1);
    GtkWidget *button = gtk_menu_button_new ();
    GtkWidget *popover = gtk_popover_new ();
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget *title = gtk_label_new (_("Connect a Phone"));
    GtkWidget *body = gtk_label_new (_("Scan with the phone's camera to get LocalSend, then open it on the same network."));
    GtkWidget *content = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);

    gtk_box_append (GTK_BOX (content), gtk_image_new_from_gicon (icon));
    gtk_box_append (GTK_BOX (content), gtk_label_new_with_mnemonic (_("_Phone")));
    gtk_menu_button_set_child (GTK_MENU_BUTTON (button), content);
    gtk_widget_add_css_class (button, "flat");
    gtk_widget_set_tooltip_text (button, _("Show a code to scan with a phone"));

    gtk_widget_add_css_class (title, "title-4");
    gtk_box_append (GTK_BOX (box), title);
    gtk_box_append (GTK_BOX (box), new_qr_area (LOCALSEND_PHONE_URL));
    gtk_label_set_wrap (GTK_LABEL (body), TRUE);
    gtk_label_set_justify (GTK_LABEL (body), GTK_JUSTIFY_CENTER);
    gtk_label_set_max_width_chars (GTK_LABEL (body), 30);
    gtk_box_append (GTK_BOX (box), body);
    view->phone_hint = gtk_label_new (NULL);
    gtk_label_set_wrap (GTK_LABEL (view->phone_hint), TRUE);
    gtk_label_set_justify (GTK_LABEL (view->phone_hint), GTK_JUSTIFY_CENTER);
    gtk_label_set_max_width_chars (GTK_LABEL (view->phone_hint), 30);
    gtk_widget_add_css_class (view->phone_hint, "dim-label");
    gtk_box_append (GTK_BOX (box), view->phone_hint);
    gtk_widget_set_margin_top (box, 12);
    gtk_widget_set_margin_bottom (box, 12);
    gtk_widget_set_margin_start (box, 12);
    gtk_widget_set_margin_end (box, 12);
    gtk_popover_set_child (GTK_POPOVER (popover), box);
    gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_TOP);
    gtk_menu_button_set_popover (GTK_MENU_BUTTON (button), popover);

    return button;
}

static void
view_sync (View *view)
{
    NautilusLocalSendHub *hub = hub_get ();
    static gsize order = 0;
    GHashTableIter iter;
    gpointer key, value;
    GtkWidget *self_card = g_hash_table_lookup (view->cards, SELF_KEY);
    g_autofree char *old_here = g_steal_pointer (&view->here_key);
    const char *address = our_address (hub);
    g_autofree char *self_subtitle = NULL;
    g_autofree char *self_name = NULL;
    Device *here = NULL;
    gboolean others = FALSE;

    /* LocalSend on this computer is this computer's face: by the name
     * the other devices know it by. */
    g_hash_table_iter_init (&iter, hub->devices);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        if (((Device *) value)->here && view->here_key == NULL)
        {
            view->here_key = g_strdup (key);
            here = value;
        }
    }
    if (g_strcmp0 (old_here, view->here_key) != 0 && old_here != NULL)
    {
        g_hash_table_remove (view->picked, old_here);
        set_picked (view, self_card, FALSE);
    }
    self_name = here != NULL ? g_strdup (here->alias) : computer_name ();
    self_subtitle = address != NULL ? g_strdup_printf (_("This computer · %s"), address)
                                    : g_strdup (_("This computer"));
    fill_card (self_card, "computer-symbolic", self_name, self_subtitle,
               here != NULL ? _("Ready to receive") : _("LocalSend isn't running"));
    card_face (self_card)->unavailable = here == NULL;
    if (view->phone_hint != NULL)
    {
        g_autofree char *hint = here != NULL ? g_strdup_printf (_("This computer shows up there as “%s”."), self_name)
                                             : g_strdup (_("LocalSend isn't running on this computer yet."));

        gtk_label_set_text (GTK_LABEL (view->phone_hint), hint);
    }
    update_card_transfer (view, self_card, view->here_key);

    /* Faces for devices that went */
    g_hash_table_iter_init (&iter, view->cards);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        if (g_str_equal (key, SELF_KEY))
        {
            continue;
        }
        if (!g_hash_table_contains (hub->devices, key) || g_strcmp0 (key, view->here_key) == 0)
        {
            g_hash_table_remove (view->picked, key);
            gtk_flow_box_remove (view->flow, value);
            g_hash_table_iter_remove (&iter);
        }
    }

    g_hash_table_iter_init (&iter, hub->devices);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        Device *device = value;
        GtkWidget *card;

        if (g_strcmp0 (key, view->here_key) == 0)
        {
            continue;
        }
        others = TRUE;
        card = g_hash_table_lookup (view->cards, key);
        if (card == NULL)
        {
            card = new_card (view, key, TRUE);
            g_object_set_data (G_OBJECT (card), "order", GSIZE_TO_POINTER (++order));
            g_hash_table_insert (view->cards, g_strdup (key), card);
            gtk_flow_box_append (view->flow, card);
        }
        fill_card (card, device_icon (device), device->alias,
                   device->model != NULL && device->model[0] != '\0' ? device->model : device->host, NULL);
        update_card_transfer (view, card, key);
    }

    set_searching (view, !others);
    gtk_flow_box_invalidate_sort (view->flow);
    sync_buttons (view);
}

static void
on_accent_changed (GtkWidget *root)
{
    View *view = g_object_get_data (G_OBJECT (root), "mako-localsend-view");
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init (&iter, view->cards);
    while (g_hash_table_iter_next (&iter, NULL, &value))
    {
        gtk_widget_queue_draw (card_part (value, "avatar"));
    }
    gtk_widget_queue_draw (view->radar);
}

static void
on_transfer_changed (NautilusLocalSendHub *hub,
                     const char           *key,
                     View                 *view)
{
    GtkWidget *card = g_strcmp0 (key, view->here_key) == 0
                      ? g_hash_table_lookup (view->cards, SELF_KEY)
                      : g_hash_table_lookup (view->cards, key);

    if (card != NULL)
    {
        update_card_transfer (view, card, key);
    }
}

static GtkWidget *
view_new (GPtrArray *preset)
{
    View *view = g_new0 (View, 1);
    NautilusLocalSendHub *hub = hub_get ();
    GtkWidget *overlay = adw_toast_overlay_new ();
    GtkWidget *outer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *stage = gtk_overlay_new ();
    GtkWidget *scroller = gtk_scrolled_window_new ();
    GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 24);
    GtkWidget *me = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *front = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *searching_title = gtk_label_new (_("Looking for devices nearby…"));
    GtkWidget *searching_body = gtk_label_new (_("Open LocalSend on the phone or computer you want to send to. It has to be on the same network."));
    GtkDropTarget *drop = gtk_drop_target_new (GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
    GtkEventController *keys = gtk_event_controller_key_new ();
    GtkWidget *self_card;

    hub_use ();
    view->root = overlay;
    view->preset = preset != NULL ? g_ptr_array_ref (preset) : NULL;
    view->cards = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    view->picked = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    g_object_set_data_full (G_OBJECT (overlay), "mako-localsend-view", view, (GDestroyNotify) view_free);
    gtk_widget_add_css_class (overlay, "localsend-view");

    /* The rings, behind everything */
    view->radar = gtk_drawing_area_new ();
    gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (view->radar), draw_radar, view, NULL);
    gtk_widget_add_css_class (view->radar, "localsend-accent");
    gtk_widget_set_can_target (view->radar, FALSE);
    gtk_overlay_set_child (GTK_OVERLAY (stage), view->radar);

    if (preset == NULL)
    {
        GtkWidget *title = gtk_label_new (_("LocalSend"));

        gtk_widget_add_css_class (title, "title-2");
        gtk_box_append (GTK_BOX (content), title);
    }

    view->searching = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_valign (view->searching, GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand (view->searching, TRUE);
    gtk_widget_add_css_class (searching_title, "title-4");
    gtk_box_append (GTK_BOX (view->searching), searching_title);
    gtk_label_set_wrap (GTK_LABEL (searching_body), TRUE);
    gtk_label_set_justify (GTK_LABEL (searching_body), GTK_JUSTIFY_CENTER);
    gtk_label_set_max_width_chars (GTK_LABEL (searching_body), 44);
    gtk_widget_add_css_class (searching_body, "dim-label");
    gtk_box_append (GTK_BOX (view->searching), searching_body);
    gtk_box_append (GTK_BOX (content), view->searching);

    view->flow = GTK_FLOW_BOX (gtk_flow_box_new ());
    gtk_flow_box_set_selection_mode (view->flow, GTK_SELECTION_NONE);
    gtk_flow_box_set_activate_on_single_click (view->flow, FALSE);
    gtk_flow_box_set_homogeneous (view->flow, TRUE);
    gtk_flow_box_set_min_children_per_line (view->flow, 1);
    gtk_flow_box_set_max_children_per_line (view->flow, 6);
    gtk_flow_box_set_column_spacing (view->flow, 24);
    gtk_flow_box_set_row_spacing (view->flow, 24);
    gtk_flow_box_set_sort_func (view->flow, sort_cards, NULL, NULL);
    gtk_widget_set_halign (GTK_WIDGET (view->flow), GTK_ALIGN_CENTER);
    gtk_widget_set_valign (GTK_WIDGET (view->flow), GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand (GTK_WIDGET (view->flow), TRUE);
    gtk_widget_add_css_class (GTK_WIDGET (view->flow), "localsend-devices");
    g_signal_connect (view->flow, "child-activated", G_CALLBACK (on_card_activated), view);
    gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
    g_signal_connect (keys, "key-pressed", G_CALLBACK (on_flow_key), view);
    gtk_widget_add_controller (GTK_WIDGET (view->flow), keys);
    gtk_box_append (GTK_BOX (content), GTK_WIDGET (view->flow));

    gtk_widget_set_margin_top (content, preset == NULL ? 24 : 12);
    gtk_widget_set_margin_bottom (content, 24);
    gtk_widget_set_margin_start (content, 18);
    gtk_widget_set_margin_end (content, 18);
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), content);
    gtk_widget_set_vexpand (scroller, TRUE);
    gtk_box_append (GTK_BOX (front), scroller);
    gtk_overlay_add_overlay (GTK_OVERLAY (stage), front);
    gtk_overlay_set_measure_overlay (GTK_OVERLAY (stage), front, TRUE);
    gtk_widget_set_vexpand (stage, TRUE);
    gtk_box_append (GTK_BOX (outer), stage);

    g_signal_connect (drop, "drop", G_CALLBACK (on_view_drop), view);
    gtk_widget_add_controller (scroller, GTK_EVENT_CONTROLLER (drop));

    /* This computer, where the rings start */
    self_card = new_card (view, SELF_KEY, FALSE);
    g_hash_table_insert (view->cards, g_strdup (SELF_KEY), self_card);
    gtk_widget_set_halign (self_card, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (me), self_card);
    gtk_widget_set_margin_top (me, 12);
    gtk_widget_set_margin_bottom (me, 56);
    gtk_box_append (GTK_BOX (front), me);

    /* The bar: what is picked, and sending to it */
    gtk_widget_add_css_class (bar, "localsend-bar");
    gtk_box_append (GTK_BOX (bar), new_phone_button (view));
    view->hint = gtk_label_new (NULL);
    gtk_label_set_ellipsize (GTK_LABEL (view->hint), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign (GTK_LABEL (view->hint), 0);
    gtk_widget_set_hexpand (view->hint, TRUE);
    gtk_widget_add_css_class (view->hint, "dim-label");
    gtk_box_append (GTK_BOX (bar), view->hint);
    view->clear_button = gtk_button_new_with_mnemonic (_("_Unpick All"));
    gtk_widget_add_css_class (view->clear_button, "flat");
    g_signal_connect_swapped (view->clear_button, "clicked", G_CALLBACK (on_clear_clicked), view);
    gtk_box_append (GTK_BOX (bar), view->clear_button);
    view->send_button = gtk_button_new_with_mnemonic (_("_Send"));
    gtk_widget_add_css_class (view->send_button, "suggested-action");
    gtk_widget_add_css_class (view->send_button, "pill");
    g_signal_connect_swapped (view->send_button, "clicked", G_CALLBACK (on_send_clicked), view);
    gtk_box_append (GTK_BOX (bar), view->send_button);
    gtk_box_append (GTK_BOX (outer), bar);
    view->bar = g_object_ref (bar);

    adw_toast_overlay_set_child (ADW_TOAST_OVERLAY (overlay), outer);

    view->devices_id = g_signal_connect_swapped (hub, "devices-changed", G_CALLBACK (view_sync), view);
    view->transfer_id = g_signal_connect (hub, "transfer-changed", G_CALLBACK (on_transfer_changed), view);
    g_signal_connect_object (adw_style_manager_get_default (), "notify::accent-color",
                             G_CALLBACK (on_accent_changed), overlay, G_CONNECT_SWAPPED);
    view_sync (view);

    return overlay;
}

/* ------------------------------------------------------------ Dialog */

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

        if (!g_file_is_native (location) ||
            !(nautilus_file_is_regular_file (l->data) || nautilus_file_is_directory (l->data)))
        {
            return FALSE;
        }
    }
    return TRUE;
}

static void
present_items (GPtrArray *items,
               GtkWidget *parent)
{
    AdwDialog *dialog;
    GtkWidget *toolbar = adw_toolbar_view_new ();
    GtkWidget *header = adw_header_bar_new ();
    GtkWidget *content;
    g_autofree char *size = g_format_size (items_size (items));
    g_autofree char *what = g_strdup_printf (ngettext ("%u file · %s", "%u files · %s", items->len),
                                             items->len, size);

    dialog = adw_dialog_new ();
    adw_dialog_set_title (dialog, _("LocalSend"));
    adw_dialog_set_content_width (dialog, 600);
    adw_dialog_set_content_height (dialog, 480);
    adw_header_bar_set_title_widget (ADW_HEADER_BAR (header), adw_window_title_new (_("LocalSend"), what));

    content = view_new (items);
    adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);
    adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), content);
    adw_dialog_set_child (dialog, toolbar);
    adw_dialog_present (dialog, parent);
}

void
nautilus_localsend_present_locations (GSList    *locations,
                                      GtkWidget *parent)
{
    g_autolist (GFile) list = NULL;
    g_autoptr (GPtrArray) items = NULL;

    for (GSList *l = locations; l != NULL; l = l->next)
    {
        if (g_file_is_native (l->data))
        {
            list = g_list_prepend (list, g_object_ref (l->data));
        }
    }
    list = g_list_reverse (list);
    items = items_for (list);
    if (items->len == 0)
    {
        return;
    }
    present_items (items, parent);
}

void
nautilus_localsend_present (GList     *files,
                            GtkWidget *parent)
{
    g_autolist (GFile) locations = NULL;
    g_autoptr (GPtrArray) items = NULL;

    if (!nautilus_localsend_can_send (files))
    {
        return;
    }
    for (GList *l = files; l != NULL; l = l->next)
    {
        locations = g_list_prepend (locations, nautilus_file_get_location (l->data));
    }
    locations = g_list_reverse (locations);
    items = items_for (locations);
    if (items->len == 0)
    {
        return;
    }
    present_items (items, parent);
}

/* --------------------------------------------------------- In a tab */

typedef struct
{
    GtkWidget *page;
    GtkWidget *previous;        /* weak; what the stack showed before */
    GFile *location;            /* the tab's, when the page came */
} Page;

static void
page_free (Page *page)
{
    g_clear_weak_pointer (&page->previous);
    g_clear_object (&page->location);
    g_free (page);
}

gboolean
nautilus_localsend_enabled (void)
{
    return g_settings_get_boolean (nautilus_flier_settings (), "localsend");
}

gboolean
nautilus_localsend_is_location (GFile *location)
{
    return location != NULL && g_file_has_uri_scheme (location, "localsend");
}

static void
on_slot_location (NautilusWindowSlot *slot)
{
    Page *page = g_object_get_data (G_OBJECT (slot), "mako-localsend");
    GFile *location = nautilus_window_slot_get_location (slot);

    if (page == NULL || page->page == NULL)
    {
        return;
    }
    /* A new tab gets its folder after the page came. */
    if (page->location == NULL)
    {
        g_set_object (&page->location, location);
        return;
    }
    if (location != NULL && !g_file_equal (location, page->location))
    {
        nautilus_localsend_page_set_shown (slot, FALSE);
    }
}

void
nautilus_localsend_page_set_shown (NautilusWindowSlot *slot,
                                   gboolean            shown)
{
    Page *page = g_object_get_data (G_OBJECT (slot), "mako-localsend");
    GtkWidget *columns = nautilus_window_slot_get_columns (slot);
    GtkWidget *vbox = columns != NULL ? gtk_widget_get_parent (columns) : NULL;
    GtkWidget *stack = vbox != NULL ? gtk_widget_get_parent (vbox) : NULL;

    if (!GTK_IS_STACK (stack))
    {
        return;
    }
    if (page == NULL)
    {
        if (!shown)
        {
            return;
        }
        page = g_new0 (Page, 1);
        g_object_set_data_full (G_OBJECT (slot), "mako-localsend", page, (GDestroyNotify) page_free);
        g_signal_connect (slot, "notify::location", G_CALLBACK (on_slot_location), NULL);
    }

    if (shown && page->page == NULL)
    {
        GtkWidget *visible = gtk_stack_get_visible_child (GTK_STACK (stack));

        g_set_weak_pointer (&page->previous, visible != NULL ? visible : vbox);
        g_set_object (&page->location, nautilus_window_slot_get_location (slot));
        page->page = view_new (NULL);
        {
            /* Its phone button, hint and Send go in the tab's bottom bar. */
            View *view = g_object_get_data (G_OBJECT (page->page), "mako-localsend-view");
            GtkWidget *bottom = nautilus_window_slot_get_bottom_bar (slot);

            if (bottom != NULL)
            {
                gtk_box_remove (GTK_BOX (gtk_widget_get_parent (view->bar)), view->bar);
                nautilus_bottom_bar_set_page_bar (NAUTILUS_BOTTOM_BAR (bottom), view->bar);
            }
        }
        gtk_stack_add_child (GTK_STACK (stack), page->page);
        gtk_stack_set_visible_child (GTK_STACK (stack), page->page);
        gtk_widget_grab_focus (GTK_WIDGET (((View *) g_object_get_data (G_OBJECT (page->page),
                                                                        "mako-localsend-view"))->flow));
    }
    else if (!shown && page->page != NULL)
    {
        GtkWidget *back = page->previous != NULL && gtk_widget_get_parent (page->previous) == stack
                          ? page->previous : vbox;

        View *view = g_object_get_data (G_OBJECT (page->page), "mako-localsend-view");
        GtkWidget *bottom = nautilus_window_slot_get_bottom_bar (slot);

        if (bottom != NULL &&
            nautilus_bottom_bar_get_page_bar (NAUTILUS_BOTTOM_BAR (bottom)) == view->bar)
        {
            nautilus_bottom_bar_set_page_bar (NAUTILUS_BOTTOM_BAR (bottom), NULL);
        }
        gtk_stack_set_visible_child (GTK_STACK (stack), back);
        gtk_stack_remove (GTK_STACK (stack), page->page);
        page->page = NULL;
        g_clear_object (&page->location);
    }
}
