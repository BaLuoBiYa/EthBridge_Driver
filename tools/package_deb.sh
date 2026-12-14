#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PKG_NAME="ethbridge"
DEB_NAME="ethbridge-dkms"
PKG_VER="$(awk -F':=' '/^PACKAGE_VERSION/ {gsub(/[ \t]/, "", $2); print $2}' "$ROOT_DIR/Makefile")"
HOST_ARCH="$(dpkg --print-architecture)"
ARCH="${DEB_ARCH:-$HOST_ARCH}"

OUT_DIR="${1:-$ROOT_DIR/build/release}"
STAGE_DIR="$ROOT_DIR/build/deb-stage/${DEB_NAME}_${PKG_VER}_${ARCH}"
DEB_FILE="$OUT_DIR/${DEB_NAME}_${PKG_VER}_${ARCH}.deb"
EBCTL_BIN="$ROOT_DIR/build/ebctl-${ARCH}"

GO_BIN="${GO:-$(command -v go || echo /opt/go/latest/bin/go)}"
[[ -x "$GO_BIN" ]] || { echo "ERROR: go compiler not found (set GO=...)" >&2; exit 1; }

echo "[*] Building static ebctl for linux/${ARCH} using $GO_BIN..."
mkdir -p "$ROOT_DIR/build"
(cd "$ROOT_DIR/host" && CGO_ENABLED=0 GOOS=linux GOARCH="$ARCH" "$GO_BIN" build -o "$EBCTL_BIN" .)
if [[ "$ARCH" == "$HOST_ARCH" ]]; then
    cp -f "$EBCTL_BIN" "$ROOT_DIR/build/ebctl"
fi

echo "[*] Preparing deb staging directory: $STAGE_DIR"
rm -rf "$STAGE_DIR"
mkdir -p \
    "$STAGE_DIR/DEBIAN" \
    "$STAGE_DIR/usr/src/${PKG_NAME}-${PKG_VER}/driver" \
    "$STAGE_DIR/usr/bin" \
    "$STAGE_DIR/etc/udev/rules.d" \
    "$STAGE_DIR/etc/modules-load.d" \
    "$OUT_DIR"

# 1. DKMS source tree
install -m 644 "$ROOT_DIR/dkms.conf" "$STAGE_DIR/usr/src/${PKG_NAME}-${PKG_VER}/dkms.conf"
cp -a "$ROOT_DIR/driver/." "$STAGE_DIR/usr/src/${PKG_NAME}-${PKG_VER}/driver/"
# Remove any stray build artifacts or editor configs if present
find "$STAGE_DIR/usr/src/${PKG_NAME}-${PKG_VER}/driver" \
    \( -name '*.o' -o -name '*.ko' -o -name '*.mod*' -o -name '*.cmd' -o -name 'Module.symvers' -o -name 'modules.order' -o -name '.clang-format' \) \
    -delete

# 2. ebctl CLI
install -m 755 "$EBCTL_BIN" "$STAGE_DIR/usr/bin/ebctl"

# 3. udev rules & autoload config
install -m 644 "$ROOT_DIR/driver/99-ethbridge.rules" "$STAGE_DIR/etc/udev/rules.d/99-ethbridge.rules"
printf 'ethbridge\n' > "$STAGE_DIR/etc/modules-load.d/ethbridge.conf"
chmod 644 "$STAGE_DIR/etc/modules-load.d/ethbridge.conf"

# 4. DEBIAN control files
INSTALLED_KB="$(du -sk "$STAGE_DIR" | awk '{print $1}')"

cat > "$STAGE_DIR/DEBIAN/control" <<EOF
Package: ${DEB_NAME}
Version: ${PKG_VER}
Section: kernel
Priority: optional
Architecture: ${ARCH}
Depends: dkms, libcap2-bin
Maintainer: EthBridge Maintainers <dev@ethbridge.local>
Installed-Size: ${INSTALLED_KB}
Description: EthBridge L2 Ethernet-to-RS485/CAN kernel driver (DKMS) and ebctl CLI
 Installs the ethbridge Linux kernel module via DKMS, udev rules for stable
 /dev/ethbridge/by-mac symlinks (ignoring ModemManager), module autoload config,
 and the static ebctl control CLI.
EOF

cat > "$STAGE_DIR/DEBIAN/conffiles" <<EOF
/etc/udev/rules.d/99-ethbridge.rules
/etc/modules-load.d/ethbridge.conf
EOF

cat > "$STAGE_DIR/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e

PKG_NAME="${PKG_NAME}"
PKG_VER="${PKG_VER}"

case "\$1" in
    configure)
        if dkms status -m "\$PKG_NAME" -v "\$PKG_VER" 2>/dev/null | grep -q "\$PKG_NAME"; then
            dkms remove -m "\$PKG_NAME" -v "\$PKG_VER" --all >/dev/null 2>&1 || true
        fi
        dkms add -m "\$PKG_NAME" -v "\$PKG_VER"
        dkms build -m "\$PKG_NAME" -v "\$PKG_VER"
        dkms install -m "\$PKG_NAME" -v "\$PKG_VER"

        if command -v setcap >/dev/null 2>&1; then
            setcap cap_net_admin,cap_net_raw+ep /usr/bin/ebctl || true
        fi
        if command -v udevadm >/dev/null 2>&1; then
            udevadm control --reload-rules || true
        fi
        if ! modprobe ethbridge 2>/dev/null; then
            echo "ethbridge-dkms: module installed; if Secure Boot is enabled, complete MOK enrollment and reboot, then run 'sudo modprobe ethbridge'." >&2
        fi
        ;;
esac

exit 0
EOF
chmod 755 "$STAGE_DIR/DEBIAN/postinst"

cat > "$STAGE_DIR/DEBIAN/prerm" <<EOF
#!/bin/sh
set -e

PKG_NAME="${PKG_NAME}"
PKG_VER="${PKG_VER}"

case "\$1" in
    remove|upgrade|deconfigure)
        modprobe -r ethbridge 2>/dev/null || true
        if command -v dkms >/dev/null 2>&1; then
            dkms remove -m "\$PKG_NAME" -v "\$PKG_VER" --all 2>/dev/null || true
        fi
        ;;
esac

exit 0
EOF
chmod 755 "$STAGE_DIR/DEBIAN/prerm"

cat > "$STAGE_DIR/DEBIAN/postrm" <<EOF
#!/bin/sh
set -e

if command -v udevadm >/dev/null 2>&1; then
    udevadm control --reload-rules 2>/dev/null || true
fi

exit 0
EOF
chmod 755 "$STAGE_DIR/DEBIAN/postrm"

find "$STAGE_DIR" -type d -exec chmod 755 {} +
chmod 644 "$STAGE_DIR/DEBIAN/control" "$STAGE_DIR/DEBIAN/conffiles"

echo "[*] Building .deb package: $DEB_FILE"
dpkg-deb --root-owner-group --build "$STAGE_DIR" "$DEB_FILE"
echo "[*] Built: $DEB_FILE ($(du -h "$DEB_FILE" | awk '{print $1}'))"
