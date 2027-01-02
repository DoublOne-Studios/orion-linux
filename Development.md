# orion-linux development

## Quick start (recommended): system WebKitGTK

The fastest way to a working browser. Uses your distro's WebKitGTK instead of
compiling WebKit from source (minutes instead of hours).

Requires a recent distro: GTK >= 4.18 and libadwaita >= 1.7
(e.g. Ubuntu 25.04+, Fedora 42+). Tested on Ubuntu 26.04 (arm64) with WebKitGTK 2.52.

```
sudo apt install -y git g++ make cmake ninja-build pkg-config python3 python3-gi golang zip gettext \
  libgtk-4-dev libadwaita-1-dev libsecret-1-dev libsoup-3.0-dev libfontconfig-dev \
  libbz2-dev libwebp-dev libglib2.0-dev libcurl4-openssl-dev libssl-dev libwebkitgtk-6.0-dev

git clone https://github.com/DoublOne-Studios/orion-linux.git
cd orion-linux
git config submodule.third_party/WebKit.update none
git submodule update --init --recursive

cmake --preset linux-system-webkit-release
cmake --build --preset linux-system-webkit-release
./build/linux-system-webkit-release/app/oriongtk
```

### Runtime packages

The build does not need these, but some browser features do at run time:

| Package | Needed for |
| --- | --- |
| `gstreamer1.0-plugins-good`, `gstreamer1.0-plugins-bad` | Video and audio playback (WebM, VP8/VP9, Opus) |
| `gstreamer1.0-libav` | H.264 and AAC playback (most MP4 video) |
| `gstreamer1.0-pipewire` | Camera, microphone and screen sharing |
| `hunspell-en-us` (or the dictionary for your language) | Spell checking |
| `xdg-desktop-portal-gnome` or `xdg-desktop-portal-gtk` | File open and save dialogs, printing |
| `gnome-keyring` (or another Secret Service provider) | Saved passwords |

```
sudo apt install -y gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-libav \
  gstreamer1.0-pipewire hunspell-en-us xdg-desktop-portal-gnome gnome-keyring
```

Without a GPU, WebKitGTK falls back to software rendering (Mesa llvmpipe).
H.264 and VP9 playback was checked that way under Xvfb on Ubuntu 26.04.

### Developing on macOS
Orion for Linux does not build natively on macOS. Run Ubuntu 26.04 (arm64) in a
VM (e.g. UTM: Virtualize > Linux, 8 GB RAM, 4 cores, 100 GB disk), then follow
the quick start inside the VM.

Note: in a VM, do not set `WEBKIT_DISABLE_DMABUF_RENDERER=1`; with WebKitGTK 2.52
it crashes on startup.

## Build setup with WebKit (native)
Install more dependencies:
```
sudo apt update
sudo apt install -y g++ make cmake ninja-build pkg-config libgtk-4-dev libadwaita-1-dev python3 python3-gi golang git ruby gperf unifdef gettext gobject-introspection gi-docgen libgtk-4-dev libadwaita-1-dev libcairo2-dev libgcrypt20-dev libtasn1-6-dev libxml2-dev libsqlite3-dev libsoup-3.0-dev libxslt1-dev libsecret-1-dev libdrm-dev libgbm-dev libwoff-dev libmanette-0.2-dev flite1-dev libenchant-2-dev libjxl-dev libhyphen-dev libavif-dev libsystemd-dev libseccomp-dev libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev libmanette-0.2-dev libjpeg-dev
```

Checkout submodules:
```
git submodule update --init --recursive
```

Configure and build with:
```
cmake --preset linux-webkit-release
```

To build Linux version of the application, choose number of CPU cores wisely (`taskset` `-c` parameter),
a safe choice is cca 3-4 GiB of available RAM per core, for example:
```
taskset -c 0-15 cmake --build --preset linux-webkit-release
```

## Build setup (native Linux build without WebKit)

Tested on:
- Ubuntu 24.10 with libgtk-4-dev v4.16, libadwaita-1-dev v1.6. Note that some features are not available in libadwaita v1.6 and older, some dialogs may not work correctly in this case.
- Kali Linux (in WSL) with libgtk-4-dev v4.17, libadwaita-1-dev v1.7.

On Ubuntu 22.04 LTS and Ubuntu 24.04 LTS, both libgtk and libadwaita package versions are older.

Install dependencies:
```
sudo apt update
sudo apt install -y g++ make cmake ninja-build pkg-config libgtk-4-dev libadwaita-1-dev python3 python3-gi golang libsecret-1-dev libbz2-dev libwebp-dev
```

After git clone (ie., clean checkout of git repository), run:
```
cd orion-linux
```

To configure and build Linux version of the application, run:
```
cmake --preset linux-release
taskset -c 0-15 cmake --build --preset linux-release
```

All required files will be installed in 'install' directory.

### Ubuntu: AppArmor
When attempting to debug native build, you may get failures with dbus proxy.
```
sudo sysctl -w kernel.apparmor_restrict_unprivileged_unconfined=0
sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0
```

## Development setup (Windows OS with WSL)
Deprecated – not guaranteed to work anymore.

Tested on Windows 11 Pro 24H2 using WSL.

If WSL has not been installed yet, then run:
```
wsl --install
```
Else if WSL has been installed, then run:
```
wsl --update
wsl --shutdown
```

Set default WSL version:
```
wsl --set-default-version 2
```

### kali-linux
Deprecated – not guaranteed to work anymore.

Note that this is a rolling distribution – this may cause issues with the setup in the future and may make reproducibility difficult. This distribution contains libgtk library version 4.17 (or greater in the future) which is sufficiently up-to-date.

Install kali-linux (using WSL version 2):
```
wsl --install --distribution kali-linux
wsl --set-default kali-linux
wsl ~
```
In case of graphics issues, install vGPU drivers (may be needed to work properly) – choose one of Intel, AMD, NVIDIA:
https://learn.microsoft.com/en-us/windows/wsl/tutorials/gui-apps#install-support-for-linux-gui-apps

### Setup in WSL session
Deprecated – not guaranteed to work anymore.

Run:
```
sudo apt update
sudo apt install g++ gdb make ninja-build rsync zip cmake libgtk-4-dev libadwaita-1-dev python3 python3-gi -y
```

## Releasing

Versions follow [Semantic Versioning](https://semver.org/). Before 1.0, a
minor bump (0.6 → 0.7) brings new features and a patch bump (0.6.0 → 0.6.1)
brings fixes only. Test builds get a suffix on the tag: `v0.6.1-beta.1`,
`v0.7.0-rc.1`. Each new version number starts again at `.1`; raise it
(`-beta.2`) only to rebuild the same version before its final release.

1. Merge the pull requests for the release into `main`.
2. In [Manifest.cmake](Manifest.cmake), set `APPLICATION_VERSION` to the
   version without the suffix (`0.6.1`, not `0.6.1-beta.1`: GNOME Software
   hides the release notes of suffixed versions). For a stable release, also
   set `APPLICATION_NAME` to `"Orion"` and `APPLICATION_IS_BETA` to `FALSE`.
3. Update the `<release>` notes in
   [cmake/app.metainfo.xml.in](cmake/app.metainfo.xml.in).
4. In [CHANGELOG.md](CHANGELOG.md), add a section at the top for the version
   with today's date. List the merged pull requests since the last tag under
   Added, Changed and Fixed, credit contributors, and add the version's link at
   the bottom. GitHub's **Generate release notes** on a draft release makes a
   good starting list.
5. Open a pull request titled `chore(release): 0.6.1-beta.1`, and merge it.
6. Tag the merge commit and push the tag:
   ```
   git switch main && git pull
   git tag -a v0.6.1-beta.1 -m "0.6.1-beta.1"
   git push origin v0.6.1-beta.1
   ```
7. The Flatpak workflow builds both bundles and attaches them to a draft
   release. Open the draft, click **Generate release notes**, add the
   highlights and install steps from the previous release, and publish it.

Keep these rules so the website's download button keeps working:

- Keep the bundle names unchanged: `orion-linux-x86_64.flatpak` and
  `orion-linux-aarch64.flatpak`. The button links to
  `https://github.com/DoublOne-Studios/orion-linux/releases/latest/download/<name>`,
  which always serves the newest release.
- Don't tick **Set as a pre-release**. The `latest` link skips pre-releases,
  so the button would keep serving the previous version.
- Install commands in the notes use the same file names:
  `flatpak install ./orion-linux-x86_64.flatpak`.
