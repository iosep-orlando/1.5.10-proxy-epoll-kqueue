/*
 * http_parser: lo justo de HTTP/1.x para un proxy L7.
 *
 * No construye un árbol de headers: recorre la cabecera una vez y se queda
 * con lo que el proxy necesita para decidir y reenviar:
 *   - Host (normalizado: minúsculas, sin puerto ni punto final) para el router,
 *   - el largo del cuerpo (Content-Length) o si es chunked,
 *   - si el cliente pidió cerrar la conexión.
 * La reescritura agrega X-Forwarded-For / X-Forwarded-Proto / X-Real-IP.
 */
#ifndef HTTP_PARSER_H
#define HTTP_PARSER_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define HTTP_HOST_MAX 256

typedef enum {
    HTTP_OK = 0,
    HTTP_INCOMPLETE = -1, /* falta recibir el resto de la cabecera */
    HTTP_BAD = -2,        /* petición malformada o ambigua: 400 */
    HTTP_TOO_LARGE = -3,  /* la cabecera no entra en el buffer: 431 */
} http_status_t;

typedef struct {
    size_t head_len;           /* bytes de la cabecera, incluido el \r\n\r\n final */
    char host[HTTP_HOST_MAX];  /* "" si no vino Host (HTTP/1.0) */
    size_t host_len;
    int64_t content_length;    /* -1 si no hay Content-Length */
    int chunked;               /* Transfer-Encoding: chunked */
    int keep_alive;            /* 1 si la conexión sigue abierta después de esta petición */
    int version_minor;         /* HTTP/1.<n> */
} http_request_t;

/* Datos que agrega el proxy al reenviar. */
typedef struct {
    const char *client_ip; /* p. ej. "203.0.113.7" */
    const char *proto;     /* "http" o "https" */
} http_forward_t;

/* Busca el final de la cabecera. Devuelve su largo (con \r\n\r\n) o 0 si aún no llegó. */
size_t http_head_length(const char *buf, size_t len);

/* Analiza la cabecera de una petición. `cap` es el tamaño del buffer: si la
 * cabecera no terminó y el buffer está lleno, devuelve HTTP_TOO_LARGE. */
http_status_t http_parse_request(const char *buf, size_t len, size_t cap, http_request_t *req);

/* Copia la cabecera a `out` reescribiendo los headers de reenvío:
 *   X-Forwarded-For   se agrega la IP del cliente al final (o se crea),
 *   X-Real-IP         se reemplaza por la IP del cliente,
 *   X-Forwarded-Proto se reemplaza por fwd->proto.
 * Los dos últimos se reemplazan para que un cliente no pueda falsificarlos.
 * Devuelve los bytes escritos, o -1 si no entran en out_cap. */
ssize_t http_rewrite_head(const char *head, size_t head_len, const http_forward_t *fwd, char *out, size_t out_cap);

/* Normaliza un Host: minúsculas, sin ":puerto", sin punto final. Devuelve el largo. */
size_t http_normalize_host(const char *in, size_t len, char *out, size_t cap);

#endif
