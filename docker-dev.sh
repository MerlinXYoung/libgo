#!/usr/bin/env bash
set -euo pipefail

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IMAGE_NAME="${IMAGE_NAME:-libgo-dev:bookworm}"
CMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Debug}"
HOST_UID="$(id -u)"
HOST_GID="$(id -g)"
APT_MIRROR="${APT_MIRROR:-}"
APT_SECURITY_MIRROR="${APT_SECURITY_MIRROR:-${APT_MIRROR:-deb.debian.org}}"
DNS_SERVER="${DNS_SERVER:-}"

# Rootless Docker maps container UID 0 to the host user. Running as container
# root is therefore required to write to bind-mounted source trees, and files
# are still owned by the host user outside the container.
CONTAINER_USER="${HOST_UID}:${HOST_GID}"
CONTAINER_HOME="/home/developer"
if command -v docker >/dev/null 2>&1 && \
   docker info --format '{{json .SecurityOptions}}' 2>/dev/null | grep -q 'rootless'; then
    CONTAINER_USER="0:0"
    CONTAINER_HOME="/root"
fi

COMPOSE=()
if command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1; then
    COMPOSE=(docker compose)
elif command -v docker-compose >/dev/null 2>&1; then
    COMPOSE=(docker-compose)
fi

usage() {
    cat <<'EOF'
Usage: ./docker-dev.sh <command>

Commands:
  build [--rebuild]     Build the development image; skip if it already exists.
  shell                 Start an interactive shell in the development container.
  prepare               Normalize CRLF in vendored Boost build scripts.
  compile [--tests] [--clean]
                        Incrementally compile libgo without running tests.
                        --tests also compiles test/gtest_unit.
  test [--clean]        Build libgo and run test/gtest_unit.
                        --clean removes build/ and test/gtest_unit/build first.

Environment:
  IMAGE_NAME            Image tag (default: libgo-dev:bookworm)
  CMAKE_BUILD_TYPE      Root build type (default: Debug)
  APT_MIRROR            Optional Debian mirror, without http:// prefix
  DNS_SERVER            Optional DNS server for the test container
EOF
}

have_compose() {
    [ "${#COMPOSE[@]}" -gt 0 ]
}

warn_missing_buildx() {
    cat >&2 <<'EOF'
ERROR: Docker Buildx is not available.
  Recent Docker versions require the Buildx plugin to build images.
  Install it first, then retry:
    sudo apt-get install docker-buildx-plugin
  or see: https://docs.docker.com/build/install-buildx/
EOF
}

build_image() {
    local force="${1:-0}"

    if [ "${force}" != "1" ] && docker image inspect "${IMAGE_NAME}" >/dev/null 2>&1; then
        echo "==> Image ${IMAGE_NAME} already exists; skipping build."
        echo "    Use './docker-dev.sh build --rebuild' to force a rebuild."
        return
    fi

    echo "==> Building image ${IMAGE_NAME} (UID=${HOST_UID}, GID=${HOST_GID})"

    local build_args=(
        --build-arg "USER_ID=${HOST_UID}"
        --build-arg "GROUP_ID=${HOST_GID}"
    )
    if [ -n "${APT_MIRROR}" ]; then
        build_args+=(
            --build-arg "APT_MIRROR=${APT_MIRROR}"
            --build-arg "APT_SECURITY_MIRROR=${APT_SECURITY_MIRROR}"
        )
    fi

    if have_compose; then
        IMAGE_NAME="$IMAGE_NAME" \
        HOST_UID="$HOST_UID" HOST_GID="$HOST_GID" \
        APT_MIRROR="${APT_MIRROR:-deb.debian.org}" \
        APT_SECURITY_MIRROR="${APT_SECURITY_MIRROR}" \
            "${COMPOSE[@]}" build dev
        return
    fi

    if docker buildx version >/dev/null 2>&1; then
        docker build "${build_args[@]}" -t "${IMAGE_NAME}" "${PROJECT_ROOT}"
    else
        warn_missing_buildx
        echo "==> Trying the legacy builder (may be unavailable on recent Docker versions)..." >&2
        DOCKER_BUILDKIT=0 docker build "${build_args[@]}" -t "${IMAGE_NAME}" "${PROJECT_ROOT}"
    fi
}

ensure_image() {
    build_image 0
}

prepare_sources() {
    echo "==> Normalizing CRLF in vendored Boost build scripts"
    local prepare_script
    prepare_script=$(cat <<'EOF'
set -euo pipefail
for f in \
    third_party/select_asm.sh \
    third_party/boost.context/bootstrap.sh \
    third_party/boost.context/tools/build/src/engine/build.sh \
    test/gtest_unit/runall.sh
do
    if [ -f "$f" ] && grep -q $'\r' "$f"; then
        sed -i 's/\r$//' "$f"
        echo "  normalized $f"
    fi
done
EOF
)
    docker run --rm \
        --user "${CONTAINER_USER}" \
        --env "HOME=${CONTAINER_HOME}" \
        --volume "${PROJECT_ROOT}:/workspace" \
        --workdir /workspace \
        "${IMAGE_NAME}" bash -lc "${prepare_script}"
}

check_build_caches() {
    local hint="${1:-./docker-dev.sh test --clean}"
    local check_tests="${2:-1}"

    if [ -f "${PROJECT_ROOT}/build/CMakeCache.txt" ]; then
        if ! grep -q '^CMAKE_HOME_DIRECTORY:INTERNAL=/workspace$' "${PROJECT_ROOT}/build/CMakeCache.txt"; then
            cat >&2 <<EOF
ERROR: build/ was configured for a different path or host toolchain.
  Run \`${hint}\` to remove build/ and test/gtest_unit/build first.
EOF
            exit 1
        fi
    fi

    if [ "${check_tests}" = "1" ] && [ -f "${PROJECT_ROOT}/test/gtest_unit/build/CMakeCache.txt" ]; then
        if ! grep -q '^CMAKE_HOME_DIRECTORY:INTERNAL=/workspace/test/gtest_unit$' "${PROJECT_ROOT}/test/gtest_unit/build/CMakeCache.txt"; then
            cat >&2 <<EOF
ERROR: test/gtest_unit/build/ was configured for a different path or host toolchain.
  Run \`${hint}\` to remove build/ and test/gtest_unit/build first.
EOF
            exit 1
        fi
    fi
}

run_shell() {
    ensure_image
    prepare_sources
    if have_compose; then
        IMAGE_NAME="$IMAGE_NAME" \
        HOST_UID="$HOST_UID" HOST_GID="$HOST_GID" \
        CONTAINER_USER="$CONTAINER_USER" CONTAINER_HOME="$CONTAINER_HOME" \
        CMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
            "${COMPOSE[@]}" run --rm dev
        return
    fi

    docker run --rm -it --init \
        --cap-add=SYS_PTRACE \
        --user "${CONTAINER_USER}" \
        --env "HOME=${CONTAINER_HOME}" \
        --env "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}" \
        --volume "${PROJECT_ROOT}:/workspace" \
        --workdir /workspace \
        "${IMAGE_NAME}" /bin/bash
}

run_compile() {
    local clean="${1:-0}"
    local tests="${2:-0}"

    ensure_image
    prepare_sources

    if [ "${clean}" != "1" ]; then
        check_build_caches "./docker-dev.sh compile --clean" "${tests}"
    fi

    local compile_script
    compile_script=$(cat <<'EOF'
set -euo pipefail
if [ "${CLEAN_BUILD:-0}" = "1" ]; then
    echo "==> Cleaning build directories"
    rm -rf build test/gtest_unit/build
fi
echo "==> Configuring libgo (${CMAKE_BUILD_TYPE:-Debug})"
cmake -S . -B build -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Debug}"
echo "==> Building libgo"
cmake --build build --parallel "$(nproc)"
if [ "${BUILD_TESTS:-0}" = "1" ]; then
    echo "==> Configuring unit tests"
    cmake -S test/gtest_unit -B test/gtest_unit/build -DCMAKE_BUILD_TYPE=Debug -DBoost_NO_BOOST_CMAKE=ON
    echo "==> Building unit tests"
    cmake --build test/gtest_unit/build --parallel "$(nproc)"
fi
echo "==> Compile finished"
EOF
)

    if have_compose; then
        IMAGE_NAME="$IMAGE_NAME" \
        HOST_UID="$HOST_UID" HOST_GID="$HOST_GID" \
        CONTAINER_USER="$CONTAINER_USER" CONTAINER_HOME="$CONTAINER_HOME" \
            "${COMPOSE[@]}" run --rm -T \
            --env "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}" \
            --env "CLEAN_BUILD=${clean}" \
            --env "BUILD_TESTS=${tests}" \
            dev bash -lc "${compile_script}"
        return
    fi

    docker run --rm --init \
        --cap-add=SYS_PTRACE \
        --user "${CONTAINER_USER}" \
        --env "HOME=${CONTAINER_HOME}" \
        --env "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}" \
        --env "CLEAN_BUILD=${clean}" \
        --env "BUILD_TESTS=${tests}" \
        --volume "${PROJECT_ROOT}:/workspace" \
        --workdir /workspace \
        "${IMAGE_NAME}" bash -lc "${compile_script}"
}

run_test() {
    local clean="${1:-0}"
    ensure_image
    prepare_sources

    if [ "${clean}" != "1" ]; then
        check_build_caches "./docker-dev.sh test --clean"
    fi

    local test_script
    test_script=$(cat <<'EOF'
set -euo pipefail
if [ "${CLEAN_BUILD:-0}" = "1" ]; then
    echo "==> Cleaning build directories"
    rm -rf build test/gtest_unit/build
fi
echo "==> Configuring libgo (${CMAKE_BUILD_TYPE:-Debug})"
cmake -S . -B build -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Debug}"
echo "==> Building libgo"
cmake --build build --parallel "$(nproc)"
echo "==> Configuring unit tests"
cmake -S test/gtest_unit -B test/gtest_unit/build -DCMAKE_BUILD_TYPE=Debug -DBoost_NO_BOOST_CMAKE=ON
echo "==> Building unit tests"
cmake --build test/gtest_unit/build --parallel "$(nproc)"
echo "==> Running unit tests"
cd test/gtest_unit/build
../runall.sh
EOF
)

    # Compose has no portable per-run --dns option; use plain Docker when a
    # custom resolver is requested.
    if have_compose && [ -z "${DNS_SERVER}" ]; then
        IMAGE_NAME="$IMAGE_NAME" \
        HOST_UID="$HOST_UID" HOST_GID="$HOST_GID" \
        CONTAINER_USER="$CONTAINER_USER" CONTAINER_HOME="$CONTAINER_HOME" \
            "${COMPOSE[@]}" run --rm -T \
            --env "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}" \
            --env "CLEAN_BUILD=${clean}" \
            dev bash -lc "${test_script}"
        return
    fi

    local dns_args=()
    if [ -n "${DNS_SERVER}" ]; then
        dns_args=(--dns "${DNS_SERVER}")
    fi

    docker run --rm --init \
        --cap-add=SYS_PTRACE \
        "${dns_args[@]}" \
        --user "${CONTAINER_USER}" \
        --env "HOME=${CONTAINER_HOME}" \
        --env "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}" \
        --env "CLEAN_BUILD=${clean}" \
        --volume "${PROJECT_ROOT}:/workspace" \
        --workdir /workspace \
        "${IMAGE_NAME}" bash -lc "${test_script}"
}

main() {
    if ! command -v docker >/dev/null 2>&1; then
        echo "ERROR: docker not found." >&2
        exit 1
    fi

    local command="${1:-}"
    case "${command}" in
        build)
            shift || true
            local force=0
            while [ "$#" -gt 0 ]; do
                case "$1" in
                    --rebuild|--force)
                        force=1
                        ;;
                    *)
                        echo "ERROR: unknown build option: $1" >&2
                        usage
                        exit 2
                        ;;
                esac
                shift
            done
            build_image "${force}"
            ;;
        shell)
            run_shell
            ;;
        prepare)
            ensure_image
            prepare_sources
            ;;
        compile)
            shift || true
            local clean=0
            local tests=0
            while [ "$#" -gt 0 ]; do
                case "$1" in
                    --clean)
                        clean=1
                        ;;
                    --tests)
                        tests=1
                        ;;
                    *)
                        echo "ERROR: unknown compile option: $1" >&2
                        usage
                        exit 2
                        ;;
                esac
                shift
            done
            run_compile "${clean}" "${tests}"
            ;;
        test)
            shift || true
            local clean=0
            while [ "$#" -gt 0 ]; do
                case "$1" in
                    --clean)
                        clean=1
                        ;;
                    *)
                        echo "ERROR: unknown test option: $1" >&2
                        usage
                        exit 2
                        ;;
                esac
                shift
            done
            run_test "${clean}"
            ;;
        ""|-h|--help|help)
            usage
            ;;
        *)
            echo "ERROR: unknown command: ${command}" >&2
            usage
            exit 2
            ;;
    esac
}

main "$@"
