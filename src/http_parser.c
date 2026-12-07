#include "http_parser.h"

#include <ctype.h>
#include <string.h>
#include <strings.h>

size_t http_head_length(const char *buf, size_t len) {
    for (size_t i = 3; i < len; i++) {
        if (buf[i] == '\n' && buf[i - 1] == '\r' && buf[i - 2] == '\n' && buf[i - 3] == '\r') return i + 1;
    }
    return 0;
}

static int header_is(const char *name, size_t nlen, const char *want) {
    size_t wlen = strlen(want);
    return nlen == wlen && strncasecmp(name, want, wlen) == 0;
}

static const char *trim(const char *s, const char *end, size_t *out_len) {
    while (s < end && (*s == ' ' || *s == '\t')) s++;
    while (end > s && (end[-1] == ' ' || end[-1] == '\t')) end--;
    *out_len = (size_t)(end - s);
    return s;
}

/* ¿La lista separada por comas contiene `token` (sin distinguir mayúsculas)? */
static int has_token(const char *v, size_t len, const char *token) {
    size_t tlen = strlen(token);
    const char *end = v + len;
    while (v < end) {
        const char *comma = memchr(v, ',', (size_t)(end - v));
        const char *stop = comma ? comma : end;
        size_t n;
        const char *t = trim(v, stop, &n);
        if (n == tlen && strncasecmp(t, token, tlen) == 0) return 1;
        v = comma ? comma + 1 : end;
    }
    return 0;
}

size_t http_normalize_host(const char *in, size_t len, char *out, size_t cap) {
    if (cap == 0) return 0;
    size_t n = 0;
    if (len > 0 && in[0] == '[') { /* IPv6 literal: [::1]:8080 */
        const char *close = memchr(in, ']', len);
        if (close) len = (size_t)(close - in) + 1;
    } else {
        const char *colon = memchr(in, ':', len);
        if (colon) len = (size_t)(colon - in);
    }
    if (len > 0 && in[len - 1] == '.') len--;
    for (size_t i = 0; i < len && n + 1 < cap; i++) out[n++] = (char)tolower((unsigned char)in[i]);
    out[n] = '\0';
    return n;
}

static int parse_u64(const char *s, size_t len, int64_t *out) {
    if (len == 0 || len > 18) return -1;
    int64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return 0;
}

http_status_t http_parse_request(const char *buf, size_t len, size_t cap, http_request_t *req) {
    memset(req, 0, sizeof *req);
    req->content_length = -1;

    size_t head_len = http_head_length(buf, len);
    if (head_len == 0) return len >= cap ? HTTP_TOO_LARGE : HTTP_INCOMPLETE;
    req->head_len = head_len;
    const char *end = buf + head_len - 2; /* sin el \r\n de la línea vacía */

    /* Línea de petición: MÉTODO SP destino SP HTTP/1.x */
    const char *eol = memchr(buf, '\r', head_len);
    if (!eol || eol[1] != '\n') return HTTP_BAD;
    const char *sp1 = memchr(buf, ' ', (size_t)(eol - buf));
    if (!sp1 || sp1 == buf) return HTTP_BAD;
    const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(eol - sp1 - 1));
    if (!sp2 || sp2 == sp1 + 1) return HTTP_BAD;
    if (eol - sp2 - 1 != 8 || strncmp(sp2 + 1, "HTTP/1.", 7) != 0) return HTTP_BAD;
    char minor = sp2[8];
    if (minor != '0' && minor != '1') return HTTP_BAD;
    req->version_minor = minor - '0';
    for (const char *m = buf; m < sp1; m++)
        if (!isupper((unsigned char)*m)) return HTTP_BAD;

    int keep_alive = req->version_minor == 1; /* por defecto en HTTP/1.1 */
    int seen_host = 0, seen_cl = 0, seen_te = 0;
    const char *line = eol + 2;
    while (line < end) {
        const char *le = memchr(line, '\r', (size_t)(end - line));
        if (!le || le[1] != '\n') return HTTP_BAD;
        const char *colon = memchr(line, ':', (size_t)(le - line));
        /* Sin ":" o con espacio antes del ":" (obs-fold / smuggling): se rechaza. */
        if (!colon || colon == line) return HTTP_BAD;
        for (const char *c = line; c < colon; c++)
            if (*c == ' ' || *c == '\t') return HTTP_BAD;
        size_t vlen;
        const char *v = trim(colon + 1, le, &vlen);
        size_t nlen = (size_t)(colon - line);

        if (header_is(line, nlen, "host")) {
            if (seen_host++) return HTTP_BAD; /* dos Host: ambiguo */
            if (vlen >= HTTP_HOST_MAX) return HTTP_BAD;
            req->host_len = http_normalize_host(v, vlen, req->host, sizeof req->host);
        } else if (header_is(line, nlen, "content-length")) {
            int64_t cl;
            if (parse_u64(v, vlen, &cl) != 0) return HTTP_BAD;
            if (seen_cl++ && cl != req->content_length) return HTTP_BAD;
            req->content_length = cl;
        } else if (header_is(line, nlen, "transfer-encoding")) {
            seen_te = 1;
            if (has_token(v, vlen, "chunked")) req->chunked = 1;
        } else if (header_is(line, nlen, "connection")) {
            if (has_token(v, vlen, "close")) keep_alive = 0;
            if (has_token(v, vlen, "keep-alive")) keep_alive = 1;
        }
        line = le + 2;
    }
    /* Content-Length y Transfer-Encoding juntos es la base del request smuggling (RFC 9112 §6.3). */
    if (seen_cl && seen_te) return HTTP_BAD;
    if (seen_te && !req->chunked) return HTTP_BAD; /* un TE que no entendemos */
    if (req->version_minor == 1 && !seen_host) return HTTP_BAD; /* Host es obligatorio en 1.1 */
    req->keep_alive = keep_alive;
    return HTTP_OK;
}

/* Escritor acotado: deja de escribir (y marca error) al llegar al límite. */
typedef struct {
    char *p;
    size_t cap, len;
    int overflow;
} out_t;

static void put(out_t *o, const char *s, size_t n) {
    if (o->overflow || o->len + n > o->cap) {
        o->overflow = 1;
        return;
    }
    memcpy(o->p + o->len, s, n);
    o->len += n;
}

static void puts_(out_t *o, const char *s) {
    put(o, s, strlen(s));
}

ssize_t http_rewrite_head(const char *head, size_t head_len, const http_forward_t *fwd, char *out, size_t out_cap) {
    out_t o = {.p = out, .cap = out_cap};
    const char *end = head + head_len - 2;
    const char *eol = memchr(head, '\r', head_len);
    if (!eol) return -1;
    put(&o, head, (size_t)(eol - head) + 2); /* línea de petición tal cual */

    int had_xff = 0;
    const char *line = eol + 2;
    while (line < end) {
        const char *le = memchr(line, '\r', (size_t)(end - line));
        if (!le) return -1;
        const char *colon = memchr(line, ':', (size_t)(le - line));
        size_t nlen = colon ? (size_t)(colon - line) : 0;
        if (colon && header_is(line, nlen, "x-forwarded-for")) {
            size_t vlen;
            const char *v = trim(colon + 1, le, &vlen);
            puts_(&o, "X-Forwarded-For: ");
            put(&o, v, vlen);
            puts_(&o, ", ");
            puts_(&o, fwd->client_ip);
            puts_(&o, "\r\n");
            had_xff = 1;
        } else if (colon && (header_is(line, nlen, "x-real-ip") || header_is(line, nlen, "x-forwarded-proto"))) {
            /* se descarta: lo escribimos nosotros abajo */
        } else {
            put(&o, line, (size_t)(le - line) + 2);
        }
        line = le + 2;
    }
    if (!had_xff) {
        puts_(&o, "X-Forwarded-For: ");
        puts_(&o, fwd->client_ip);
        puts_(&o, "\r\n");
    }
    puts_(&o, "X-Real-IP: ");
    puts_(&o, fwd->client_ip);
    puts_(&o, "\r\nX-Forwarded-Proto: ");
    puts_(&o, fwd->proto);
    puts_(&o, "\r\n\r\n");
    return o.overflow ? -1 : (ssize_t)o.len;
}
