ARG BASE_IMAGE=docker.io/library/ubuntu:24.04
FROM ${BASE_IMAGE}

RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates libssl3t64 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /opt/hf3fs
ENV LANG=C.UTF-8 LC_ALL=C.UTF-8 PATH="/opt/hf3fs/bin:${PATH}"
COPY common/check-libs.sh /tmp/
COPY payload/ ./
RUN sh /tmp/check-libs.sh && rm /tmp/check-libs.sh

LABEL org.opencontainers.image.title="3fs-webui" \
      org.opencontainers.image.description="3FS web management UI"
ENTRYPOINT ["/opt/hf3fs/bin/hf3fs-webui"]
