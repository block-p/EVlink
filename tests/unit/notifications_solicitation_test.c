#include "evlink/notifications.h"

#include <gio/gio.h>
#include <string.h>

#define ADAPTER "/org/bluez/hci0"
#define ANCS_SERVICE "7905F431-B5CE-4E99-A40F-4B1E122D00D0"

typedef struct {
    GTestDBus *test_bus;
    GDBusConnection *server_connection;
    GDBusConnection *client_connection;
    GMainContext *server_context;
    GMainLoop *server_loop;
    GThread *thread;
    GDBusNodeInfo *node;
    GMutex ready_mutex;
    GCond ready_cond;
    gboolean ready;
    GError *setup_error;
    gint register_count;
    gint unregister_count;
    gint full_props_seen;
    gint compact_props_seen;
    gint base_props_ok;
    gint reject_first_invalid_length;
    gint already_exists;
    gint no_reply_once;
} FakeBluez;

typedef struct {
    GMainLoop *loop;
    EvAncsSolicitation *advertisement;
    gboolean ok;
    GError *error;
} StartResult;

static const char bluez_xml[] =
    "<node>"
    "<interface name='org.freedesktop.DBus.ObjectManager'>"
    "<method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>"
    "</interface>"
    "<interface name='org.bluez.LEAdvertisingManager1'>"
    "<method name='RegisterAdvertisement'><arg type='o' direction='in'/><arg type='a{sv}' direction='in'/></method>"
    "<method name='UnregisterAdvertisement'><arg type='o' direction='in'/></method>"
    "</interface>"
    "</node>";

static gboolean bytes_equal(GVariant *value, const guint8 *expected, gsize expected_length) {
    if (value == NULL || !g_variant_is_of_type(value, G_VARIANT_TYPE("ay"))) return FALSE;
    gsize length = 0;
    const guint8 *bytes = g_variant_get_fixed_array(value, &length, sizeof(guint8));
    return length == expected_length && memcmp(bytes, expected, expected_length) == 0;
}

static gboolean inspect_advertisement(FakeBluez *fake, GDBusConnection *connection,
                                      const char *sender, const char *advert_path) {
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(connection, sender, advert_path,
        "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", "org.bluez.LEAdvertisement1"), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    if (reply == NULL) {
        g_clear_error(&error);
        return FALSE;
    }
    GVariant *properties = NULL;
    g_variant_get(reply, "(@a{sv})", &properties);
    g_variant_unref(reply);

    gboolean ok = TRUE;
    const char *type = NULL;
    gboolean discoverable = FALSE;
    guint16 timeout = 0;
    const char *local_name = NULL;
    ok = ok && g_variant_lookup(properties, "Type", "&s", &type) && g_str_equal(type, "peripheral");
    ok = ok && g_variant_lookup(properties, "Discoverable", "b", &discoverable) && discoverable;
    ok = ok && g_variant_lookup(properties, "DiscoverableTimeout", "q", &timeout) && timeout == 90;
    ok = ok && g_variant_lookup(properties, "LocalName", "&s", &local_name) && g_str_equal(local_name, "EVlink");
    guint32 min_interval = 0;
    guint32 max_interval = 0;
    ok = ok && g_variant_lookup(properties, "MinInterval", "u", &min_interval) && min_interval == 20;
    ok = ok && g_variant_lookup(properties, "MaxInterval", "u", &max_interval) && max_interval == 20;

    GVariant *uuids = g_variant_lookup_value(properties, "SolicitUUIDs", G_VARIANT_TYPE("as"));
    const char *uuid = NULL;
    if (uuids == NULL || g_variant_n_children(uuids) != 1) ok = FALSE;
    else g_variant_get_child(uuids, 0, "&s", &uuid);
    ok = ok && uuid != NULL && g_ascii_strcasecmp(uuid, ANCS_SERVICE) == 0;
    g_clear_pointer(&uuids, g_variant_unref);

    GVariant *manufacturer = g_variant_lookup_value(properties, "ManufacturerData", G_VARIANT_TYPE("a{qv}"));
    gboolean manufacturer_ok = FALSE;
    if (manufacturer != NULL && g_variant_n_children(manufacturer) == 1) {
        GVariantIter iterator;
        guint16 company = 0;
        GVariant *data = NULL;
        g_variant_iter_init(&iterator, manufacturer);
        if (g_variant_iter_next(&iterator, "{qv}", &company, &data)) {
            static const guint8 expected[] = {0x50, 0xb0, 0x13, 0xf0};
            manufacturer_ok = company == 0xffffU && bytes_equal(data, expected, sizeof expected);
            g_variant_unref(data);
        }
    }
    ok = ok && manufacturer_ok;
    g_clear_pointer(&manufacturer, g_variant_unref);

    GVariant *service_data = g_variant_lookup_value(properties, "ServiceData", G_VARIANT_TYPE("a{sv}"));
    gboolean service_data_ok = service_data != NULL;
    gboolean full_service_data = FALSE;
    gsize service_entries = service_data != NULL ? g_variant_n_children(service_data) : 0;
    if (service_entries == 1) {
        GVariantIter iterator;
        const char *key = NULL;
        GVariant *value = NULL;
        g_variant_iter_init(&iterator, service_data);
        if (g_variant_iter_next(&iterator, "{&sv}", &key, &value)) {
            static const guint8 expected[] = {0x9e, 0x85, 0x39, 0x96};
            full_service_data = g_str_equal(key, "00009999-0000-1000-8000-00805f9b34fb") &&
                bytes_equal(value, expected, sizeof expected);
            g_variant_unref(value);
        }
    }
    if (service_entries != 0 && !full_service_data) service_data_ok = FALSE;
    g_clear_pointer(&service_data, g_variant_unref);

    GVariant *includes = g_variant_lookup_value(properties, "Includes", G_VARIANT_TYPE("as"));
    gboolean includes_ok = includes != NULL;
    gboolean full_includes = FALSE;
    gsize include_entries = includes != NULL ? g_variant_n_children(includes) : 0;
    if (include_entries == 1) {
        const char *item = NULL;
        g_variant_get_child(includes, 0, "&s", &item);
        full_includes = g_str_equal(item, "tx-power");
    }
    if (include_entries != 0 && !full_includes) includes_ok = FALSE;
    g_clear_pointer(&includes, g_variant_unref);

    gboolean full = ok && service_data_ok && includes_ok && full_service_data && full_includes;
    gboolean compact = ok && service_data_ok && includes_ok && service_entries == 0 && include_entries == 0;
    if (ok && service_data_ok && includes_ok) g_atomic_int_set(&fake->base_props_ok, 1);
    if (full) g_atomic_int_set(&fake->full_props_seen, 1);
    if (compact) g_atomic_int_set(&fake->compact_props_seen, 1);
    g_variant_unref(properties);
    return TRUE;
}

static void fake_method_call(GDBusConnection *connection, const char *sender, const char *object_path,
                             const char *interface_name, const char *method_name, GVariant *parameters,
                             GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)object_path;
    FakeBluez *fake = user_data;
    if (g_str_equal(interface_name, "org.freedesktop.DBus.ObjectManager") &&
        g_str_equal(method_name, "GetManagedObjects")) {
        GVariantBuilder manager, interfaces, objects;
        g_variant_builder_init(&manager, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_init(&interfaces, G_VARIANT_TYPE("a{sa{sv}}"));
        g_variant_builder_add(&interfaces, "{s@a{sv}}", "org.bluez.LEAdvertisingManager1",
                              g_variant_builder_end(&manager));
        g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
        g_variant_builder_add(&objects, "{o@a{sa{sv}}}", ADAPTER, g_variant_builder_end(&interfaces));
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(@a{oa{sa{sv}}})", g_variant_builder_end(&objects)));
        return;
    }
    if (g_str_equal(interface_name, "org.bluez.LEAdvertisingManager1") &&
        g_str_equal(method_name, "RegisterAdvertisement")) {
        const char *advert_path = NULL;
        GVariant *options = NULL;
        g_variant_get(parameters, "(&o@a{sv})", &advert_path, &options);
        g_variant_unref(options);
        gint registration = g_atomic_int_add(&fake->register_count, 1) + 1;
        if (!inspect_advertisement(fake, connection, sender, advert_path)) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.Failed",
                                                       "advertisement properties could not be read");
            return;
        }
        if (g_atomic_int_get(&fake->already_exists)) {
            g_dbus_method_invocation_return_dbus_error(invocation,
                "org.bluez.Error.AlreadyExists", "Advertisement already exists");
            return;
        }
        if (g_atomic_int_get(&fake->no_reply_once) && registration == 1) {
            g_dbus_method_invocation_return_dbus_error(invocation,
                "org.freedesktop.DBus.Error.NoReply", "Registration reply timed out");
            return;
        }
        if (g_atomic_int_get(&fake->reject_first_invalid_length) && registration == 1) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.InvalidLength",
                                                       "Advertisement data is too long");
            return;
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    if (g_str_equal(interface_name, "org.bluez.LEAdvertisingManager1") &&
        g_str_equal(method_name, "UnregisterAdvertisement")) {
        g_atomic_int_inc(&fake->unregister_count);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.NotSupported",
                                               "Unsupported test method");
}

static const GDBusInterfaceVTable fake_vtable = { .method_call = fake_method_call };

static gpointer fake_bluez_thread(gpointer data) {
    FakeBluez *fake = data;
    g_main_context_push_thread_default(fake->server_context);
    GError *error = NULL;
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(bluez_xml, &error);
    guint manager_registration = 0;
    guint advertising_registration = 0;
    if (node != NULL && error == NULL) {
        manager_registration = g_dbus_connection_register_object(fake->server_connection, "/",
            g_dbus_node_info_lookup_interface(node, "org.freedesktop.DBus.ObjectManager"),
            &fake_vtable, fake, NULL, &error);
        if (error == NULL)
            advertising_registration = g_dbus_connection_register_object(fake->server_connection,
                ADAPTER, g_dbus_node_info_lookup_interface(node, "org.bluez.LEAdvertisingManager1"),
                &fake_vtable, fake, NULL, &error);
    }
    g_mutex_lock(&fake->ready_mutex);
    fake->ready = TRUE;
    fake->setup_error = error;
    g_cond_signal(&fake->ready_cond);
    g_mutex_unlock(&fake->ready_mutex);
    if (error == NULL) g_main_loop_run(fake->server_loop);
    if (advertising_registration != 0)
        g_dbus_connection_unregister_object(fake->server_connection, advertising_registration);
    if (manager_registration != 0)
        g_dbus_connection_unregister_object(fake->server_connection, manager_registration);
    g_clear_pointer(&node, g_dbus_node_info_unref);
    g_main_context_pop_thread_default(fake->server_context);
    return NULL;
}

static void fake_bluez_start(FakeBluez *fake, gboolean reject_first) {
    memset(fake, 0, sizeof *fake);
    g_atomic_int_set(&fake->reject_first_invalid_length, reject_first ? 1 : 0);
    fake->test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(fake->test_bus);
    GError *error = NULL;
    GDBusConnectionFlags flags = G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION;
    const char *address = g_test_dbus_get_bus_address(fake->test_bus);
    fake->server_connection = g_dbus_connection_new_for_address_sync(address, flags, NULL, NULL, &error);
    g_assert_no_error(error);
    fake->client_connection = g_dbus_connection_new_for_address_sync(address, flags, NULL, NULL, &error);
    g_assert_no_error(error);
    GVariant *name_reply = g_dbus_connection_call_sync(fake->server_connection, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", "org.bluez", 0U), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    g_assert_no_error(error);
    g_variant_unref(name_reply);
    fake->server_context = g_main_context_new();
    g_mutex_init(&fake->ready_mutex);
    g_cond_init(&fake->ready_cond);
    fake->server_loop = g_main_loop_new(fake->server_context, FALSE);
    fake->thread = g_thread_new("fake-bluez", fake_bluez_thread, fake);
    g_mutex_lock(&fake->ready_mutex);
    while (!fake->ready) g_cond_wait(&fake->ready_cond, &fake->ready_mutex);
    g_mutex_unlock(&fake->ready_mutex);
    g_assert_no_error(fake->setup_error);
}

static void fake_bluez_stop(FakeBluez *fake) {
    g_main_loop_quit(fake->server_loop);
    g_thread_join(fake->thread);
    g_main_loop_unref(fake->server_loop);
    g_mutex_clear(&fake->ready_mutex);
    g_cond_clear(&fake->ready_cond);
    g_main_context_unref(fake->server_context);
    g_object_unref(fake->client_connection);
    g_object_unref(fake->server_connection);
    g_test_dbus_down(fake->test_bus);
    g_object_unref(fake->test_bus);
}

static gboolean wait_for_counter(const gint *counter, gint minimum) {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (g_atomic_int_get(counter) < minimum && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000);
    }
    return g_atomic_int_get(counter) >= minimum;
}

static void start_finished(GObject *source, GAsyncResult *result, gpointer user_data) {
    (void)source;
    StartResult *start = user_data;
    start->ok = ev_ancs_solicitation_start_finish(start->advertisement, result, &start->error);
    g_main_loop_quit(start->loop);
}

static gboolean start_solicitation(EvAncsSolicitation *advertisement, GError **error) {
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    StartResult start = { .loop = loop, .advertisement = advertisement };
    ev_ancs_solicitation_start_async(advertisement, NULL, start_finished, &start);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    if (start.error != NULL) {
        if (error != NULL) {
            *error = start.error;
        } else {
            g_error_free(start.error);
        }
        return FALSE;
    }
    return start.ok;
}

static void test_advertisement_start_and_stop(void) {
    FakeBluez fake;
    fake_bluez_start(&fake, FALSE);
    GError *error = NULL;
    EvAncsSolicitation *advertisement = ev_ancs_solicitation_new(fake.client_connection,
        ADAPTER, 90, &error);
    g_assert_no_error(error);
    g_assert_nonnull(advertisement);
    g_assert_false(ev_ancs_solicitation_is_active(advertisement));
    g_assert_true(start_solicitation(advertisement, &error));
    g_assert_no_error(error);
    g_assert_true(ev_ancs_solicitation_is_active(advertisement));
    g_assert_cmpint(g_atomic_int_get(&fake.register_count), ==, 1);
    g_assert_true(g_atomic_int_get(&fake.base_props_ok));
    g_assert_true(g_atomic_int_get(&fake.full_props_seen));
    g_assert_false(g_atomic_int_get(&fake.compact_props_seen));
    ev_ancs_solicitation_stop(advertisement);
    g_assert_true(wait_for_counter(&fake.unregister_count, 1));
    g_assert_false(ev_ancs_solicitation_is_active(advertisement));
    ev_ancs_solicitation_free(advertisement);
    fake_bluez_stop(&fake);
}

static void test_advertisement_falls_back_to_compact(void) {
    FakeBluez fake;
    fake_bluez_start(&fake, TRUE);
    GError *error = NULL;
    EvAncsSolicitation *advertisement = ev_ancs_solicitation_new(fake.client_connection,
        ADAPTER, 90, &error);
    g_assert_no_error(error);
    g_assert_nonnull(advertisement);
    g_assert_true(start_solicitation(advertisement, &error));
    g_assert_no_error(error);
    g_assert_true(ev_ancs_solicitation_is_active(advertisement));
    g_assert_cmpint(g_atomic_int_get(&fake.register_count), ==, 2);
    g_assert_true(g_atomic_int_get(&fake.full_props_seen));
    g_assert_true(g_atomic_int_get(&fake.compact_props_seen));
    ev_ancs_solicitation_stop(advertisement);
    g_assert_true(wait_for_counter(&fake.unregister_count, 1));
    g_assert_false(ev_ancs_solicitation_is_active(advertisement));
    ev_ancs_solicitation_free(advertisement);
    fake_bluez_stop(&fake);
}

static void test_advertisement_adopts_already_exists(void) {
    FakeBluez fake;
    fake_bluez_start(&fake, FALSE);
    g_atomic_int_set(&fake.already_exists, 1);
    GError *error = NULL;
    EvAncsSolicitation *advertisement = ev_ancs_solicitation_new(fake.client_connection,
        ADAPTER, 90, &error);
    g_assert_no_error(error);
    g_assert_nonnull(advertisement);
    g_assert_true(start_solicitation(advertisement, &error));
    g_assert_no_error(error);
    g_assert_true(ev_ancs_solicitation_is_active(advertisement));
    ev_ancs_solicitation_stop(advertisement);
    g_assert_true(wait_for_counter(&fake.unregister_count, 1));
    g_assert_false(ev_ancs_solicitation_is_active(advertisement));
    ev_ancs_solicitation_free(advertisement);
    fake_bluez_stop(&fake);
}

static void test_advertisement_releases_timed_out_registration(void) {
    FakeBluez fake;
    fake_bluez_start(&fake, FALSE);
    g_atomic_int_set(&fake.no_reply_once, 1);
    GError *error = NULL;
    EvAncsSolicitation *advertisement = ev_ancs_solicitation_new(fake.client_connection,
        ADAPTER, 90, &error);
    g_assert_no_error(error);
    g_assert_nonnull(advertisement);
    g_assert_false(start_solicitation(advertisement, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    g_assert_true(wait_for_counter(&fake.unregister_count, 1));
    g_assert_false(ev_ancs_solicitation_is_active(advertisement));
    ev_ancs_solicitation_free(advertisement);
    fake_bluez_stop(&fake);
}

static void test_advertisement_validation(void) {
    FakeBluez fake;
    fake_bluez_start(&fake, FALSE);
    GError *error = NULL;
    g_assert_null(ev_ancs_solicitation_new(fake.client_connection, "invalid", 60, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_assert_null(ev_ancs_solicitation_new(fake.client_connection, ADAPTER, 181, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_assert_null(ev_ancs_solicitation_new(fake.client_connection, "/org/bluez/hci1", 60, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    g_clear_error(&error);
    fake_bluez_stop(&fake);
}

static void test_probe_response_parser(void) {
    const guint8 valid[] = {
        0x01, 'c', 'o', 'm', '.', 'a', 'p', 'p', 'l', 'e', '.', 'M', 'o', 'b', 'i', 'l', 'e',
        'S', 'M', 'S', 0x00, 0x00, 0x03, 0x00, 'S', 'M', 'S'
    };
    char *message = NULL;
    for (gsize prefix = 0; prefix < sizeof valid; prefix++) {
        g_assert_cmpint(ev_ancs_probe_parse(valid, prefix, &message), ==, EV_ANCS_PROBE_INCOMPLETE);
        g_assert_null(message);
    }
    g_assert_cmpint(ev_ancs_probe_parse(valid, sizeof valid, &message), ==, EV_ANCS_PROBE_AUTHORIZED);
    g_assert_null(message);

    guint8 wrong_command[sizeof valid];
    memcpy(wrong_command, valid, sizeof valid);
    wrong_command[0] = 0x00;
    g_assert_cmpint(ev_ancs_probe_parse(wrong_command, sizeof wrong_command, &message), ==,
                    EV_ANCS_PROBE_FAILED);
    g_assert_nonnull(message);
    g_clear_pointer(&message, g_free);

    guint8 wrong_app[sizeof valid];
    memcpy(wrong_app, valid, sizeof valid);
    wrong_app[1] = 'x';
    g_assert_cmpint(ev_ancs_probe_parse(wrong_app, sizeof wrong_app, &message), ==, EV_ANCS_PROBE_FAILED);
    g_assert_nonnull(message);
    g_clear_pointer(&message, g_free);

    guint8 wrong_attribute[sizeof valid];
    memcpy(wrong_attribute, valid, sizeof valid);
    wrong_attribute[21] = 0x01;
    g_assert_cmpint(ev_ancs_probe_parse(wrong_attribute, sizeof wrong_attribute, &message), ==,
                    EV_ANCS_PROBE_FAILED);
    g_assert_nonnull(message);
    g_clear_pointer(&message, g_free);

    guint8 trailing[sizeof valid + 1];
    memcpy(trailing, valid, sizeof valid);
    trailing[sizeof valid] = 0x00;
    g_assert_cmpint(ev_ancs_probe_parse(trailing, sizeof trailing, &message), ==, EV_ANCS_PROBE_FAILED);
    g_assert_nonnull(message);
    g_clear_pointer(&message, g_free);
}

static void test_ancs_request_and_actions(void) {
    guint8 request[EV_ANCS_ATTRIBUTES_REQUEST_SIZE];
    ev_ancs_build_attributes_request(0x11223344U, request);
    const guint8 expected[EV_ANCS_ATTRIBUTES_REQUEST_SIZE] = {
        0x00, 0x44, 0x33, 0x22, 0x11,
        0x00,
        0x01, 0x00, 0x04,
        0x02, 0x00, 0x04,
        0x03, 0x00, 0x04,
        0x05, 0x06, 0x07
    };
    g_assert_cmpuint(G_N_ELEMENTS(request), ==, G_N_ELEMENTS(expected));
    g_assert_cmpmem(request, sizeof request, expected, sizeof expected);

    g_assert_true(ev_ancs_action_supported(1U << 3U, EV_NOTIFICATION_ACTION_POSITIVE));
    g_assert_false(ev_ancs_action_supported(1U << 3U, EV_NOTIFICATION_ACTION_NEGATIVE));
    g_assert_true(ev_ancs_action_supported(1U << 4U, EV_NOTIFICATION_ACTION_NEGATIVE));
    g_assert_false(ev_ancs_action_supported(1U << 4U, EV_NOTIFICATION_ACTION_POSITIVE));
    g_assert_false(ev_ancs_action_supported(0U, EV_NOTIFICATION_ACTION_POSITIVE));
    g_assert_false(ev_ancs_action_supported(0U, EV_NOTIFICATION_ACTION_NEGATIVE));
    g_assert_cmpuint(ev_ancs_action_id(EV_NOTIFICATION_ACTION_POSITIVE), ==, 0U);
    g_assert_cmpuint(ev_ancs_action_id(EV_NOTIFICATION_ACTION_NEGATIVE), ==, 1U);
}

#define ANCS_CLIENT_DEVICE "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF"
#define ANCS_CLIENT_NS_PATH ANCS_CLIENT_DEVICE "/service001/char001"
#define ANCS_CLIENT_CP_PATH ANCS_CLIENT_DEVICE "/service001/char002"
#define ANCS_CLIENT_DS_PATH ANCS_CLIENT_DEVICE "/service001/char003"
#define ANCS_CLIENT_NS_UUID "9FBF120D-6301-42D9-8C58-25E699A21DBD"
#define ANCS_CLIENT_CP_UUID "69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9"
#define ANCS_CLIENT_DS_UUID "22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB"

typedef enum {
    ANCS_ROLE_NS,
    ANCS_ROLE_CP,
    ANCS_ROLE_DS
} FakeAncsRole;

typedef struct {
    guint8 bytes[128];
    gsize length;
} FakeAncsRequest;

typedef struct FakeAncs FakeAncs;

typedef struct {
    FakeAncs *fake;
    FakeAncsRole role;
} FakeAncsCharacteristic;

struct FakeAncs {
    GTestDBus *test_bus;
    GDBusConnection *server_connection;
    GDBusConnection *client_connection;
    GMainContext *server_context;
    GMainLoop *server_loop;
    GThread *thread;
    GMutex lock;
    GCond ready_cond;
    gboolean ready;
    GError *setup_error;
    gint notify_started[3];
    gint notify_stopped[3];
    gint cp_requests;
    FakeAncsRequest requests[10];
    FakeAncsCharacteristic characteristics[3];
};

typedef struct {
    gint count;
    EvNotificationSource source;
    EvNotificationEvent event;
    guint8 event_flags;
    guint32 uid;
    char device_id[128];
    char remote_id[32];
    char app_identifier[128];
    char app_name[128];
    char title[128];
    char subtitle[128];
    char body[256];
    char date[128];
    char positive[64];
    char negative[64];
} AncsEventCapture;

static const char ancs_client_bluez_xml[] =
    "<node>"
    "<interface name='org.freedesktop.DBus.ObjectManager'>"
    "<method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>"
    "</interface>"
    "<interface name='org.bluez.GattCharacteristic1'>"
    "<method name='StartNotify'/>"
    "<method name='StopNotify'/>"
    "<method name='WriteValue'><arg type='ay' direction='in'/><arg type='a{sv}' direction='in'/></method>"
    "</interface>"
    "</node>";

static void fake_ancs_om_call(GDBusConnection *connection, const char *sender, const char *object_path,
                              const char *interface_name, const char *method_name, GVariant *parameters,
                              GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection;
    (void)sender;
    (void)object_path;
    (void)parameters;
    FakeAncs *fake = user_data;
    if (!g_str_equal(interface_name, "org.freedesktop.DBus.ObjectManager") ||
        !g_str_equal(method_name, "GetManagedObjects")) {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.NotSupported",
                                                   "Unsupported test method");
        return;
    }
    static const char *const paths[] = {
        ANCS_CLIENT_NS_PATH, ANCS_CLIENT_CP_PATH, ANCS_CLIENT_DS_PATH
    };
    static const char *const uuids[] = {
        ANCS_CLIENT_NS_UUID, ANCS_CLIENT_CP_UUID, ANCS_CLIENT_DS_UUID
    };
    GVariantBuilder objects;
    g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    for (gsize index = 0; index < G_N_ELEMENTS(paths); index++) {
        GVariantBuilder properties;
        g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&properties, "{sv}", "UUID", g_variant_new_string(uuids[index]));
        GVariantBuilder interfaces;
        g_variant_builder_init(&interfaces, G_VARIANT_TYPE("a{sa{sv}}"));
        g_variant_builder_add(&interfaces, "{s@a{sv}}", "org.bluez.GattCharacteristic1",
                              g_variant_builder_end(&properties));
        g_variant_builder_add(&objects, "{o@a{sa{sv}}}", paths[index],
                              g_variant_builder_end(&interfaces));
    }
    (void)fake;
    g_dbus_method_invocation_return_value(invocation,
        g_variant_new("(@a{oa{sa{sv}}})", g_variant_builder_end(&objects)));
}

static void fake_ancs_characteristic_call(GDBusConnection *connection, const char *sender,
                                          const char *object_path, const char *interface_name,
                                          const char *method_name, GVariant *parameters,
                                          GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection;
    (void)sender;
    (void)object_path;
    (void)interface_name;
    FakeAncsCharacteristic *characteristic = user_data;
    FakeAncs *fake = characteristic->fake;
    if (g_str_equal(method_name, "StartNotify")) {
        g_mutex_lock(&fake->lock);
        fake->notify_started[characteristic->role]++;
        g_mutex_unlock(&fake->lock);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    if (g_str_equal(method_name, "StopNotify")) {
        g_mutex_lock(&fake->lock);
        fake->notify_stopped[characteristic->role]++;
        g_mutex_unlock(&fake->lock);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    if (g_str_equal(method_name, "WriteValue")) {
        GVariant *value = g_variant_get_child_value(parameters, 0);
        gsize length = 0;
        const guint8 *bytes = g_variant_get_fixed_array(value, &length, sizeof(guint8));
        if (characteristic->role == ANCS_ROLE_CP) {
            g_mutex_lock(&fake->lock);
            if (fake->cp_requests < (gint)G_N_ELEMENTS(fake->requests)) {
                FakeAncsRequest *request = &fake->requests[fake->cp_requests];
                request->length = MIN(length, sizeof request->bytes);
                memcpy(request->bytes, bytes, request->length);
                fake->cp_requests++;
            }
            g_mutex_unlock(&fake->lock);
        }
        g_variant_unref(value);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.NotSupported",
                                               "Unsupported test method");
}

static const GDBusInterfaceVTable fake_ancs_om_vtable = { .method_call = fake_ancs_om_call };
static const GDBusInterfaceVTable fake_ancs_characteristic_vtable = {
    .method_call = fake_ancs_characteristic_call
};

static gpointer fake_ancs_thread(gpointer data) {
    FakeAncs *fake = data;
    g_main_context_push_thread_default(fake->server_context);
    GError *error = NULL;
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(ancs_client_bluez_xml, &error);
    guint om_registration = 0;
    guint characteristic_registrations[3] = {0, 0, 0};
    static const char *const paths[] = {
        ANCS_CLIENT_NS_PATH, ANCS_CLIENT_CP_PATH, ANCS_CLIENT_DS_PATH
    };
    static const FakeAncsRole roles[] = { ANCS_ROLE_NS, ANCS_ROLE_CP, ANCS_ROLE_DS };
    if (node != NULL && error == NULL) {
        om_registration = g_dbus_connection_register_object(fake->server_connection, "/",
            g_dbus_node_info_lookup_interface(node, "org.freedesktop.DBus.ObjectManager"),
            &fake_ancs_om_vtable, fake, NULL, &error);
        for (gsize index = 0; index < G_N_ELEMENTS(paths) && error == NULL; index++) {
            fake->characteristics[index].fake = fake;
            fake->characteristics[index].role = roles[index];
            characteristic_registrations[index] = g_dbus_connection_register_object(
                fake->server_connection, paths[index],
                g_dbus_node_info_lookup_interface(node, "org.bluez.GattCharacteristic1"),
                &fake_ancs_characteristic_vtable, &fake->characteristics[index], NULL, &error);
        }
    }
    g_mutex_lock(&fake->lock);
    fake->ready = TRUE;
    fake->setup_error = error;
    g_cond_signal(&fake->ready_cond);
    g_mutex_unlock(&fake->lock);
    if (error == NULL) g_main_loop_run(fake->server_loop);
    for (gsize index = 0; index < G_N_ELEMENTS(characteristic_registrations); index++) {
        if (characteristic_registrations[index] != 0)
            g_dbus_connection_unregister_object(fake->server_connection,
                                                characteristic_registrations[index]);
    }
    if (om_registration != 0)
        g_dbus_connection_unregister_object(fake->server_connection, om_registration);
    g_clear_pointer(&node, g_dbus_node_info_unref);
    g_main_context_pop_thread_default(fake->server_context);
    return NULL;
}

static void fake_ancs_start(FakeAncs *fake) {
    memset(fake, 0, sizeof *fake);
    g_mutex_init(&fake->lock);
    g_cond_init(&fake->ready_cond);
    fake->test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(fake->test_bus);
    GError *error = NULL;
    GDBusConnectionFlags flags = G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION;
    const char *address = g_test_dbus_get_bus_address(fake->test_bus);
    fake->server_connection = g_dbus_connection_new_for_address_sync(address, flags, NULL, NULL, &error);
    g_assert_no_error(error);
    fake->client_connection = g_dbus_connection_new_for_address_sync(address, flags, NULL, NULL, &error);
    g_assert_no_error(error);
    GVariant *name_reply = g_dbus_connection_call_sync(fake->server_connection, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", "org.bluez", 0U), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    g_assert_no_error(error);
    g_variant_unref(name_reply);
    fake->server_context = g_main_context_new();
    fake->server_loop = g_main_loop_new(fake->server_context, FALSE);
    fake->thread = g_thread_new("fake-ancs-bluez", fake_ancs_thread, fake);
    g_mutex_lock(&fake->lock);
    while (!fake->ready) g_cond_wait(&fake->ready_cond, &fake->lock);
    GError *setup_error = fake->setup_error;
    fake->setup_error = NULL;
    g_mutex_unlock(&fake->lock);
    g_assert_no_error(setup_error);
}

static void fake_ancs_stop(FakeAncs *fake) {
    g_main_loop_quit(fake->server_loop);
    g_thread_join(fake->thread);
    g_main_loop_unref(fake->server_loop);
    g_main_context_unref(fake->server_context);
    g_object_unref(fake->client_connection);
    g_object_unref(fake->server_connection);
    g_test_dbus_down(fake->test_bus);
    g_object_unref(fake->test_bus);
    g_mutex_clear(&fake->lock);
    g_cond_clear(&fake->ready_cond);
}

static void fake_ancs_emit_value(FakeAncs *fake, const char *path, const guint8 *bytes,
                                 gsize length) {
    GVariantBuilder changed;
    g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&changed, "{sv}", "Value",
        g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes, length, sizeof(guint8)));
    GVariantBuilder invalidated;
    g_variant_builder_init(&invalidated, G_VARIANT_TYPE("as"));
    GError *error = NULL;
    gboolean emitted = g_dbus_connection_emit_signal(fake->server_connection, NULL, path,
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "org.bluez.GattCharacteristic1", &changed, &invalidated), &error);
    g_assert_no_error(error);
    g_assert_true(emitted);
}

static void fake_ancs_emit_device_change(FakeAncs *fake, gboolean connected,
                                         gboolean resolved) {
    GVariantBuilder changed;
    g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&changed, "{sv}", "Connected", g_variant_new_boolean(connected));
    g_variant_builder_add(&changed, "{sv}", "ServicesResolved", g_variant_new_boolean(resolved));
    GVariantBuilder invalidated;
    g_variant_builder_init(&invalidated, G_VARIANT_TYPE("as"));
    GError *error = NULL;
    gboolean emitted = g_dbus_connection_emit_signal(fake->server_connection, NULL,
        ANCS_CLIENT_DEVICE, "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "org.bluez.Device1", &changed, &invalidated), &error);
    g_assert_no_error(error);
    g_assert_true(emitted);
}

static gint fake_ancs_cp_request_count(FakeAncs *fake) {
    g_mutex_lock(&fake->lock);
    gint count = fake->cp_requests;
    g_mutex_unlock(&fake->lock);
    return count;
}

static gsize fake_ancs_copy_request(FakeAncs *fake, gint index, guint8 *out, gsize capacity) {
    g_mutex_lock(&fake->lock);
    gsize length = 0;
    if (index >= 0 && index < fake->cp_requests) {
        const FakeAncsRequest *request = &fake->requests[index];
        length = MIN(request->length, capacity);
        memcpy(out, request->bytes, length);
    }
    g_mutex_unlock(&fake->lock);
    return length;
}

static void pump_main_context(guint milliseconds) {
    gint64 deadline = g_get_monotonic_time() + (gint64)milliseconds * G_TIME_SPAN_MILLISECOND;
    do {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000);
    } while (g_get_monotonic_time() < deadline);
}

static gboolean wait_for_ancs_cp_requests(FakeAncs *fake, gint count) {
    gint64 deadline = g_get_monotonic_time() + 11 * G_TIME_SPAN_SECOND;
    for (;;) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        if (fake_ancs_cp_request_count(fake) >= count) return TRUE;
        if (g_get_monotonic_time() >= deadline) return FALSE;
        g_usleep(1000);
    }
}

static gboolean wait_for_ancs_authorized(EvAncsClient *client) {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    for (;;) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        if (ev_ancs_client_is_authorized(client)) return TRUE;
        if (g_get_monotonic_time() >= deadline) return FALSE;
        g_usleep(1000);
    }
}

static gboolean wait_for_ancs_events(AncsEventCapture *capture, gint count) {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    for (;;) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        if (capture->count >= count) return TRUE;
        if (g_get_monotonic_time() >= deadline) return FALSE;
        g_usleep(1000);
    }
}

static void capture_ancs_event(const EvPhoneNotification *notification, gpointer user_data) {
    AncsEventCapture *capture = user_data;
    capture->count++;
    capture->source = notification->source;
    capture->event = notification->event;
    capture->event_flags = notification->event_flags;
    capture->uid = notification->uid;
    g_strlcpy(capture->device_id, notification->device_id != NULL ? notification->device_id : "",
              sizeof capture->device_id);
    g_strlcpy(capture->remote_id, notification->remote_id != NULL ? notification->remote_id : "",
              sizeof capture->remote_id);
    g_strlcpy(capture->app_identifier,
              notification->app_identifier != NULL ? notification->app_identifier : "",
              sizeof capture->app_identifier);
    g_strlcpy(capture->app_name, notification->app_name != NULL ? notification->app_name : "",
              sizeof capture->app_name);
    g_strlcpy(capture->title, notification->title != NULL ? notification->title : "",
              sizeof capture->title);
    g_strlcpy(capture->subtitle, notification->subtitle != NULL ? notification->subtitle : "",
              sizeof capture->subtitle);
    g_strlcpy(capture->body, notification->body != NULL ? notification->body : "",
              sizeof capture->body);
    g_strlcpy(capture->date, notification->date != NULL ? notification->date : "",
              sizeof capture->date);
    g_strlcpy(capture->positive,
              notification->positive_action_label != NULL ? notification->positive_action_label : "",
              sizeof capture->positive);
    g_strlcpy(capture->negative,
              notification->negative_action_label != NULL ? notification->negative_action_label : "",
              sizeof capture->negative);
}

static void append_ancs_bytes(GByteArray *bytes, const guint8 *data, gsize length) {
    g_byte_array_append(bytes, data, (guint)length);
}

static void append_ancs_attribute(GByteArray *bytes, guint8 id, const char *value) {
    gsize length = strlen(value);
    guint8 header[3] = { id, (guint8)(length & 0xffU), (guint8)((length >> 8U) & 0xffU) };
    append_ancs_bytes(bytes, header, sizeof header);
    append_ancs_bytes(bytes, (const guint8 *)value, length);
}

static void test_ancs_client_link_liveness(void) {
    FakeAncs fake;
    fake_ancs_start(&fake);
    EvAncsClient *client = ev_ancs_client_new(fake.client_connection, ANCS_CLIENT_DEVICE,
                                              capture_ancs_event, NULL, NULL);
    g_assert_nonnull(client);
    GError *error = NULL;
    g_assert_true(ev_ancs_client_start(client, &error));
    g_assert_no_error(error);
    g_assert_true(ev_ancs_client_is_live(client));

    /* Losing ServicesResolved clears cached Notifying flags; re-resolving the
     * stale GATT tree without subscribing again must not look like a live link. */
    fake_ancs_emit_device_change(&fake, TRUE, FALSE);
    pump_main_context(100);
    g_assert_false(ev_ancs_client_is_live(client));
    fake_ancs_emit_device_change(&fake, TRUE, TRUE);
    pump_main_context(100);
    g_assert_false(ev_ancs_client_is_live(client));

    ev_ancs_client_free(client);
    fake_ancs_stop(&fake);
}

static void test_ancs_client_notification_and_actions(void) {
    FakeAncs fake;
    fake_ancs_start(&fake);
    AncsEventCapture capture = {0};
    EvAncsClient *client = ev_ancs_client_new(fake.client_connection, ANCS_CLIENT_DEVICE,
                                              capture_ancs_event, &capture, NULL);
    g_assert_nonnull(client);
    GError *error = NULL;
    g_assert_true(ev_ancs_client_start(client, &error));
    g_assert_no_error(error);
    g_assert_true(ev_ancs_client_supports_attributes(client));

    g_assert_true(wait_for_ancs_cp_requests(&fake, 1));
    guint8 received[128];
    gsize received_length = fake_ancs_copy_request(&fake, 0, received, sizeof received);
    const guint8 probe_expected[] = {
        0x01, 'c', 'o', 'm', '.', 'a', 'p', 'p', 'l', 'e', '.', 'M', 'o', 'b', 'i', 'l', 'e',
        'S', 'M', 'S', 0x00, 0x00
    };
    g_assert_cmpuint(received_length, ==, sizeof probe_expected);
    g_assert_cmpmem(received, received_length, probe_expected, sizeof probe_expected);

    GByteArray *probe_response = g_byte_array_new();
    const guint8 probe_command = 1;
    const guint8 probe_attr = 0;
    const guint8 probe_length[] = { 0x03, 0x00 };
    append_ancs_bytes(probe_response, &probe_command, 1);
    const char probe_app[] = "com.apple.MobileSMS";
    append_ancs_bytes(probe_response, (const guint8 *)probe_app, sizeof probe_app);
    append_ancs_bytes(probe_response, &probe_attr, 1);
    append_ancs_bytes(probe_response, probe_length, sizeof probe_length);
    append_ancs_bytes(probe_response, (const guint8 *)"SMS", 3);
    fake_ancs_emit_value(&fake, ANCS_CLIENT_DS_PATH, probe_response->data, probe_response->len);
    g_byte_array_unref(probe_response);
    g_assert_true(wait_for_ancs_authorized(client));

    const guint32 uid = 0xA1B2C3D4U;
    const guint8 added[] = {
        0, 0x18, 0, 0,
        (guint8)(uid & 0xffU), (guint8)((uid >> 8U) & 0xffU),
        (guint8)((uid >> 16U) & 0xffU), (guint8)((uid >> 24U) & 0xffU)
    };
    fake_ancs_emit_value(&fake, ANCS_CLIENT_NS_PATH, added, sizeof added);
    g_assert_true(wait_for_ancs_cp_requests(&fake, 2));
    received_length = fake_ancs_copy_request(&fake, 1, received, sizeof received);
    guint8 attributes_request[EV_ANCS_ATTRIBUTES_REQUEST_SIZE];
    ev_ancs_build_attributes_request(uid, attributes_request);
    g_assert_cmpuint(received_length, ==, sizeof attributes_request);
    g_assert_cmpmem(received, received_length, attributes_request, sizeof attributes_request);

    GByteArray *response = g_byte_array_new();
    const guint8 response_header[] = {
        0, (guint8)(uid & 0xffU), (guint8)((uid >> 8U) & 0xffU),
        (guint8)((uid >> 16U) & 0xffU), (guint8)((uid >> 24U) & 0xffU)
    };
    append_ancs_bytes(response, response_header, sizeof response_header);
    append_ancs_attribute(response, 0, "com.apple.MobileSMS");
    append_ancs_attribute(response, 1, "Alice");
    append_ancs_attribute(response, 2, "Messages");
    append_ancs_attribute(response, 3, "Hello from phone");
    guint split = response->len;
    append_ancs_attribute(response, 5, "2026-12-21T19:30:00Z");
    append_ancs_attribute(response, 6, "Reply");
    append_ancs_attribute(response, 7, "Dismiss");
    split += 4;
    g_assert_cmpuint(split, <, response->len);

    fake_ancs_emit_value(&fake, ANCS_CLIENT_DS_PATH, response->data, split);
    pump_main_context(50);
    g_assert_cmpint(capture.count, ==, 0);
    fake_ancs_emit_value(&fake, ANCS_CLIENT_DS_PATH, response->data + split,
                         response->len - split);
    g_assert_true(wait_for_ancs_events(&capture, 1));

    g_assert_cmpint(capture.count, ==, 1);
    g_assert_cmpint(capture.source, ==, EV_NOTIFICATION_SOURCE_IOS_ANCS);
    g_assert_cmpint(capture.event, ==, EV_NOTIFICATION_ADDED);
    g_assert_cmpuint(capture.event_flags, ==, 0x18U);
    g_assert_cmpuint(capture.uid, ==, uid);
    g_assert_cmpstr(capture.device_id, ==, ANCS_CLIENT_DEVICE);
    g_assert_cmpstr(capture.remote_id, ==, "2712847316");
    g_assert_cmpstr(capture.app_identifier, ==, "com.apple.MobileSMS");
    g_assert_cmpstr(capture.app_name, ==, "Messages");
    g_assert_cmpstr(capture.title, ==, "Alice");
    g_assert_cmpstr(capture.subtitle, ==, "Messages");
    g_assert_cmpstr(capture.body, ==, "Hello from phone");
    g_assert_cmpstr(capture.date, ==, "2026-12-21T19:30:00Z");
    g_assert_cmpstr(capture.positive, ==, "Reply");
    g_assert_cmpstr(capture.negative, ==, "Dismiss");

    error = NULL;
    g_assert_true(ev_ancs_client_perform_action(client, uid,
                                                EV_NOTIFICATION_ACTION_POSITIVE, &error));
    g_assert_no_error(error);
    received_length = fake_ancs_copy_request(&fake, 2, received, sizeof received);
    const guint8 positive_action[] = {
        2, (guint8)(uid & 0xffU), (guint8)((uid >> 8U) & 0xffU),
        (guint8)((uid >> 16U) & 0xffU), (guint8)((uid >> 24U) & 0xffU), 0
    };
    g_assert_cmpuint(received_length, ==, sizeof positive_action);
    g_assert_cmpmem(received, received_length, positive_action, sizeof positive_action);

    g_assert_true(ev_ancs_client_perform_action(client, uid,
                                                EV_NOTIFICATION_ACTION_NEGATIVE, &error));
    g_assert_no_error(error);
    received_length = fake_ancs_copy_request(&fake, 3, received, sizeof received);
    guint8 negative_action[sizeof positive_action];
    memcpy(negative_action, positive_action, sizeof positive_action);
    negative_action[5] = 1;
    g_assert_cmpuint(received_length, ==, sizeof negative_action);
    g_assert_cmpmem(received, received_length, negative_action, sizeof negative_action);

    const guint8 removed[] = {
        2, 0, 0, 0,
        (guint8)(uid & 0xffU), (guint8)((uid >> 8U) & 0xffU),
        (guint8)((uid >> 16U) & 0xffU), (guint8)((uid >> 24U) & 0xffU)
    };
    fake_ancs_emit_value(&fake, ANCS_CLIENT_NS_PATH, removed, sizeof removed);
    g_assert_true(wait_for_ancs_events(&capture, 2));
    g_assert_cmpint(capture.count, ==, 2);
    g_assert_cmpint(capture.event, ==, EV_NOTIFICATION_REMOVED);
    g_assert_cmpuint(capture.uid, ==, uid);

    for (int late = 0; late <= 1; late++) {
        const guint8 old[] = {0, 4, 0, 0, 41, 0, 0, 0};
        const guint8 live[] = {0, 0, 0, 0, 42, 0, 0, 0};
        int base = capture.count;
        fake_ancs_emit_value(&fake, ANCS_CLIENT_NS_PATH, old, sizeof old);
        g_assert_true(wait_for_ancs_cp_requests(&fake, 5 + late * 2));
        fake_ancs_emit_value(&fake, ANCS_CLIENT_NS_PATH, live, sizeof live);
        if (late) g_assert_true(wait_for_ancs_cp_requests(&fake, 8));
        response->data[1] = 41;
        memset(response->data + 2, 0, 3);
        guint first = late ? response->len - 2 : response->len;
        fake_ancs_emit_value(&fake, ANCS_CLIENT_DS_PATH, response->data, first);
        if (late) fake_ancs_emit_value(&fake, ANCS_CLIENT_DS_PATH, response->data + first, 2);
        g_assert_true(wait_for_ancs_events(&capture, base + 1));
        g_assert_cmpuint(capture.uid, ==, 41);
        if (!late) g_assert_cmpstr(capture.title, ==, "Alice");
        g_assert_true(wait_for_ancs_cp_requests(&fake, 6 + late * 2));
        g_assert_cmpuint(fake_ancs_copy_request(&fake, 5 + late * 2, received, sizeof received), >=, 5);
        g_assert_cmpuint(received[1], ==, 42);
        response->data[1] = 42;
        fake_ancs_emit_value(&fake, ANCS_CLIENT_DS_PATH, response->data, response->len);
        g_assert_true(wait_for_ancs_events(&capture, base + 2));
        g_assert_cmpuint(capture.uid, ==, 42);
        g_assert_cmpstr(capture.body, ==, "Hello from phone");
    }
    /* A removal must survive a full queue, even for the active UID. */
    guint8 burst[258][8] = {0};
    for (guint i = 0; i < 257; i++) {
        burst[i][1] = 4;
        burst[i][4] = (guint8)i;
        burst[i][5] = (guint8)(i >> 8);
    }
    burst[257][0] = 2;
    int previous = capture.count;
    fake_ancs_emit_value(&fake, ANCS_CLIENT_NS_PATH, &burst[0][0], sizeof burst);
    g_assert_true(wait_for_ancs_events(&capture, previous + 1));
    g_assert_cmpint(capture.event, ==, EV_NOTIFICATION_REMOVED);
    g_assert_cmpuint(capture.uid, ==, 0);
    g_assert_true(wait_for_ancs_cp_requests(&fake, 9));
    pump_main_context(50);
    g_byte_array_unref(response);
    ev_ancs_client_free(client);
    g_mutex_lock(&fake.lock);
    g_assert_cmpint(fake.notify_started[ANCS_ROLE_NS], ==, 1);
    g_assert_cmpint(fake.notify_started[ANCS_ROLE_CP], ==, 0);
    g_assert_cmpint(fake.notify_started[ANCS_ROLE_DS], ==, 1);
    g_assert_cmpint(fake.notify_stopped[ANCS_ROLE_NS], ==, 1);
    g_assert_cmpint(fake.notify_stopped[ANCS_ROLE_DS], ==, 1);
    g_mutex_unlock(&fake.lock);
    fake_ancs_stop(&fake);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/notifications/solicitation-start-stop", test_advertisement_start_and_stop);
    g_test_add_func("/evlink/notifications/solicitation-already-exists",
                    test_advertisement_adopts_already_exists);
    g_test_add_func("/evlink/notifications/solicitation-timed-out-release",
                    test_advertisement_releases_timed_out_registration);
    g_test_add_func("/evlink/notifications/solicitation-compact-fallback", test_advertisement_falls_back_to_compact);
    g_test_add_func("/evlink/notifications/solicitation-validation", test_advertisement_validation);
    g_test_add_func("/evlink/notifications/ancs-probe-parser", test_probe_response_parser);
    g_test_add_func("/evlink/notifications/ancs-request-actions", test_ancs_request_and_actions);
    g_test_add_func("/evlink/notifications/ancs-client-link-liveness",
                    test_ancs_client_link_liveness);
    g_test_add_func("/evlink/notifications/ancs-client-notification-actions",
                    test_ancs_client_notification_and_actions);
    return g_test_run();
}
