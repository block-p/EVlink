#include "evlink/bluez.h"

#include <string.h>

#define ADAPTER_PATH "/org/bluez/hci0"
#define PHONE_PATH ADAPTER_PATH "/dev_11_22_33_44_55_66"
#define LEVEL_PATH PHONE_PATH "/service01/char02"

typedef struct {
    GMainContext *context;
    GMainLoop *loop;
    GMutex lock;
    GCond cond;
    gboolean ready;
    GError *error;
    gchar *alias;
    guint set_calls;
    gint battery_level;
    gint disconnected;
    gchar *last_interface;
    gchar *last_property;
} IdentityFixture;

static const char object_manager_xml[] =
    "<node><interface name='org.freedesktop.DBus.ObjectManager'>"
    "<method name='GetManagedObjects'>"
    "<arg name='objects' type='a{oa{sa{sv}}}' direction='out'/>"
    "</method></interface></node>";

static const char properties_xml[] =
    "<node><interface name='org.freedesktop.DBus.Properties'>"
    "<method name='Set'>"
    "<arg name='interface_name' type='s' direction='in'/>"
    "<arg name='property_name' type='s' direction='in'/>"
    "<arg name='value' type='v' direction='in'/>"
    "</method></interface></node>";

static void fake_object_manager_call(GDBusConnection *connection, const char *sender,
                                     const char *object_path, const char *interface_name,
                                     const char *method_name, GVariant *parameters,
                                     GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name;
    (void)parameters; (void)method_name;
    IdentityFixture *fixture = user_data;
    g_mutex_lock(&fixture->lock);
    gchar *alias = g_strdup(fixture->alias);
    g_mutex_unlock(&fixture->lock);
    GVariantBuilder properties;
    g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&properties, "{sv}", "Alias", g_variant_new_string(alias));
    g_variant_builder_add(&properties, "{sv}", "Name", g_variant_new_string("testuser"));
    g_variant_builder_add(&properties, "{sv}", "Class", g_variant_new_uint32(0x005c010c));
    GVariantBuilder interfaces;
    g_variant_builder_init(&interfaces, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_add(&interfaces, "{s@a{sv}}", "org.bluez.Adapter1",
                          g_variant_builder_end(&properties));
    GVariantBuilder objects;
    g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    g_variant_builder_add(&objects, "{o@a{sa{sv}}}", ADAPTER_PATH,
                          g_variant_builder_end(&interfaces));
    g_variant_builder_add(&objects, "{o@a{sa{sv}}}", PHONE_PATH,
        g_variant_new_parsed("{'org.bluez.Device1': {'Address': <'11:22:33:44:55:66'>, "
                             "'Adapter': <%o>, 'Connected': <%b>}, "
                             "'org.bluez.Battery1': {'Percentage': <byte 44>}}",
                             ADAPTER_PATH, !g_atomic_int_get(&fixture->disconnected)));
    g_variant_builder_add(&objects, "{o@a{sa{sv}}}", LEVEL_PATH,
        g_variant_new_parsed("{'org.bluez.GattCharacteristic1': {"
            "'UUID': <'00002a19-0000-1000-8000-00805f9b34fb'>, 'Value': <[byte 51]>}}"));
    g_free(alias);
    g_dbus_method_invocation_return_value(invocation,
        g_variant_new("(@a{oa{sa{sv}}})", g_variant_builder_end(&objects)));
}

static void fake_properties_call(GDBusConnection *connection, const char *sender,
                                 const char *object_path, const char *interface_name,
                                 const char *method_name, GVariant *parameters,
                                 GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)method_name;
    IdentityFixture *fixture = user_data;
    const char *target_interface = NULL;
    const char *property = NULL;
    GVariant *boxed = NULL;
    g_variant_get(parameters, "(&s&s@v)", &target_interface, &property, &boxed);
    GVariant *value = g_variant_get_variant(boxed);
    g_variant_unref(boxed);
    if (!g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
        g_variant_unref(value);
        g_dbus_method_invocation_return_dbus_error(invocation,
            "org.freedesktop.DBus.Error.InvalidArgs", "expected a string");
        return;
    }
    gchar *new_value = g_variant_dup_string(value, NULL);
    g_variant_unref(value);
    g_mutex_lock(&fixture->lock);
    fixture->set_calls++;
    g_free(fixture->last_interface);
    fixture->last_interface = g_strdup(target_interface);
    g_free(fixture->last_property);
    fixture->last_property = g_strdup(property);
    if (!g_str_equal(target_interface, "org.bluez.Adapter1") || !g_str_equal(property, "Alias")) {
        g_mutex_unlock(&fixture->lock);
        g_free(new_value);
        g_dbus_method_invocation_return_dbus_error(invocation,
            "org.freedesktop.DBus.Error.PropertyReadOnly", "unexpected property");
        return;
    }
    g_free(fixture->alias);
    fixture->alias = new_value;
    g_mutex_unlock(&fixture->lock);
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static void fake_battery_call(GDBusConnection *bus, const char *sender, const char *path,
                              const char *iface, const char *method, GVariant *params,
                              GDBusMethodInvocation *invocation, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)params;
    IdentityFixture *fixture = data;
    g_assert_cmpstr(method, ==, "ReadValue");
    guint8 level = (guint8)g_atomic_int_get(&fixture->battery_level);
    g_dbus_method_invocation_return_value(invocation, g_variant_new_parsed("([%y],)", level));
}

static const GDBusInterfaceVTable battery_vtable = {.method_call = fake_battery_call};

static void fake_device_call(GDBusConnection *bus, const char *sender, const char *path,
                             const char *iface, const char *method, GVariant *params,
                             GDBusMethodInvocation *invocation, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)params; (void)data;
    g_assert_true(g_str_equal(method, "Connect") || g_str_equal(method, "Disconnect"));
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static const GDBusInterfaceVTable device_vtable = {.method_call = fake_device_call};

static const GDBusInterfaceVTable object_manager_vtable = {
    .method_call = fake_object_manager_call
};

static const GDBusInterfaceVTable properties_vtable = {
    .method_call = fake_properties_call
};

static gpointer identity_service_thread(gpointer data) {
    IdentityFixture *fixture = data;
    g_main_context_push_thread_default(fixture->context);
    GError *error = NULL;
    const char *address = g_getenv("DBUS_SYSTEM_BUS_ADDRESS");
    GDBusConnection *connection = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    GVariant *name_reply = NULL;
    if (connection != NULL) {
        name_reply = g_dbus_connection_call_sync(connection, "org.freedesktop.DBus",
            "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", "org.bluez", 0U), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    }
    if (name_reply != NULL) g_variant_unref(name_reply);
    GDBusNodeInfo *om_node = NULL;
    GDBusNodeInfo *props_node = NULL;
    guint om_registration = 0;
    guint props_registration = 0;
    guint level_registration = 0;
    guint device_registration = 0;
    g_autoptr(GDBusNodeInfo) level_node = g_dbus_node_info_new_for_xml(
        "<node><interface name='org.bluez.GattCharacteristic1'><method name='ReadValue'>"
        "<arg type='a{sv}' direction='in'/><arg type='ay' direction='out'/>"
        "</method></interface></node>", NULL);
    g_autoptr(GDBusNodeInfo) device_node = g_dbus_node_info_new_for_xml(
        "<node><interface name='org.bluez.Device1'>"
        "<method name='Connect'/><method name='Disconnect'/>"
        "</interface></node>", NULL);
    if (error == NULL) {
        om_node = g_dbus_node_info_new_for_xml(object_manager_xml, &error);
        props_node = g_dbus_node_info_new_for_xml(properties_xml, &error);
    }
    if (error == NULL) {
        om_registration = g_dbus_connection_register_object(connection, "/",
            g_dbus_node_info_lookup_interface(om_node, "org.freedesktop.DBus.ObjectManager"),
            &object_manager_vtable, fixture, NULL, &error);
    }
    if (error == NULL) {
        props_registration = g_dbus_connection_register_object(connection, ADAPTER_PATH,
            g_dbus_node_info_lookup_interface(props_node, "org.freedesktop.DBus.Properties"),
            &properties_vtable, fixture, NULL, &error);
    }
    if (error == NULL)
        level_registration = g_dbus_connection_register_object(connection, LEVEL_PATH,
            level_node->interfaces[0], &battery_vtable, fixture, NULL, &error);
    if (error == NULL)
        device_registration = g_dbus_connection_register_object(connection, PHONE_PATH,
            device_node->interfaces[0], &device_vtable, fixture, NULL, &error);
    g_mutex_lock(&fixture->lock);
    fixture->ready = TRUE;
    fixture->error = error;
    g_cond_signal(&fixture->cond);
    g_mutex_unlock(&fixture->lock);
    if (error == NULL) g_main_loop_run(fixture->loop);
    if (connection != NULL) {
        if (device_registration) g_dbus_connection_unregister_object(connection, device_registration);
        if (level_registration) g_dbus_connection_unregister_object(connection, level_registration);
        if (props_registration != 0)
            g_dbus_connection_unregister_object(connection, props_registration);
        if (om_registration != 0)
            g_dbus_connection_unregister_object(connection, om_registration);
        g_dbus_connection_close_sync(connection, NULL, NULL);
        g_object_unref(connection);
    }
    if (props_node != NULL) g_dbus_node_info_unref(props_node);
    if (om_node != NULL) g_dbus_node_info_unref(om_node);
    g_main_context_pop_thread_default(fixture->context);
    return NULL;
}

static void test_macbook_identity(void) {
    GTestDBus *test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    GError *error = NULL;
    GDBusConnection *client = g_dbus_connection_new_for_address_sync(
        g_test_dbus_get_bus_address(test_bus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_assert_no_error(error);
    gchar *old_system_bus = g_strdup(g_getenv("DBUS_SYSTEM_BUS_ADDRESS"));
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", g_test_dbus_get_bus_address(test_bus), TRUE);

    IdentityFixture fixture = { .alias = g_strdup("testuser") };
    fixture.context = g_main_context_new();
    fixture.loop = g_main_loop_new(fixture.context, FALSE);
    g_mutex_init(&fixture.lock);
    g_cond_init(&fixture.cond);
    GThread *thread = g_thread_new("fake-bluez-identity", identity_service_thread, &fixture);
    g_mutex_lock(&fixture.lock);
    while (!fixture.ready) g_cond_wait(&fixture.cond, &fixture.lock);
    g_mutex_unlock(&fixture.lock);
    g_assert_no_error(fixture.error);

    EvBluez bluez = { .system_bus = client };
    GVariant *identities = ev_bluez_list_adapter_identities(&bluez, &error);
    g_assert_no_error(error);
    g_assert_nonnull(identities);
    g_assert_cmpuint(g_variant_n_children(identities), ==, 1u);
    const char *path = NULL;
    const char *alias = NULL;
    const char *name = NULL;
    guint32 device_class = 0;
    GVariantIter iterator;
    g_variant_iter_init(&iterator, identities);
    g_assert_true(g_variant_iter_next(&iterator, "(&o&s&su)", &path, &alias, &name, &device_class));
    g_assert_cmpstr(path, ==, ADAPTER_PATH);
    g_assert_cmpstr(alias, ==, "testuser");
    g_assert_cmpstr(name, ==, "testuser");
    g_assert_cmpuint(device_class, ==, 0x005c010cU);
    g_variant_unref(identities);

    g_assert_true(ev_bluez_prepare_macbook_identity(&bluez, &error));
    g_assert_no_error(error);
    g_mutex_lock(&fixture.lock);
    g_assert_cmpuint(fixture.set_calls, ==, 1u);
    g_assert_cmpstr(fixture.last_interface, ==, "org.bluez.Adapter1");
    g_assert_cmpstr(fixture.last_property, ==, "Alias");
    g_assert_cmpstr(fixture.alias, ==, "MacBook Pro");
    g_mutex_unlock(&fixture.lock);

    g_assert_true(ev_bluez_prepare_macbook_identity(&bluez, &error));
    g_assert_no_error(error);
    g_mutex_lock(&fixture.lock);
    g_assert_cmpuint(fixture.set_calls, ==, 1u);
    g_mutex_unlock(&fixture.lock);

    identities = ev_bluez_list_adapter_identities(&bluez, &error);
    g_assert_no_error(error);
    g_assert_nonnull(identities);
    g_assert_cmpuint(g_variant_n_children(identities), ==, 1u);
    g_variant_iter_init(&iterator, identities);
    g_assert_true(g_variant_iter_next(&iterator, "(&o&s&su)", &path, &alias, &name, &device_class));
    g_assert_cmpstr(alias, ==, "MacBook Pro");
    g_assert_cmpuint(device_class, ==, 0x005c010cU);
    g_variant_unref(identities);

    /* The cached GATT value stays at 51 throughout these reads. */
    const int reported[] = {63, 62, 0, 101};
    const int expected[] = {63, 62, 0, 44};
    gboolean connected = FALSE;
    int battery = -1;
    for (guint i = 0; i < G_N_ELEMENTS(reported); i++) {
        g_atomic_int_set(&fixture.battery_level, reported[i]);
        g_assert_true(ev_bluez_get_device_status(&bluez, PHONE_PATH, &connected, &battery, &error));
        g_assert_no_error(error);
        g_assert_true(connected);
        g_assert_cmpint(battery, ==, expected[i]);
    }
    g_atomic_int_set(&fixture.battery_level, 63);
    g_autofree char *resolved = ev_bluez_resolve_device_path(&bluez, "/org/bluez/hci1/dev_11_22_33_44_55_66");
    g_assert_cmpstr(resolved, ==, PHONE_PATH);
    g_assert_true(ev_bluez_get_device_status(&bluez, "/org/bluez/hci1/dev_11_22_33_44_55_66",
                                             &connected, &battery, &error));
    g_assert_no_error(error);
    g_assert_true(connected);
    g_assert_cmpint(battery, ==, 63);
    g_assert_true(ev_bluez_set_connected(&bluez, "/org/bluez/hci1/dev_11_22_33_44_55_66", TRUE, &error));
    g_assert_no_error(error);
    g_assert_true(ev_bluez_set_connected(&bluez, "/org/bluez/hci1/dev_11_22_33_44_55_66", FALSE, &error));
    g_assert_no_error(error);

    g_atomic_int_set(&fixture.disconnected, TRUE);
    g_assert_true(ev_bluez_get_device_status(&bluez, PHONE_PATH, &connected, &battery, &error));
    g_assert_false(connected);
    g_assert_cmpint(battery, ==, -1);

    g_main_loop_quit(fixture.loop);
    g_thread_join(thread);
    if (old_system_bus != NULL) g_setenv("DBUS_SYSTEM_BUS_ADDRESS", old_system_bus, TRUE);
    else g_unsetenv("DBUS_SYSTEM_BUS_ADDRESS");
    g_free(old_system_bus);
    g_free(fixture.alias);
    g_free(fixture.last_interface);
    g_free(fixture.last_property);
    g_mutex_clear(&fixture.lock);
    g_cond_clear(&fixture.cond);
    g_main_loop_unref(fixture.loop);
    g_main_context_unref(fixture.context);
    g_object_unref(client);
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/bluez/macbook-identity", test_macbook_identity);
    return g_test_run();
}
