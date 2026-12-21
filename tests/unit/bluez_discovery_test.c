#include "evlink/bluez.h"

#include <string.h>

#define ADAPTER_PATH "/org/bluez/hci0"

typedef struct {
    GDBusConnection *bus;
    const char *reply_error;
    const char *reply_message;
    gint done;
    gboolean result;
    GError *error;
    char *method_called;
} DiscoveryFixture;

typedef struct {
    DiscoveryFixture *fixture;
    gboolean enabled;
} DiscoveryCall;

static const char adapter_xml[] =
    "<node><interface name='org.bluez.Adapter1'>"
    "<method name='StartDiscovery'/><method name='StopDiscovery'/>"
    "</interface></node>";

static void fake_method_call(GDBusConnection *connection, const char *sender,
                             const char *object_path, const char *interface_name,
                             const char *method_name, GVariant *parameters,
                             GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)parameters;
    DiscoveryFixture *fixture = user_data;
    g_free(fixture->method_called);
    fixture->method_called = g_strdup(method_name);
    if (fixture->reply_error != NULL) {
        g_dbus_method_invocation_return_dbus_error(invocation, fixture->reply_error,
                                                   fixture->reply_message != NULL ? fixture->reply_message : "failed");
        return;
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static const GDBusInterfaceVTable adapter_vtable = {.method_call = fake_method_call};

static gpointer discovery_thread(gpointer data) {
    DiscoveryCall *call = data;
    EvBluez bluez = {.system_bus = g_object_ref(call->fixture->bus)};
    call->fixture->result = ev_bluez_set_discovery(&bluez, ADAPTER_PATH, call->enabled,
                                                   &call->fixture->error);
    g_object_unref(bluez.system_bus);
    g_atomic_int_set(&call->fixture->done, 1);
    return NULL;
}

static void run_discovery_test(gboolean enabled, const char *reply_error, const char *reply_message,
                               gboolean expected_result, const char *expected_method) {
    GTestDBus *test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    GError *error = NULL;
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(test_bus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_assert_no_error(error);
    GVariant *name_reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", "org.bluez", 0U),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    g_assert_no_error(error);
    g_variant_unref(name_reply);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(adapter_xml, &error);
    g_assert_no_error(error);
    DiscoveryFixture fixture = {.bus = bus, .reply_error = reply_error, .reply_message = reply_message};
    guint registration = g_dbus_connection_register_object(bus, ADAPTER_PATH,
        node->interfaces[0], &adapter_vtable, &fixture, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(registration, >, 0U);

    DiscoveryCall call = {.fixture = &fixture, .enabled = enabled};
    GThread *thread = g_thread_new("discovery-test", discovery_thread, &call);
    while (!g_atomic_int_get(&fixture.done)) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000U);
    }
    g_thread_join(thread);
    g_assert_cmpint(fixture.result, ==, expected_result);
    if (expected_result) {
        g_assert_null(fixture.error);
    } else {
        g_assert_nonnull(fixture.error);
        g_assert_nonnull(strstr(fixture.error->message, "org.bluez.Error"));
        g_clear_error(&fixture.error);
    }
    g_assert_cmpstr(fixture.method_called, ==, expected_method);
    g_free(fixture.method_called);

    g_dbus_connection_unregister_object(bus, registration);
    g_dbus_node_info_unref(node);
    g_object_unref(bus);
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);
}

static void test_start_and_stop_success(void) {
    run_discovery_test(TRUE, NULL, NULL, TRUE, "StartDiscovery");
    run_discovery_test(FALSE, NULL, NULL, TRUE, "StopDiscovery");
}

static void test_tolerates_stale_discovery_state(void) {
    run_discovery_test(FALSE, "org.bluez.Error.Failed", "No discovery started", TRUE, "StopDiscovery");
    run_discovery_test(TRUE, "org.bluez.Error.InProgress", "Operation already in progress", TRUE,
                       "StartDiscovery");
}

static void test_preserves_real_errors(void) {
    run_discovery_test(FALSE, "org.bluez.Error.Failed", "Permission denied", FALSE, "StopDiscovery");
    run_discovery_test(TRUE, "org.bluez.Error.NotReady", "Resource Not Ready", FALSE, "StartDiscovery");
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/bluez/discovery-success", test_start_and_stop_success);
    g_test_add_func("/evlink/bluez/discovery-idempotent", test_tolerates_stale_discovery_state);
    g_test_add_func("/evlink/bluez/discovery-errors", test_preserves_real_errors);
    return g_test_run();
}
