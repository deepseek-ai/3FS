ARG BASE_IMAGE=docker.io/library/ubuntu:24.04
FROM ${BASE_IMAGE}

COPY common/install-native.sh /tmp/
RUN sh /tmp/install-native.sh && rm /tmp/install-native.sh
RUN apt-get update \
    && apt-get install -y --no-install-recommends libgoogle-perftools4t64 util-linux \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /opt/hf3fs
ENV LANG=C.UTF-8 LC_ALL=C.UTF-8 PATH="/opt/hf3fs/bin:${PATH}"
ENV LD_LIBRARY_PATH=/opt/hf3fs/lib
COPY common/check-libs.sh /tmp/
COPY payload/ ./
RUN sh /tmp/check-libs.sh && rm /tmp/check-libs.sh

LABEL org.opencontainers.image.title="3fs-storage" \
      org.opencontainers.image.description="3FS storage server"
ENTRYPOINT ["/opt/hf3fs/bin/storage_main"]
