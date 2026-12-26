#include "evlink/calls.h"

#include <glib.h>
#include <string.h>

typedef struct {
    gchar *type;
    gchar *serial;
    gboolean voice_calls;
    gboolean powered;
    gboolean online;
    gboolean deny_power;
    const char *power_error;
    gboolean call_present;
    gchar *call_number;
    gchar *call_name;
    gchar *call_state;
    gchar *last_call_method;
    const gchar *modem_path;
    GDBusConnection *connection;
    GString *set_order;
    GMutex lock;
} FakeOfono;

static const gchar fake_call_path[] = "/org/ofono/modem0/voicecall01";

typedef struct {
    FakeOfono fake;
    GMainContext *context;
    GMainLoop *loop;
    GMutex lock;
    GCond ready_cond;
    gboolean ready;
    GError *start_error;
} FakeOfonoService;

typedef struct {
    gboolean activation_error_seen;
    gchar *message;
    guint added;
    guint updated;
    guint removed;
    gchar *last_call_state;
    gchar *last_call_number;
} CallEventCapture;

typedef struct {
    gboolean called;
    gboolean success;
    gchar *message;
} OperationCapture;

static void test_phone_number_validation(void) {
    g_assert_true(ev_call_number_is_valid("+15551234567"));
    g_assert_true(ev_call_number_is_valid("*123#"));
    g_assert_true(ev_call_number_is_valid("1"));
    g_assert_false(ev_call_number_is_valid(NULL));
    g_assert_false(ev_call_number_is_valid(""));
    g_assert_false(ev_call_number_is_valid("+"));
    g_assert_false(ev_call_number_is_valid("+ 15551234567"));
    g_assert_false(ev_call_number_is_valid("123-4567"));
    g_assert_false(ev_call_number_is_valid("١٢٣"));
    gchar maximum[82];
    memset(maximum, '1', 81);
    maximum[81] = '\0';
    g_assert_false(ev_call_number_is_valid(maximum));
}

static void test_operations_without_backend(void) {
    EvCallManager *manager = ev_call_manager_new(NULL, NULL, NULL);
    GError *error = NULL;
    g_assert_false(ev_call_manager_dial_async(manager, "+15551234567", NULL, NULL, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
    g_clear_error(&error);
    g_assert_false(ev_call_manager_answer_async(manager, "/org/ofono/modem0/voicecall01", NULL,
                                                NULL, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
    g_clear_error(&error);
    g_assert_false(ev_call_manager_hangup_async(manager, "/org/ofono/modem0/voicecall01", NULL,
                                                NULL, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
    g_clear_error(&error);
    g_object_unref(manager);
}

static void test_invalid_device_path(void) {
    EvCallManager *manager = ev_call_manager_new(NULL, NULL, NULL);
    GError *error = NULL;
    g_assert_false(ev_call_manager_select_device(manager, "/org/bluez/hci0/not_a_device", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_object_unref(manager);
}

static void capture_call_event(EvCallManager *manager, EvCallEvent event, const EvCall *call,
                               const gchar *message, gpointer user_data) {
    (void)manager;
    CallEventCapture *capture = user_data;
    if (event == EV_CALL_EVENT_CONNECTING || event == EV_CALL_EVENT_UNAVAILABLE) {
        g_free(capture->message);
        capture->message = g_strdup(message);
    }
    if (event == EV_CALL_EVENT_ADDED) capture->added++;
    if (event == EV_CALL_EVENT_UPDATED) capture->updated++;
    if (event == EV_CALL_EVENT_REMOVED) capture->removed++;
    if (call != NULL && (event == EV_CALL_EVENT_ADDED || event == EV_CALL_EVENT_UPDATED)) {
        g_free(capture->last_call_state);
        capture->last_call_state = g_strdup(call->state);
        g_free(capture->last_call_number);
        capture->last_call_number = g_strdup(call->number);
    }
    if (event == EV_CALL_EVENT_UNAVAILABLE && message != NULL &&
        (strstr(message, "system D-Bus policy") || strstr(message, "activation failed")))
        capture->activation_error_seen = TRUE;
}

static void fake_ofono_method_call(GDBusConnection *connection, const gchar *sender,
                                   const gchar *object_path, const gchar *interface_name,
                                   const gchar *method_name, GVariant *parameters,
                                   GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection;
    (void)sender;
    (void)object_path;
    (void)parameters;
    FakeOfono *fake = user_data;
    if (g_str_equal(interface_name, "org.ofono.Manager") && g_str_equal(method_name, "GetModems")) {
        g_mutex_lock(&fake->lock);
        gchar *type = g_strdup(fake->type);
        gchar *serial = g_strdup(fake->serial);
        gboolean voice_calls = fake->voice_calls;
        gboolean powered = fake->powered;
        gboolean online = fake->online;
        g_mutex_unlock(&fake->lock);
        GVariantBuilder modems;
        GVariantBuilder properties;
        g_variant_builder_init(&modems, G_VARIANT_TYPE("a(oa{sv})"));
        g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&properties, "{sv}", "Type", g_variant_new_string(type));
        if (serial != NULL)
            g_variant_builder_add(&properties, "{sv}", "Serial", g_variant_new_string(serial));
        g_variant_builder_add(&properties, "{sv}", "Powered", g_variant_new_boolean(powered));
        g_variant_builder_add(&properties, "{sv}", "Online", g_variant_new_boolean(online));
        GVariantBuilder interfaces;
        g_variant_builder_init(&interfaces, G_VARIANT_TYPE("as"));
        if (voice_calls)
            g_variant_builder_add(&interfaces, "s", "org.ofono.VoiceCallManager");
        g_variant_builder_add(&properties, "{sv}", "Interfaces", g_variant_builder_end(&interfaces));
        g_variant_builder_add(&modems, "(o@a{sv})", fake->modem_path, g_variant_builder_end(&properties));
        g_free(type);
        g_free(serial);
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(@a(oa{sv}))", g_variant_builder_end(&modems)));
        return;
    }
    if (g_str_equal(interface_name, "org.ofono.Modem") && g_str_equal(method_name, "SetProperty")) {
        const gchar *property = NULL;
        GVariant *boxed = NULL;
        g_variant_get(parameters, "(&s@v)", &property, &boxed);
        GVariant *value = g_variant_get_variant(boxed);
        g_variant_unref(boxed);
        if (!g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
            g_variant_unref(value);
            g_dbus_method_invocation_return_dbus_error(invocation, "org.ofono.Error.InvalidArguments",
                                                       "fake modem properties must be boolean");
            return;
        }
        gboolean requested = g_variant_get_boolean(value);
        g_variant_unref(value);
        gboolean interfaces_changed = FALSE;
        g_mutex_lock(&fake->lock);
        if (g_str_equal(property, "Powered")) {
            if (requested && fake->power_error) {
                const char *name = fake->power_error;
                fake->power_error = NULL;
                g_mutex_unlock(&fake->lock);
                g_dbus_method_invocation_return_dbus_error(invocation, name, "activation failed");
                return;
            }
            if (requested && fake->deny_power) {
                g_mutex_unlock(&fake->lock);
                g_dbus_method_invocation_return_dbus_error(invocation, "org.ofono.Error.AccessDenied",
                                                           "fake policy denied modem activation");
                return;
            }
            fake->powered = requested;
            g_string_append_c(fake->set_order, 'P');
            if (requested && !fake->voice_calls) {
                fake->voice_calls = TRUE;
                interfaces_changed = TRUE;
            }
        } else if (g_str_equal(property, "Online")) {
            if (!fake->powered) {
                g_mutex_unlock(&fake->lock);
                g_dbus_method_invocation_return_dbus_error(invocation, "org.ofono.Error.NotAvailable",
                                                           "Powered must be true before Online");
                return;
            }
            fake->online = requested;
            g_string_append_c(fake->set_order, 'O');
        } else {
            g_mutex_unlock(&fake->lock);
            g_dbus_method_invocation_return_dbus_error(invocation, "org.ofono.Error.InvalidArguments",
                                                       "unsupported modem property");
            return;
        }
        g_mutex_unlock(&fake->lock);
        g_dbus_connection_emit_signal(fake->connection, NULL, fake->modem_path, "org.ofono.Modem",
            "PropertyChanged", g_variant_new("(sv)", property, g_variant_new_boolean(requested)), NULL);
        if (interfaces_changed) {
            const gchar *interfaces[] = { "org.ofono.VoiceCallManager", NULL };
            g_dbus_connection_emit_signal(fake->connection, NULL, fake->modem_path, "org.ofono.Modem",
                "PropertyChanged", g_variant_new("(sv)", "Interfaces", g_variant_new_strv(interfaces, -1)), NULL);
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(interface_name, "org.ofono.VoiceCallManager") && g_str_equal(method_name, "GetCalls")) {
        GVariantBuilder calls;
        g_variant_builder_init(&calls, G_VARIANT_TYPE("a(oa{sv})"));
        g_mutex_lock(&fake->lock);
        gboolean present = fake->call_present;
        gchar *number = g_strdup(fake->call_number);
        gchar *name = g_strdup(fake->call_name);
        gchar *state = g_strdup(fake->call_state);
        g_mutex_unlock(&fake->lock);
        if (present) {
            GVariantBuilder properties;
            g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&properties, "{sv}", "LineIdentification", g_variant_new_string(number));
            g_variant_builder_add(&properties, "{sv}", "Name", g_variant_new_string(name));
            g_variant_builder_add(&properties, "{sv}", "State", g_variant_new_string(state));
            g_variant_builder_add(&calls, "(o@a{sv})", fake_call_path,
                                  g_variant_builder_end(&properties));
        }
        g_free(number);
        g_free(name);
        g_free(state);
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(@a(oa{sv}))", g_variant_builder_end(&calls)));
        return;
    }
    if (g_str_equal(interface_name, "org.ofono.VoiceCall") &&
        (g_str_equal(method_name, "Answer") || g_str_equal(method_name, "Hangup"))) {
        g_mutex_lock(&fake->lock);
        if (!fake->call_present) {
            g_mutex_unlock(&fake->lock);
            g_dbus_method_invocation_return_dbus_error(invocation, "org.ofono.Error.NotAvailable",
                                                       "The voice call is no longer active");
            return;
        }
        g_free(fake->last_call_method);
        fake->last_call_method = g_strdup(method_name);
        if (g_str_equal(method_name, "Answer")) {
            g_free(fake->call_state);
            fake->call_state = g_strdup("active");
            g_mutex_unlock(&fake->lock);
            g_dbus_connection_emit_signal(fake->connection, NULL, fake_call_path, "org.ofono.VoiceCall",
                "PropertyChanged", g_variant_new("(sv)", "State", g_variant_new_string("active")), NULL);
        } else {
            fake->call_present = FALSE;
            g_mutex_unlock(&fake->lock);
            g_dbus_connection_emit_signal(fake->connection, NULL, fake->modem_path,
                "org.ofono.VoiceCallManager", "CallRemoved", g_variant_new("(o)", fake_call_path), NULL);
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    g_dbus_method_invocation_return_dbus_error(invocation, "org.ofono.Error.NotImplemented",
                                               "Unsupported fake oFono method");
}

static const GDBusInterfaceVTable fake_ofono_vtable = {
    .method_call = fake_ofono_method_call,
    .get_property = NULL,
    .set_property = NULL
};

static GDBusConnection *open_test_bus_connection(const gchar *address, GError **error) {
    return g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, error);
}

static gboolean wait_for_calls_available(EvCallManager *manager) {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!ev_call_manager_is_available(manager) && g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(1000);
    }
    return ev_call_manager_is_available(manager);
}

static gboolean wait_for_activation_error(CallEventCapture *capture) {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!capture->activation_error_seen && g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(1000);
    }
    return capture->activation_error_seen;
}

static gboolean wait_for_call_state(EvCallManager *manager, const gchar *expected) {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    for (;;) {
        GPtrArray *calls = ev_call_manager_list(manager);
        gboolean matches = calls->len == 1u &&
            g_strcmp0(((EvCall *)g_ptr_array_index(calls, 0))->state, expected) == 0;
        g_ptr_array_unref(calls);
        if (matches) return TRUE;
        if (g_get_monotonic_time() >= deadline) return FALSE;
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(1000);
    }
}

static void capture_operation(EvCallManager *manager, const gchar *created_call_path,
                              const GError *error, gpointer user_data) {
    (void)manager;
    (void)created_call_path;
    OperationCapture *capture = user_data;
    capture->called = TRUE;
    capture->success = error == NULL;
    g_free(capture->message);
    capture->message = error != NULL ? g_strdup(error->message) : NULL;
}

static gboolean wait_for_operation(OperationCapture *capture) {
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!capture->called && g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(1000);
    }
    return capture->called;
}

static gpointer run_fake_ofono_service(gpointer user_data) {
    FakeOfonoService *fake_service = user_data;
    g_main_context_push_thread_default(fake_service->context);
    GError *error = NULL;
    const gchar *address = g_getenv("DBUS_SYSTEM_BUS_ADDRESS");
    GDBusConnection *connection = open_test_bus_connection(address, &error);
    if (connection != NULL) {
        fake_service->fake.connection = connection;
        GVariant *name_reply = g_dbus_connection_call_sync(connection, "org.freedesktop.DBus",
            "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", "org.ofono", 0U), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
        if (name_reply != NULL) g_variant_unref(name_reply);
    }
    static const gchar xml[] =
        "<node>"
        "<interface name='org.ofono.Manager'>"
        "<method name='GetModems'><arg name='modems' type='a(oa{sv})' direction='out'/></method>"
        "</interface>"
        "<interface name='org.ofono.VoiceCallManager'>"
        "<method name='GetCalls'><arg name='calls' type='a(oa{sv})' direction='out'/></method>"
        "</interface>"
        "<interface name='org.ofono.VoiceCall'>"
        "<method name='Answer'></method>"
        "<method name='Hangup'></method>"
        "</interface>"
        "<interface name='org.ofono.Modem'>"
        "<method name='SetProperty'><arg name='property' type='s' direction='in'/>"
        "<arg name='value' type='v' direction='in'/></method>"
        "</interface>"
        "</node>";
    GDBusNodeInfo *node = NULL;
    guint manager_registration = 0;
    guint modem_registration = 0;
    guint modem_interface_registration = 0;
    guint call_registration = 0;
    if (error == NULL) {
        node = g_dbus_node_info_new_for_xml(xml, &error);
        if (node != NULL) {
            manager_registration = g_dbus_connection_register_object(connection, "/",
                g_dbus_node_info_lookup_interface(node, "org.ofono.Manager"), &fake_ofono_vtable,
                &fake_service->fake, NULL, &error);
            if (error == NULL)
                modem_registration = g_dbus_connection_register_object(connection,
                    fake_service->fake.modem_path,
                    g_dbus_node_info_lookup_interface(node, "org.ofono.VoiceCallManager"),
                    &fake_ofono_vtable, &fake_service->fake, NULL, &error);
            if (error == NULL && modem_registration != 0)
                modem_interface_registration = g_dbus_connection_register_object(connection,
                    fake_service->fake.modem_path,
                    g_dbus_node_info_lookup_interface(node, "org.ofono.Modem"),
                    &fake_ofono_vtable, &fake_service->fake, NULL, &error);
            if (error == NULL && modem_interface_registration != 0)
                call_registration = g_dbus_connection_register_object(connection, fake_call_path,
                    g_dbus_node_info_lookup_interface(node, "org.ofono.VoiceCall"),
                    &fake_ofono_vtable, &fake_service->fake, NULL, &error);
        }
    }
    g_mutex_lock(&fake_service->lock);
    fake_service->ready = TRUE;
    fake_service->start_error = error;
    g_cond_signal(&fake_service->ready_cond);
    g_mutex_unlock(&fake_service->lock);
    if (error == NULL) g_main_loop_run(fake_service->loop);
    if (connection != NULL) {
        if (call_registration != 0)
            g_dbus_connection_unregister_object(connection, call_registration);
        if (modem_interface_registration != 0)
            g_dbus_connection_unregister_object(connection, modem_interface_registration);
        if (modem_registration != 0) g_dbus_connection_unregister_object(connection, modem_registration);
        if (manager_registration != 0) g_dbus_connection_unregister_object(connection, manager_registration);
        g_dbus_connection_close_sync(connection, NULL, NULL);
        g_object_unref(connection);
    }
    if (node != NULL) g_dbus_node_info_unref(node);
    g_main_context_pop_thread_default(fake_service->context);
    return NULL;
}

static void test_selects_only_matching_hfp_modem(void) {
    static const gchar device_path[] = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF";
    static const gchar modem_path[] = "/hfp/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF";
    const gchar *address = g_getenv("DBUS_SESSION_BUS_ADDRESS");
    if (g_strcmp0(g_getenv("EVLINK_TEST_BUS"), "1") != 0 || address == NULL || *address == '\0') {
        g_test_skip("requires execution inside dbus-run-session");
        return;
    }
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", address, TRUE);

    FakeOfonoService fake_service = { 0 };
    fake_service.fake.type = g_strdup("hardware");
    fake_service.fake.serial = g_strdup("AA:BB:CC:DD:EE:FF");
    fake_service.fake.voice_calls = FALSE;
    fake_service.fake.call_present = TRUE;
    fake_service.fake.call_number = g_strdup("+15551234567");
    fake_service.fake.call_name = g_strdup("Alice");
    fake_service.fake.call_state = g_strdup("incoming");
    fake_service.fake.set_order = g_string_new(NULL);
    fake_service.fake.modem_path = modem_path;
    g_mutex_init(&fake_service.fake.lock);
    fake_service.context = g_main_context_new();
    fake_service.loop = g_main_loop_new(fake_service.context, FALSE);
    g_mutex_init(&fake_service.lock);
    g_cond_init(&fake_service.ready_cond);
    GThread *service_thread = g_thread_new("fake-ofono", run_fake_ofono_service, &fake_service);
    g_mutex_lock(&fake_service.lock);
    while (!fake_service.ready) g_cond_wait(&fake_service.ready_cond, &fake_service.lock);
    g_mutex_unlock(&fake_service.lock);
    g_assert_no_error(fake_service.start_error);

    GError *error = NULL;
    CallEventCapture capture = { 0 };
    EvCallManager *manager = ev_call_manager_new(capture_call_event, &capture, NULL);
    g_assert_true(ev_call_manager_open(manager, &error));
    g_assert_no_error(error);
    g_assert_false(ev_call_manager_select_device(manager, device_path, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_clear_error(&error);
    g_assert_false(ev_call_manager_is_available(manager));

    g_mutex_lock(&fake_service.fake.lock);
    g_free(fake_service.fake.type);
    g_free(fake_service.fake.serial);
    fake_service.fake.type = g_strdup("hfp");
    fake_service.fake.serial = g_strdup("00:00:00:00:00:00");
    fake_service.fake.modem_path = "/hfp/org/bluez/hci0/dev_00_00_00_00_00_00";
    g_mutex_unlock(&fake_service.fake.lock);
    g_assert_false(ev_call_manager_select_device(manager, device_path, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_clear_error(&error);

    g_mutex_lock(&fake_service.fake.lock);
    fake_service.fake.modem_path = modem_path;
    g_free(fake_service.fake.serial);
    fake_service.fake.serial = g_strdup("aa:bb:cc:dd:ee:ff");
    g_mutex_unlock(&fake_service.fake.lock);
    g_assert_true(ev_call_manager_select_device(manager, device_path, &error));
    g_assert_no_error(error);
    g_assert_false(ev_call_manager_is_available(manager));
    g_assert_true(wait_for_calls_available(manager));
    g_assert_true(ev_call_manager_is_available(manager));
    g_assert_cmpstr(ev_call_manager_get_modem_path(manager), ==, modem_path);
    g_mutex_lock(&fake_service.fake.lock);
    g_assert_cmpstr(fake_service.fake.set_order->str, ==, "PO");
    g_assert_true(fake_service.fake.powered);
    g_assert_true(fake_service.fake.online);
    g_mutex_unlock(&fake_service.fake.lock);

    GPtrArray *calls = ev_call_manager_list(manager);
    g_assert_cmpuint(calls->len, ==, 1u);
    EvCall *incoming_call = g_ptr_array_index(calls, 0);
    g_assert_cmpstr(incoming_call->path, ==, fake_call_path);
    g_assert_cmpstr(incoming_call->number, ==, "+15551234567");
    g_assert_cmpstr(incoming_call->name, ==, "Alice");
    g_assert_cmpstr(incoming_call->state, ==, "incoming");
    g_ptr_array_unref(calls);
    g_assert_cmpuint(capture.added, >=, 1u);
    g_assert_cmpstr(capture.last_call_state, ==, "incoming");

    OperationCapture operation = { 0 };
    g_assert_false(ev_call_manager_answer_async(manager, "/org/ofono/modem0/voicecall99", NULL,
                                                capture_operation, &operation, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_clear_error(&error);
    g_assert_false(operation.called);

    g_assert_true(ev_call_manager_answer_async(manager, fake_call_path, NULL,
                                               capture_operation, &operation, &error));
    g_assert_no_error(error);
    g_assert_true(wait_for_operation(&operation));
    g_assert_true(operation.success);
    g_assert_null(operation.message);
    g_assert_true(wait_for_call_state(manager, "active"));
    g_assert_cmpstr(capture.last_call_state, ==, "active");
    calls = ev_call_manager_list(manager);
    g_assert_cmpuint(calls->len, ==, 1u);
    g_assert_cmpstr(((EvCall *)g_ptr_array_index(calls, 0))->state, ==, "active");
    g_ptr_array_unref(calls);
    g_mutex_lock(&fake_service.fake.lock);
    g_assert_cmpstr(fake_service.fake.last_call_method, ==, "Answer");
    g_mutex_unlock(&fake_service.fake.lock);

    operation.called = FALSE;
    operation.success = FALSE;
    g_clear_pointer(&operation.message, g_free);
    g_assert_true(ev_call_manager_hangup_async(manager, fake_call_path, NULL,
                                               capture_operation, &operation, &error));
    g_assert_no_error(error);
    g_assert_true(wait_for_operation(&operation));
    g_assert_true(operation.success);
    gint64 hangup_deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    for (;;) {
        calls = ev_call_manager_list(manager);
        guint remaining = calls->len;
        g_ptr_array_unref(calls);
        if (remaining == 0u) break;
        g_assert_cmpint(g_get_monotonic_time(), <, hangup_deadline);
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(1000);
    }
    g_assert_cmpuint(capture.removed, >=, 1u);
    g_mutex_lock(&fake_service.fake.lock);
    g_assert_cmpstr(fake_service.fake.last_call_method, ==, "Hangup");
    g_assert_false(fake_service.fake.call_present);
    g_mutex_unlock(&fake_service.fake.lock);
    g_free(operation.message);

    g_assert_true(ev_call_manager_select_device(manager, NULL, &error));
    g_assert_no_error(error);
    g_assert_false(ev_call_manager_is_available(manager));

    /* oFono's BlueZ HFP modem has no Serial property; its object path is
     * "hfp" + the BlueZ device path. */
    g_mutex_lock(&fake_service.fake.lock);
    g_clear_pointer(&fake_service.fake.serial, g_free);
    fake_service.fake.powered = FALSE;
    fake_service.fake.online = FALSE;
    fake_service.fake.voice_calls = FALSE;
    fake_service.fake.power_error = "org.ofono.Error.InProgress";
    g_string_truncate(fake_service.fake.set_order, 0);
    g_mutex_unlock(&fake_service.fake.lock);
    g_assert_true(ev_call_manager_select_device(manager, device_path, &error));
    g_assert_no_error(error);
    g_assert_true(wait_for_calls_available(manager));
    g_assert_cmpstr(ev_call_manager_get_modem_path(manager), ==, modem_path);
    g_mutex_lock(&fake_service.fake.lock);
    g_assert_cmpstr(fake_service.fake.set_order->str, ==, "PO");
    g_mutex_unlock(&fake_service.fake.lock);
    g_assert_true(ev_call_manager_select_device(manager, NULL, &error));
    g_assert_no_error(error);
    g_assert_false(ev_call_manager_is_available(manager));

    g_mutex_lock(&fake_service.fake.lock);
    fake_service.fake.powered = FALSE;
    fake_service.fake.online = FALSE;
    fake_service.fake.voice_calls = FALSE;
    fake_service.fake.power_error = "org.ofono.Error.NotSupported";
    g_mutex_unlock(&fake_service.fake.lock);
    capture.activation_error_seen = FALSE;
    g_assert_true(ev_call_manager_select_device(manager, device_path, &error));
    g_assert_true(wait_for_activation_error(&capture));
    g_assert_nonnull(strstr(capture.message, "activation failed"));
    g_assert_false(ev_call_manager_is_available(manager));
    g_assert_true(ev_call_manager_select_device(manager, NULL, &error));
    capture.activation_error_seen = FALSE;
    g_mutex_lock(&fake_service.fake.lock);
    fake_service.fake.deny_power = TRUE;
    g_mutex_unlock(&fake_service.fake.lock);
    g_assert_true(ev_call_manager_select_device(manager, device_path, &error));
    g_assert_no_error(error);
    g_assert_false(ev_call_manager_is_available(manager));
    g_assert_true(wait_for_activation_error(&capture));
    g_assert_nonnull(strstr(capture.message, "system D-Bus policy"));
    g_assert_false(ev_call_manager_is_available(manager));
    g_assert_true(ev_call_manager_select_device(manager, NULL, &error));
    g_assert_no_error(error);
    g_object_unref(manager);
    g_free(capture.message);
    g_free(capture.last_call_state);
    g_free(capture.last_call_number);
    g_main_loop_quit(fake_service.loop);
    g_thread_join(service_thread);
    g_clear_error(&fake_service.start_error);
    g_free(fake_service.fake.type);
    g_free(fake_service.fake.serial);
    g_free(fake_service.fake.call_number);
    g_free(fake_service.fake.call_name);
    g_free(fake_service.fake.call_state);
    g_free(fake_service.fake.last_call_method);
    g_string_free(fake_service.fake.set_order, TRUE);
    g_mutex_clear(&fake_service.fake.lock);
    g_mutex_clear(&fake_service.lock);
    g_cond_clear(&fake_service.ready_cond);
    g_main_loop_unref(fake_service.loop);
    g_main_context_unref(fake_service.context);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/calls/number-validation", test_phone_number_validation);
    g_test_add_func("/evlink/calls/unavailable-backend", test_operations_without_backend);
    g_test_add_func("/evlink/calls/invalid-device-path", test_invalid_device_path);
    g_test_add_func("/evlink/calls/select-matching-hfp", test_selects_only_matching_hfp_modem);
    return g_test_run();
}
