#!/usr/bin/env python3
"""Pruebas de integración del proxy: procesos reales, sockets reales.

    python3 tests/integration_test.py build/proxy build/demo_backend

Levanta tres demo_backend y el proxy con una configuración propia en puertos
libres, y recorre lo que pide el enunciado: enrutamiento por Host, balanceo,
headers X-Forwarded-*, keep-alive, cuerpos grandes en los dos sentidos,
errores 400/431/502/504, health checks activos y pasivos, recarga con SIGHUP
sin cortar conexiones, estadísticas y apagado ordenado.

Solo usa la biblioteca estándar de Python.
"""

import hashlib
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

PROXY = BACKEND = None
TMP = tempfile.mkdtemp(prefix="proxy-it-")


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"nadie escucha en {port}")


def raw(port, data, read_until_close=True, timeout=5.0):
    """Manda bytes crudos y devuelve todo lo que responda hasta que cierre."""
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        s.sendall(data)
        chunks = []
        while read_until_close:
            b = s.recv(65536)
            if not b:
                break
            chunks.append(b)
        return b"".join(chunks)


_pending = {}  # bytes ya recibidos de cada socket que pertenecen a la próxima respuesta


def read_response(sock):
    """Lee UNA respuesta HTTP con Content-Length de un socket keep-alive.
    Lo que sobra (la respuesta siguiente, con pipelining) se guarda para la próxima llamada."""
    buf = _pending.pop(id(sock), b"")
    while b"\r\n\r\n" not in buf:
        b = sock.recv(65536)
        if not b:
            return None, None, buf
        buf += b
    head, rest = buf.split(b"\r\n\r\n", 1)
    lines = head.decode("latin-1").split("\r\n")
    status = int(lines[0].split()[1])
    headers = {k.lower(): v.strip() for k, v in (l.split(":", 1) for l in lines[1:])}
    length = int(headers.get("content-length", "0"))
    while len(rest) < length:
        b = sock.recv(65536)
        if not b:
            break
        rest += b
    if len(rest) > length:
        _pending[id(sock)] = rest[length:]
    return status, headers, rest[:length]


def get(port, path="/api", host="web.test", extra=b"", method="GET", body=b""):
    req = (f"{method} {path} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n").encode() + extra
    if body:
        req += f"Content-Length: {len(body)}\r\n".encode()
    req += b"\r\n" + body
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall(req)
        return read_response(s)


def api(port, **kw):
    status, headers, body = get(port, **kw)
    assert status == 200, (status, body)
    return json.loads(body)


def stats(path):
    with socket.socket(socket.AF_UNIX) as s:
        s.connect(path)
        data = b""
        while True:
            b = s.recv(65536)
            if not b:
                break
            data += b
    return json.loads(data)


class SinkBackend(threading.Thread):
    """Backend en Python que cuenta los bytes de cuerpo recibidos (para subidas grandes)."""

    def __init__(self):
        super().__init__(daemon=True)
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]

    def run(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        with c:
            buf = b""
            while b"\r\n\r\n" not in buf:
                b = c.recv(65536)
                if not b:
                    return
                buf += b
            head, rest = buf.split(b"\r\n\r\n", 1)
            length = 0
            for line in head.split(b"\r\n")[1:]:
                k, v = line.split(b":", 1)
                if k.strip().lower() == b"content-length":
                    length = int(v)
            h = hashlib.sha256(rest)
            got = len(rest)
            while got < length:
                b = c.recv(65536)
                if not b:
                    break
                h.update(b)
                got += len(b)
            body = json.dumps({"received": got, "sha256": h.hexdigest()}).encode()
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % len(body) + body)


class ProxyTest(unittest.TestCase):
    procs = []

    @classmethod
    def setUpClass(cls):
        cls.port = free_port()
        cls.b = {name: free_port() for name in ("verde", "azul", "api")}
        cls.sock = os.path.join(TMP, "stats.sock")
        cls.down = os.path.join(TMP, "verde.down")
        cls.cfg = os.path.join(TMP, "proxy.toml")
        cls.sink = SinkBackend()
        cls.sink.start()
        # Un backend que nunca acepta: backlog lleno, el connect() queda colgado (para el 504).
        cls.blackhole = socket.socket()
        cls.blackhole.bind(("127.0.0.1", 0))
        cls.blackhole.listen(0)
        cls.hole_port = cls.blackhole.getsockname()[1]
        cls.hole_fill = []
        for _ in range(4):
            s = socket.socket()
            s.setblocking(False)
            try:
                s.connect(("127.0.0.1", cls.hole_port))
            except BlockingIOError:
                pass
            cls.hole_fill.append(s)

        for name, port in cls.b.items():
            args = [BACKEND, "-p", str(port), "-n", name, "-s", cls.sock]
            if name == "verde":
                args += ["-d", cls.down]
            cls.procs.append(subprocess.Popen(args, stderr=subprocess.DEVNULL))
        for port in cls.b.values():
            wait_port(port)
        cls.write_config()
        cls.proxy = subprocess.Popen([PROXY, "-c", cls.cfg], stderr=open(os.path.join(TMP, "proxy.log"), "w"))
        wait_port(cls.port)
        time.sleep(0.3)

    @classmethod
    def write_config(cls, extra_routes=""):
        with open(cls.cfg, "w") as f:
            f.write(f"""
[global]
workers = 1
stats_socket = "{cls.sock}"
connect_timeout_ms = 400
idle_timeout_ms = 3000
log_level = "info"

[[frontend]]
listen = "127.0.0.1:{cls.port}"

[[pool]]
name = "web"
health_check = {{ type = "http", path = "/health", interval_ms = 200, timeout_ms = 200, rise = 1, fall = 1 }}
  [[pool.backend]]
  address = "127.0.0.1:{cls.b['verde']}"
  name = "verde"
  [[pool.backend]]
  address = "127.0.0.1:{cls.b['azul']}"
  name = "azul"

[[pool]]
name = "api"
balance = "least_conn"
  [[pool.backend]]
  address = "127.0.0.1:{cls.b['api']}"
  name = "api"

[[pool]]
name = "sink"
  [[pool.backend]]
  address = "127.0.0.1:{cls.sink.port}"

[[pool]]
name = "agujero"
  [[pool.backend]]
  address = "127.0.0.1:{cls.hole_port}"

[[route]]
host = "api.test"
pool = "api"
[[route]]
host = "*.web.test"
pool = "web"
[[route]]
host = "web.test"
pool = "web"
[[route]]
host = "sink.test"
pool = "sink"
[[route]]
host = "agujero.test"
pool = "agujero"
{extra_routes}
""")

    @classmethod
    def tearDownClass(cls):
        if cls.proxy.poll() is None:
            cls.proxy.terminate()
            cls.proxy.wait(10)
        for p in cls.procs:
            p.terminate()
            p.wait(5)
        for s in cls.hole_fill:
            s.close()
        cls.blackhole.close()

    # ---- enrutamiento y balanceo ----------------------------------------------------------

    def test_01_round_robin_entre_backends(self):
        vistos = [api(self.port)["backend"] for _ in range(6)]
        self.assertEqual(sorted(set(vistos)), ["azul", "verde"])
        self.assertEqual(vistos.count("verde"), 3)  # un worker: alterna exacto

    def test_02_host_exacto_comodin_y_sin_ruta(self):
        self.assertEqual(api(self.port, host="API.test:8080")["backend"], "api")  # mayúsculas y puerto
        self.assertIn(api(self.port, host="a.b.web.test")["backend"], ("verde", "azul"))
        status, _, body = get(self.port, host="desconocido.test")
        self.assertEqual(status, 502)  # sin ruta default
        self.assertIn(b"No hay un servidor", body)

    def test_03_headers_forwarded_y_antisuplantacion(self):
        d = api(self.port, extra=b"X-Forwarded-For: 10.0.0.9\r\nX-Real-IP: 6.6.6.6\r\nX-Forwarded-Proto: https\r\n")
        self.assertEqual(d["x-forwarded-for"], "10.0.0.9, 127.0.0.1")  # se agrega al final
        self.assertEqual(d["x-real-ip"], "127.0.0.1")  # se reemplaza
        self.assertEqual(d["x-forwarded-proto"], "http")
        self.assertEqual(d["host"], "web.test")

    # ---- keep-alive y cuerpos ---------------------------------------------------------------

    def test_04_keep_alive_y_peticiones_encadenadas(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as s:
            for _ in range(3):  # tres peticiones por la misma conexión
                s.sendall(b"GET /api HTTP/1.1\r\nHost: api.test\r\n\r\n")
                status, _, body = read_response(s)
                self.assertEqual(status, 200)
            # pipelining: tres de una sola vez; cada una recibe su X-Forwarded-For
            s.sendall(b"GET /api HTTP/1.1\r\nHost: api.test\r\n\r\n" * 3)
            for _ in range(3):
                status, _, body = read_response(s)
                self.assertEqual(json.loads(body)["x-forwarded-for"], "127.0.0.1")

    def test_05_post_con_cuerpo(self):
        cuerpo = b"x" * 10000
        d = api(self.port, host="api.test", method="POST", body=cuerpo)
        self.assertEqual(d["body_bytes"], 10000)

    def test_06_subida_grande_pasa_entera(self):
        cuerpo = os.urandom(5 * 1024 * 1024)  # 5 MB: 320 veces el buffer de 16 KB
        status, _, body = get(self.port, path="/up", host="sink.test", method="POST", body=cuerpo)
        self.assertEqual(status, 200)
        d = json.loads(body)
        self.assertEqual(d["received"], len(cuerpo))
        self.assertEqual(d["sha256"], hashlib.sha256(cuerpo).hexdigest())

    def test_07_descarga_grande_con_cliente_que_frena(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=10) as s:
            s.sendall(b"GET /big?kb=16384 HTTP/1.1\r\nHost: api.test\r\nConnection: close\r\n\r\n")
            # 16 MB y el cliente sin leer 1,5 s: se llenan los buffers del kernel y el proxy
            # tiene que dejar de leer del backend (contrapresión) en vez de acumular en memoria.
            time.sleep(1.5)
            vivos = stats(self.sock)["totals"]["active"]
            status, _, body = read_response(s)
        self.assertEqual(status, 200)
        self.assertGreaterEqual(vivos, 1)  # seguía abierta mientras el cliente no leía
        self.assertEqual(len(body), 16384 * 1024)
        esperado = bytes(ord("a") + (i * 7 + i // 1024) % 26 for i in range(16384 * 1024))
        self.assertEqual(hashlib.sha256(body).digest(), hashlib.sha256(esperado).digest())

    # ---- errores ----------------------------------------------------------------------------

    def test_08_peticiones_invalidas(self):
        self.assertTrue(raw(self.port, b"GET / HTTP/1.1\r\n\r\n").startswith(b"HTTP/1.1 400"))  # sin Host
        smuggling = b"POST / HTTP/1.1\r\nHost: web.test\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n"
        self.assertTrue(raw(self.port, smuggling).startswith(b"HTTP/1.1 400"))
        enorme = b"GET / HTTP/1.1\r\nHost: web.test\r\nX-Relleno: " + b"a" * 20000 + b"\r\n\r\n"
        self.assertTrue(raw(self.port, enorme).startswith(b"HTTP/1.1 431"))

    def test_09_backend_que_no_acepta_da_504(self):
        t0 = time.time()
        status, _, _ = get(self.port, host="agujero.test")
        self.assertEqual(status, 504)
        self.assertLess(time.time() - t0, 3)  # connect_timeout_ms = 400

    def test_10_otro_host_en_la_misma_conexion_la_cierra(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as s:
            s.sendall(b"GET /api HTTP/1.1\r\nHost: api.test\r\n\r\n")
            self.assertEqual(read_response(s)[0], 200)
            s.sendall(b"GET /api HTTP/1.1\r\nHost: web.test\r\n\r\n")
            self.assertEqual(s.recv(100), b"")  # cerrada: el cliente reabre y se enruta de nuevo

    # ---- health checks -----------------------------------------------------------------------

    def test_11_health_activo_saca_y_reincorpora(self):
        open(self.down, "w").close()
        try:
            time.sleep(0.8)
            vistos = {api(self.port)["backend"] for _ in range(6)}
            self.assertEqual(vistos, {"azul"})
            b = {x["name"]: x["health"] for x in stats(self.sock)["backends"]}
            self.assertEqual(b["verde"], "down")
        finally:
            os.remove(self.down)
        time.sleep(0.8)
        self.assertIn("verde", {api(self.port)["backend"] for _ in range(6)})

    def test_12_backend_muerto_se_reintenta_en_otro(self):
        verde = self.procs[0]
        verde.terminate()
        verde.wait(5)
        try:
            # Antes de que el health check lo note, el reintento ya evita el 502.
            for _ in range(6):
                self.assertEqual(api(self.port)["backend"], "azul")
        finally:
            self.procs[0] = subprocess.Popen(
                [BACKEND, "-p", str(self.b["verde"]), "-n", "verde", "-s", self.sock, "-d", self.down],
                stderr=subprocess.DEVNULL)
            wait_port(self.b["verde"])
            time.sleep(0.6)

    # ---- recarga ------------------------------------------------------------------------------

    def test_13_recarga_sin_cortar_conexiones(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as viva:
            viva.sendall(b"GET /api HTTP/1.1\r\nHost: api.test\r\n\r\n")
            self.assertEqual(read_response(viva)[0], 200)
            gen = stats(self.sock)["config_generation"]
            self.write_config('[[route]]\nhost = "nueva.test"\npool = "api"\n')
            self.proxy.send_signal(signal.SIGHUP)
            time.sleep(0.5)
            self.assertEqual(stats(self.sock)["config_generation"], gen + 1)
            self.assertEqual(api(self.port, host="nueva.test")["backend"], "api")  # ruta nueva
            viva.sendall(b"GET /api HTTP/1.1\r\nHost: api.test\r\n\r\n")  # la conexión vieja sigue
            self.assertEqual(read_response(viva)[0], 200)

    def test_14_recarga_rota_se_descarta(self):
        gen = stats(self.sock)["config_generation"]
        with open(self.cfg, "a") as f:
            f.write("esto no es = toml =\n")
        self.proxy.send_signal(signal.SIGHUP)
        time.sleep(0.4)
        self.assertEqual(stats(self.sock)["config_generation"], gen)
        self.assertEqual(api(self.port, host="api.test")["backend"], "api")
        self.write_config('[[route]]\nhost = "nueva.test"\npool = "api"\n')

    # ---- estadísticas y apagado -----------------------------------------------------------------

    def test_15_estadisticas(self):
        s = stats(self.sock)
        self.assertIn(s["io_backend"], ("epoll", "kqueue"))
        self.assertEqual(len(s["workers"]), 1)
        self.assertGreater(s["totals"]["requests"], 20)
        self.assertGreater(s["totals"]["responses"]["400"], 0)
        self.assertGreater(s["totals"]["responses"]["502"], 0)
        self.assertGreater(s["totals"]["responses"]["504"], 0)
        self.assertEqual({b["pool"] for b in s["backends"]}, {"web", "api", "sink", "agujero"})

    def test_99_apagado_ordenado(self):
        # Una conexión keep-alive quieta no debe retener el apagado: se le da 1 s (DRAIN_IDLE_MS).
        quieta = socket.create_connection(("127.0.0.1", self.port))
        quieta.sendall(b"GET /api HTTP/1.1\r\nHost: web.test\r\n\r\n")
        read_response(quieta)
        t0 = time.monotonic()
        self.proxy.send_signal(signal.SIGTERM)
        try:
            rc = self.proxy.wait(20)
        except subprocess.TimeoutExpired:
            rc = "sigue vivo"
        if rc != 0:  # para poder diagnosticarlo en el CI
            with open(os.path.join(TMP, "proxy.log")) as f:
                sys.stderr.write("---- proxy.log (final) ----\n" + "".join(f.readlines()[-40:]))
        print(f"apagado en {time.monotonic() - t0:.2f} s", file=sys.stderr)
        self.assertEqual(rc, 0)
        self.assertLess(time.monotonic() - t0, 8, "el apagado esperó a una conexión sin tráfico")
        quieta.close()
        self.assertFalse(os.path.exists(self.sock))
        with open(os.path.join(TMP, "proxy.log")) as f:
            log = f.read()
        errores = [l for l in log.splitlines() if "[ERROR]" in l and "recarga descartada" not in l]  # la del test 14 es esperada
        self.assertEqual(errores, [])
        # Con -Db_sanitize: un error de memoria en un worker no debe quedar tapado por el relanzamiento.
        for marca in ("AddressSanitizer", "LeakSanitizer", "runtime error", "terminó inesperadamente"):
            self.assertNotIn(marca, log)


if __name__ == "__main__":
    PROXY, BACKEND = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    unittest.main(argv=[sys.argv[0], "-v"])
