#include "evlink/calls.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

static void test_ofono_policy(void) {
    char *policy = ev_call_setup_ofono_policy_xml("testuser");
    g_assert_nonnull(policy);
    g_assert_nonnull(strstr(policy, "<policy user=\"testuser\">"));
    g_assert_nonnull(strstr(policy, "<allow send_destination=\"org.ofono\"/>"));
    g_assert_nonnull(strstr(policy, "</busconfig>"));
    g_free(policy);

    char *escaped = ev_call_setup_ofono_policy_xml("a\"<&b");
    g_assert_nonnull(escaped);
    g_assert_nonnull(strstr(escaped, "user=\"a&quot;&lt;&amp;b\""));
    g_free(escaped);

    g_assert_null(ev_call_setup_ofono_policy_xml(NULL));
    g_assert_null(ev_call_setup_ofono_policy_xml(""));
    g_assert_null(ev_call_setup_ofono_policy_xml("bad\nuser"));
}

static void test_wireplumber_fragment(void) {
    char *conf = ev_call_setup_wireplumber_conf();
    g_assert_nonnull(conf);
    g_assert_nonnull(strstr(conf, "bluez5.hfphsp-backend = \"ofono\""));
    g_assert_nonnull(strstr(conf, "bluez5.roles = [ hfp_hf ]"));
    g_assert_null(strstr(conf, "a2dp_"));
    g_assert_null(strstr(conf, "hfp_ag"));
    g_assert_null(strstr(conf, "hsp_"));
    g_free(conf);

    char *directory = g_dir_make_tmp("evlink-calls-setup-XXXXXX", NULL);
    g_assert_nonnull(directory);
    g_setenv("XDG_CONFIG_HOME", directory, TRUE);

    char *expected_path = ev_call_setup_wireplumber_conf_path();
    char *expected = g_build_filename(directory, "wireplumber", "wireplumber.conf.d",
                                      "51-evlink-ofono.conf", NULL);
    g_assert_cmpstr(expected_path, ==, expected);

    char *path = NULL;
    GError *error = NULL;
    g_assert_true(ev_call_setup_install_wireplumber_conf(&path, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(path, ==, expected_path);
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));

    char *content = NULL;
    gsize length = 0;
    g_assert_true(g_file_get_contents(path, &content, &length, &error));
    g_assert_no_error(error);
    char *wanted = ev_call_setup_wireplumber_conf();
    g_assert_cmpuint(length, ==, strlen(wanted));
    g_assert_cmpstr(content, ==, wanted);
    g_free(wanted);
    g_free(content);

    g_free(path);
    g_free(expected);
    g_free(expected_path);
    g_remove(expected_path);
    char *config_dir = g_build_filename(directory, "wireplumber", "wireplumber.conf.d", NULL);
    char *wp_dir = g_build_filename(directory, "wireplumber", NULL);
    g_rmdir(config_dir);
    g_rmdir(wp_dir);
    g_rmdir(directory);
    g_free(config_dir);
    g_free(wp_dir);
    g_free(directory);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/evlink/calls/setup-policy", test_ofono_policy);
    g_test_add_func("/evlink/calls/setup-wireplumber", test_wireplumber_fragment);
    return g_test_run();
}
