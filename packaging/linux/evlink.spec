%global debug_package %{nil}
%global _build_id_links none
Name: evlink
Version: 0.1.0
Release: 3
Summary: Linux desktop companion for iPhone and Android
License: GPL-3.0-or-later
URL: https://github.com/block-p/EVlink
ExclusiveArch: x86_64
Source0: evlink-root.tar
Requires: bluez, bluez-obexd, python3, dbus, systemd, google-noto-color-emoji-fonts
Suggests: android-tools

%description
Connect your phone to a Linux desktop for notifications, messages and calls.

%install
mkdir -p %{buildroot}
tar -xf %{SOURCE0} -C %{buildroot}

%files
/usr/bin/evlink
/usr/bin/evlinkd
/usr/bin/evlinkctl
/usr/libexec/evlink
/usr/lib/systemd/user/evlinkd.service
/usr/share/applications/org.evlink.EVlink.desktop
/usr/share/dbus-1/services/org.evlink.Daemon1.service
/usr/share/icons/hicolor/*/apps/org.evlink.EVlink.*
/usr/share/doc/evlink
