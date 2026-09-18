# Third-party dependency registry

This project vendors third-party code (copies sources directly into the repo).
Every dependency must be registered here; keep this file in sync when upgrading.

| Dependency | Version | Purpose | License |
|---|---|---|---|
| [greatest](greatest/) | v1.5.0 | Unit test framework | ISC |

## greatest

- **Version**: v1.5.0
- **Source**: <https://github.com/silentbicycle/greatest>
- **Vendored**: 2026-08-25, `greatest.h` (single header, drop-in)
- **License**: ISC (full text in the `greatest.h` header comment; copyright (c) 2011-2021 Scott Vokes)
- **Local changes**: none
- **Upgrade**: download the new `greatest.h` from an upstream release, overwrite the file, bump the version above, re-run `ctest`
