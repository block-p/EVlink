#include "evlink/obex.h"

#include <string.h>

static void test_vcard_fold_and_escape(void) {
    const char card[] =
        "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ali\r\n Reza\r\nN:Ahmadi;Ali\\, Jr.;;;\r\n"
        "TEL;TYPE=CELL:+989121234567\r\nEMAIL:ali@example.test\r\nUID:person-1\r\nEND:VCARD\r\n";
    GError *error = NULL;
    GPtrArray *contacts = ev_obex_parse_vcards((const guint8 *)card, strlen(card), &error);
    g_assert_no_error(error);
    g_assert_nonnull(contacts);
    g_assert_cmpuint(contacts->len, ==, 1U);
    EvObexContact *contact = g_ptr_array_index(contacts, 0U);
    g_assert_cmpstr(contact->display_name, ==, "AliReza");
    g_assert_cmpstr(contact->family_name, ==, "Ahmadi");
    g_assert_cmpstr(contact->given_name, ==, "Ali, Jr.");
    g_assert_cmpuint(contact->phone_numbers->len, ==, 1U);
    g_assert_cmpstr(g_ptr_array_index(contact->phone_numbers, 0U), ==, "+989121234567");
    g_assert_cmpstr(g_ptr_array_index(contact->email_addresses, 0U), ==, "ali@example.test");
    g_ptr_array_unref(contacts);
}

static void test_vcard_qp_and_malformed(void) {
    const char card[] = "BEGIN:VCARD\r\nFN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:=D8=B9=D9=84=DB=8C\r\nEND:VCARD\r\n";
    GError *error = NULL;
    GPtrArray *contacts = ev_obex_parse_vcards((const guint8 *)card, strlen(card), &error);
    g_assert_no_error(error);
    g_assert_nonnull(contacts);
    g_assert_cmpstr(((EvObexContact *)g_ptr_array_index(contacts, 0U))->display_name, ==, "علی");
    g_ptr_array_unref(contacts);
    const char malformed[] = "BEGIN:VCARD\r\nFN:missing end\r\n";
    contacts = ev_obex_parse_vcards((const guint8 *)malformed, strlen(malformed), &error);
    g_assert_null(contacts);
    g_assert_error(error, EV_OBEX_ERROR, EV_OBEX_ERROR_MALFORMED_DATA);
    g_clear_error(&error);
}

static void test_vcard_empty_fields(void) {
    const char card[] = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:\r\nN:;;;;\r\nEMAIL:\r\nEND:VCARD\r\n";
    GError *error = NULL;
    GPtrArray *contacts = ev_obex_parse_vcards((const guint8 *)card, strlen(card), &error);
    g_assert_no_error(error);
    g_assert_nonnull(contacts);
    g_assert_cmpuint(contacts->len, ==, 1U);
    EvObexContact *contact = g_ptr_array_index(contacts, 0U);
    g_assert_cmpstr(contact->display_name, ==, "");
    g_assert_null(contact->family_name);
    g_assert_null(contact->given_name);
    g_assert_cmpuint(contact->phone_numbers->len, ==, 0U);
    g_assert_cmpuint(contact->email_addresses->len, ==, 0U);
    g_ptr_array_unref(contacts);
}

static void test_bmessage_roundtrip(void) {
    const char body[] = "Persian: سلام\nQuoted token: \\END:MSG\nEND:MSG\nLast line";
    GError *error = NULL;
    char *encoded = ev_obex_build_sms_bmessage("+989121234567", body, &error);
    g_assert_no_error(error);
    g_assert_nonnull(encoded);
    g_assert_nonnull(strstr(encoded, "TYPE:SMS_GSM\r\n"));
    g_assert_nonnull(strstr(encoded, "LENGTH:"));
    char *decoded = ev_obex_parse_bmessage((const guint8 *)encoded, strlen(encoded), &error);
    g_assert_no_error(error);
    g_assert_cmpstr(decoded, ==, body);
    g_free(decoded);
    g_free(encoded);
}

static void test_bmessage_rejects_missing_end(void) {
    const char malformed[] = "BEGIN:BMSG\r\nBEGIN:MSG\r\nhello\r\n";
    GError *error = NULL;
    char *body = ev_obex_parse_bmessage((const guint8 *)malformed, strlen(malformed), &error);
    g_assert_null(body);
    g_assert_error(error, EV_OBEX_ERROR, EV_OBEX_ERROR_MALFORMED_DATA);
    g_clear_error(&error);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/obex/vcard/fold-escape", test_vcard_fold_and_escape);
    g_test_add_func("/obex/vcard/quoted-printable", test_vcard_qp_and_malformed);
    g_test_add_func("/obex/vcard/empty-fields", test_vcard_empty_fields);
    g_test_add_func("/obex/bmessage/roundtrip", test_bmessage_roundtrip);
    g_test_add_func("/obex/bmessage/missing-end", test_bmessage_rejects_missing_end);
    return g_test_run();
}
