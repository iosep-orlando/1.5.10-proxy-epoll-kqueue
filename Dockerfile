# Imagen de la demo pública: el proxy delante de dos backends de demostración.
# Etapa 1: compilar. Etapa 2: solo los binarios sobre una base mínima.
FROM debian:trixie-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential meson ninja-build pkg-config python3 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN meson setup /build --buildtype=release -Dtests=disabled -Dwerror=false \
    && meson compile -C /build proxy demo_backend

FROM debian:trixie-slim
RUN useradd --system --no-create-home anden
COPY --from=build /build/proxy /build/demo_backend /usr/local/bin/
COPY deploy/entrypoint.sh /usr/local/bin/entrypoint.sh
COPY deploy/render.toml /etc/anden/proxy.toml.in
USER anden
# Render asigna el puerto público en $PORT (10000 por defecto).
ENV PORT=10000
EXPOSE 10000
ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]
