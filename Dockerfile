# Immage Accelerator standalone image with ExifTool and the Qt SQLite driver.
# SPDX-License-Identifier: GPL-3.0-only

FROM debian:trixie-slim AS build
RUN apt-get update \
    && apt-get install -y --no-install-recommends cmake ninja-build g++ qt6-base-dev zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# Build the service only. Docker deployments mount photo folders on the host.
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    && cmake --build /build --target morfphoto \
    && strip /build/service/morfphoto

FROM debian:trixie-slim
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        libqt6core6t64 libqt6gui6 libqt6network6 libqt6sql6 libqt6sql6-sqlite libqt6concurrent6 qt6-image-formats-plugins \
        libimage-exiftool-perl curl ca-certificates tini caddy \
    && rm -rf /var/lib/apt/lists/*
COPY docker/clip/requirements.txt /tmp/clip-requirements.txt
RUN apt-get update \
    && apt-get install -y --no-install-recommends python3 python3-venv \
    && python3 -m venv /opt/morfphoto-clip \
    && /opt/morfphoto-clip/bin/pip install --no-cache-dir -r /tmp/clip-requirements.txt \
    && rm -rf /var/lib/apt/lists/* /tmp/clip-requirements.txt
COPY docker/clip/*.py /opt/morfphoto-clip/
COPY --from=build /build/service/morfphoto /usr/local/bin/morfphoto
COPY docker/morfphoto.json /etc/morfsystem/morfphoto/morfphoto.json
COPY docker/face_prompts.f32 /usr/local/share/morfphoto/face_prompts.f32
COPY docker/entrypoint.sh /usr/local/bin/morfphoto-entrypoint
COPY docker/healthcheck.sh docker/supervise.py /usr/local/lib/morfphoto/
COPY docker/Caddyfile /etc/morfsystem/morfphoto/Caddyfile
RUN chmod 0755 /usr/local/bin/morfphoto-entrypoint && mkdir -p /data /photos

# Paths::stateDir uses this variable to store the database on the data volume.
ENV STATE_DIRECTORY=/data
# Limit the per-thread heaps that glibc keeps after a burst of work.
ENV MALLOC_ARENA_MAX=2
VOLUME /data
EXPOSE 8793
HEALTHCHECK --interval=30s --timeout=5s --start-period=20s \
    CMD ["/bin/sh", "/usr/local/lib/morfphoto/healthcheck.sh"]

# Run tini as PID 1 so that SIGTERM reaches the service.
ENTRYPOINT ["/usr/bin/tini", "-g", "--", "/usr/local/bin/morfphoto-entrypoint"]
CMD ["/usr/local/bin/morfphoto", "--config", "/etc/morfsystem/morfphoto/morfphoto.json"]
