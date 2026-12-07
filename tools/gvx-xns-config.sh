# gvx-xns-config.sh - XNS userland settings from xnskernel.cfg.
# Sourced by gvx-services.sh and gvx-launch.  gvx_xns_settings ROOT sets XNS_DOMAIN
# and XNS_ORG; GVX_XNS_DOMAIN/GVX_XNS_ORG in the environment override the file.

xns_cfg_value() {   # FILE SECTION KEY
    [ -f "$1" ] || return 0
    awk -v section="$2" -v key="$3" '
        function trim(s) { sub(/^[ \t]+/, "", s); sub(/[ \t\r]+$/, "", s); return s }
        function uncomment(s,  i, c, q, out) {
            out = ""; q = ""
            for (i = 1; i <= length(s); i++) {
                c = substr(s, i, 1)
                if ((c == "#" || c == ";") && q == "") break
                out = out c
                if (c == "\"" || c == sprintf("%c", 39)) {
                    if (q == "") q = c
                    else if (q == c) q = ""
                }
            }
            return out
        }
        BEGIN { section = tolower(section); key = tolower(key) }
        {
            s = trim(uncomment($0))
            if (s == "" || s ~ /^[#;]/) next
            if (s ~ /^\[/) {
                sub(/^\[/, "", s); sub(/\].*$/, "", s)
                sect = tolower(trim(s))
                next
            }
            eq = index(s, "=")
            if (!eq) next
            k = tolower(trim(substr(s, 1, eq - 1)))
            v = trim(substr(s, eq + 1))
            l = length(v)
            q = substr(v, 1, 1)
            if (l >= 2 && (q == "\"" || q == sprintf("%c", 39)) && substr(v, l, 1) == q)
                v = substr(v, 2, l - 2)
            if (sect == section && k == key) { print v; exit }
        }' "$1"
}

gvx_xns_settings() {   # ROOT
    r=${1%/}
    cfg=${GVX_XNSK_CONFIG:-${r%/*}/xnskernel.cfg}
    XNS_DOMAIN=${GVX_XNS_DOMAIN:-$(xns_cfg_value "$cfg" XNSup domain)}
    XNS_ORG=${GVX_XNS_ORG:-$(xns_cfg_value "$cfg" XNSup organization)}
    [ -n "$XNS_DOMAIN" ] || XNS_DOMAIN=Home
    [ -n "$XNS_ORG" ] || XNS_ORG=Xerox
}
