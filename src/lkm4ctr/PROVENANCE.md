# lkm4ctr sources (vendored)

Imported from <https://github.com/cyanmint/lkm4ctr>, branch `lkm4ctr`,
commit `d033555d2d7f9c302b45d787ebcbbe9faed434fc` (2026-10-19).

`vendor/` and `glue/` are the upstream trees with this repository's
`patches/0001..0011` applied once at import time. The build no longer clones
upstream or applies patches; `patches/` stays as the record of what changed
relative to upstream.

License: see `copying.txt`.

- `vendor/kernel/` and the other vendored subsystem copies come from Linux,
  **GPL-2.0-only**.
- `glue/` and the rest of `vendor/` are part of lkm4ctr, GPL-2.0 (see
  `copying.txt`).
