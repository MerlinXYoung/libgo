FROM debian:bookworm-slim

ARG USER_ID=1000
ARG GROUP_ID=1000
ARG APT_MIRROR=deb.debian.org
ARG APT_SECURITY_MIRROR=deb.debian.org

ENV DEBIAN_FRONTEND=noninteractive \
    TZ=UTC \
    LANG=C.UTF-8 \
    LC_ALL=C.UTF-8

RUN set -eux; \
    if [ -f /etc/apt/sources.list.d/debian.sources ]; then \
        sed -i \
            -e "s|deb.debian.org/debian-security|${APT_SECURITY_MIRROR}/debian-security|g" \
            -e "s|deb.debian.org/debian|${APT_MIRROR}/debian|g" \
            /etc/apt/sources.list.d/debian.sources; \
    fi; \
    if [ -f /etc/apt/sources.list ]; then \
        sed -i \
            -e "s|deb.debian.org/debian-security|${APT_SECURITY_MIRROR}/debian-security|g" \
            -e "s|deb.debian.org/debian|${APT_MIRROR}/debian|g" \
            /etc/apt/sources.list; \
    fi; \
    apt-get update; \
    apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        ca-certificates \
        git \
        gdb \
        vim \
        openssh-client \
        libboost-thread-dev \
        libboost-system-dev \
        libboost-date-time-dev \
        libboost-chrono-dev \
        libboost-regex-dev \
        libboost-atomic-dev; \
    rm -rf /var/lib/apt/lists/*

RUN set -eux; \
    if ! getent group "${GROUP_ID}" >/dev/null; then \
        groupadd --gid "${GROUP_ID}" developer; \
    fi; \
    if getent passwd "${USER_ID}" >/dev/null; then \
        echo "ERROR: UID ${USER_ID} already exists in the image. Rebuild with a different USER_ID." >&2; \
        exit 1; \
    fi; \
    useradd --uid "${USER_ID}" --gid "${GROUP_ID}" --create-home --shell /bin/bash developer; \
    mkdir -p /workspace; \
    chown -R "${USER_ID}:${GROUP_ID}" /home/developer /workspace

WORKDIR /workspace
USER developer
CMD ["/bin/bash"]
