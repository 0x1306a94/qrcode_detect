#!/usr/bin/env bash

set -ex

GIT_ROOT_DIR=$(realpath $(dirname $(dirname $0)))
LIB_NAME=sqlite
THIRD_PARTY_DIR=$GIT_ROOT_DIR/third_party
THIRD_PARTY_BUILD_DIR=$GIT_ROOT_DIR/third_party_build
BUILD_SOURCE_DIR=$THIRD_PARTY_DIR/$LIB_NAME
BUILD_INSTALL_DIR=$THIRD_PARTY_BUILD_DIR/$LIB_NAME
BUILD_TEMP_DIR=$THIRD_PARTY_BUILD_DIR/cmake_build/$LIB_NAME

if [[ -d "$BUILD_TEMP_DIR" ]]; then
    rm -rf "$BUILD_TEMP_DIR"
fi

if [[ -d "$BUILD_INSTALL_DIR" ]]; then
    rm -rf "$BUILD_INSTALL_DIR"
fi

mkdir -p "$BUILD_TEMP_DIR"
pushd "$BUILD_TEMP_DIR"

CFLAGS="-O2 -fPIC -DSQLITE_THREADSAFE=1" "${BUILD_SOURCE_DIR}/configure" \
    --prefix="${BUILD_INSTALL_DIR}" \
    --disable-shared \
    --disable-tcl \
    --disable-readline

make -j8 libsqlite3.a sqlite3.h
mkdir -p "${BUILD_INSTALL_DIR}/include" "${BUILD_INSTALL_DIR}/lib"
cp -f sqlite3.h "${BUILD_INSTALL_DIR}/include/"
cp -f libsqlite3.a "${BUILD_INSTALL_DIR}/lib/"

popd
