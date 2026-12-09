# Security policy

## Reporting a vulnerability

Report security issues in the Prismio compiler, runtime, tooling or release infrastructure privately. Please do not open a public GitHub issue.

Email [security@prismio.org](mailto:security@prismio.org) and include, where you can:

- a description of the issue
- steps to reproduce it
- the affected component and platform
- proof-of-concept code, logs or a test case
- what you think the impact is
- how to reach you for follow-up

## Scope

This policy covers:

- the Prismio compiler
- the runtime library
- the LLVM bridge layer
- package and build tooling
- the official Prismio infrastructure and repositories

Vulnerabilities in third-party dependencies, including LLVM, belong with their maintainers. The compiler links one pinned LLVM (23.1.5, verified by SHA-256 when it is downloaded) statically, and the pin moves when an LLVM vulnerability requires it.

## What to trust

Building a project is running code, and the policy is written with that in mind.

A project's `build.ums` can declare commands that run scripts, `native` blocks that compile and link C sources with the system's C compiler, and a `toolchain.host` that is an executable the build runs. Do not build or run a project you do not trust, any more than you would run its install script.

Release archives are published with a SHA-256 beside each one. They are not signed. The checksum shows the download is intact, not who made it, so take the archive and its checksum from the same release page, over HTTPS.

## Response timeline

We aim to:

- acknowledge a report within 48 hours
- give an initial assessment within 7 days
- agree a fix and disclosure date with you where the issue needs one

Complex issues can take longer. We will tell you when that happens.

## Supported versions

| Version | Support |
|---|---|
| `main` (development) | Supported |
| 0.3.x, the latest release | Supported |
| 0.2.x, the previous minor release | Critical issues only |
| Anything older, and pre-release candidates | Not supported |

Prismio is pre-1.0. The language and library can change incompatibly between minor releases, and a security fix may ship only in the newest one. Stay on the latest.

## Disclosure

Please do not disclose a vulnerability publicly until it has been verified, a fix or mitigation exists, and we have agreed a date with you.
