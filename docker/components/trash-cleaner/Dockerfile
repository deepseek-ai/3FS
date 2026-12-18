ARG BASE_IMAGE=docker.io/library/ubuntu:24.04
FROM ${BASE_IMAGE}

WORKDIR /opt/hf3fs
ENV LANG=C.UTF-8 LC_ALL=C.UTF-8 PATH="/opt/hf3fs/bin:${PATH}"
COPY common/check-libs.sh /tmp/
COPY payload/ ./
RUN sh /tmp/check-libs.sh && rm /tmp/check-libs.sh

LABEL org.opencontainers.image.title="3fs-trash-cleaner" \
      org.opencontainers.image.description="3FS trash cleaner"
ENTRYPOINT ["/opt/hf3fs/bin/trash_cleaner"]
