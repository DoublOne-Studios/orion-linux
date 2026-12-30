# Changelog

All notable changes to DoublOne Orion for Linux are listed here.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project uses [Semantic Versioning](https://semver.org/). Downloads for
each version are on the
[Releases page](https://github.com/DoublOne-Studios/orion-linux/releases).

## [0.6.1-beta.1] - 2026-12-28

A bug-fix beta.

### Fixed
- Print (Ctrl+P) and Export as PDF work; both were stubs (#12, @shervinafshar).
- Downloads create the download folder when it is missing, privately (`0700`),
  and the Flatpak can create `~/Downloads` on the host (#8, @shervinafshar;
  #11, @lofidesigner).
- `file:` URLs load in Orion instead of asking to open an external app
  (#9, @shervinafshar).
- PDFs show their file name as the tab title and add one History entry, not
  two (#17, @shervinafshar).
- After Enter in the address bar, the page takes keyboard focus, so Page Down,
  Space and zoom shortcuts work (#18, @shervinafshar).
- The command bar selects a new tab opened in a space that is still loading
  (#15, @shervinafshar).
- The favicon loader refuses loopback, link-local and private-network
  addresses, unless the site itself is on one (#16, @shervinafshar).

### Documentation
- Contributing guide, changelog and release process (#10, @lofidesigner).

## [0.6.0-beta.1] - 2026-12-15

The first beta of Orion for Linux from DoublOne Studios, based on Orion by Kagi.

### Added
- New 0.6 interface: sidebar layout, Phosphor icons, and favourite sites in the
  sidebar.
- Command bar (Ctrl+T) to search tabs, history, bookmarks and actions.
- Flatpak bundles for `x86_64` and `aarch64`, using the WebKitGTK of the GNOME
  runtime.

### Changed
- The app ID is now `com.doublone.Orion`, so the profile is separate from
  Kagi's Orion. Existing profiles aren't imported.

### Fixed
- The install script stops when the install fails.
- Refreshed favicons stay current.

[0.6.1-beta.1]: https://github.com/DoublOne-Studios/orion-linux/releases/tag/v0.6.1-beta.1
[0.6.0-beta.1]: https://github.com/DoublOne-Studios/orion-linux/releases/tag/v0.6.0-beta.1
