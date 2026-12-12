#!/bin/bash

depend() {
  sudo apt install -y libpoppler-glib-dev
  echo "Install depend done"
}

build() {
  make
  sudo make install
  echo "Build done"
}

clean() {
  make clean
  echo "Clean done"
}

usage() {
  app=$(basename $0)
  cat <<EOF
Usage: $app {option}

Option:
dep             install dependencies
build|-b        build
clean|-c        clean

General:
help | -h       Show this help message
EOF
}

case $1 in
  dep )
    depend
    ;;
  build|-b )
    build
    ;;
  clean|-c )
    clean
    ;;
  help|-h|--help )
    usage
    exit 0
    ;;
  "" )
    usage >&2
    exit 1
    ;;
  * )
    printf '%s: unknown option: %s\n\n' "$(basename "$0")" "$1" >&2
    usage >&2
    exit 1
    ;;
esac
