#!/bin/sh

SCRIPT_DIR=$(dirname "$(readlink -f "$0")")
MNT_DIR=$(git rev-parse --show-toplevel)
WS=$SCRIPT_DIR
TEST_DIR=test

[ -f /etc/os-release ] && . /etc/os-release

usage() {
    app=$(basename $0)
    cat <<EOF
Usage: $app {option}

Option:
build|-b        build {test|-t|all|-a}
ai|-a           build me with AI support (default)
windows|-w      build Windows me.exe
docs|-D         update PDF documentation
clean|-c        clean {test|-t|all|-a}
debug|-d        debug
release|-r      release
minimal|-m      build minimal me without color, mouse, Lisp, and AI
publish|-p      publish Linux static me
package|-s      package MicroEMACS source code
install|-i      install
uninstall|-u    uninstall

General:
help | -h       Show this help message
EOF
}

build() {
    case ${1:-""} in
        test|-t )
            shift
            make -C "$TEST_DIR" "$@"
            ;;
        all|-a )
            make
            make -C "$TEST_DIR"
            ;;
        -* )
            usage
            exit 1
            ;;
        * )
            make $@
            ;;
    esac
    echo "Build done"
}

mingw_image() {
    echo "${MINGW_IMG:-${IMG_NS:-zhoujd}/mingw:base}"
}

docs_image() {
    echo "${DOCS_IMG:-${IMG_NS:-zhoujd}/docs:base}"
}

windows() {
    compiler=${MINGW_CC:-x86_64-w64-mingw32-gcc}
    img=$(mingw_image)

    if [ -n "$INSIDE_DOCKER" ]; then
        if ! command -v "$compiler" >/dev/null 2>&1; then
            echo "MinGW compiler not found: $compiler" >&2
            exit 1
        fi
        make -f Make.Mingw clean || exit 1
        make -f Make.Mingw CC="$compiler" LD="$compiler" "$@" || exit 1
        echo "Build Windows done"
        return
    fi

    if ! command -v docker >/dev/null 2>&1; then
        echo "Docker is required to build me.exe" >&2
        exit 1
    fi
    if ! docker image inspect "$img" >/dev/null 2>&1; then
        echo "MinGW Docker image not found: $img" >&2
        echo "Build it with: make -C docker/dockerfiles/tool mingw-base" >&2
        exit 1
    fi

    if ! docker run \
        --name="build-me-mingw-1" \
        --rm \
        -i \
        -u "$(id -u):$(id -g)" \
        -e INSIDE_DOCKER=1 \
        -e MINGW_CC="$compiler" \
        -v "$MNT_DIR:$MNT_DIR" \
        -w "$WS" \
        "$img" \
        sh -c '
        cat /etc/os-release &&
        make -f Make.Mingw clean &&
        make -f Make.Mingw CC="$MINGW_CC" LD="$MINGW_CC" "$@"
        ' sh "$@"
    then
        exit 1
    fi
    echo "Build Windows done"
}

docs() {
    img=$(docs_image)

    if ! command -v docker >/dev/null 2>&1; then
        echo "Docker is required to update the documentation" >&2
        exit 1
    fi
    if ! docker image inspect "$img" >/dev/null 2>&1; then
        echo "Docs Docker image not found: $img" >&2
        echo "Build it with: make -C docker/dockerfiles/tool docs-base" >&2
        exit 1
    fi

    if ! docker run \
        --name="build-me-docs-1" \
        --rm \
        -i \
        -u "$(id -u):$(id -g)" \
        -v "$MNT_DIR:$MNT_DIR" \
        -w "$WS/doc" \
        "$img" \
        sh -c '
        make clean &&
        make microemacs.pdf
        '
    then
        exit 1
    fi
    echo "Documentation update done"
}

debug() {
    make clean
    make DEBUG=yes
    echo "Build debug done"
}

release() {
    make clean
    case $ID in
        alpine|void )
            make STATIC=yes strip
            ;;
        * )
            make strip
            ;;
    esac
    echo "Build release on $ID done"
}

minimal() {
    make clean || exit 1
    make min || exit 1
    echo "Build minimal done"
}

ai() {
    make clean || exit 1
    make -f Make.Linux AI=yes me || exit 1
    echo "Build AI done"
}

publish() {
    CMD=${1:-}
    if [ -n "$INSIDE_DOCKER" ]; then
        echo "Build release"
        release
    else
        img=zhoujd/alpine
        docker run \
            --name="build-me-1" \
            --rm \
            -i \
            -u "$(id -u):$(id -g)" \
            -e INSIDE_DOCKER=1 \
            -v "$MNT_DIR:$MNT_DIR" \
            -w "$WS" \
            "$img" \
            sh -c "
            cat /etc/os-release &&
            make clean &&
            make STATIC=yes strip
            "
        case $CMD in
            --upx|-u )
                upx --ultra-brute me
                ;;
        esac
    fi
    echo "Build publish done"
}

package() {
    version=$(sed -n 's/.*"MicroEMACS"[[:space:]]*" \([0-9][0-9]*\) ".*/\1/p' \
        "$WS/version.c")
    if [ -z "$version" ]; then
        echo "MicroEMACS version not found in version.c" >&2
        exit 1
    fi

    archive="$WS/microemacs-$version.tar.gz"
    rm -f "$archive"
    git -C "$MNT_DIR" archive \
        --format=tar.gz \
        --prefix="microemacs-$version/" \
        --output="$archive" \
        HEAD:tools/MicroEMACS || exit 1
    echo "Source package done: $archive"
}

clean() {
    case ${1:-""} in
        test|-t )
            make -C "$TEST_DIR" clean
            ;;
        all|-a )
            make -f Make.Linux clean
            make -f Make.Mingw clean
            make -C "$TEST_DIR" clean
            ;;
        -* )
            usage
            exit 1
            ;;
        * )
            make -f Make.Linux clean
            make -f Make.Mingw clean
            ;;
    esac
    echo "Clean done"
}

install() {
    if [ "$(id -u)" -eq 0 ]; then
        make install
    else
        sudo make install
    fi
    echo "Install done"
}

uninstall() {
    if [ "$(id -u)" -eq 0 ]; then
        make uninstall
    else
        sudo make uninstall
    fi
    echo "Uninstall done"
}

case $1 in
    build|-b )
        shift
        build "$@"
        ;;
    windows|-w )
        shift
        windows "$@"
        ;;
    docs|-D )
        docs
        ;;
    debug|-d )
        debug
        ;;
    release|-r )
        release
        ;;
    minimal|-m )
        minimal
        ;;
    ai|-a )
        ai
        ;;
    publish|-p )
        shift
        publish "$@"
        ;;
    package|-s )
        package
        ;;
    clean|-c )
        shift
        clean "$@"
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
