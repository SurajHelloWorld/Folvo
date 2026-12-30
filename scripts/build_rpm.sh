#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="0.1.0"
NAME="folvo"
TOPDIR="$ROOT/build/rpmbuild"
DIST="$ROOT/dist"

echo "==> Preparing rpmbuild tree at $TOPDIR..."
rm -rf "$TOPDIR"
mkdir -p "$TOPDIR"/{BUILD,RPMS,SOURCES,SPECS,SRPMS} "$DIST"

cp "$ROOT/packaging/rpm/folvo.spec" "$TOPDIR/SPECS/folvo.spec"

echo "==> Creating source tarball ${NAME}-${VERSION}.tar.gz..."
git -C "$ROOT" archive --format=tar.gz --prefix="${NAME}-${VERSION}/" HEAD \
  -o "$TOPDIR/SOURCES/${NAME}-${VERSION}.tar.gz"

echo "==> Running rpmbuild..."
rpmbuild --define "_topdir $TOPDIR" -ba "$TOPDIR/SPECS/folvo.spec"

find "$TOPDIR/RPMS" -name '*.rpm' -exec cp {} "$DIST/" \;
echo "==> Done! RPM packages in $DIST:"
ls -lh "$DIST"/*.rpm
