#!/bin/bash

set -euo pipefail

SCRIPT_ROOT=$(cd $(dirname "${BASH_SOURCE[0]}") && pwd)
CORE_ROOT=$(cd $SCRIPT_ROOT && pwd)
CORE_TOP=$(cd $CORE_ROOT/.. && pwd)

[ -f /etc/os-release ] && . /etc/os-release

install_dep() {
    case $ID in
        ubuntu|debian )
            echo "Install prepare"
            sudo apt update
            echo "Install dev package"
            sudo apt install -y \
                 make gcc g++ yacc \
                 libx11-dev libxft-dev libxinerama-dev libxrender-dev \
                 libasound2-dev \
                 libxfixes-dev libxi-dev libxext-dev \
                 libxrandr-dev \
                 libxcomposite-dev libxdamage-dev \
                 libx11-xcb-dev libxcb-randr0-dev libxcb-xinerama0-dev \
                 libcairo2-dev libxdo-dev
            echo "Install tool package"
            sudo apt install -y \
                 alsa-utils x11-utils wmctrl xdotool psmisc gnupg2
            ;;
        void )
            echo "Install prepare"
            sudo xbps-install -Syu xbps
            echo "Install dev package"
            sudo xbps-install -Sy \
                 make gcc byacc \
                 libX11-devel libuuid libXft-devel libXinerama-devel \
                 gd-devel pkg-config \
                 alsa-lib-devel \
                 libXrandr-devel byacc \
                 libXfixes-devel libXi-devel \
                 libXcomposite-devel libXdamage-devel \
                 libcairo2-dev libxdo-dev
            echo "Install tool package"
            sudo xbps-install -Sy \
                 bash-completion xorg wmctrl xdotool psmisc gnupg2
            ;;
        * )
            echo "Distro $ID not supported"
            exit 1
            ;;
    esac
    echo "Install dep done"
}

install_dm() {
    echo "Init xsession"
    local target=/usr/share/xsessions
    local dm=$CORE_ROOT/misc/dm
    sudo mkdir -p $target
    sudo cp -fv $dm/{dwm,cwm}.desktop $target
    echo "Init dm"
    local bin=${DEST:-/usr/local}/bin
    local libexec=$CORE_ROOT/libexec
    local apps=(
        $libexec/dm/nextwin
        $libexec/dm/prevwin
        $libexec/dm/nextwincd
        $libexec/dm/prevwincd
        $libexec/dm/fclip
        $libexec/dm/focuswin
        $libexec/dm/focuswincd
        $libexec/dm/dupterm
        $libexec/dm/rebterm
        $libexec/dm/movewin
        $libexec/dm/deckwin
        $libexec/dm/doubledeck
        $libexec/dm/monocle
        $libexec/dm/grid
        $libexec/dm/tile
        $libexec/dm/rclip
        $libexec/dm/startdwm
        $libexec/dm/startcwm
        $libexec/dm/dwm-session
        $libexec/dm/cwm-session
    )
    for app in ${apps[@]}; do
        if [ -f "$app" ]; then
            echo "Install $app"
            sudo install -m 755 "$app" "$bin"
        else
            echo "Skip $app (not found)"
        fi
    done
    echo "Install dm done"
}

install_bin() {
    local bin=${DEST:-/usr/local}/bin
    local apps=(
        $CORE_ROOT/bin/me
        $CORE_ROOT/bin/sc
        $CORE_ROOT/bin/ag
        $CORE_ROOT/bin/nnn
        $CORE_ROOT/bin/less
        $CORE_ROOT/bin/pick
        $CORE_ROOT/bin/cs
        $CORE_ROOT/bin/cscope
        $CORE_ROOT/bin/screen
        $CORE_ROOT/bin/busybox
        $CORE_ROOT/bin/xxd
        $CORE_ROOT/bin/ref
        $CORE_ROOT/bin/ctags
        $CORE_ROOT/bin/etags
        $CORE_ROOT/bin/elvis
        $CORE_ROOT/bin/abduco
        $CORE_ROOT/bin/tg
        $CORE_ROOT/bin/tig
        $CORE_ROOT/bin/tlock
        $CORE_ROOT/libexec/ai/ai
        $CORE_ROOT/libexec/ai/fd
        $CORE_ROOT/libexec/ai/rg
        $CORE_ROOT/libexec/dvtm/dvtm
        $CORE_ROOT/libexec/dvtm/dvtm-editor
        $CORE_ROOT/libexec/dvtm/dvtm-pager
        $CORE_ROOT/libexec/dvtm/dvtm-status
        $CORE_ROOT/libexec/dvtm/dvtm-cmd
        $CORE_ROOT/libexec/dvtm/dvtm-open
        $CORE_ROOT/libexec/dvtm/dvtm-tree
    )
    for app in ${apps[@]}; do
        if [ -f "$app" ]; then
            echo "Install $app"
            sudo install -m 755 "$app" "$bin"
        else
            echo "Skip $app (not found)"
        fi
    done
    echo "Install bin done"
}

install_misc() {
    echo "Install cwmrc"
    local cwm=$CORE_ROOT/misc/cwm
    ln -sfTv $cwm/cwmrc ~/.cwmrc
    echo "Install keynavrc"
    local keynav=$CORE_ROOT/misc/keynav
    ln -sfTv $keynav/keynavrc ~/.keynavrc
    echo "Install me lisp"
    local me=$CORE_ROOT/misc/me
    ln -sfTv $me/.mel ~/.mel
    ln -sfTv $me/.mel.d ~/.mel.d
    echo "Install terminfo"
    local term=$CORE_ROOT/misc/term
    tis=(
        $term/dvtm/dvtm.ti
        $term/dvtm/dvtm-256color.ti
        $term/screen/screen.ti
        $term/screen/screen-256color.ti
        $term/st/st.ti
        $term/st/st-256color.ti
        $term/rxvt/rxvt.ti
        $term/rxvt/rxvt-256color.ti
        $term/xterm/xterm.ti
        $term/xterm/xterm-256color.ti
        $term/eterm/eterm-256color.ti
    )
    for ti in ${tis[@]}; do
        echo "Import $ti"
        tic -sx $ti
    done
    echo "Install misc done"
}

install_tool() {
    local bin=${DEST:-/usr/local}/bin
    local apps=(
        $CORE_ROOT/libexec/emacs/ec
        $CORE_ROOT/libexec/utils/upx
    )
    for app in ${apps[@]}; do
        if [ -f "$app" ]; then
            echo "Install $app"
            sudo install -m 755 "$app" "$bin"
        else
            echo "Skip $app (not found)"
        fi
    done
    echo "Install tool done"
}

install() {
    install_dm
    install_bin
    install_misc
    install_tool
    echo "Install all done"
}

build() {
    local project=(
        $CORE_ROOT/src/dwm
        $CORE_ROOT/src/cwm
        $CORE_ROOT/tools/dmenu
        $CORE_ROOT/tools/dwmstatus
        $CORE_ROOT/tools/slock
        $CORE_ROOT/tools/shotkey
        $CORE_ROOT/tools/x11
        $CORE_ROOT/tools/xbanish
        $CORE_ROOT/tools/xcompmgr
    )
    for proj in ${project[@]}; do
        echo "Build $proj"
        make -C $proj clean
        make -C $proj
        sudo make -C $proj install
        echo "Build $proj done"
    done
    echo "Build done"
}

clean() {
    git clean -dfx
    echo "Clean done"
}

all() {
    install_dep
    install_dm
    install_bin
    install_misc
    install_tool
    build
    clean
    echo "Init all done"
}

usage() {
    app=$(basename $0)
    cat <<EOF
Usage: init.sh <option>

Build:
build | -b   Build binaries
clean | -c   Clean build artifacts
all   | -a   Init and build everything

Install (Default DEST=/usr/local):
dep          Install system dependencies (Ubuntu/Debian/Void)
bin          Install binaries
tool         Install internal tools
dm           Install XSession desktop assets
misc         Install miscellaneous configs
install | -i Install all components

General:
help | -h    Show this help message
EOF
}

CMD=${1:-""}
case $CMD in
    dep )
        install_dep
        ;;
    dm )
        install_dm
        ;;
    bin )
        install_bin
        ;;
    misc )
        install_misc
        ;;
    tool )
        install_tool
        ;;
    install|-i )
        install
        ;;
    build|-b )
        build
        clean
        ;;
    clean|-c )
        clean
        ;;
    all|-a )
        all
        ;;
    help|-h|--help)
        usage
        exit 0
        ;;
    "")
        usage >&2
        exit 1
        ;;
    *)
        printf '%s: unknown option: %s\n\n' "$(basename "$0")" "$1" >&2
        usage >&2
        exit 1
        ;;
esac
