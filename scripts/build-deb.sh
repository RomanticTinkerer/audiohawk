#!/usr/bin/env bash
# Build an installable AudioHawk .deb (amd64).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="${AUDIOHAWK_VERSION:-$(sed -n 's/^set(AUDIOHAWK_RELEASE \(.*\))$/\1/p' "$ROOT/CMakeLists.txt")}"
ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
BUILD="$ROOT/build-deb"
STAGE="$BUILD/stage"
OUT="$ROOT/dist"

rm -rf "$BUILD"
mkdir -p "$STAGE" "$OUT"

cmake -S "$ROOT" -B "$BUILD/cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr
cmake --build "$BUILD/cmake" -j"$(nproc)"
DESTDIR="$STAGE" cmake --install "$BUILD/cmake"

# Debian package metadata
mkdir -p "$STAGE/DEBIAN"
SIZE_KB="$(du -sk "$STAGE" | awk '{print $1}')"
# Library dependencies, with minimum versions, read from the binaries.
# dpkg-shlibdeps only runs next to a debian/control, so give it an empty one.
# PipeWire ships no symbols file, so its "minimum" is just our build machine's
# version, epoch and all. Drop it and accept either package name.
mkdir -p "$BUILD/shlibs/debian"
touch "$BUILD/shlibs/debian/control"
DEPENDS="$(cd "$BUILD/shlibs" && dpkg-shlibdeps -O "$STAGE/usr/bin/audiohawk" "$STAGE/usr/bin/audiohawk-gtk" | sed -n '/^shlibs:Depends=/{s///;s/libpipewire-0\.3-0[^,]*/libpipewire-0.3-0 | libpipewire-0.3-0t64/;p}')"

cat > "$STAGE/DEBIAN/control" <<EOF
Package: audiohawk
Version: ${VERSION}
Section: sound
Priority: optional
Architecture: ${ARCH}
Depends: ${DEPENDS}
Recommends: curl, pkexec | policykit-1
Maintainer: Animesh Singh <253191443+RomanticTinkerer@users.noreply.github.com>
Installed-Size: ${SIZE_KB}
Homepage: https://github.com/RomanticTinkerer/audiohawk
Description: A simple audio enhancer.
 AudioHawk is a PipeWire equalizer and listening-profile controller.
 It can run in the system tray so processing continues after the window
 is closed.
EOF

cat > "$STAGE/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database -q /usr/share/applications || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -f -t /usr/share/icons/hicolor >/dev/null 2>&1 || true
fi
exit 0
EOF
chmod 0755 "$STAGE/DEBIAN/postinst"

cat > "$STAGE/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database -q /usr/share/applications || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -f -t /usr/share/icons/hicolor >/dev/null 2>&1 || true
fi
exit 0
EOF
chmod 0755 "$STAGE/DEBIAN/postrm"

# Fix permissions for packaging
find "$STAGE" -type d -exec chmod 0755 {} \;
find "$STAGE/usr" -type f -exec chmod 0644 {} \;
chmod 0755 "$STAGE/usr/bin/"* "$STAGE/usr/lib/audiohawk/audiohawk-update" || true

DEB="$OUT/audiohawk_${VERSION}_${ARCH}.deb"
dpkg-deb --root-owner-group --build "$STAGE" "$DEB"
echo "Built $DEB"
dpkg-deb -I "$DEB"
ls -lh "$DEB"
