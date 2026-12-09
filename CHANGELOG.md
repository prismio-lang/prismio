# Changelog

This file records what is changing in **0.4.0**, the release being prepared. It does not carry earlier
releases: those are on the [release notes page](https://docs.prismio.org/releases). The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project follows
[Semantic Versioning](https://semver.org/) (pre-1.0, so a minor release may still break things).

## [0.4.0] - Unreleased

### Fixed

- **`prismio --version` said `stdlib (none found)` with the library installed.** It probed for `string.psm` at the
  top of the library, and `std.string` became a folder in 0.3. It prints `libraryRoot()` now, the directory `std` is
  resolved from.
