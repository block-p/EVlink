#!/usr/bin/env bash
# From the repository root, supply a freshly built x86_64 DEB as the argument.
set -euo pipefail
deb=$(realpath "${1:?Provide the .deb file}")
out=$(dirname "$deb")
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
dpkg-deb -x "$deb" "$tmp/root"
tar -C "$tmp/root" -cf "$tmp/evlink-root.tar" usr
cp packaging/linux/{evlink.spec,PKGBUILD} "$tmp/"
sha=$(sha256sum "$tmp/evlink-root.tar" | cut -d' ' -f1)
sed -i "s/'SKIP'/'$sha'/" "$tmp/PKGBUILD"
docker run --rm -v "$tmp:/input:ro" "${ARCH_IMAGE:-archlinux:base-devel}" bash -ec '
  mkdir /work
  cp /input/{evlink-root.tar,PKGBUILD} /work/
  chown -R nobody /work
  cd /work
  runuser -u nobody -- env HOME=/work PACKAGER="EVlink contributors" makepkg -d >&2
  cat *.pkg.tar.zst' > "$tmp/evlink-0.1.0-3-x86_64.pkg.tar.zst"
docker run --rm -v "$tmp:/input:ro" "${RPM_IMAGE:-fedora:43}" bash -ec '
  command -v rpmbuild >/dev/null || dnf -y --setopt=install_weak_deps=False install rpm-build tar >&2
  rpmbuild -bb --define "_sourcedir /input" --define "_buildhost evlink-builder" /input/evlink.spec >&2
  cat /root/rpmbuild/RPMS/x86_64/evlink-*.rpm' > "$tmp/evlink-0.1.0-3.x86_64.rpm"
cp "$tmp"/*.{rpm,pkg.tar.zst} packaging/linux/install.sh "$out/"
