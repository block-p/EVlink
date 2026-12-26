#define _POSIX_C_SOURCE 200809L
#include <unistd.h>
#include "evlink/database.h"
#include "evlink/notifications.h"
#include "evlink/device.h"
#include "evlink/mirroring.h"
#include "evlink/android.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

static void test_mock_device_lifecycle(void) {
    GError *error = NULL;
    char *test_data = g_dir_make_tmp("evlink-test-XXXXXX", &error);
    g_assert_no_error(error);
    g_setenv("XDG_DATA_HOME", test_data, TRUE);
    EvDatabase database = {0};
    g_assert_true(ev_database_open(&database, &error));
    g_assert_no_error(error);
    struct stat info;
    g_assert_cmpint(g_stat(database.path, &info), ==, 0);
    g_assert_cmpint(info.st_mode & 0777, ==, 0600);
    guint before = 0;
    g_assert_true(ev_database_count_devices(&database, &before, &error));
    char *id = NULL;
    g_assert_true(ev_database_add_mock_device(&database, &id, &error));
    g_assert_no_error(error);
    GPtrArray *devices = NULL;
    g_assert_true(ev_database_list_devices(&database, &devices, &error));
    g_assert_cmpuint(devices->len, ==, (guint)(before + 1u));
    EvDevice *device = g_ptr_array_index(devices, devices->len - 1u);
    g_assert_cmpstr(device->id, ==, id);
    g_assert_cmpstr(device->platform, ==, "mock");
    g_assert_cmpint(device->battery_percent, ==, 87);
    g_assert_true(device->connected);
    g_assert_true(device->is_mock);
    g_ptr_array_unref(devices);
    const char book[] = "BEGIN:VCARD\nFN:One\nTEL:+1 912 345 6789\nEND:VCARD\nBEGIN:VCARD\nFN:Two\nTEL:+۹۸ ۹۱۲/۳۴۵۶۷۸۹\nEND:VCARD\n";
    g_autoptr(GPtrArray) people = ev_obex_parse_vcards((const guint8 *)book, strlen(book), &error);
    g_assert_no_error(error);
    g_assert_true(ev_database_replace_contacts(&database, id, people, &error));
    const char *numbers[] = {"+989123456789", "۰۹۱۲۳۴۵۶۷۸۹", "٠٩١٢٣٤٥٦٧٨٩", "+19123456789", "+449123456789"};
    const char *names[] = {"Two", "Two", "Two", "One", NULL};
    for (guint i = 0; i < G_N_ELEMENTS(numbers); i++) {
        g_autofree char *name = ev_database_find_contact_name(&database, id, numbers[i]);
        g_assert_cmpstr(name, ==, names[i]);
    }
    EvObexMessage msg = {.id = "/session1/message17", .body = "سلام", .timestamp="20261222T010000"};
    g_assert_true(ev_database_store_message(&database, id, &msg, &error));
    g_autoptr(GHashTable) viewed=g_hash_table_new(g_str_hash,g_str_equal);
    g_hash_table_insert(viewed,"message17",msg.timestamp);
    g_assert_true(ev_database_mark_viewed(database.handle,id,viewed));
    ev_database_close(&database);
    g_assert_true(ev_database_open(&database,&error));
    msg.id = "/session2/message17";
    msg.body = NULL;
    g_assert_true(ev_database_store_message(&database, id, &msg, &error));
    sqlite3_stmt *query = NULL;
    g_assert_cmpint(sqlite3_prepare_v2(database.handle,
        "SELECT (SELECT count(*) FROM contacts),count(*),body FROM messages", -1, &query, NULL), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_step(query), ==, SQLITE_ROW);
    g_assert_cmpint(sqlite3_column_int(query, 0), ==, 2);
    g_assert_cmpint(sqlite3_column_int(query, 1), ==, 1);
    g_assert_cmpstr((const char *)sqlite3_column_text(query, 2), ==, "سلام");
    sqlite3_finalize(query);
    const char *check="SELECT read, EXISTS(SELECT 1 FROM viewed_messages v "
        "WHERE v.device_id=messages.device_id AND v.message_id=messages.message_id "
        "AND v.timestamp=messages.timestamp) FROM messages";
    g_assert_cmpint(sqlite3_prepare_v2(database.handle,check,-1,&query,NULL),==,SQLITE_OK);
    g_assert_cmpint(sqlite3_step(query),==,SQLITE_ROW);
    g_assert_cmpint(sqlite3_column_int(query,0),==,0);
    g_assert_cmpint(sqlite3_column_int(query,1),==,1);
    sqlite3_reset(query);
    msg.timestamp="20261222T010001";
    g_assert_true(ev_database_store_message(&database,id,&msg,&error));
    g_assert_cmpint(sqlite3_step(query),==,SQLITE_ROW);
    g_assert_cmpint(sqlite3_column_int(query,1),==,0);
    sqlite3_finalize(query);
    gboolean removed = FALSE;
    g_assert_true(ev_database_remove_device(&database, id, &removed, &error));
    g_assert_true(removed);
    g_assert_no_error(error);
    g_assert_cmpint(sqlite3_prepare_v2(database.handle,
        "SELECT (SELECT count(*) FROM contacts)+(SELECT count(*) FROM messages)+(SELECT count(*) FROM viewed_messages)", -1, &query, NULL), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_step(query), ==, SQLITE_ROW);
    g_assert_cmpint(sqlite3_column_int(query, 0), ==, 0);
    sqlite3_finalize(query);
    g_free(id);
    char *database_path = g_strdup(database.path);
    ev_database_close(&database);
    g_unlink(database_path);
    g_assert_cmpint(symlink("elsewhere", database_path), ==, 0);
    g_assert_false(ev_database_open(&database, &error));
    g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_ACCES);
    g_clear_error(&error);
    g_unlink(database_path);
    g_free(database_path);
    char *directory = g_build_filename(test_data, "evlink", NULL);
    g_rmdir(directory);
    g_free(directory);
    g_rmdir(test_data);
    g_free(test_data);
}

static void test_mirroring_rejects_unknown_platform(void) {
    EvMirror mirror = {0};
    ev_mirror_init(&mirror);
    GError *error = NULL;
    g_assert_false(ev_mirror_start(&mirror, "windows-phone", "", FALSE, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    char *state = NULL;
    char *platform = NULL;
    char *pin = NULL;
    char *message = NULL;
    ev_mirror_get_state(&mirror, &state, &platform, &pin, &message);
    g_assert_cmpstr(state, ==, "stopped");
    g_assert_cmpstr(platform, ==, "");
    g_free(state);
    g_free(platform);
    g_free(pin);
    g_free(message);
    ev_mirror_clear(&mirror);
}

static void wait_mirror_stopped(EvMirror *mirror, const char *platform) {
    for (int attempt = 0; attempt < 200; attempt++) {
        char *state = NULL;
        char *pin = NULL;
        char *message = NULL;
        g_assert_true(ev_mirror_get_platform_state(mirror, platform, &state, &pin, &message));
        gboolean stopped = g_str_equal(state, "stopped");
        g_free(state);
        g_free(pin);
        g_free(message);
        if (stopped) return;
        g_usleep(10000);
    }
    g_assert_not_reached();
}

static void test_mirroring_concurrent_sessions(void) {
    const char *directory = g_getenv("PATH");
    g_autofree char *uxplay = g_build_filename(directory, "uxplay", NULL);
    g_autofree char *uxplay_args = g_build_filename(directory, "uxplay.args", NULL);
    g_autofree char *scrcpy = g_build_filename(directory, "scrcpy", NULL);
    g_autofree char *scrcpy_args = g_build_filename(directory, "scrcpy.args", NULL);
    g_assert_true(g_file_set_contents(uxplay,
        "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$0.args\"\nexec /bin/sleep 30\n", -1, NULL));
    g_assert_true(g_file_set_contents(scrcpy,
        "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$0.args\"\nexec /bin/sleep 30\n", -1, NULL));
    g_assert_cmpint(g_chmod(uxplay, 0700), ==, 0);
    g_assert_cmpint(g_chmod(scrcpy, 0700), ==, 0);
    EvMirror mirror = {0};
    ev_mirror_init(&mirror);
    GError *error = NULL;
    g_assert_true(ev_mirror_start(&mirror, "iphone", "", FALSE, &error));
    g_assert_no_error(error);
    g_assert_true(ev_mirror_start_android(&mirror, "mock-device", NULL, &error));
    g_assert_no_error(error);
    char *state = NULL, *pin = NULL, *message = NULL;
    g_assert_true(ev_mirror_get_platform_state(&mirror, "iphone", &state, &pin, &message));
    g_assert_cmpstr(state, ==, "running");
    g_free(state); g_free(pin); g_free(message);
    g_assert_true(ev_mirror_get_platform_state(&mirror, "android", &state, &pin, &message));
    g_assert_cmpstr(state, ==, "running");
    g_free(state); g_free(pin); g_free(message);
    g_assert_false(ev_mirror_start(&mirror, "iphone", "", FALSE, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
    g_clear_error(&error);
    g_autofree char *argv = NULL;
    g_assert_true(g_file_get_contents(uxplay_args, &argv, NULL, NULL));
    g_assert_nonnull(strstr(argv, "\n-pin\n"));
    g_assert_null(strstr(argv, "-pin1"));
    g_assert_null(strstr(argv, "-pin0"));
    ev_mirror_stop_platform(&mirror, "iphone");
    g_assert_true(ev_mirror_get_platform_state(&mirror, "iphone", &state, &pin, &message));
    g_assert_cmpstr(state, ==, "stopped");
    g_free(state); g_free(pin); g_free(message);
    g_assert_true(ev_mirror_get_platform_state(&mirror, "android", &state, &pin, &message));
    g_assert_cmpstr(state, ==, "running");
    g_free(state); g_free(pin); g_free(message);
    ev_mirror_clear(&mirror);
    g_unlink(uxplay);
    g_unlink(uxplay_args);
    g_unlink(scrcpy);
    g_unlink(scrcpy_args);
}

static void test_mirroring_stops_managed_process(void) {
    GError *error = NULL;
    const char *directory = g_getenv("PATH");
    g_assert_no_error(error);
    char *executable = g_build_filename(directory, "uxplay", NULL);
    g_assert_true(g_file_set_contents(executable, "#!/bin/sh\nexec /bin/sleep 30\n", -1, &error));
    g_assert_no_error(error);
    g_assert_cmpint(g_chmod(executable, 0700), ==, 0);


    EvMirror mirror = {0};
    ev_mirror_init(&mirror);
    g_assert_true(ev_mirror_start(&mirror, "iphone", "", FALSE, &error));
    g_assert_no_error(error);
    char *state = NULL;
    char *platform = NULL;
    char *pin = NULL;
    char *message = NULL;
    ev_mirror_get_state(&mirror, &state, &platform, &pin, &message);
    g_assert_cmpstr(state, ==, "running");
    g_assert_cmpstr(platform, ==, "iphone");
    g_assert_cmpuint(strlen(pin), ==, 4u);
    g_free(state);
    g_free(platform);
    g_free(pin);
    g_free(message);

    ev_mirror_stop(&mirror);
    ev_mirror_get_state(&mirror, &state, &platform, &pin, &message);
    g_assert_cmpstr(state, ==, "stopped");
    g_assert_cmpstr(message, ==, "");
    g_assert_cmpstr(pin, ==, "");
    g_free(state);
    g_free(platform);
    g_free(pin);
    g_free(message);
    ev_mirror_clear(&mirror);

    g_unlink(executable);
    g_free(executable);
}

static void test_adb_device_output_parser(void) {
    GVariant *devices = ev_android_parse_adb_devices(
        "List of devices attached\n"
        "emulator-5554 device product:sdk_gphone64 model:Pixel_8\n"
        "192.168.1.20:37123 unauthorized transport_id:5\n"
        "offline-device offline\n\n");
    g_assert_cmpuint(g_variant_n_children(devices), ==, 3u);
    GVariantIter iterator;
    const char *serial = NULL;
    const char *state = NULL;
    g_variant_iter_init(&iterator, devices);
    g_assert_true(g_variant_iter_next(&iterator, "(&s&s)", &serial, &state));
    g_assert_cmpstr(serial, ==, "emulator-5554");
    g_assert_cmpstr(state, ==, "device");
    g_assert_true(g_variant_iter_next(&iterator, "(&s&s)", &serial, &state));
    g_assert_cmpstr(serial, ==, "192.168.1.20:37123");
    g_assert_cmpstr(state, ==, "unauthorized");
    g_variant_unref(devices);
}

static void test_android_permissions(void) {
    const char *dir = g_getenv("PATH");
    g_autofree char *tool = g_build_filename(dir, "scrcpy", NULL);
    g_autofree char *args = g_build_filename(dir, "scrcpy.args", NULL);
    g_assert_true(g_file_set_contents(tool, "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$0.args\"\n", -1, NULL));
    g_assert_cmpint(g_chmod(tool, 0700), ==, 0);
    EvMirror mirror = {0};
    ev_mirror_init(&mirror);
    g_assert_false(ev_mirror_start_android(&mirror, "", NULL, NULL));
    EvAndroidMirrorOptions invalid = {.max_fps = 241};
    g_assert_false(ev_mirror_start_android(&mirror, "mock-device", &invalid, NULL));
    for (int mode = 0; mode < 6; mode++) {
        EvAndroidMirrorOptions opts = {.control = mode & 1, .clipboard = (mode & 2) != 0};
        if (mode == 5)
            g_assert_true(ev_mirror_start(&mirror, "android", "mock-device", FALSE, NULL));
        else
            g_assert_true(ev_mirror_start_android(&mirror, "mock-device", mode == 4 ? NULL : &opts, NULL));
        wait_mirror_stopped(&mirror, "android");
        g_autofree char *argv = NULL;
        g_assert_true(g_file_get_contents(args, &argv, NULL, NULL));
        g_assert_nonnull(strstr(argv, "-s\nmock-device\n"));
        g_assert_cmpint(strstr(argv, "--no-control") != NULL, ==, mode >= 4 || !opts.control);
        g_assert_cmpint(strstr(argv, "--no-clipboard-autosync") != NULL, ==, mode != 3);
    }
    ev_mirror_clear(&mirror);
    g_unlink(args);
    g_unlink(tool);
}

static void test_otp(void) {
    const char *messages[] = {"Order 123456 shipped", "Card 4321. Verification code: 987654",
                              "G-123456", "کد ورود ۱۲۳-۴۵۶", "Your balance is 50000", "1234 is your PIN"};
    const char *codes[] = {NULL, "987654", "123456", "123456", NULL, "1234"};
    for (guint i = 0; i < G_N_ELEMENTS(messages); i++) {
        g_autofree char *code = ev_extract_otp_code(messages[i]);
        g_assert_cmpstr(code, ==, codes[i]);
    }
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/otp", test_otp);
    g_test_add_func("/evlink/device/mock-lifecycle", test_mock_device_lifecycle);
    g_test_add_func("/evlink/mirroring/rejects-unknown-platform", test_mirroring_rejects_unknown_platform);
    g_test_add_func("/evlink/mirroring/stops-managed-process", test_mirroring_stops_managed_process);
    g_test_add_func("/evlink/mirroring/concurrent-sessions", test_mirroring_concurrent_sessions);
    g_test_add_func("/evlink/android/permissions", test_android_permissions);
    g_test_add_func("/evlink/android/parses-adb-device-output", test_adb_device_output_parser);
    g_autofree char *tools = g_dir_make_tmp("evlink-tools-XXXXXX", NULL);
    g_assert_nonnull(tools);
    g_assert_true(g_setenv("PATH", tools, TRUE));
    g_autofree char *cache = g_dir_make_tmp("evlink-cache-XXXXXX", NULL);
    g_assert_nonnull(cache);
    g_assert_true(g_setenv("XDG_CACHE_HOME", cache, TRUE));
    int result = g_test_run();
    g_autofree char *cache_evlink = g_build_filename(cache, "evlink", NULL);
    g_autofree char *iphone_log = g_build_filename(cache_evlink, "mirror-iphone.log", NULL);
    g_autofree char *android_log = g_build_filename(cache_evlink, "mirror-android.log", NULL);
    g_unlink(iphone_log);
    g_unlink(android_log);
    g_rmdir(cache_evlink);
    g_rmdir(cache);
    g_rmdir(tools);
    return result;
}
