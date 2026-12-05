# finish-install.sh - the last steps of install.sh (from source) and setup.sh (prebuilt
# release), sourced by both: install the license, put startgvx on PATH.
#   needs: ROOT PREFIX BIN LICENSE (may be empty) YES OS, functions say and yesno;
#   HOW: the command that installs a license later ("./install.sh --license FILE")

# the license: GlobalView does not start without one
finish_license() {
    if [ -n "$LICENSE" ] && [ -s "$LICENSE" ]; then
        mkdir -p "$ROOT/opt/XSoft/License"
        cp "$LICENSE" "$ROOT/opt/XSoft/License/license.dat" && chmod 644 "$ROOT/opt/XSoft/License/license.dat"
        echo "license installed: $ROOT/opt/XSoft/License/license.dat"
    elif [ -s "$ROOT/opt/XSoft/License/license.dat" ]; then
        echo "license: $ROOT/opt/XSoft/License/license.dat"
    else
        echo "no license installed: GlobalView will not start until you run $HOW"
    fi
}

# the startgvx command, and BIN on PATH
finish_startgvx() {
    cat > "$BIN/startgvx" <<EOF
#!/bin/sh
# startgvx - start Xerox GlobalView for X (installed in $PREFIX by gvx-port)
#   startgvx -cleanup     clear what a crashed GlobalView left behind
# Environment: GVX_STANDALONE=yes|no, GVX_XNS_DOMAIN, GVX_XNS_ORG, GVX_DISPLAY_MODE
# (proxy|xephyr|no), GVX_PRINT_ACTION (dialog|save|none), GVX_VPS.
exec "$ROOT/opt/XSoft/GVX/native/gvx-launch" "\$@"
EOF
    chmod 755 "$BIN/startgvx"
    say "Done"
    case ":$PATH:" in
    *":$BIN:"*) echo "Start it with: startgvx" ;;
    *)  rc=$HOME/.profile; [ "$OS" = Darwin ] && rc=$HOME/.zprofile
        line="export PATH=\"$BIN:\$PATH\""
        a=yes; [ -t 0 ] && [ -z "$YES" ] && { printf 'Add %s to PATH in %s? [yes]: ' "$BIN" "$rc"; read a </dev/tty || a=; a=${a:-yes}; }
        if [ "$(yesno "$a")" = yes ]; then
            grep -qF "$line" "$rc" 2>/dev/null || echo "$line" >> "$rc"
            echo "Added $BIN to PATH in $rc (open a new terminal), then start it with: startgvx"
        else
            echo "Start it with: $BIN/startgvx"
        fi ;;
    esac
}
