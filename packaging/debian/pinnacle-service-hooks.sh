lhm_pinnacle_postinst() {
    case "$1" in configure|abort-upgrade|abort-remove|abort-deconfigure) ;; *) return 0 ;; esac
    [ -z "${DPKG_ROOT:-}" ] && [ -d /run/systemd/system ] || return 0
    lhm_pinnacle_unit=lhm-pinnacle-power.service
    [ -f "/usr/lib/systemd/system/$lhm_pinnacle_unit" ] || return 0
    systemctl --system daemon-reload || return 0
    if systemctl --system is-enabled --quiet "$lhm_pinnacle_unit"; then
        deb-systemd-invoke start "$lhm_pinnacle_unit" || true
    fi
}

lhm_pinnacle_prerm() {
    case "$1" in remove|upgrade|deconfigure) ;; *) return 0 ;; esac
    [ -z "${DPKG_ROOT:-}" ] && [ -d /run/systemd/system ] || return 0
    lhm_pinnacle_unit=lhm-pinnacle-power.service
    [ -f "/usr/lib/systemd/system/$lhm_pinnacle_unit" ] || return 0
    deb-systemd-invoke stop "$lhm_pinnacle_unit" || true
    if [ "$1" = remove ]; then
        systemctl --system disable "$lhm_pinnacle_unit" || true
    fi
}

lhm_b350f_postinst() {
    case "$1" in configure|abort-upgrade|abort-remove|abort-deconfigure) ;; *) return 0 ;; esac
    [ -z "${DPKG_ROOT:-}" ] && [ -d /run/systemd/system ] || return 0
    dmi=/sys/class/dmi/id
    grep -Fqsx 'ASUSTeK COMPUTER INC.' "$dmi/board_vendor" &&
        grep -Fqsx 'ROG STRIX B350-F GAMING' "$dmi/board_name" &&
        grep -Fqsx 6203 "$dmi/bios_version" || return 0
    systemctl --system daemon-reload || return 0
    for unit in lhm-b350f-hwmon.service lhm-pinnacle-umc-snapshot.service; do
        [ -f "/usr/lib/systemd/system/$unit" ] || continue
        if [ "$1" = configure ] && deb-systemd-helper --quiet was-enabled "$unit"; then
            deb-systemd-helper enable "$unit" >/dev/null || continue
        fi
        if systemctl --system is-enabled --quiet "$unit"; then
            deb-systemd-invoke start "$unit" ||
                echo "LHM: failed to start $unit. See journalctl -b -u $unit." >&2
        fi
    done
    return 0
}

lhm_b350f_prerm() {
    case "$1" in remove|upgrade|deconfigure) ;; *) return 0 ;; esac
    [ -z "${DPKG_ROOT:-}" ] && [ -d /run/systemd/system ] || return 0
    for unit in lhm-b350f-hwmon.service lhm-pinnacle-umc-snapshot.service; do
        [ -f "/usr/lib/systemd/system/$unit" ] || continue
        deb-systemd-invoke stop "$unit" || true
        if [ "$1" = remove ]; then
            deb-systemd-helper disable "$unit" >/dev/null || true
        fi
    done
    return 0
}

lhm_b350f_postrm() {
    if [ "$1" = purge ] && [ -z "${DPKG_ROOT:-}" ] && [ -x /usr/bin/deb-systemd-helper ]; then
        deb-systemd-helper purge lhm-b350f-hwmon.service lhm-pinnacle-umc-snapshot.service >/dev/null || true
    fi
}
