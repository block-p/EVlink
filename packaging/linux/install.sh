#!/usr/bin/env bash
set -euo pipefail
base=https://github.com/block-p/EVlink/releases/download/v0.1.0
if [[ $(uname -m) != x86_64 || ! -r /etc/os-release ]]; then
  echo "EVlink packages require an x86-64 Linux desktop." >&2
  exit 1
fi
. /etc/os-release
case "$ID" in
  debian|ubuntu|linuxmint|pop|zorin)
    file=evlink_0.1.0-3_amd64.deb
    install=(apt install) ;;
  fedora)
    file=evlink-0.1.0-3.x86_64.rpm
    install=(dnf install) ;;
  arch|endeavouros|manjaro)
    file=evlink-0.1.0-3-x86_64.pkg.tar.zst
    install=(pacman -U) ;;
  *) echo "See https://github.com/block-p/EVlink#build-dependencies for source installation." >&2; exit 1 ;;
esac
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
echo "Downloading $file for $PRETTY_NAME"
for asset in "$file" SHA256SUMS; do
  curl --proto '=https' --proto-redir '=https' -fsSL --retry 3 "$base/$asset" -o "$asset"
done
awk -v name="$file" '$2 == name {print $1 "  " name}' SHA256SUMS | sha256sum -c -
if (( EUID != 0 )); then install=(sudo "${install[@]}"); fi
"${install[@]}" "./$file"
echo "Open EVlink from your application menu and pair your phone in Devices."
