# Third-Party Single-File C Libraries

All dependencies are vendored as unmodified single-file Pure C sources for reproducible, zero-external-dependency cross-compilation with `ps5-payload-dev/sdk` (`prospero-clang`).

| Library | Version | Files | License | Upstream |
| :--- | :--- | :--- | :--- | :--- |
| SQLite Amalgamation | 3.55.0 (`3550000`) | `sqlite3.c`, `sqlite3.h` | Public Domain | https://www.sqlite.org/download.html |
| cJSON | 1.7.19 | `cJSON.c`, `cJSON.h` | MIT | https://github.com/DaveGamble/cJSON |
| miniz | 3.1.2 | `miniz.c`, `miniz.h` | MIT | https://github.com/richgel999/miniz |
| minimp4 | master (single-header) | `minimp4.h` | CC0 / Public Domain | https://github.com/lieff/minimp4 |

## SHA-256 Checksums

- `sqlite3.c`: `d16663a4682aed21b2e595c68d94758b94c1efba655636093cf18f12b4c1df5a`
- `sqlite3.h`: `40f64c4288bb9ec835d5f8926bfcbb610e715af625d4041a4d82beaaa3945ed6`
- `cJSON.c`: `298581a04a36c0165da4b0aade235c23088cb2faa58651d720ea2f3706ed0b0d`
- `cJSON.h`: `25b0145150d500498e4d209cec69c18c42cf818bffcc54690be3b895a2a16dee`
- `miniz.c`: `e2c1aeb66eef9191d8c3feb164db2def2335a61d039bf04ed849f6b042433b30`
- `miniz.h`: `b53b62ed122e559b8f679e3cb787a0b0035fe87a58f909da0e44931678f4e85f`
- `minimp4.h`: `83bd1c24b02b4144d5468f1aeb4b4011b355c15001e56e497fa86cd0eaab9867`
