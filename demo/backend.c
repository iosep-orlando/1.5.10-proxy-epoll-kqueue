/*
 * demo_backend: servidor HTTP/1.1 mínimo para probar el proxy.
 *
 *   demo_backend -p 9001 -n verde -c '#2f7d4f' [-s /tmp/proxy.sock] [-d /tmp/verde.down]
 *
 *   GET /          página que muestra qué backend atendió y qué headers agregó el proxy
 *   GET /api       lo mismo en JSON
 *   GET /health    200 "ok" (503 si existe el archivo de -d: para mostrar los health checks)
 *   GET /__stats   las estadísticas del proxy (lee su socket UNIX, -s)
 *   GET /bench     respuesta mínima, para medir el proxy y no al backend
 *   GET /big?kb=N  N KB de datos fijos (para probar la contrapresión del proxy)
 *   POST /api      también informa cuántos bytes de cuerpo llegaron
 *
 * Mantiene la conexión abierta (keep-alive) y acepta peticiones encadenadas.
 * Usa el mismo io_event que el proxy, en un solo hilo.
 */
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "config.h"
#include "http_parser.h"
#include "io_event.h"
#include "listener.h"

#define IN_CAP 16384

typedef struct {
    int fd;
    int is_listener;
    char in[IN_CAP];
    size_t in_len;
    char *out;
    size_t out_len, out_off, out_cap;
    int close_after;
} bconn_t;

static const char *g_name = "backend";
static const char *g_color = "#1f3a5f";
static const char *g_stats = NULL;
static const char *g_down_file = NULL;
static unsigned long g_served;

/* ---- utilidades ---- */

static void out_append(bconn_t *c, const char *s, size_t n) {
    if (c->out_len + n > c->out_cap) {
        size_t cap = c->out_cap ? c->out_cap : 4096;
        while (cap < c->out_len + n) cap *= 2;
        char *p = realloc(c->out, cap);
        if (!p) return;
        c->out = p;
        c->out_cap = cap;
    }
    memcpy(c->out + c->out_len, s, n);
    c->out_len += n;
}

typedef struct {
    char *p;
    size_t len, cap;
} str_t;

static void s_printf(str_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void s_printf(str_t *s, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(s->p ? s->p + s->len : NULL, s->p ? s->cap - s->len : 0, fmt, ap);
        va_end(ap);
        if (n < 0) return;
        if (s->p && s->len + (size_t)n < s->cap) {
            s->len += (size_t)n;
            return;
        }
        size_t cap = s->cap ? s->cap * 2 : 4096;
        while (cap < s->len + (size_t)n + 1) cap *= 2;
        char *p = realloc(s->p, cap);
        if (!p) return;
        s->p = p;
        s->cap = cap;
    }
}

/* Escapa para HTML: los headers los manda el cliente y no se puede confiar en ellos. */
static void s_html(str_t *s, const char *v, size_t n) {
    for (size_t i = 0; i < n; i++) {
        switch (v[i]) {
        case '<': s_printf(s, "&lt;"); break;
        case '>': s_printf(s, "&gt;"); break;
        case '&': s_printf(s, "&amp;"); break;
        case '"': s_printf(s, "&quot;"); break;
        case '\'': s_printf(s, "&#39;"); break;
        default: s_printf(s, "%c", v[i]);
        }
    }
}

static void s_json(str_t *s, const char *v, size_t n) {
    s_printf(s, "\"");
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)v[i];
        if (ch == '"' || ch == '\\') s_printf(s, "\\%c", ch);
        else if (ch < 0x20) s_printf(s, "\\u%04x", ch);
        else s_printf(s, "%c", ch);
    }
    s_printf(s, "\"");
}

/* Valor de un header en la cabecera (o NULL). */
static const char *header(const char *head, size_t len, const char *name, size_t *vlen) {
    size_t nlen = strlen(name);
    const char *p = memchr(head, '\n', len);
    const char *end = head + len;
    while (p && p + 1 < end) {
        const char *line = p + 1;
        const char *le = memchr(line, '\r', (size_t)(end - line));
        if (!le) break;
        if ((size_t)(le - line) > nlen && line[nlen] == ':' && strncasecmp(line, name, nlen) == 0) {
            const char *v = line + nlen + 1;
            while (v < le && (*v == ' ' || *v == '\t')) v++;
            *vlen = (size_t)(le - v);
            return v;
        }
        p = le + 1;
    }
    *vlen = 0;
    return NULL;
}

static int is_down(void) {
    struct stat st;
    return g_down_file && stat(g_down_file, &st) == 0;
}

static void respond(bconn_t *c, int code, const char *ctype, const char *body, size_t blen, int keep_alive) {
    const char *reason = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 503 ? "Service Unavailable" : "Bad Gateway";
    char head[512];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nX-Backend: %s\r\n"
                     "Cache-Control: no-store\r\n%s\r\n",
                     code, reason, ctype, blen, g_name, keep_alive ? "" : "Connection: close\r\n");
    out_append(c, head, (size_t)n);
    out_append(c, body, blen);
    if (!keep_alive) c->close_after = 1;
}

/* Pide la foto JSON al socket UNIX del proxy. */
static char *read_stats(size_t *len) {
    if (!g_stats) return NULL;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", g_stats);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        if (fd >= 0) close(fd);
        return NULL;
    }
    str_t s = {0};
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) s_printf(&s, "%.*s", (int)n, buf);
    close(fd);
    *len = s.len;
    return s.p;
}

static const char *PAGE_STYLE =
    "<style>"
    ":root{--azul:#1f3a5f;--andén:#f2c230;--papel:#f5f3ee;--tinta:#1c1d1f;--gris:#5d6168}"
    "*{box-sizing:border-box}body{margin:0;background:var(--papel);color:var(--tinta);"
    "font:16px/1.55 'Atkinson Hyperlegible','Segoe UI',system-ui,sans-serif}"
    "header{background:var(--azul);color:#fff;padding:28px 24px 22px;border-bottom:10px solid var(--andén)}"
    "header .w,main{max-width:760px;margin:0 auto}"
    "h1{margin:0;font-size:2.2rem;letter-spacing:-.01em}header p{margin:6px 0 0;opacity:.85}"
    "main{padding:28px 24px 48px}"
    ".cartel{display:flex;align-items:center;gap:18px;padding:20px 22px;background:#fff;border-radius:10px;"
    "border-left:14px solid var(--color);box-shadow:0 1px 0 rgba(0,0,0,.06)}"
    ".cartel .via{font-size:.85rem;color:var(--gris)}.cartel .nombre{font-size:2rem;font-weight:700;color:var(--color)}"
    "h2{font-size:1.05rem;margin:34px 0 10px}table{width:100%;border-collapse:collapse;background:#fff;border-radius:10px;overflow:hidden}"
    "th,td{text-align:left;padding:9px 14px;border-bottom:1px solid #e6e3dc;vertical-align:top}"
    "th{font-weight:600;width:42%;color:var(--gris)}td{font-family:ui-monospace,Menlo,Consolas,monospace;font-size:.92rem;word-break:break-all}"
    ".nota{color:var(--gris);font-size:.92rem}.up{color:#2f7d4f;font-weight:600}.down{color:#a23b2a;font-weight:600}"
    "a{color:var(--azul)}footer{max-width:760px;margin:0 auto;padding:0 24px 40px;color:var(--gris);font-size:.85rem}"
    "</style>";

static void page(bconn_t *c, const char *head, size_t hlen, int keep_alive) {
    str_t s = {0};
    s_printf(&s, "<!doctype html><html lang=\"es\"><head><meta charset=\"utf-8\">"
                 "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                 "<title>Andén · proxy inverso en C</title>%s</head><body style=\"--color:%s\">",
             PAGE_STYLE, g_color);
    s_printf(&s, "<header><div class=\"w\"><h1>Andén</h1><p>Proxy inverso en C11 con epoll/kqueue. "
                 "Proyecto de práctica: esta página la sirve un backend de demostración.</p></div></header><main>");
    s_printf(&s, "<div class=\"cartel\"><div><div class=\"via\">Esta petición la atendió el backend</div>"
                 "<div class=\"nombre\">");
    s_html(&s, g_name, strlen(g_name));
    s_printf(&s, "</div></div></div><p class=\"nota\">Recargá la página: el proxy reparte las peticiones "
                 "entre los backends del pool.</p>");

    s_printf(&s, "<h2>Lo que agregó el proxy a tu petición</h2><table>");
    const char *names[] = {"Host", "X-Forwarded-For", "X-Real-IP", "X-Forwarded-Proto"};
    for (int i = 0; i < 4; i++) {
        size_t vl;
        const char *v = header(head, hlen, names[i], &vl);
        s_printf(&s, "<tr><th>%s</th><td>", names[i]);
        if (v) s_html(&s, v, vl);
        else s_printf(&s, "(no vino)");
        s_printf(&s, "</td></tr>");
    }
    s_printf(&s, "</table>");

    s_printf(&s, "<h2>Estado del proxy</h2><div id=\"stats\" class=\"nota\">Cargando…</div>"
                 "<p class=\"nota\">Datos en vivo del socket de estadísticas del proxy "
                 "(<a href=\"/__stats\">JSON</a>), cada 2 segundos.</p></main>"
                 "<footer>Andén es un proyecto de práctica del curso de CodeCrypto Academy.</footer>"
                 "<script>"
                 "function esc(t){return String(t).replace(/[&<>\"']/g,function(c){return'&#'+c.charCodeAt(0)+';'})}"
                 "async function tick(){try{const r=await fetch('/__stats',{cache:'no-store'});const d=await r.json();"
                 "let h='<table><tr><th>Peticiones reenviadas</th><td>'+d.totals.requests+'</td></tr>'"
                 "+'<tr><th>Conexiones abiertas</th><td>'+d.totals.active+'</td></tr>'"
                 "+'<tr><th>Workers / event loop</th><td>'+d.workers.length+' / '+esc(d.io_backend)+'</td></tr>'"
                 "+'<tr><th>Generación de la configuración</th><td>'+d.config_generation+'</td></tr></table>'"
                 "+'<h2>Backends</h2><table><tr><th>Backend</th><td><b>Estado · peticiones</b></td></tr>';"
                 "for(const b of d.backends){const st=b.health==='down'?'<span class=down>caído</span>':'<span class=up>disponible</span>';"
                 "h+='<tr><th>'+esc(b.pool)+' / '+esc(b.name)+'</th><td>'+st+' · '+b.requests+'</td></tr>'}"
                 "document.getElementById('stats').innerHTML=h+'</table>'}catch(e){"
                 "document.getElementById('stats').textContent='Sin datos del proxy ahora.'}}"
                 "tick();setInterval(tick,2000);</script></body></html>");
    respond(c, 200, "text/html; charset=utf-8", s.p, s.len, keep_alive);
    free(s.p);
}

static void handle_request(bconn_t *c, const char *head, size_t hlen, size_t body_len, int keep_alive) {
    g_served++;
    const char *sp = memchr(head, ' ', hlen);
    const char *path = sp ? sp + 1 : "/";
    const char *pe = memchr(path, ' ', hlen - (size_t)(path - head));
    size_t plen = pe ? (size_t)(pe - path) : 1;
    const char *q = memchr(path, '?', plen);
    if (q) plen = (size_t)(q - path);
#define IS(p) (plen == strlen(p) && memcmp(path, p, plen) == 0)

    if (IS("/bench")) {
        respond(c, 200, "text/plain", "ok\n", 3, keep_alive);
    } else if (IS("/big")) {
        long kb = 1024;
        const char *k = q ? strstr(q, "kb=") : NULL;
        if (k) kb = strtol(k + 3, NULL, 10);
        if (kb < 1 || kb > 65536) kb = 1024;
        size_t n = (size_t)kb * 1024;
        char *body = malloc(n);
        if (!body) {
            respond(c, 503, "text/plain", "sin memoria\n", 12, 0);
        } else {
            for (size_t i = 0; i < n; i++) body[i] = (char)('a' + (i * 7 + i / 1024) % 26); /* fijo: se puede verificar */
            respond(c, 200, "application/octet-stream", body, n, keep_alive);
            free(body);
        }
    } else if (IS("/health")) {
        if (is_down()) respond(c, 503, "text/plain", "down\n", 5, keep_alive);
        else respond(c, 200, "text/plain", "ok\n", 3, keep_alive);
    } else if (IS("/__stats")) {
        size_t len = 0;
        char *json = read_stats(&len);
        if (json) respond(c, 200, "application/json", json, len, keep_alive);
        else {
            static const char msg[] = "{\"error\":\"sin acceso a las estadísticas del proxy\"}";
            respond(c, 502, "application/json", msg, sizeof msg - 1, keep_alive);
        }
        free(json);
    } else if (IS("/api")) {
        str_t s = {0};
        s_printf(&s, "{\"backend\":");
        s_json(&s, g_name, strlen(g_name));
        const char *keys[] = {"host", "x-forwarded-for", "x-real-ip", "x-forwarded-proto"};
        for (int i = 0; i < 4; i++) {
            size_t vl;
            const char *v = header(head, hlen, keys[i], &vl);
            s_printf(&s, ",\"%s\":", keys[i]);
            if (v) s_json(&s, v, vl);
            else s_printf(&s, "null");
        }
        s_printf(&s, ",\"body_bytes\":%zu,\"served\":%lu}\n", body_len, g_served);
        respond(c, 200, "application/json", s.p, s.len, keep_alive);
        free(s.p);
    } else if (IS("/") || IS("/index.html")) {
        page(c, head, hlen, keep_alive);
    } else {
        respond(c, 404, "text/plain; charset=utf-8", "No existe.\n", 11, keep_alive);
    }
#undef IS
}

static void conn_free(io_loop_t *loop, bconn_t *c) {
    io_loop_del(loop, c->fd);
    close(c->fd);
    free(c->out);
    free(c);
}

/* Devuelve 1 si la conexión se cerró (y `c` ya no existe). */
static int flush_out(io_loop_t *loop, bconn_t *c) {
    while (c->out_off < c->out_len) {
        ssize_t n = write(c->fd, c->out + c->out_off, c->out_len - c->out_off);
        if (n > 0) c->out_off += (size_t)n;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        else {
            conn_free(loop, c);
            return 1;
        }
    }
    c->out_off = c->out_len = 0;
    if (c->close_after) {
        conn_free(loop, c);
        return 1;
    }
    return 0;
}

static void on_client(io_loop_t *loop, bconn_t *c, uint32_t ev) {
    /* Edge-triggered: si el evento trae lectura y escritura juntas, hay que atender las
     * dos. Volver después de escribir dejaría datos sin leer que nadie vuelve a avisar. */
    if ((ev & IO_WRITE) && flush_out(loop, c)) return;
    if (!(ev & (IO_READ | IO_HUP | IO_ERROR))) return;
    for (;;) {
        ssize_t n = read(c->fd, c->in + c->in_len, IN_CAP - c->in_len);
        if (n > 0) {
            c->in_len += (size_t)n;
        } else if (n == 0) {
            conn_free(loop, c);
            return;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            conn_free(loop, c);
            return;
        }
        /* Atender todas las peticiones completas que haya en el buffer. */
        for (;;) {
            http_request_t req;
            if (c->close_after) break;
            http_status_t st = http_parse_request(c->in, c->in_len, IN_CAP, &req);
            if (st == HTTP_INCOMPLETE) break;
            if (st != HTTP_OK || req.chunked) {
                respond(c, 502, "text/plain", "bad request\n", 12, 0);
                c->in_len = 0;
                break;
            }
            size_t total = req.head_len + (req.content_length > 0 ? (size_t)req.content_length : 0);
            if (total > c->in_len) break; /* falta el cuerpo */
            handle_request(c, c->in, req.head_len, total - req.head_len, req.keep_alive);
            memmove(c->in, c->in + total, c->in_len - total);
            c->in_len -= total;
        }
        if (c->in_len == IN_CAP) { /* cuerpo más grande que el buffer: no es para esta demo */
            respond(c, 502, "text/plain", "too large\n", 10, 0);
            c->in_len = 0;
        }
    }
    (void)flush_out(loop, c);
}

static void on_event(io_loop_t *loop, uint32_t ev, void *udata) {
    bconn_t *c = udata;
    if (!c->is_listener) {
        on_client(loop, c, ev);
        return;
    }
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int fd = accept_nonblocking(c->fd, &ss, &sl);
        if (fd < 0) return;
        bconn_t *nc = calloc(1, sizeof *nc);
        if (!nc) {
            close(fd);
            continue;
        }
        nc->fd = fd;
        io_loop_add(loop, fd, IO_READ | IO_WRITE, nc);
    }
}

int main(int argc, char **argv) {
    const char *port = "9001", *host = "127.0.0.1";
    int opt;
    while ((opt = getopt(argc, argv, "p:n:c:s:d:H:")) != -1) {
        switch (opt) {
        case 'p': port = optarg; break;
        case 'n': g_name = optarg; break;
        case 'c': g_color = optarg; break;
        case 's': g_stats = optarg; break;
        case 'd': g_down_file = optarg; break;
        case 'H': host = optarg; break;
        default:
            fprintf(stderr, "uso: demo_backend -p puerto -n nombre [-c color] [-s stats.sock] [-d archivo_caido] [-H host]\n");
            return 2;
        }
    }
    /* El color se inserta en CSS: solo se acepta #rrggbb. */
    if (strlen(g_color) != 7 || g_color[0] != '#') g_color = "#1f3a5f";
    for (int i = 1; i < 7; i++)
        if (!isxdigit((unsigned char)g_color[i])) g_color = "#1f3a5f";

    signal(SIGPIPE, SIG_IGN);
    frontend_cfg_t f = {0};
    char addr[sizeof f.listen], err[256];
    snprintf(addr, sizeof addr, "%.60s:%.10s", host, port);
    memcpy(f.listen, addr, sizeof addr);
    if (bp_resolve(addr, &f.addr, &f.addrlen, err, sizeof err) != 0) {
        fprintf(stderr, "demo_backend: %s\n", err);
        return 1;
    }
    int lfd = listener_open(&f, err, sizeof err);
    if (lfd < 0) {
        fprintf(stderr, "demo_backend: %s\n", err);
        return 1;
    }
    io_loop_t *loop = io_loop_create(1024);
    bconn_t lst = {.fd = lfd, .is_listener = 1};
    io_loop_add(loop, lfd, IO_READ, &lst);
    fprintf(stderr, "demo_backend «%s» en %s\n", g_name, addr);
    io_loop_run(loop, 1000, on_event, NULL, NULL);
    return 0;
}
