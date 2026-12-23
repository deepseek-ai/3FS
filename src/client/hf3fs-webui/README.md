# 3FS WebUI

`hf3fs-webui` provides an HTTP management UI for 3FS clusters. It talks to mgmtd and cluster nodes over HTTP RPC, so the WebUI host needs neither an RDMA device nor FoundationDB. Open `/api-docs/` for the API reference or `/api-docs/openapi.json` for the OpenAPI document. Operators can scrape cached cluster health from `GET /api/v1/metrics` in Prometheus text exposition format.

## Build and run

From the repository root, build a release binary and start it on loopback.

```bash
cargo build --release -p hf3fs-webui --target-dir build/cargo-target
build/cargo-target/release/hf3fs-webui --data-dir "$HOME/.local/share/hf3fs-webui" --listen 127.0.0.1:8080
```

Open `http://127.0.0.1:8080/`. By default, the CMake target `cargo_build_all` writes to `<build>/cargo-target/release/hf3fs-webui` for `Release` (for example, `build/release/cargo-target/release/hf3fs-webui` with the `release` preset) and `<build>/cargo-target/release-cmake/hf3fs-webui` for `RelWithDebInfo`. For the `3fs-webui` container image, see [Running 3FS containers](../../../docker/README.md). For bare-metal service management, see [Running 3FS with systemd](../../../deploy/systemd/README.md).

| Option | Purpose |
| --- | --- |
| `--data-dir <DIR>` | Required writable directory for `config.toml` and the SQLite chain history database `hf3fs-webui.db`. |
| `--listen <ADDR>` | Listen address. Defaults to `0.0.0.0:8080`. |
| `--base-path <PREFIX>` | Reverse-proxy URL prefix, for example `/3fs/webui`. Defaults to `""`. |

## Configuration

On first startup, the WebUI creates `<data-dir>/config.toml` with no clusters if the file is absent. To preconfigure a new deployment, copy [config.toml.example](config.toml.example) before starting and replace the example address and tokens. Keep the data directory private.

```bash
install -d -m 700 "$HOME/.local/share/hf3fs-webui"
install -m 600 src/client/hf3fs-webui/config.toml.example "$HOME/.local/share/hf3fs-webui/config.toml"
```

Set `refresh_interval_secs` to control the refresh interval (default 3 seconds). Add one `[[clusters]]` table per cluster.

- Set `name` to the 3FS cluster ID. Use `http://host:port` for mgmtd `endpoints`. The WebUI converts `rdma://host:port` to HTTP only for node addresses discovered through routing.
- `auth_token` authenticates HTTP requests to mgmtd. Other components use `secondary_auth_token` when set and fall back to `auth_token`.
- `meta_token` supplies the separate MetaSerde credential for metadata queries such as inode lookups.
- `is_test = true` places a cluster after non-test clusters in the selector.
- `chain_filter_prefix` and `target_filter_prefix` hide and exclude matching decimal IDs from counts. Empty strings disable filtering.
- `[clusters.filter_nodes]` hides a node only when both its quoted node ID and hostname match.

## Security and authentication

**Replace the default server HTTP tokens.** The [generated configs](../../../configs/) default to `http_auth_token = 'hf3fs-default-http-token'` and `http_access_level = 'ro'`. Replace `http_auth_token` on every production server and match the values in `auth_token` and `secondary_auth_token`.

**Protect the WebUI.** When `[auth.sso]` is absent or `enabled = false`, pages and management actions are public. Bind to `127.0.0.1:8080` behind an authenticated reverse proxy or enable OIDC single sign-on with a provider such as Logto. Register the exact `redirect_uri`, including any base path before `/callback`.

Prefer `HF3FS_WEBUI_SSO_CLIENT_SECRET` over `client_secret` and `HF3FS_WEBUI_API_TOKENS` over `api_tokens` in `[auth]` to keep those secrets out of `config.toml`. With SSO disabled, the comma-separated API tokens protect only `/api/*` requests using `Authorization: Bearer <token>`. Restart the WebUI after changing authentication settings.

## Prometheus metrics

`GET /api/v1/metrics` exposes cached 3FS cluster health in [Prometheus text exposition format 0.0.4](https://prometheus.io/docs/instrumenting/exposition_formats/). The handler is mounted on the same `/api/v1` router as the JSON API, so it uses the same authentication (SSO session cookie or `Authorization: Bearer` static/PAT token) and returns JSON `401` when unauthenticated. It reads only the WebUI cache and never triggers live RPCs to mgmtd.

Responses use `Content-Type: text/plain; version=0.0.4; charset=utf-8` and `Cache-Control: no-store`. Pass `?cluster=<name>` to restrict output to one configured cluster; unknown names return `404`.

Example Prometheus scrape configuration:

```yaml
scrape_configs:
  - job_name: hf3fs-webui
    metrics_path: /api/v1/metrics
    scheme: http
    static_configs:
      - targets: ["127.0.0.1:8080"]
    authorization:
      type: Bearer
      credentials: <api-token-or-pat>
```

When the WebUI is served behind a reverse-proxy prefix such as `/3fs/webui`, set `metrics_path` to `/3fs/webui/api/v1/metrics`. The OpenAPI document at `/api/v1/openapi.json` includes this endpoint under the `Global` tag.
