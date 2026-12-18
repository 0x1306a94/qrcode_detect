#!/bin/sh -e

set -e

GIT_ROOT_DIR=$(realpath $(dirname $(dirname $0)))
RAW_VERSION=$(tr -d '[:space:]' < "${GIT_ROOT_DIR}/VERSION")
if ! printf '%s\n' "${RAW_VERSION}" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$'; then
    echo "Invalid VERSION format: '${RAW_VERSION}', expected MAJOR.MINOR.PATCH" >&2
    exit 1
fi
VERSION="v${RAW_VERSION}"
DOCKER_IMAGE_NAME="qrcode_detect:${VERSION}"
DOCKER_LATEST_IMAGE_NAME="qrcode_detect:latest"
INSTALL_DIR_NAME="qrcode_detect"
CURRENT_SCRIPT_DIR=$(realpath $(dirname $0))
CMAKE_BUILD_DIR=$CURRENT_SCRIPT_DIR/cmake_build
CMAKE_INSTALL_DIR=$CURRENT_SCRIPT_DIR/cmake_install/qrcode_detect

if [ -d "${CMAKE_BUILD_DIR}" ]; then
    rm -rf $CMAKE_BUILD_DIR
fi

if [ -d "${CMAKE_INSTALL_DIR}" ]; then
    rm -rf $CMAKE_INSTALL_DIR
fi

cmake -S ${GIT_ROOT_DIR} \
-B $CMAKE_BUILD_DIR \
-DCMAKE_BUILD_TYPE=Release \
-DCMAKE_INSTALL_PREFIX="$CMAKE_INSTALL_DIR"

cmake --build $CMAKE_BUILD_DIR -j8
cmake --install $CMAKE_BUILD_DIR

mkdir -p $CMAKE_INSTALL_DIR/config
echo "/opt/qrcode_detect/lib" > $CMAKE_INSTALL_DIR/config/qrcode_detect.conf

# Create tar.gz package of the install directory
TAR_FILE="${CURRENT_SCRIPT_DIR}/${INSTALL_DIR_NAME}-${VERSION}.tar.gz"
tar -czf "$TAR_FILE" -C "$CMAKE_INSTALL_DIR" .

echo "Created tar.gz package: $TAR_FILE"

docker build --build-arg "VERSION=${VERSION}" -t "${DOCKER_IMAGE_NAME}" -t "${DOCKER_LATEST_IMAGE_NAME}" "$CURRENT_SCRIPT_DIR"