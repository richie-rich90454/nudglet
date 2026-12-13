# Linux distribution assets

The Linux CMake install tree is the common input to these formats. It contains `bin/Nudglet`, `bin/nudglet`, any optional worker executables built in that configuration, runtime libraries in the configured install library directory, and the installed license and documentation files. Configure and build the Release preset, then install it to a staging prefix before creating either package. Optional workers are included exactly when they were built; OCR language files and large models remain separately selected local data.

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix "$PWD/build/linux-install"
```

## AppImage

`scripts/linux/build-appimage.sh` assembles an AppDir from an already-installed prefix, uses `linuxdeploy` to collect executable dependencies, and calls `appimagetool` to produce one AppImage without replacing an existing output. Pass the paths of locally provisioned packaging tools; the script does not download or execute package tooling from the network.

```sh
bash scripts/linux/build-appimage.sh \
  --prefix "$PWD/build/linux-install" \
  --linuxdeploy /path/to/linuxdeploy \
  --appimagetool /path/to/appimagetool \
  --arch x86_64 \
  --output "$PWD/release/Nudglet-x86_64.AppImage"
```

Use `--arch aarch64` for an ARM64 install prefix and matching AppImage runtime/toolchain. The selected tools must support that architecture. AppImage does not provide a sandbox. The output includes the dependencies discoverable from the installed executables, while core platform libraries such as glibc remain host requirements; produce release artifacts from the project's supported baseline Linux environment and verify them on each target distribution before publishing.

## Flatpak

The manifest consumes a local archive made from the installed prefix. Prepare a Linux install prefix for the host architecture, then run:

```sh
bash scripts/linux/prepare-flatpak-prefix.sh "$PWD/build/linux-install"
flatpak-builder --force-clean build/flatpak packaging/linux/org.nudglet.Nudglet.yml
```

The helper writes `packaging/linux/flatpak-prefix.tar.gz` and refuses to replace an existing archive. The archive is generated package input, not source; it is not checked in. For a store submission, publish this prefix archive as an immutable, versioned source and update the manifest to use its URL and verified SHA-256. The checked-in local-path manifest is intended for reproducible local/release staging from the CMake install prefix and cannot be built until that archive exists.

The Flatpak uses Freedesktop Platform 26.08 and enables X11/Wayland display access. The current FLTK workspaces use path-based file dialogs and do not use document portals, so the manifest grants access to the user's home directory to preserve normal file workflows there. Files outside the home directory, including some removable-media mount points, remain inaccessible unless the user expands the Flatpak permission. User-invoked DNS/TLS and local-network workflows require network sockets, so the sandbox enables networking; the application does not make a network request automatically at startup. The package does not request blanket device access, so Linux V4L2 camera capture is unavailable inside this Flatpak until the application has a portal-backed camera path or a user explicitly grants device access.

The manifest intentionally does not claim that Flatpak provides filesystem isolation for user-selected paths: the current file-dialog code has not been migrated to document portals. AppImage is likewise unsandboxed. Both formats preserve the application's local-first behavior and do not bundle OCR language packs, models, or automatically fetched engine data.
