#include "evlink/bluez.h"

#include <glib.h>
#include <string.h>

#define DEVICE_PATH "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF"

typedef struct {
    GDBusConnection *bus;
    char *agent_path;
    GString *trace;
    gboolean connect_fails;
    gboolean paired;
    gboolean confirmation_accepted;
    gint confirmation_count;
} FakeBluez;

typedef struct {
    FakeBluez *fake;
    GDBusMethodInvocation *connect_invocation;
} ConnectConfirmation;

typedef struct {
    FakeBluez *fake;
    const char *platform;
    gboolean result;
    GError *error;
    gint done;
} PairThread;

static const char manager_xml[] =
    "<node><interface name='org.bluez.AgentManager1'>"
    "<method name='RegisterAgent'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='RequestDefaultAgent'><arg type='o' direction='in'/></method>"
    "<method name='UnregisterAgent'><arg type='o' direction='in'/></method>"
    "</interface></node>";

static const char device_xml[] =
    "<node><interface name='org.bluez.Device1'>"
    "<method name='Connect'/><method name='Pair'/>"
    "<property name='Paired' type='b' access='read'/><property name='Trusted' type='b' access='readwrite'/>"
    "<property name='Address' type='s' access='read'/><property name='Adapter' type='o' access='read'/>"
    "<property name='Alias' type='s' access='read'/>"
    "</interface></node>";

static void trace(FakeBluez *fake, const char *event) {
    if (fake->trace->len != 0U) g_string_append_c(fake->trace, ',');
    g_string_append(fake->trace, event);
}

static void confirmation_finished(GObject *source, GAsyncResult *result, gpointer user_data) {
    (void)source;
    ConnectConfirmation *request = user_data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(request->fake->bus, result, &error);
    if (reply != NULL) {
        request->fake->paired = TRUE;
        g_variant_unref(reply);
        g_dbus_method_invocation_return_value(request->connect_invocation, NULL);
    } else {
        g_dbus_method_invocation_return_gerror(request->connect_invocation, error);
        g_clear_error(&error);
    }
    g_object_unref(request->connect_invocation);
    g_free(request);
}

static void fake_method_call(GDBusConnection *connection, const char *sender,
                             const char *object_path, const char *interface_name,
                             const char *method_name, GVariant *parameters,
                             GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path;
    FakeBluez *fake = user_data;
    if (g_str_equal(interface_name, "org.bluez.AgentManager1")) {
        const char *agent_path = NULL;
        if (g_str_equal(method_name, "RegisterAgent")) {
            const char *capability = NULL;
            g_variant_get(parameters, "(&o&s)", &agent_path, &capability);
            g_assert_cmpstr(capability, ==, "DisplayYesNo");
            g_free(fake->agent_path);
            fake->agent_path = g_strdup(agent_path);
            trace(fake, "register");
        } else {
            g_variant_get(parameters, "(&o)", &agent_path);
            if (g_str_equal(method_name, "RequestDefaultAgent")) trace(fake, "default");
            else trace(fake, "unregister");
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "Pair")) {
        trace(fake, "pair");
        fake->paired = TRUE;
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    g_assert_true(g_str_equal(method_name, "Connect"));
    trace(fake, "connect");
    if (fake->connect_fails) {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.Failed", "test pre-auth failure");
        return;
    }
    g_assert_nonnull(fake->agent_path);
    ConnectConfirmation *request = g_new0(ConnectConfirmation, 1);
    request->fake = fake;
    request->connect_invocation = g_object_ref(invocation);
    g_dbus_connection_call(fake->bus, "org.bluez", fake->agent_path, "org.bluez.Agent1",
        "RequestConfirmation", g_variant_new("(ou)", DEVICE_PATH, 123456U), G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, confirmation_finished, request);
}

static GVariant *fake_get_property(GDBusConnection *connection, const char *sender,
                                   const char *object_path, const char *interface_name,
                                   const char *property_name, GError **error, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)error;
    FakeBluez *fake = user_data;
    if (g_str_equal(property_name, "Paired")) return g_variant_new_boolean(fake->paired);
    if (g_str_equal(property_name, "Trusted")) return g_variant_new_boolean(TRUE);
    if (g_str_equal(property_name, "Address")) return g_variant_new_string("AA:BB:CC:DD:EE:FF");
    if (g_str_equal(property_name, "Adapter")) return g_variant_new_object_path("/org/bluez/hci0");
    if (g_str_equal(property_name, "Alias")) return g_variant_new_string("Test iPhone");
    return NULL;
}

static gboolean fake_set_property(GDBusConnection *connection, const char *sender,
                                  const char *object_path, const char *interface_name,
                                  const char *property_name, GVariant *value,
                                  GError **error, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)error; (void)user_data;
    return g_str_equal(property_name, "Trusted") && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN);
}

static const GDBusInterfaceVTable manager_vtable = {.method_call = fake_method_call};
static const GDBusInterfaceVTable device_vtable = {
    .method_call = fake_method_call,
    .get_property = fake_get_property,
    .set_property = fake_set_property
};

static gboolean confirm_passkey(const char *device_path, guint32 passkey, gpointer user_data, GError **error) {
    (void)error;
    FakeBluez *fake = user_data;
    g_assert_cmpstr(device_path, ==, DEVICE_PATH);
    g_assert_cmpuint(passkey, ==, 123456U);
    g_atomic_int_inc(&fake->confirmation_count);
    return fake->confirmation_accepted;
}

static gpointer pair_thread(gpointer user_data) {
    PairThread *thread = user_data;
    EvBluez bluez = {0};
    bluez.system_bus = g_object_ref(thread->fake->bus);
    g_mutex_init(&bluez.pairing_lock);
    bluez.pairing_lock_initialized = TRUE;
    char *name = NULL;
    g_assert_cmpstr(ev_bluez_detect_platform(&bluez, DEVICE_PATH), ==, "iphone");
    thread->result = ev_bluez_pair_with_confirmation(&bluez, DEVICE_PATH, thread->platform,
        &name, confirm_passkey, thread->fake, &thread->error);
    g_free(name);
    ev_bluez_close(&bluez);
    g_atomic_int_set(&thread->done, 1);
    return NULL;
}

static void run_pair_test(gboolean connect_fails, gboolean accepted, const char *platform,
                          const char *expected_trace, guint expected_confirmations) {
    GTestDBus *test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    GError *error = NULL;
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(test_bus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(bus);
    GVariant *name_reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", "org.bluez", 0U),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(name_reply);
    g_variant_unref(name_reply);
    GDBusNodeInfo *manager_node = g_dbus_node_info_new_for_xml(manager_xml, &error);
    GDBusNodeInfo *device_node = g_dbus_node_info_new_for_xml(device_xml, &error);
    g_assert_no_error(error);
    FakeBluez fake = {.bus = bus, .trace = g_string_new(NULL), .connect_fails = connect_fails,
                      .confirmation_accepted = accepted};
    guint manager_registration = g_dbus_connection_register_object(bus, "/org/bluez",
        manager_node->interfaces[0], &manager_vtable, &fake, NULL, &error);
    guint device_registration = g_dbus_connection_register_object(bus, DEVICE_PATH,
        device_node->interfaces[0], &device_vtable, &fake, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(manager_registration, >, 0U);
    g_assert_cmpuint(device_registration, >, 0U);
    PairThread pair = {.fake = &fake, .platform = platform};
    GThread *thread = g_thread_new("pair-test", pair_thread, &pair);
    while (!g_atomic_int_get(&pair.done)) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000U);
    }
    g_thread_join(thread);
    g_assert_cmpint(pair.result, ==, !(!accepted && g_str_equal(platform, "iphone") && !connect_fails));
    g_assert_cmpstr(fake.trace->str, ==, expected_trace);
    g_assert_cmpint(fake.confirmation_count, ==, (gint)expected_confirmations);
    if (pair.error != NULL) g_error_free(pair.error);
    g_free(fake.agent_path);
    g_string_free(fake.trace, TRUE);
    g_dbus_connection_unregister_object(bus, manager_registration);
    g_dbus_connection_unregister_object(bus, device_registration);
    g_dbus_node_info_unref(manager_node);
    g_dbus_node_info_unref(device_node);
    g_object_unref(bus);
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);
}

static void test_iphone_connect_first_confirms_passkey(void) {
    run_pair_test(FALSE, TRUE, "iphone", "register,default,connect,unregister", 1U);
}

static void test_iphone_reject_does_not_fallback_to_pair(void) {
    run_pair_test(FALSE, FALSE, "iphone", "register,default,connect,unregister", 1U);
}

static void test_iphone_uses_pair_only_as_fallback(void) {
    run_pair_test(TRUE, TRUE, "iphone", "register,default,connect,pair,unregister", 0U);
}

static void test_android_keeps_direct_pair_flow(void) {
    run_pair_test(TRUE, TRUE, "android", "pair", 0U);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/bluez/iphone-connect-first", test_iphone_connect_first_confirms_passkey);
    g_test_add_func("/evlink/bluez/iphone-reject-no-fallback", test_iphone_reject_does_not_fallback_to_pair);
    g_test_add_func("/evlink/bluez/iphone-pair-fallback", test_iphone_uses_pair_only_as_fallback);
    g_test_add_func("/evlink/bluez/android-direct-pair", test_android_keeps_direct_pair_flow);
    return g_test_run();
}
