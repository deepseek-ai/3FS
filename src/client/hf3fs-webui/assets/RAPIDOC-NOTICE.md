# Vendored RapiDoc assets

The API reference page (`/api-docs/`) is rendered by [RapiDoc](https://rapidocweb.com/).
Its browser bundle is committed here and embedded into the `hf3fs-webui` binary
with `include_bytes!`, so the page works without internet access and without a
CDN dependency.

| File | Purpose |
|------|---------|
| `rapidoc-min.js` | RapiDoc v15.0.0 standalone web-component bundle |
| `rapidoc-min.js.LICENSE.txt` | third-party notices bundled by RapiDoc |
| `RAPIDOC-LICENSE` | RapiDoc's MIT license text |

- Upstream package: <https://unpkg.com/rapidoc@15.0.0/dist/rapidoc-min.js>
- SHA-256 of `rapidoc-min.js`:
  `c533dcb0ae6c59be27243e3fa5d00a937117e076f6cb94857c3b02249fba0d0c`
- License: MIT (Copyright (c) 2026 Mrinmoy Majumdar <mrin9@yahoo.com>), see
  `RAPIDOC-LICENSE`; bundled third-party code and licenses are listed in
  `rapidoc-min.js.LICENSE.txt`.

## Upgrading

1. Download `dist/rapidoc-min.js` and `dist/rapidoc-min.js.LICENSE.txt` from a
   new pinned npm release (unpkg URL above, replace the version).
2. Update the version and SHA-256 in this file.
3. Rebuild: `cargo build -p hf3fs-webui` (the file is embedded at compile time).
