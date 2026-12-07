# Andén: proxy inverso en C11 con epoll / kqueue

[![CI](https://github.com/iosep-orlando/1.5.10-proxy-epoll-kqueue/actions/workflows/ci.yml/badge.svg)](https://github.com/iosep-orlando/1.5.10-proxy-epoll-kqueue/actions/workflows/ci.yml)

Proxy inverso HTTP/1.1 (capa 7) escrito en C11, sin frameworks, programado directamente contra el sistema operativo. Atiende miles de conexiones con un event loop *edge-triggered* por proceso, enruta por el header `Host`, reparte entre backends con tres algoritmos, saca de servicio a los que se caen y recarga la configuración sin cortar conexiones.

- **Rendimiento medido:** 76.463 peticiones/s con **un solo worker** (meta del enunciado: 50.000).
- **Portable:** la misma API sobre `epoll` (Linux) y `kqueue` (macOS/BSD); los tests pasan con las dos.
- **Probado:** 36 tests unitarios (cmocka) + 16 de integración con procesos y sockets reales, también bajo AddressSanitizer y UBSan. Cobertura de líneas: 91,6 %.
- **Demo pública:** https://anden-proxy.onrender.com (plan gratuito de Render: la primera visita tarda unos 50 s en despertar el servicio).

> El enunciado original del curso está en [README-enunciado.md](README-enunciado.md). Andén es un proyecto de práctica de CodeCrypto Academy.

## Arquitectura

![Arquitectura de Andén](docs/arquitectura.png)

```
                 ┌──────────────── master ─────────────────┐       ┌── memoria compartida ──┐
                 │ config TOML · fork de workers · SIGHUP  │──────►│ up/down por backend    │
                 │ hilo de health checks · socket de stats │       │ tablas por generación  │
                 └───────────────┬─────────────────────────┘       │ contadores por worker  │
                                 │ fork()                          └──────────▲─────────────┘
 clientes ──► kernel ──┬──► worker 0 ─┐                                       │ leen
         SO_REUSEPORT  ├──► worker 1 ─┼──► parser → router → balanceo ──► backends (pools)
                       └──► worker N ─┘    (un event loop epoll/kqueue por worker)
```

### Recorrido de una petición

1. **accept:** el kernel elige un worker (`SO_REUSEPORT`); el socket queda no bloqueante.
2. **Parsear la cabecera:** `http_parser` exige una cabecera completa y válida. Responde 400 si está mal formada, 431 si supera 16 KB.
3. **Rutear por `Host`:** dominio exacto → comodín más largo (`*.api.ejemplo.com` antes que `*.ejemplo.com`) → `default` → 502.
4. **Elegir backend:** según el algoritmo del pool, salteando los caídos (health activo) y los que acumularon fallos (health pasivo).
5. **Conectar sin bloquear:** si falla antes de mandar un byte, se reintenta en otro backend (hasta 3). 504 si vence `connect_timeout_ms`.
6. **Bombear bytes** en los dos sentidos con *backpressure*: si un lado no puede escribir, el otro deja de leer.

### Módulos

| Módulo | Archivo | Responsabilidad |
|---|---|---|
| `io_event` | `src/io_event_{epoll,kqueue,common}.c` | API común `io_loop_create/add/mod/del/run/stop` sobre epoll (`EPOLLET`) y kqueue (`EV_CLEAR`) |
| `listener` | `src/listener.c` | Sockets de escucha con `SO_REUSEPORT`, `accept4` en Linux |
| `connection` | `src/connection.c` | Máquina de estados cliente ↔ upstream, reintentos, timeouts, cierre diferido |
| `http_parser` | `src/http_parser.c` | Valida la cabecera, extrae `Host`, reescribe `X-Forwarded-For/Proto` y `X-Real-IP` |
| `router` | `src/router.c` | Tabla hash djb2 (direccionamiento abierto), comodines, `default`, refcount para el cambio en caliente |
| `backend_pool` | `src/backend_pool.c` | `round_robin`, `weighted` (smooth WRR, como nginx), `least_conn`, health pasivo |
| `health` | `src/health.c` | Sondas TCP o HTTP en un hilo del master, umbrales *rise/fall* |
| `config` | `src/config.c` | TOML con tomlc99 (vendorizado en `third_party/`), validación con mensajes claros |
| `shared` | `src/shared.c` | Memoria compartida master ↔ workers |
| `log` | `src/log.c` | Anillo MPSC sin locks de 4096 × 512 B y un hilo escritor |
| `buffer_pool` | `src/buffer_pool.c` | Arena `mmap` de slots de 16 KB con *freelist* |
| `stats` | `src/stats.c` | Snapshot JSON por socket UNIX |
| `worker` / `main` | `src/worker.c`, `src/main.c` | Señales (self-pipe), recarga, apagado ordenado, reemplazo de workers caídos |

## Cómo ejecutarlo

Requisitos: un compilador C11 (gcc o clang), Meson ≥ 1.0, Ninja, pkg-config, Python 3 (tests de integración) y cmocka (tests unitarios).

```bash
# Ubuntu / Debian / WSL
sudo apt install build-essential meson ninja-build pkg-config libcmocka-dev python3
# macOS
brew install meson ninja pkg-config cmocka
```

Compilar y probar:

```bash
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
```

Levantar la demo local (tres backends + el proxy en el puerto 8080):

```bash
scripts/demo-local.sh
curl -H 'Host: web.localhost' localhost:8080/api       # pool web: verde y azul, peso 3:1
curl -H 'Host: x.api.localhost' localhost:8080/api     # comodín → pool api (naranja)
```

Otras operaciones:

```bash
./build/proxy -c config/proxy.toml -t          # solo validar la configuración
kill -HUP "$(pgrep -o -f 'proxy -c')"          # recargar sin cortar conexiones
python3 -c "import socket;s=socket.socket(socket.AF_UNIX);s.connect('/tmp/proxy.sock');print(s.recv(65536).decode())"   # estadísticas
```

Variantes de compilación (las mismas que corre el CI):

```bash
meson setup build-kq -Dio_backend=kqueue                                  # kqueue (nativo en macOS, libkqueue en Linux)
meson setup build-asan -Db_sanitize=address,undefined -Db_lundef=false    # sanitizers
meson setup build-cov -Db_coverage=true && meson test -C build-cov && gcovr -r . --filter src/ build-cov
```

## Configuración

Ejemplo completo y comentado en [`config/proxy.toml`](config/proxy.toml).

| Sección | Clave | Por defecto | Qué hace |
|---|---|---|---|
| `[global]` | `workers` | 0 | Procesos worker (0 = uno por CPU); `-w` lo pisa |
| | `max_connections` | 10000 | Conexiones simultáneas por worker |
| | `idle_timeout_ms` | 60000 | Cierra conexiones sin tráfico en ningún sentido |
| | `connect_timeout_ms` | 3000 | Plazo para conectar al backend (luego, 504) |
| | `stats_socket` | — | Ruta del socket UNIX de estadísticas |
| | `log_level`, `access_log` | `info`, `false` | Nivel de log y una línea por petición |
| `[[frontend]]` | `name`, `listen`, `proto` | — | Puerto de escucha; `proto = "https"` si hay un TLS delante (se informa en `X-Forwarded-Proto`) |
| `[[pool]]` | `name`, `balance` | `round_robin` | `round_robin`, `weighted` o `least_conn` |
| | `max_fails`, `fail_timeout_ms` | 3, 10000 | Health pasivo: tras N fallos seguidos, fuera durante ese tiempo |
| | `health_check` | sin sondas | `{ type = "tcp" \| "http", path, interval_ms, timeout_ms, rise, fall }`; por defecto 2000 ms, 1000 ms, 2 y 3 |
| `[[pool.backend]]` | `address`, `weight`, `name` | peso 1 | Un backend `ip:puerto` |
| `[[route]]` | `host`, `pool` | — | `host` exacto, `*.dominio` o `default` |

## Benchmark

`bench/bench_proxy.sh build-rel 30 1` corre los tres escenarios del enunciado con `wrk` contra el proxy (build `release`) delante de un backend de demostración, fijando procesos a núcleos con `taskset`.

Máquina: contenedor Linux x86-64 con **2 vCPU**. El proxy (1 worker) y el backend comparten un núcleo; `wrk` usa el otro.

| Escenario | Peticiones/s | Latencia media | Errores |
|---|---|---|---|
| `wrk -t4 -c400 -d30s` | **68.260** | 5,82 ms | 0 |
| `wrk -t4 -c200 -d30s` | **78.754** | 2,57 ms | 0 |
| `wrk -t2 -c100 -d30s` | **76.463** | 1,26 ms | 0 |

Referencia: el backend solo, sin proxy, da 168.000–172.000 peticiones/s en el mismo núcleo. La meta de 50.000 se supera en los tres escenarios **con un solo worker y medio núcleo efectivo**; con un worker por núcleo en una máquina dedicada el techo lo pone el backend, no el proxy.

## Tests

| Suite | Cantidad | Qué cubre |
|---|---|---|
| `http_parser` | 10 | Cabeceras incompletas y gigantes, `Host` faltante o repetido, CL + TE, CL duplicado, TE desconocido, reescritura de `X-Forwarded-*`, normalización de `Host` (mayúsculas, puerto, IPv6) |
| `router` | 7 | Exacto, comodín más específico, `default`, rutas inválidas, crecimiento de la tabla, refcount, valores de djb2 |
| `backend_pool` | 7 | Distribución exacta de smooth WRR (5:1:1), `least_conn`, health pasivo y recuperación |
| `config` | 4 | Config válida, errores con mensaje, valores por defecto |
| `buffer_pool` | 3 | Agotamiento, reutilización, límites |
| `io_event` | 5 | Lectura/escritura edge-triggered, `mod`, `del`, `stop` (se corre con epoll y con kqueue) |
| integración | 16 | Procesos reales: reparto, rutas, *headers*, keep-alive y *pipelining*, subida de 5 MB, descarga de 16 MB con cliente lento, 400/431/502/504, health activo, reintento, recarga en caliente (y recarga rota descartada), estadísticas, apagado ordenado sin errores en el log |

El test de integración termina revisando el log del proxy: falla si aparece un `[ERROR]` inesperado o una marca de sanitizer.

**CI** ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)): gcc y clang con `-Werror`, kqueue sobre libkqueue 2.7.0 en Linux, ASan + UBSan, cobertura con `gcovr` (falla por debajo del 85 %), `cppcheck` y la imagen Docker con una prueba de humo. El kqueue nativo de macOS está en un workflow aparte ([`.github/workflows/macos.yml`](.github/workflows/macos.yml)) que se lanza a mano, porque GitHub tiene pocas Mac disponibles y un trabajo puede quedar en cola hasta cancelarse sin llegar a correr. [`.gitlab-ci.yml`](.gitlab-ci.yml) replica los trabajos principales; el GitLab del curso no tiene runners, por eso la ejecución real está en GitHub Actions.

## Decisiones de arquitectura (ADR)

### ADR-01 · Procesos con `SO_REUSEPORT` en lugar de hilos
- **Contexto:** hay que usar todos los núcleos. Con hilos, el router, los pools y los buffers serían compartidos y necesitarían locks en el camino caliente.
- **Decisión:** un master y N workers creados con `fork()`; cada worker abre su propio socket de escucha con `SO_REUSEPORT` y el kernel reparte las conexiones.
- **Consecuencias:** cero locks por petición; si un worker muere, el master lo reemplaza y los demás siguen atendiendo. El costo es que el estado común (salud de backends, contadores) tiene que vivir en memoria compartida (ADR-04). Con 1 worker ya se alcanzan 76.463 req/s, así que la escala por núcleo es casi lineal hasta que satura el backend.

### ADR-02 · Edge-triggered (`EPOLLET` / `EV_CLEAR`)
- **Contexto:** en modo *level-triggered* el kernel repite el aviso mientras quede algo por leer; con miles de conexiones eso son despertares de más.
- **Decisión:** modo *edge-triggered*. Cada conexión guarda cuatro banderas (`c_rd`, `c_wr`, `u_rd`, `u_wr`) y la función `pump()` lee y escribe hasta `EAGAIN`.
- **Consecuencias:** un aviso por cambio de estado; a cambio, olvidarse de drenar cuelga la conexión. Ese error apareció de verdad en el backend de demo (ver *Uso de IA*) y lo cubren los tests de *pipelining* y de cliente lento.

### ADR-03 · Una API y dos implementaciones, elegidas en Meson
- **Contexto:** epoll y kqueue tienen modelos distintos (un registro por fd con máscara contra un filtro por dirección).
- **Decisión:** `include/io_event.h` define seis funciones; `io_event_epoll.c` e `io_event_kqueue.c` las implementan; la opción `io_backend` (auto/epoll/kqueue) elige cuál compilar. En kqueue se manda **un cambio por llamada** a `kevent` y se borra con `EV_DELETE` el filtro que no interesa.
- **Consecuencias:** el resto del código no sabe en qué sistema corre (cero `#ifdef` fuera de `listener.c`). Para probar kqueue en Linux se usa libkqueue: la 2.3.1 de Ubuntu rechazaba lectura y escritura sobre el mismo fd, por eso el CI compila la 2.7.0. Los 52 tests pasan con las dos implementaciones.

### ADR-04 · Memoria compartida con doble tabla por generación
- **Contexto:** el hilo de health del master tiene que avisar a N workers qué backend está caído, y la lista de backends cambia al recargar.
- **Decisión:** una región `mmap(MAP_SHARED)` con dos tablas de backends; cada recarga escribe la tabla de la generación siguiente (paridad) y la publica con un atómico. Cada worker lee el estado `up` con una carga atómica.
- **Consecuencias:** leer la salud de un backend cuesta una lectura de memoria, sin mensajes ni syscalls. Las dos tablas permiten que un worker que todavía no recargó siga leyendo la generación vieja sin que se la pisen.

### ADR-05 · Las sondas activas las hace el master, no cada worker
- **Contexto:** si cada worker sondeara, con 8 workers cada backend recibiría 8 veces más sondas.
- **Decisión:** un solo hilo en el master, con umbrales *rise/fall*; el health pasivo (`max_fails`) sí lo lleva cada worker con lo que ve.
- **Consecuencias:** una sonda por backend e intervalo, sin importar N. Con la config de ejemplo (2 s × `fall` 2 + 0,5 s de timeout) un backend caído sale de servicio en ≤ 4,5 s; mientras tanto el health pasivo y el reintento (ADR-08) evitan que el cliente vea el error.

### ADR-06 · Pool de buffers de 16 KB, tres por conexión
- **Contexto:** hacer `malloc`/`free` por petición fragmenta la memoria y suma latencia.
- **Decisión:** una arena `mmap` por worker con `max_connections × 3` slots de 16 KB (cabecera del cliente, cliente → backend y backend → cliente) y una *freelist*.
- **Consecuencias:** cero `malloc` en el camino caliente y un tope de memoria conocido: 48 KB por conexión. Con 10.000 conexiones son 480 MB de espacio *reservado*, pero `mmap` anónimo solo ocupa RAM en las páginas que se tocan. 16 KB también fija el límite de la cabecera (431 si se pasa), el mismo orden que nginx (8–32 KB).

### ADR-07 · Parser estricto contra *request smuggling*
- **Contexto:** si el proxy y el backend interpretan distinto dónde termina un cuerpo, un atacante puede "contrabandear" una segunda petición.
- **Decisión:** 400 ante `Content-Length` y `Transfer-Encoding` juntos, `Content-Length` repetidos con valores distintos, `Transfer-Encoding` que no sea `chunked`, espacio antes de los dos puntos, o HTTP/1.1 sin `Host`. `X-Real-IP` y `X-Forwarded-Proto` del cliente se **reemplazan**; `X-Forwarded-For` se **agrega**.
- **Consecuencias:** se rechazan pedidos raros que algún cliente viejo podría mandar, a cambio de que el backend nunca vea una cabecera ambigua ni una IP falsificada. El parser tiene 100 % de líneas cubiertas.

### ADR-08 · Reintentar solo si no se mandó ni un byte
- **Contexto:** un backend recién caído hace fallar el `connect`; reintentar un POST ya enviado podría duplicarlo.
- **Decisión:** se reintenta en otro backend del pool (hasta `min(3, tamaño del pool)` veces) solo mientras nada se haya reenviado; después de eso, el error se devuelve al cliente.
- **Consecuencias:** un backend muerto no se nota (test 12) y nunca se repite una petición no idempotente.

### ADR-09 · Ruteo por conexión y cuerpos *chunked* en modo túnel
- **Contexto:** re-rutear cada petición de una conexión keep-alive obliga a re-encuadrar todos los cuerpos, incluidos los *chunked*.
- **Decisión:** la ruta se decide con la primera petición. Si llega otro `Host` por la misma conexión, se responde lo pendiente y se cierra (el cliente reabre). Los cuerpos con `Content-Length` se cuentan; con *chunked* la conexión pasa a túnel hasta que se cierre.
- **Consecuencias:** el camino caliente es un `read`/`write` sin parsear cuerpos; la subida de 5 MB pasa entera. El costo es una conexión extra en el caso raro de un cliente que mezcla dominios.

### ADR-10 · Cierre diferido (*lingering close*) de 2 s
- **Contexto:** al responder 431 con datos todavía sin leer, `close()` mandaba un RST y el cliente perdía la respuesta.
- **Decisión:** `shutdown(SHUT_WR)`, seguir leyendo y descartando hasta 2 s, recién entonces `close()`.
- **Consecuencias:** el cliente siempre recibe el código de error; una conexión de error ocupa su slot como mucho 2 s más.

### ADR-11 · Log asíncrono que descarta antes que bloquear
- **Contexto:** escribir el log desde el event loop bloquea a todas las conexiones del worker si el disco tarda.
- **Decisión:** anillo MPSC sin locks de 4096 entradas × 512 B (2 MB por proceso) y un hilo escritor; si el anillo está lleno, el mensaje se descarta y se cuenta en las estadísticas (`log_dropped`).
- **Consecuencias:** el event loop nunca espera al disco. En el benchmark con `access_log` apagado el contador quedó en 0.

### ADR-12 · Demo pública solo HTTP, con el TLS de Render
- **Contexto:** el enunciado menciona `:443`; implementar TLS en el proxy suma OpenSSL, certificados y un modelo de lectura distinto (`SSL_read` puede pedir escritura).
- **Decisión:** el proxy habla HTTP. En Render el TLS lo termina la plataforma y el frontend se declara `proto = "https"` para informar bien `X-Forwarded-Proto`.
- **Consecuencias:** la demo es HTTPS para el visitante sin código criptográfico propio. Terminar TLS en el proxy queda en *Posibles mejoras*.

## Uso de IA

Usé Claude (Anthropic) como par de programación: para discutir el diseño, escribir borradores de módulos y tests, y revisar fallos. Todo se compiló con `-Werror`, se probó con sanitizers y se revisó a mano. Estos son errores reales que aparecieron en el camino y cómo se encontraron:

- **libkqueue 2.3.1 incompatible:** rechazaba `EV_ADD|EV_DISABLE`, varios cambios en una sola llamada a `kevent` y lectura + escritura en el mismo fd. Lo detectaron los tests de `io_event` con `-Dio_backend=kqueue`. Solución: un cambio por llamada, `EV_DELETE`, y libkqueue 2.7.0.
- **Bug de edge-triggered en el backend de demo:** si llegaban `IO_WRITE` e `IO_READ` juntos, solo se atendía la escritura y la petición siguiente quedaba sin leer para siempre. Lo destapó el test de *pipelining*.
- **Respuesta de error encima de otra en curso:** un timeout en mitad de una respuesta escribía un 504 sobre bytes ya enviados. Ahora, en estado `PROXYING`, solo se marca `close_after_flush`.
- **Evento viejo de kqueue tras un reintento:** el aviso del socket anterior se confundía con el nuevo; se confirma la conexión con `getpeername()`.
- **El timeout de inactividad ignoraba las escrituras:** una descarga larga a un cliente lento se cortaba. Lo encontró el test de 16 MB con pausa.
- **El 431 llegaba como RST:** origen del ADR-10.
- **Lectura fuera de límites en las estadísticas:** el JSON podía crecer entre medir y escribir. Lo encontró AddressSanitizer de forma intermitente; tras el arreglo, 8 de 8 corridas seguidas limpias.
- **Apagado demorado por conexiones quietas:** al recibir SIGTERM, un worker esperaba hasta 10 s a cualquier conexión abierta, aunque fuera un keep-alive sin peticiones. Ahora una conexión sin tráfico tiene 1 s durante el apagado (como nginx) y el test 99 lo verifica dejando una abierta a propósito. Apareció cuando el trabajo de ASan del CI superó el plazo de apagado; en ese mismo trabajo se quitó `abort_on_error`, porque un `abort()` bajo ASan en los runners de Ubuntu puede quedar retenido por el volcado de memoria, y el test ya detecta los informes de los sanitizers en el log.
- **Truncamientos** de `snprintf` en direcciones y en `sun_path`, señalados por `-Wformat-truncation` con `-Werror`.
- Varios errores en el propio *harness* de tests (bytes de *pipelining* que se perdían, un test de cliente lento poco realista). Que el test falle no siempre significa que el código está mal.

## Despliegue

La demo pública corre en **Render** con Docker:

- [`Dockerfile`](Dockerfile): compila en una etapa (`debian:trixie-slim`, build `release`) y copia solo los dos binarios a la imagen final, que corre como usuario sin privilegios.
- [`deploy/entrypoint.sh`](deploy/entrypoint.sh): pone el `$PORT` de Render en la config, arranca los backends *verde* y *azul* y deja al proxy como PID 1 (recibe el SIGTERM y apaga ordenado).
- [`deploy/render.toml`](deploy/render.toml): 1 worker (el plan gratuito tiene una fracción de CPU), pool `web` en round robin con health HTTP.
- [`render.yaml`](render.yaml): *Blueprint* de Render. En el panel: **New → Blueprint**, elegir este repo de GitHub y confirmar.

La página de la demo muestra qué backend atendió la petición (recargá y alterna), los headers que agregó el proxy y las estadísticas en vivo del socket del proxy.

Probarlo con la imagen local:

```bash
docker build -t anden-proxy .
docker run --rm -p 10000:10000 anden-proxy
# http://localhost:10000/
```

## Posibles mejoras

- Terminar TLS en el proxy (OpenSSL o rustls-ffi) con SNI para elegir certificado por dominio.
- Re-encuadrar cuerpos *chunked* para poder rutear petición por petición en conexiones keep-alive.
- `splice()` en Linux para copiar entre sockets sin pasar por espacio de usuario.
- Métricas en formato Prometheus además del JSON.
- HTTP/2 hacia los clientes.

## Licencia

Código propio bajo licencia MIT. `third_party/tomlc99` conserva su licencia MIT original ([LICENSE](third_party/tomlc99/LICENSE)).
