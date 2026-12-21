#include "evlink/android.h"
#include "evlink/notifications.h"

#include <glib.h>
#include <string.h>

static void test_android_notification_parser(void) {
    const char *dump =
        "Current Notification Manager state:\n"
        "  Notification List:\n"
        "    NotificationRecord(0x1: pkg=com.android.shell id=0 tag=summary key=0|com.android.shell|0|summary|2000: Notification(channel=shell))\n"
        "      flags=LOCAL_ONLY|GROUP_SUMMARY\n"
        "      key=0|com.android.shell|0|summary|2000\n"
        "      notification=\n"
        "            extras={\n"
        "                android.title=String (Group summary)\n"
        "                android.text=String (Should be skipped)\n"
        "            }\n"
        "    NotificationRecord(0x2: pkg=com.android.systemui id=9 tag=system key=0|com.android.systemui|9|system|1000: Notification(channel=sys))\n"
        "      flags=0\n"
        "      key=0|com.android.systemui|9|system|1000\n"
        "      notification=\n"
        "            extras={\n"
        "                android.title=String (System UI)\n"
        "                android.text=String (Skipped package)\n"
        "            }\n"
        "    NotificationRecord(0x3: pkg=com.example.chat id=42 tag=chat key=0|com.example.chat|42|chat|1000: Notification(channel=chat))\n"
        "      flags=0\n"
        "      key=0|com.example.chat|42|chat|1000\n"
        "      notification=\n"
        "            extras={\n"
        "                android.title=String (Alice)\n"
        "                android.text=String (Hello\\nworld)\n"
        "                android.subText=String (Chat)\n"
        "            }\n"
        "      actions={\n"
        "        Notification.Action(0x1: title=\"Reply\")\n"
        "        Notification.Action(0x2: title=\"Mark read\")\n"
        "      }\n"
        "    NotificationRecord(0x4: pkg=com.whatsapp id=7 tag=empty key=0|com.whatsapp|7|empty|1000: Notification(channel=x))\n"
        "      flags=0\n"
        "      key=0|com.whatsapp|7|empty|1000\n"
        "      notification=\n"
        "            extras={\n"
        "                android.title=String ()\n"
        "            }\n"
        "    NotificationRecord(0x5: pkg=com.example.chat id=42 tag=chat key=0|com.example.chat|42|chat|1000: Notification(channel=chat))\n"
        "      flags=0\n"
        "      key=0|com.example.chat|42|chat|1000\n"
        "      notification=\n"
        "            extras={\n"
        "                android.title=String (Alice updated)\n"
        "                android.text=String (Second message)\n"
        "                android.bigText=String (Expanded body)\n"
        "                android.summaryText=String (2 messages)\n"
        "            }\n"
        "      actions={\n"
        "        Notification.Action(0x1: title=\"Reply\")\n"
        "        Notification.Action(0x2: title=\"Mark read\")\n"
        "      }\n";
    GPtrArray *notifications = ev_android_parse_notifications(dump);
    g_assert_cmpuint(notifications->len, ==, 1u);
    EvAndroidNotification *notification = g_ptr_array_index(notifications, 0);
    g_assert_cmpstr(notification->key, ==, "0|com.example.chat|42|chat|1000");
    g_assert_cmpstr(notification->package, ==, "com.example.chat");
    g_assert_cmpstr(notification->app_name, ==, "Android");
    g_assert_cmpstr(notification->title, ==, "Alice updated");
    g_assert_cmpstr(notification->text, ==, "Expanded body");
    g_assert_cmpstr(notification->subtitle, ==, "2 messages");
    g_assert_cmpstr(notification->positive_label, ==, "Reply");
    g_assert_cmpstr(notification->negative_label, ==, "Mark read");

    GPtrArray *friendly = ev_android_parse_notifications(
        "    NotificationRecord(0x1: pkg=com.google.android.gm id=1 key=0|com.google.android.gm|1|a|1000: Notification(x))\n"
        "      key=0|com.google.android.gm|1|a|1000\n"
        "      android.title=String (Inbox)\n"
        "      android.text=String (New mail)\n");
    g_assert_cmpuint(friendly->len, ==, 1u);
    EvAndroidNotification *mail = g_ptr_array_index(friendly, 0);
    g_assert_cmpstr(mail->app_name, ==, "Gmail");
    g_assert_cmpstr(mail->title, ==, "Inbox");
    g_assert_cmpstr(mail->text, ==, "New mail");
    g_ptr_array_unref(notifications);
    g_ptr_array_unref(friendly);

    GPtrArray *empty = ev_android_parse_notifications(NULL);
    g_assert_cmpuint(empty->len, ==, 0u);
    g_ptr_array_unref(empty);
}

static void count_change(gpointer user_data) {
    guint *count = user_data;
    (*count)++;
}

static void test_notification_store(void) {
    guint changes = 0;
    EvNotificationStore *store = ev_notification_store_new(count_change, &changes);
    g_assert_cmpstr(ev_notification_source_name(EV_NOTIFICATION_SOURCE_ANDROID_ADB), ==, "android");
    g_assert_cmpstr(ev_notification_source_label(EV_NOTIFICATION_SOURCE_IOS_ANCS), ==, "iPhone (ANCS)");
    g_assert_cmpstr(ev_notification_source_label(EV_NOTIFICATION_SOURCE_ANDROID_ADB), ==, "Android (ADB)");

    EvPhoneNotification android = {
        .source = EV_NOTIFICATION_SOURCE_ANDROID_ADB,
        .event = EV_NOTIFICATION_ADDED,
        .device_id = "emulator-5554",
        .remote_id = "0|com.example.chat|42|chat|1000",
        .app_identifier = "com.example.chat",
        .app_name = "Chat",
        .title = "Alice",
        .subtitle = "Chat",
        .body = "Hello",
        .date = "",
        .positive_action_label = NULL,
        .negative_action_label = NULL
    };
    g_assert_true(ev_notification_store_apply(store, &android));
    g_assert_cmpuint(changes, ==, 1u);
    char *const android_id = "android|emulator-5554|0|com.example.chat|42|chat|1000";
    EvStoredNotification *stored = ev_notification_store_get(store, android_id);
    g_assert_nonnull(stored);
    g_assert_cmpstr(stored->id, ==, android_id);
    g_assert_cmpstr(stored->remote_id, ==, "0|com.example.chat|42|chat|1000");
    g_assert_cmpstr(stored->title, ==, "Alice");
    g_assert_cmpstr(stored->body, ==, "Hello");
    g_assert_cmpstr(stored->positive_action_label, ==, "");
    char *received_at = g_strdup(stored->received_at);
    g_assert_true(*received_at != '\0');

    g_assert_false(ev_notification_store_apply(store, &android));
    g_assert_cmpuint(changes, ==, 1u);

    EvPhoneNotification modified = android;
    modified.event = EV_NOTIFICATION_MODIFIED;
    modified.title = "Alice (2)";
    modified.body = "Second message";
    g_assert_true(ev_notification_store_apply(store, &modified));
    g_assert_cmpuint(changes, ==, 2u);
    ev_stored_notification_free(stored);
    stored = ev_notification_store_get(store, android_id);
    g_assert_nonnull(stored);
    g_assert_cmpstr(stored->title, ==, "Alice (2)");
    g_assert_cmpstr(stored->body, ==, "Second message");
    g_assert_cmpstr(stored->received_at, ==, received_at);
    ev_stored_notification_free(stored);
    g_free(received_at);

    android.title = NULL;
    android.body = NULL;
    g_assert_false(ev_notification_store_apply(store, &android));
    g_assert_cmpuint(changes, ==, 2u);

    EvPhoneNotification iphone = {
        .source = EV_NOTIFICATION_SOURCE_IOS_ANCS,
        .event = EV_NOTIFICATION_ADDED,
        .device_id = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF",
        .remote_id = "9001",
        .uid = 9001,
        .event_flags = 0x03,
        .app_identifier = "com.apple.MobileSMS",
        .title = "Messages",
        .subtitle = "Bob",
        .body = "Hi from iPhone",
        .positive_action_label = "Reply",
        .negative_action_label = "Clear"
    };
    g_assert_true(ev_notification_store_apply(store, &iphone));
    g_assert_cmpuint(changes, ==, 3u);

    GPtrArray *list = ev_notification_store_list(store);
    g_assert_cmpuint(list->len, ==, 2u);
    const EvStoredNotification *newest = g_ptr_array_index(list, 0);
    g_assert_cmpstr(newest->id, ==, "ios|/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF|9001");
    g_assert_cmpuint(newest->uid, ==, 9001u);
    g_assert_cmpstr(newest->positive_action_label, ==, "Reply");
    const EvStoredNotification *older = g_ptr_array_index(list, 1);
    g_assert_cmpstr(older->id, ==, android_id);
    g_ptr_array_unref(list);

    g_assert_false(ev_notification_store_remove_id(store, "missing"));
    g_assert_true(ev_notification_store_remove_id(store, android_id));
    g_assert_cmpuint(changes, ==, 4u);
    g_assert_null(ev_notification_store_get(store, android_id));
    g_assert_true(ev_notification_store_remove_id(store, "ios|/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF|9001"));

    EvPhoneNotification first = android;
    first.event = EV_NOTIFICATION_ADDED;
    first.remote_id = "0|com.example.chat|1|one|1000";
    first.title = "One";
    first.body = "First";
    EvPhoneNotification second = first;
    second.remote_id = "0|com.example.chat|2|two|1000";
    second.title = "Two";
    EvPhoneNotification third = first;
    third.remote_id = "0|com.example.chat|3|three|1000";
    third.title = "Three";
    g_assert_true(ev_notification_store_apply(store, &first));
    g_assert_true(ev_notification_store_apply(store, &second));
    g_assert_true(ev_notification_store_apply(store, &third));
    GHashTable *keep = g_hash_table_new(g_str_hash, g_str_equal);
    g_hash_table_add(keep, "0|com.example.chat|2|two|1000");
    g_assert_true(ev_notification_store_prune(store, EV_NOTIFICATION_SOURCE_ANDROID_ADB,
                                              "emulator-5554", keep));
    g_hash_table_unref(keep);
    list = ev_notification_store_list(store);
    g_assert_cmpuint(list->len, ==, 1u);
    g_assert_cmpstr(((EvStoredNotification *)g_ptr_array_index(list, 0))->title, ==, "Two");
    g_ptr_array_unref(list);
    g_assert_false(ev_notification_store_prune(store, EV_NOTIFICATION_SOURCE_ANDROID_ADB,
                                               "other-device", NULL));
    g_assert_true(ev_notification_store_prune(store, EV_NOTIFICATION_SOURCE_ANDROID_ADB,
                                              "emulator-5554", NULL));
    list = ev_notification_store_list(store);
    g_assert_cmpuint(list->len, ==, 0u);
    g_ptr_array_unref(list);
    g_assert_true(ev_notification_store_apply(store, &second));

    EvPhoneNotification cleared = second;
    cleared.event = EV_NOTIFICATION_CLEARED;
    g_assert_true(ev_notification_store_apply(store, &cleared));
    list = ev_notification_store_list(store);
    g_assert_cmpuint(list->len, ==, 0u);
    g_ptr_array_unref(list);
    g_assert_true(ev_notification_store_remove_id(store, "still-missing") == FALSE);

    g_assert_true(ev_notification_store_apply(store, &first));
    EvPhoneNotification remove_event = first;
    remove_event.event = EV_NOTIFICATION_REMOVED;
    g_assert_true(ev_notification_store_apply(store, &remove_event));
    g_assert_false(ev_notification_store_apply(store, &remove_event));

    g_assert_true(ev_notification_store_apply(store, &first));
    ev_notification_store_clear(store);
    guint before = changes;
    ev_notification_store_clear(store);
    g_assert_cmpuint(changes, ==, before);
    list = ev_notification_store_list(store);
    g_assert_cmpuint(list->len, ==, 0u);
    g_ptr_array_unref(list);
    ev_notification_store_free(store);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/android/notification-parser", test_android_notification_parser);
    g_test_add_func("/evlink/notifications/store", test_notification_store);
    return g_test_run();
}
