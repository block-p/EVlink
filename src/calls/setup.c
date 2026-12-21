#include "evlink/calls.h"

#include <errno.h>
#include <string.h>

char *ev_call_setup_ofono_policy_xml(const char *username) {
    if (username == NULL || *username == '\0') return NULL;
    for (const unsigned char *cursor = (const unsigned char *)username; *cursor != '\0'; cursor++) {
        if (*cursor < 0x20U || *cursor == 0x7fU) return NULL;
    }
    char *escaped = g_markup_escape_text(username, -1);
    char *xml = g_strdup_printf(
        "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN\"\n"
        " \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
        "<busconfig>\n"
        "  <policy user=\"%s\">\n"
        "    <allow send_destination=\"org.ofono\"/>\n"
        "  </policy>\n"
        "</busconfig>\n", escaped);
    g_free(escaped);
    return xml;
}

char *ev_call_setup_wireplumber_conf(void) {
    return g_strdup(
        "# Written by EVlink. Select oFono as the Bluetooth Hands-Free Profile backend\n"
        "# so phone calls can be controlled and answered on this computer.\n"
        "# Expose only the Hands-Free client role (hfp_hf): no A2DP audio sink/source\n"
        "# and no HFP AG, so Bluetooth never takes over media playback from the phone.\n"
        "# Restart WirePlumber after installing or changing this fragment.\n"
        "monitor.bluez.properties = {\n"
        "  bluez5.hfphsp-backend = \"ofono\",\n"
        "  bluez5.roles = [ hfp_hf ]\n"
        "}\n");
}

char *ev_call_setup_wireplumber_conf_path(void) {
    return g_build_filename(g_get_user_config_dir(), "wireplumber", "wireplumber.conf.d",
                            "51-evlink-ofono.conf", NULL);
}

gboolean ev_call_setup_install_wireplumber_conf(char **path_out, GError **error) {
    if (path_out != NULL) *path_out = NULL;
    char *path = ev_call_setup_wireplumber_conf_path();
    if (g_file_test(path, G_FILE_TEST_IS_SYMLINK)) {
        g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                    "Refusing to replace the WirePlumber configuration symlink %s", path);
        g_free(path);
        return FALSE;
    }
    char *directory = g_path_get_dirname(path);
    if (g_mkdir_with_parents(directory, 0755) != 0) {
        int saved_errno = errno;
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved_errno),
                    "Could not create WirePlumber configuration directory %s: %s",
                    directory, g_strerror(saved_errno));
        g_free(directory);
        g_free(path);
        return FALSE;
    }
    g_free(directory);
    char *content = ev_call_setup_wireplumber_conf();
    gboolean written = g_file_set_contents(path, content, (gssize)strlen(content), error);
    g_free(content);
    if (!written) {
        g_free(path);
        return FALSE;
    }
    if (path_out != NULL) *path_out = path;
    else g_free(path);
    return TRUE;
}
