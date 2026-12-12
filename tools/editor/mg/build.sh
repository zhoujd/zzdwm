#!/bin/sh

SCRIPT_DIR=$(dirname "$(readlink -f "$0")")
MNT_DIR=$(git rev-parse --show-toplevel)
WS=$SCRIPT_DIR

. /etc/os-release

build() {
    make
    echo "Build done"
}

release() {
    make clean
    case $ID in
      alpine|void )
        LDFLAGS="-static -s"
        ;;
      * )
        LDFLAGS=
        ;;
    esac
    make LDFLAGS="$LDFLAGS" CFLAGS="-Os -Wno-cpp"
    echo "Build release on $ID done"
}

publish() {
    if [ -n "$INSIDE_DOCKER" ]; then
        echo "Build release"
        release
    else
        img=zhoujd/alpine
        opt="
            --name=build-mg-1
            --rm
            -i
            -u $(id -u):$(id -g)
            -v $MNT_DIR:$MNT_DIR
            -w $WS
            "
        docker run $opt $img sh <<'EOF'
cat /etc/os-release
make clean
make LDFLAGS="-static -s" CFLAGS="-Os -Wno-cpp"
EOF
    fi
    echo "Build publish done"
}

clean() {
    make clean
    echo "Clean done"
}

install() {
    if [ "$(whoami)" == "root" ]; then
        make install
    else
        sudo make install
    fi
    echo "Install done"
}

uninstall() {
    if [ "$(whoami)" = "root" ]; then
        make uninstall
    else
        sudo make uninstall
    fi
    echo "Uninstall done"
}

usage() {
    app=$(basename $0)
    cat <<EOF
Usage: $app {option}

Option:
build|-b        build
release|-r      release
publish|-p      publish
clean|-c        clean
install|-i      install
uninstall|-u    uninstall

General:
help | -h       Show this help message
EOF
}

case $1 in
    build|-b )
        build
        ;;
    release|-r )
        release
        ;;
   publish|-p )
        publish
        ;;
     clean|-c )
        clean
        ;;
    install|-i )
        install
        ;;
    uninstall|-u )
        uninstall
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
