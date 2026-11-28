# Shared by the base package and the universal package maintainer scripts.
lhm_ata_binding() {
    printf '# LHM installer-managed ATA socket\n[Socket]\nSocketUser=%s\n' "$1"
}

lhm_ata_provision() (
    lhm_root=$1
    lhm_uid=$2
    case "$lhm_uid" in
        ''|0*|*[!0-9]*) return 0 ;;
    esac
    [ "$lhm_uid" -lt 4294967295 ] 2>/dev/null || return 0
    lhm_account=$(getent passwd "$lhm_uid") || return 0
    [ "$(printf '%s\n' "$lhm_account" | cut -d: -f3)" = "$lhm_uid" ] || return 0

    lhm_unit=lhm-ata-smart.socket
    lhm_drop="$lhm_root/etc/systemd/system/$lhm_unit.d"
    lhm_binding="$lhm_drop/50-lhm-installer-user.conf"
    for lhm_dir in "$lhm_root/etc/systemd/system" "$lhm_root/etc/systemd/system.control" \
        "$lhm_root/run/systemd/system" "$lhm_root/run/systemd/system.control" \
        "$lhm_root/usr/local/lib/systemd/system"; do
        for lhm_custom in "$lhm_dir/$lhm_unit" "$lhm_dir/$lhm_unit.d"/*.conf; do
            if [ -e "$lhm_custom" ] || [ -L "$lhm_custom" ]; then
                return 0
            fi
        done
        [ ! -L "$lhm_dir/$lhm_unit.d" ] || return 0
    done
    [ ! -e "$lhm_root/run/lhm-ata/smart.sock" ] && [ ! -L "$lhm_root/run/lhm-ata/smart.sock" ] || return 0

    lhm_enabled=$(systemctl is-enabled "$lhm_unit" 2>/dev/null) || :
    [ "$lhm_enabled" = disabled ] || return 0
    umask 022
    mkdir -p -- "$lhm_drop" || return 1
    lhm_temp=$(mktemp "$lhm_drop/.lhm-ata.XXXXXX") || return 1
    trap 'rm -f -- "$lhm_temp"' EXIT
    lhm_ata_binding "$lhm_uid" > "$lhm_temp" &&
        chmod 0644 "$lhm_temp" &&
        ln -- "$lhm_temp" "$lhm_binding" || return 1
    if ! deb-systemd-helper enable "$lhm_unit" >/dev/null; then
        rm -f -- "$lhm_binding"
        return 1
    fi
    systemctl --system daemon-reload && deb-systemd-invoke start "$lhm_unit"
)

lhm_ata_postinst() {
    if [ "$1" = configure ] && [ -z "${DPKG_ROOT:-}" ] && [ -d /run/systemd/system ]; then
        lhm_ata_provision '' "${SUDO_UID:-${PKEXEC_UID:-}}" ||
            echo 'LHM ATA: automatic socket setup failed. Check systemctl status lhm-ata-smart.socket.' >&2
    fi
}

lhm_ata_prerm() {
    if [ "$1" = failed-upgrade ]; then
        echo 'LHM: the base package cannot recover an unsuccessful upgrade.' >&2
        return 1
    fi
    if [ "$1" = remove ] && [ -z "${DPKG_ROOT:-}" ] && [ -d /run/systemd/system ]; then
        deb-systemd-invoke stop lhm-ata-smart.socket || true
    fi
}

lhm_ata_postrm() (
    [ -z "${DPKG_ROOT:-}" ] || return 0
    lhm_drop=/etc/systemd/system/lhm-ata-smart.socket.d
    lhm_binding="$lhm_drop/50-lhm-installer-user.conf"
    if [ "$1" = purge ] && [ ! -L "$lhm_drop" ] && [ -f "$lhm_binding" ] && [ ! -L "$lhm_binding" ]; then
        lhm_uid=$(sed -n '3s/^SocketUser=\([1-9][0-9]*\)$/\1/p' "$lhm_binding")
        if [ -n "$lhm_uid" ] && [ "$(cat "$lhm_binding")" = "$(lhm_ata_binding "$lhm_uid")" ]; then
            deb-systemd-helper purge lhm-ata-smart.socket >/dev/null || true
            rm -f -- "$lhm_binding"
            rmdir -- "$lhm_drop" 2>/dev/null || true
        fi
    fi
    if { [ "$1" = remove ] || [ "$1" = purge ]; } && [ -d /run/systemd/system ]; then
        systemctl --system daemon-reload || true
    fi
)
