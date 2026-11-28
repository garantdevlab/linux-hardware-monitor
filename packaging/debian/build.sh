#!/bin/bash
set -euo pipefail
umask 022

build_dir=$1
configuration=$2
version=$3
here=$(dirname "$(realpath -e -- "$0")")
name=garantdevlab-linux-hw-monitor
architecture=$(dpkg --print-architecture)
work=$(mktemp -d "$build_dir/deb-stage.XXXXXX")
trap 'rm -rf -- "$work"' EXIT

for component in gui rapl-helper rapl-setup ata-smart-helper; do
    DESTDIR="$work/package" cmake --install "$build_dir" --prefix /usr --config "$configuration" --component "$component"
done
built_version=$("$work/package/usr/bin/linux-hw-monitor" --version)
if [[ "$built_version" != "Linux Hardware Monitor $version" ]]; then
    printf 'Staged executable version does not match package version %s (%s).\n' "$version" "$built_version" >&2
    exit 1
fi
mkdir -p "$work/debian" "$work/package/DEBIAN"
cat >"$work/debian/control" <<EOF
Source: $name
Section: utils
Priority: optional
Maintainer: Garant DevLab

Package: $name
Architecture: any
Description: Linux Hardware Monitor
EOF

cd "$work"
dependencies=$(dpkg-shlibdeps -O -e package/usr/bin/linux-hw-monitor -e package/usr/bin/linux-hw-monitor-rdpru \
    -e package/usr/bin/linux-hw-monitor-diagnostic-gpu -e package/usr/libexec/linux-hw-monitor/lhm-rapl-helper \
    -e package/usr/libexec/linux-hw-monitor/lhm-rapl-setup -e package/usr/libexec/linux-hw-monitor/lhm-ata-smart)
[[ $dependencies == shlibs:Depends=* ]]
cat >package/DEBIAN/control <<EOF
Package: $name
Version: $version
Architecture: $architecture
Section: utils
Priority: optional
Maintainer: Garant DevLab
Depends: ${dependencies#shlibs:Depends=}, libqt6waylandclient6, pkexec, polkitd, systemd, init-system-helpers, python3
Recommends: libgles2
Description: Garant DevLab Linux Hardware Monitor
 Desktop hardware monitor with optional CPU power measurements through RAPL.
EOF
for phase in postinst prerm postrm; do
    {
        printf '#!/bin/sh\nset -eu\n'
        cat "$here/ata-socket-hooks.sh"
        cat "$here/pinnacle-service-hooks.sh"
        printf '\nlhm_b350f_%s "$1"\n' "$phase"
        if [[ $phase != postrm ]]; then
            printf '\nlhm_pinnacle_%s "$1"\n' "$phase"
        fi
        printf '\nlhm_ata_%s "$1"\n' "$phase"
    } > "package/DEBIAN/$phase"
    chmod 0755 "package/DEBIAN/$phase"
done
dpkg-deb --root-owner-group --build package "${name}_${version}_${architecture}.deb"
mv -- "${name}_${version}_${architecture}.deb" "$build_dir/"
