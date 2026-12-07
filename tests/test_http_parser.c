#include "cmocka_prelude.h"

#include <string.h>

#include "http_parser.h"

static http_status_t parse(const char *s, http_request_t *r) {
    return http_parse_request(s, strlen(s), 16384, r);
}

static void get_basico_normaliza_host(void **state) {
    http_request_t r;
    const char *req = "GET /a?b=1 HTTP/1.1\r\nHost: API.Ejemplo.com:8080\r\nUser-Agent: t\r\n\r\n";
    assert_int_equal(parse(req, &r), HTTP_OK);
    assert_string_equal(r.host, "api.ejemplo.com");
    assert_int_equal(r.head_len, strlen(req));
    assert_int_equal(r.content_length, -1);
    assert_true(r.keep_alive);
}

static void cabecera_incompleta_y_demasiado_grande(void **state) {
    http_request_t r;
    const char *part = "GET / HTTP/1.1\r\nHost: a\r\n";
    assert_int_equal(http_parse_request(part, strlen(part), 16384, &r), HTTP_INCOMPLETE);
    assert_int_equal(http_parse_request(part, strlen(part), strlen(part), &r), HTTP_TOO_LARGE);
}

static void http10_sin_host_va_a_default(void **state) {
    http_request_t r;
    assert_int_equal(parse("GET / HTTP/1.0\r\n\r\n", &r), HTTP_OK);
    assert_int_equal(r.host_len, 0);
    assert_false(r.keep_alive);
}

static void http11_exige_un_solo_host(void **state) {
    http_request_t r;
    assert_int_equal(parse("GET / HTTP/1.1\r\n\r\n", &r), HTTP_BAD);
    assert_int_equal(parse("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", &r), HTTP_BAD);
}

static void rechaza_request_smuggling(void **state) {
    http_request_t r;
    /* CL + TE juntos, dos CL distintos, TE desconocido, espacio antes de ":" */
    assert_int_equal(parse("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n", &r),
                     HTTP_BAD);
    assert_int_equal(parse("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nContent-Length: 5\r\n\r\n", &r), HTTP_BAD);
    assert_int_equal(parse("POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip\r\n\r\n", &r), HTTP_BAD);
    assert_int_equal(parse("GET / HTTP/1.1\r\nHost : a\r\n\r\n", &r), HTTP_BAD);
    /* dos CL iguales sí es válido */
    assert_int_equal(parse("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nContent-Length: 4\r\n\r\n", &r), HTTP_OK);
    assert_int_equal(r.content_length, 4);
}

static void linea_de_peticion_invalida(void **state) {
    http_request_t r;
    assert_int_equal(parse("get / HTTP/1.1\r\nHost: a\r\n\r\n", &r), HTTP_BAD);
    assert_int_equal(parse("GET / HTTP/2.0\r\nHost: a\r\n\r\n", &r), HTTP_BAD);
    assert_int_equal(parse("GET /\r\nHost: a\r\n\r\n", &r), HTTP_BAD);
    assert_int_equal(parse("GET / HTTP/1.1\r\nsin-dos-puntos\r\n\r\n", &r), HTTP_BAD);
    assert_int_equal(parse("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: -3\r\n\r\n", &r), HTTP_BAD);
}

static void chunked_y_connection(void **state) {
    http_request_t r;
    assert_int_equal(parse("POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n", &r),
                     HTTP_OK);
    assert_true(r.chunked);
    assert_false(r.keep_alive);
    assert_int_equal(parse("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n", &r), HTTP_OK);
    assert_true(r.keep_alive);
}

static void reescribe_y_agrega_forwarded(void **state) {
    const char *req = "GET / HTTP/1.1\r\nHost: a\r\nX-Real-IP: 6.6.6.6\r\nX-Forwarded-Proto: https\r\n\r\n";
    http_forward_t fwd = {.client_ip = "203.0.113.7", .proto = "http"};
    char out[512];
    ssize_t n = http_rewrite_head(req, strlen(req), &fwd, out, sizeof out);
    assert_true(n > 0);
    out[n] = '\0';
    assert_string_equal(out, "GET / HTTP/1.1\r\nHost: a\r\nX-Forwarded-For: 203.0.113.7\r\n"
                             "X-Real-IP: 203.0.113.7\r\nX-Forwarded-Proto: http\r\n\r\n");
}

static void agrega_al_final_de_x_forwarded_for(void **state) {
    const char *req = "GET / HTTP/1.1\r\nX-Forwarded-For: 10.0.0.1\r\nHost: a\r\n\r\n";
    http_forward_t fwd = {.client_ip = "203.0.113.7", .proto = "https"};
    char out[512];
    ssize_t n = http_rewrite_head(req, strlen(req), &fwd, out, sizeof out);
    assert_true(n > 0);
    out[n] = '\0';
    assert_non_null(strstr(out, "X-Forwarded-For: 10.0.0.1, 203.0.113.7\r\n"));
    assert_non_null(strstr(out, "X-Forwarded-Proto: https\r\n\r\n"));
    /* sin lugar en el buffer de salida */
    assert_int_equal(http_rewrite_head(req, strlen(req), &fwd, out, 20), -1);
}

static void normaliza_ipv6_y_punto_final(void **state) {
    char out[64];
    assert_int_equal(http_normalize_host("[::1]:8080", 10, out, sizeof out), 5);
    assert_string_equal(out, "[::1]");
    http_normalize_host("Ejemplo.COM.", 12, out, sizeof out);
    assert_string_equal(out, "ejemplo.com");
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(get_basico_normaliza_host),   cmocka_unit_test(cabecera_incompleta_y_demasiado_grande),
        cmocka_unit_test(http10_sin_host_va_a_default), cmocka_unit_test(http11_exige_un_solo_host),
        cmocka_unit_test(rechaza_request_smuggling),   cmocka_unit_test(linea_de_peticion_invalida),
        cmocka_unit_test(chunked_y_connection),        cmocka_unit_test(reescribe_y_agrega_forwarded),
        cmocka_unit_test(agrega_al_final_de_x_forwarded_for), cmocka_unit_test(normaliza_ipv6_y_punto_final),
    };
    return cmocka_run_group_tests_name("http_parser", tests, NULL, NULL);
}
