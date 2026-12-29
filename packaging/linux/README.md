# Build the Linux release

Use Debian 13 on x86-64 with the project build dependencies, dpkg-dev, patch and Docker. The three packages share one X11 build. The source checkout must include the exact CUI revision pinned in CMakeLists.txt. To use a separate CUI checkout, add `-DFETCHCONTENT_SOURCE_DIR_CUI=/path/to/CUI` to the configure command.

```sh
cmake -S . -B build/dist -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DEVLINK_UI_BACKEND=X11
cmake --build build/dist
cpack -G DEB --config build/dist/CPackConfig.cmake -B build/dist/release
bash packaging/linux/repack.sh build/dist/release/evlink_0.1.0-3_amd64.deb
cd build/dist/release
sha256sum *.deb *.rpm *.pkg.tar.zst install.sh > SHA256SUMS
```

The repack script uses Fedora's rpmbuild and Arch's makepkg. The PKGBUILD consumes a locally generated payload, with the checksum inserted by repack.sh. Upload the three packages, install.sh and SHA256SUMS together. Keep the package versions, release links, installer and documentation in sync when preparing another version.
