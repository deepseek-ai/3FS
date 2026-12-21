use crate::components::{self, LayoutContext};
use crate::state::StorageNodeSpaceInfo;
use std::collections::HashMap;

/// Parsed chunk ID fields extracted from the raw chunk ID.
///
/// The semantic fields (`inode_id`, `track`, `chunk_num`) are only available
/// for the standard 16-byte (32-hex-digit) chunk IDs.  Variable-length chunk
/// IDs (e.g. KvCache keys) still get a valid `raw_hex` representation but the
/// semantic fields will be `None`.
pub struct ParsedChunkId {
    pub raw_hex: String,        // "XXXXXXXX-XXXXXXXX-..." dash-separated
    pub inode_id: Option<u64>,  // bytes [2..10] big-endian (16-byte IDs only)
    pub track: Option<u16>,     // bytes [10..12] big-endian (16-byte IDs only)
    pub chunk_num: Option<u32>, // bytes [12..16] big-endian (16-byte IDs only)
}

/// Parse a chunk ID string in dash-separated hex format.
///
/// Accepts any `XXXXXXXX-XXXXXXXX-...` pattern: hex digits separated by
/// dashes, where each segment is exactly 8 hex characters (4 bytes), except
/// the **last** segment which may be 2, 4, or 6 hex characters (1–3 bytes).
/// An empty string or strings with invalid characters are rejected.
pub fn parse_chunk_id(s: &str) -> Option<ParsedChunkId> {
    // Strip dashes and collect only hex digits, validating that the input
    // contains nothing other than hex digits and dashes.
    let mut hex = String::new();
    for ch in s.chars() {
        if ch.is_ascii_hexdigit() {
            hex.push(ch);
        } else if ch == '-' {
            // skip
        } else {
            return None; // invalid character
        }
    }
    // Must have at least one byte (2 hex digits) and an even number of digits.
    if hex.is_empty() || !hex.len().is_multiple_of(2) {
        return None;
    }

    let num_bytes = hex.len() / 2;

    // Decode hex into bytes.
    let mut bytes = Vec::with_capacity(num_bytes);
    for i in 0..num_bytes {
        bytes.push(u8::from_str_radix(&hex[i * 2..i * 2 + 2], 16).ok()?);
    }

    // Normalise to canonical dash-separated form (dash every 4 bytes, matching
    // the C++ ChunkId::describe() output).
    let hex = hex.to_uppercase();
    let mut raw_hex = String::new();
    let mut pos = 0;
    while pos < hex.len() {
        if pos > 0 {
            raw_hex.push('-');
        }
        let end = (pos + 8).min(hex.len());
        raw_hex.push_str(&hex[pos..end]);
        pos = end;
    }

    // Extract semantic fields only for the standard 16-byte chunk IDs.
    let (inode_id, track, chunk_num) = if num_bytes == 16 {
        let inode_id = u64::from_be_bytes(bytes[2..10].try_into().unwrap());
        let track = u16::from_be_bytes(bytes[10..12].try_into().unwrap());
        let chunk_num = u32::from_be_bytes(bytes[12..16].try_into().unwrap());
        (Some(inode_id), Some(track), Some(chunk_num))
    } else {
        (None, None, None)
    };

    Some(ParsedChunkId {
        raw_hex,
        inode_id,
        track,
        chunk_num,
    })
}

/// Build a standard 16-byte chunk ID string from inode_id, track (layout version),
/// and chunk index. The chunk index is `file_offset / chunk_size`.
/// Returns the canonical dash-separated hex format "XXXXXXXX-XXXXXXXX-XXXXXXXX-XXXXXXXX".
pub fn build_chunk_id_str(inode_id: u64, track: u16, chunk_index: u32) -> String {
    let mut bytes = [0u8; 16];
    bytes[0] = 0x00; // ChunkType::DataChunk
    bytes[1] = 0x00; // reserved
    bytes[2..10].copy_from_slice(&inode_id.to_be_bytes());
    bytes[10..12].copy_from_slice(&track.to_be_bytes());
    bytes[12..16].copy_from_slice(&chunk_index.to_be_bytes());

    use std::fmt::Write;
    let mut raw_hex = String::with_capacity(35);
    for (i, b) in bytes.iter().enumerate() {
        if i > 0 && i % 4 == 0 {
            raw_hex.push('-');
        }
        write!(raw_hex, "{:02X}", b).unwrap();
    }
    raw_hex
}

/// Parse a human-readable size string like "16MiB", "4KiB", "10GiB", "512", "1T".
/// Supports suffixes: K/KiB, M/MiB, G/GiB, T/TiB (case-insensitive, optional 'B').
pub fn parse_size(s: &str) -> Result<u64, String> {
    let s = s.trim();
    if s.is_empty() {
        return Ok(0);
    }
    if let Ok(v) = s.parse::<u64>() {
        return Ok(v);
    }
    let upper = s.to_uppercase().replace('B', "");
    let (num_str, mult) = if let Some(rest) = upper.strip_suffix("KI") {
        (rest, 1024u64)
    } else if let Some(rest) = upper.strip_suffix('K') {
        (rest, 1024u64)
    } else if let Some(rest) = upper.strip_suffix("MI") {
        (rest, 1024 * 1024)
    } else if let Some(rest) = upper.strip_suffix('M') {
        (rest, 1024 * 1024)
    } else if let Some(rest) = upper.strip_suffix("GI") {
        (rest, 1024 * 1024 * 1024)
    } else if let Some(rest) = upper.strip_suffix('G') {
        (rest, 1024 * 1024 * 1024)
    } else if let Some(rest) = upper.strip_suffix("TI") {
        (rest, 1024u64 * 1024 * 1024 * 1024)
    } else if let Some(rest) = upper.strip_suffix('T') {
        (rest, 1024u64 * 1024 * 1024 * 1024)
    } else {
        return Err(format!("unsupported suffix: {s}"));
    };
    num_str
        .trim()
        .parse::<u64>()
        .map(|n| n * mult)
        .map_err(|_| format!("invalid number: {s}"))
}

/// Render a value from `serde_json::Value` as a human-readable string.
fn render_json(v: &serde_json::Value) -> String {
    match v {
        serde_json::Value::Null => r#"<span style="color:#94a3b8">—</span>"#.to_string(),
        serde_json::Value::String(s) => components::html_escape(s),
        serde_json::Value::Number(n) => n.to_string(),
        serde_json::Value::Bool(b) => b.to_string(),
        other => components::html_escape(&other.to_string()),
    }
}

fn detail_row(label: &str, value: &str) -> String {
    format!(
        r#"<div class="detail-row"><div class="label">{label}</div><div class="value">{value}</div></div>"#,
    )
}

/// Render one half of an AccessTimestamp. The server stores it as 32-bit seconds and
/// serializes it as a UtcTime, so "never accessed" arrives as the epoch rather than as a
/// sentinel: render it as "—". The shared helper handles the epoch and HTML escaping.
fn access_time(v: Option<&serde_json::Value>) -> String {
    match v.and_then(|v| v.as_str()) {
        None => "—".to_string(),
        Some(s) => components::format_timestamp_or(s, "—"),
    }
}

/// Client-side behaviour for the chunk-query mode radios: toggles the
/// disabled/enabled inputs, hides the inactive field row, and updates the
/// active label styling.
fn chunk_mode_script() -> &'static str {
    r#"<script>
function switchChunkMode(mode) {
  var byChunk = mode === 'chunk';
  document.getElementById('q-chunk').disabled = !byChunk;
  document.getElementById('q-path').disabled = byChunk;
  document.getElementById('q-offset').disabled = byChunk;
  document.getElementById('q-chunk-row').hidden = !byChunk;
  document.getElementById('q-path-row').hidden = byChunk;
  var chunkLabel = document.getElementById('q-mode-chunk-label');
  var pathLabel = document.getElementById('q-mode-path-label');
  if (chunkLabel) chunkLabel.classList.toggle('active', byChunk);
  if (pathLabel) pathLabel.classList.toggle('active', !byChunk);
}
</script>"#
}

/// Shared chunk-query input form used by both the initial page and result page.
fn render_chunk_form(
    action: &str,
    chunk_id_input: &str,
    chain_id_input: &str,
    path_input: &str,
    offset_input: &str,
    by_chunk: bool,
) -> String {
    let escaped_chunk = components::html_escape(chunk_id_input);
    let escaped_chain = components::html_escape(chain_id_input);
    let escaped_path = components::html_escape(path_input);
    let escaped_offset = components::html_escape(offset_input);
    let chunk_checked = if by_chunk { "checked" } else { "" };
    let path_checked = if by_chunk { "" } else { "checked" };
    let chunk_disabled = if by_chunk { "" } else { "disabled" };
    let path_disabled = if by_chunk { "disabled" } else { "" };
    let chunk_row_hidden = if by_chunk { "" } else { "hidden" };
    let path_row_hidden = if by_chunk { "hidden" } else { "" };
    let chunk_label_class = if by_chunk {
        "radio-label active"
    } else {
        "radio-label"
    };
    let path_label_class = if by_chunk {
        "radio-label"
    } else {
        "radio-label active"
    };

    format!(
        r#"<div class="detail-card card-narrow">
  <form method="GET" action="{action}" class="stack-form">
    <div class="radio-row">
      <label class="{chunk_label_class}" id="q-mode-chunk-label">
        <input type="radio" name="mode" value="chunk" {chunk_checked}
               onchange="switchChunkMode('chunk')">
        By Chunk ID
      </label>
      <label class="{path_label_class}" id="q-mode-path-label">
        <input type="radio" name="mode" value="path" {path_checked}
               onchange="switchChunkMode('path')">
        By File Path + Offset
      </label>
    </div>
    <div class="form-row" id="q-chunk-row" {chunk_row_hidden}>
      <div class="field-grow">
        <label class="form-label" for="q-chunk">Chunk ID</label>
        <input type="text" id="q-chunk" name="chunk_id" value="{escaped_chunk}" {chunk_disabled}
               placeholder="00000000-00000000-03E80000-00000000" class="form-input mono">
      </div>
      <div class="field-narrow">
        <label class="form-label" for="q-chain">Chain ID <span class="opt">optional</span></label>
        <input type="text" id="q-chain" name="chain_id" value="{escaped_chain}"
               placeholder="auto" class="form-input">
      </div>
    </div>
    <div class="form-row" id="q-path-row" {path_row_hidden}>
      <div class="field-grow">
        <label class="form-label" for="q-path">File Path</label>
        <input type="text" id="q-path" name="path" value="{escaped_path}" {path_disabled}
               placeholder="/path/to/file" class="form-input mono">
      </div>
      <div class="field-narrow">
        <label class="form-label" for="q-offset">Offset</label>
        <input type="text" id="q-offset" name="offset" value="{escaped_offset}" {path_disabled}
               placeholder="0" class="form-input">
      </div>
    </div>
    <div><button type="submit" class="btn">Query</button></div>
  </form>
</div>"#,
    )
}

/// Render the chunk query input form.
pub fn query_form(
    ctx: &LayoutContext,
    chunk_id_input: &str,
    chain_id_input: &str,
    path_input: &str,
    offset_input: &str,
) -> String {
    let action = format!("{}/chunks", ctx.cluster_prefix);
    let by_chunk = !chunk_id_input.is_empty() || path_input.is_empty();
    let form = render_chunk_form(
        &action,
        chunk_id_input,
        chain_id_input,
        path_input,
        offset_input,
        by_chunk,
    );

    let content = format!("{form}{}", chunk_mode_script());
    components::layout(ctx, &content)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::components::LayoutContext;

    fn layout_context() -> LayoutContext<'static> {
        LayoutContext {
            title: "Query Chunk",
            active_page: "chunks",
            cluster_name: Some("test"),
            clusters: &[],
            sso_enabled: false,
            sso_user: None,
            routing_status: None,
            current_path: "/test/chunks",
            show_cluster_selector: true,
            base_path: "",
            cluster_prefix: "/test",
            default_cluster_prefix: "/test",
            topbar_extra: None,
        }
    }

    #[test]
    fn result_page_links_disk_index_with_media_pill() {
        let space = HashMap::from([(
            4u32,
            StorageNodeSpaceInfo {
                disks: vec![
                    hf3fs_client::SpaceInfo::default(),
                    hf3fs_client::SpaceInfo {
                        media_type: hf3fs_client::DiskMediaType::HDD,
                        ..Default::default()
                    },
                ],
                fetched_at: "now".into(),
                last_error: None,
            },
        )]);
        let result = ChunkQueryResult {
            parsed: ParsedChunkId {
                raw_hex: "00000000-00000000".into(),
                inode_id: None,
                track: None,
                chunk_num: None,
            },
            chain_id: 100,
            chain_resolution_error: None,
            inode_json: None,
            replicas: vec![ChunkReplicaResult {
                node_id: 4,
                node_hostname: "host-a".into(),
                target_id: 1,
                is_head: true,
                is_tail: false,
                disk_index: 1,
                local_state: "UPTODATE".into(),
                public_state: "SERVING".into(),
                target_json: None,
                endpoint: String::new(),
                auth_token: String::new(),
                rsp: Err("no response".into()),
            }],
            input_path: None,
        };
        let html = result_page(
            &layout_context(),
            &space,
            "00000000-00000000",
            "",
            "",
            "",
            &result,
        );
        assert!(html.contains(r#"class="media-badge is-hdd""#));
        assert!(html.contains(r#"href="/test/targets?node_id=4&disk_index=1""#));
    }
}

/// Result of querying a single storage target for a chunk.
pub struct ChunkReplicaResult {
    pub node_id: u32,
    pub node_hostname: String,
    pub target_id: u64,
    pub is_head: bool,
    pub is_tail: bool,
    pub disk_index: u32,
    pub local_state: String,
    pub public_state: String,
    /// Raw target JSON from QueryChunkRsp.target (for full display).
    pub target_json: Option<serde_json::Value>,
    pub endpoint: String,
    pub auth_token: String,
    pub rsp: Result<hf3fs_client::QueryChunkRsp, String>,
}

pub struct ChunkQueryResult {
    pub parsed: ParsedChunkId,
    pub chain_id: u32,
    /// Error that occurred while resolving the chain ID (if applicable).
    pub chain_resolution_error: Option<String>,
    /// Inode info (raw JSON) if resolved via meta service.
    pub inode_json: Option<serde_json::Value>,
    /// Per-target results (one per chain replica).
    pub replicas: Vec<ChunkReplicaResult>,
    /// File path used for query-by-path (if applicable).
    pub input_path: Option<String>,
}

fn render_meta_section(
    rsp: &Result<hf3fs_client::QueryChunkRsp, String>,
    ref_meta: Option<&serde_json::Value>,
) -> String {
    let raw_meta = match rsp {
        Err(e) => {
            return format!(
                r#"<div style="color:#ef4444;font-size:13px;padding:8px 0">{}</div>"#,
                components::html_escape(e)
            );
        }
        Ok(r) => r.meta.as_ref(),
    };

    // meta is serialized as a C++ Result<ChunkMetadata>:
    //   success → {"value": {commitVer, updateVer, …}}
    //   failure → {"error": {code, msg}}
    let meta_val = match raw_meta {
        Some(v) if v.get("value").is_some() => v.get("value").unwrap(),
        _ => {
            // Show the raw error code if present.
            let msg = raw_meta
                .and_then(|v| v.get("error"))
                .and_then(|e| e.get("code"))
                .map(|c| format!("Chunk not found on this target (error code {c})."))
                .unwrap_or_else(|| "Chunk not found on this target.".to_string());
            return format!(
                r#"<div style="color:#94a3b8;font-size:13px;padding:8px 0">{msg}</div>"#
            );
        }
    };

    // Keys that should be compared across replicas and highlighted.
    const CMP_KEYS: &[&str] = &[
        "commitVer",
        "updateVer",
        "chainVer",
        "chunkState",
        "_checksum", // composite key handled below
        "etag",
    ];

    // Helper: wrap value string with a consistency background.
    let consistency_style = |json_key: &str, value: &str| -> String {
        let cmp_key = if json_key == "_checksum" {
            "_checksum"
        } else {
            json_key
        };
        if !CMP_KEYS.contains(&cmp_key) {
            return value.to_string();
        }
        let ref_val = ref_meta.and_then(|rm| {
            if json_key == "_checksum" {
                // Compare the composite "type:0x..." string.
                Some(
                    rm.get("checksumType")
                        .and_then(|v| v.as_str())
                        .unwrap_or("—")
                        .to_string()
                        + ":"
                        + &rm
                            .get("checksumValue")
                            .and_then(|v| v.as_u64())
                            .map(|n| format!("0x{:08X}", !n as u32))
                            .unwrap_or_else(|| "—".to_string()),
                )
            } else {
                rm.get(json_key).map(|v| v.to_string())
            }
        });
        let cur_val = if json_key == "_checksum" {
            meta_val
                .get("checksumType")
                .and_then(|v| v.as_str())
                .unwrap_or("—")
                .to_string()
                + ":"
                + &meta_val
                    .get("checksumValue")
                    .and_then(|v| v.as_u64())
                    .map(|n| format!("0x{:08X}", !n as u32))
                    .unwrap_or_else(|| "—".to_string())
        } else {
            meta_val
                .get(json_key)
                .map(|v| v.to_string())
                .unwrap_or_default()
        };
        let bg = match ref_val {
            None => "", // no reference yet (this is the first replica)
            Some(ref rv) if rv == &cur_val => {
                "background:#f0fdf4;border-radius:3px;padding:1px 4px;"
            }
            _ => "background:#fef2f2;border-radius:3px;padding:1px 4px;color:#991b1b;",
        };
        if bg.is_empty() {
            value.to_string()
        } else {
            format!(r#"<span style="{bg}">{value}</span>"#)
        }
    };

    // Ordered field list matching admin_cli output exactly.
    let fields: &[(&str, &str)] = &[
        ("Size", "size"),
        ("Commit Ver", "commitVer"),
        ("Update Ver", "updateVer"),
        ("Chain Ver", "chainVer"),
        ("Chunk State", "chunkState"),
        ("Recycle State", "recycleState"),
        ("Checksum", "_checksum"),
        ("Last Node ID", "lastNodeId"),
        ("Last Request ID", "lastRequestId"),
        ("Inner Offset", "innerOffset"),
        ("Inner File ID", "innerFileId"),
        ("Last Client UUID", "lastClientUuid"),
        ("Timestamp", "timestamp"),
        ("ETag", "etag"),
        ("Inline Data", "inlineData"),
        ("Access Timestamp", "accessTimestamp"),
        ("Access Count", "accessCount"),
        ("Fragment Checksums", "fragmentChecksums"),
    ];

    let rows: String = fields
        .iter()
        .map(|(label, key)| {
            let display = if *key == "_checksum" {
                let t = meta_val
                    .get("checksumType")
                    .and_then(|v| v.as_str())
                    .unwrap_or("—");
                let hex = meta_val
                    .get("checksumValue")
                    .and_then(|v| v.as_u64())
                    .map(|n| format!("0x{:08X}", !n as u32))
                    .unwrap_or_else(|| "—".to_string());
                consistency_style("_checksum", &format!("{t}:{hex}"))
            } else if *key == "size" {
                meta_val
                    .get("size")
                    .and_then(|v| v.as_u64())
                    .map(|n| format!("{n} ({})", components::format_bytes(n)))
                    .unwrap_or_else(|| r#"<span style="color:#94a3b8">—</span>"#.to_string())
            } else if *key == "fragmentChecksums" {
                let Some(arr) = meta_val.get("fragmentChecksums").and_then(|v| v.as_array())
                else {
                    return String::new();
                };
                if arr.is_empty() {
                    return String::new();
                }
                let joined = arr
                    .iter()
                    .map(|x| x.to_string())
                    .collect::<Vec<_>>()
                    .join(", ");
                return detail_row(
                    label,
                    &format!(
                        r#"<span style="font-size:11px;font-family:monospace">[{joined}]</span>"#
                    ),
                );
            } else if *key == "accessTimestamp" {
                let Some(obj) = meta_val.get("accessTimestamp") else {
                    return String::new();
                };
                let primary = access_time(obj.get("primaryTs"));
                let secondary = access_time(obj.get("secondaryTs"));
                return detail_row(
                    label,
                    &format!("primary: {primary}<br>secondary: {secondary}"),
                );
            } else if *key == "innerFileId" {
                let Some(obj) = meta_val.get("innerFileId") else {
                    return String::new();
                };
                let chunk_size = obj.get("chunkSize").map(|v| v.to_string()).unwrap_or_default();
                let chunk_idx = obj.get("chunkIdx").map(|v| v.to_string()).unwrap_or_default();
                return detail_row(label, &format!("size={chunk_size}, idx={chunk_idx}"));
            } else if *key == "inlineData" {
                let v = meta_val.get("inlineData");
                match v {
                    None | Some(serde_json::Value::Null) | Some(serde_json::Value::String(_))
                        if v.and_then(|x| x.as_str()) == Some("none") =>
                    {
                        return String::new();
                    }
                    Some(serde_json::Value::Array(arr)) if !arr.is_empty() => {
                        let items = arr
                            .iter()
                            .map(|x| x.to_string())
                            .collect::<Vec<_>>()
                            .join(", ");
                        return detail_row(
                            label,
                            &format!(r#"<span style="font-size:11px;font-family:monospace">[{items}]</span>"#),
                        );
                    }
                    _ => return String::new(),
                }
            } else {
                let raw_display = match meta_val.get(*key) {
                    None | Some(serde_json::Value::Null) => return String::new(),
                    Some(v) => render_json(v),
                };
                if CMP_KEYS.contains(key) {
                    consistency_style(key, &raw_display)
                } else {
                    raw_display
                }
            };
            if display.is_empty() {
                return String::new();
            }
            detail_row(label, &display)
        })
        .collect();

    format!(
        r#"<div style="margin-top:12px;border-top:1px solid #f1f5f9;padding-top:10px">
<div style="font-size:11px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:8px">Chunk Metadata</div>
{rows}</div>"#,
    )
}

/// Render the full chunk query result page.
pub fn result_page(
    ctx: &LayoutContext,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    chunk_id_input: &str,
    chain_id_input: &str,
    path_input: &str,
    offset_input: &str,
    result: &ChunkQueryResult,
) -> String {
    let action = format!("{}/chunks", ctx.cluster_prefix);
    let by_chunk = result.input_path.is_none();

    // ── Input form (pre-filled) ───────────────────────────────────────────
    let form = render_chunk_form(
        &action,
        chunk_id_input,
        chain_id_input,
        path_input,
        offset_input,
        by_chunk,
    );

    // ── Chunk ID info card ────────────────────────────────────────────────
    let chain_link = {
        let chain_url = format!("{}/chains/{}", ctx.cluster_prefix, result.chain_id);
        format!(
            r#"<a href="{chain_url}" class="id-link">{}</a>"#,
            result.chain_id
        )
    };
    let chain_err = if let Some(e) = &result.chain_resolution_error {
        format!(
            r#"<div style="color:#ef4444;font-size:12px;margin-top:4px">{}</div>"#,
            components::html_escape(e)
        )
    } else {
        String::new()
    };

    let inode_row = if let Some(json) = &result.inode_json {
        // Inode JSON: { type: { type: "File", value: { length, layout, … } }, id, acl, … }
        let file_val = json
            .get("type")
            .and_then(|t| t.get("value"))
            .unwrap_or(json);
        let layout = file_val.get("layout").unwrap_or(json);

        let inode_id = json.get("id").map(|v| v.to_string()).unwrap_or_default();
        let length = file_val
            .get("length")
            .and_then(|v| v.as_u64())
            .map(components::format_bytes)
            .unwrap_or_default();
        let chunk_size = layout
            .get("chunkSize")
            .and_then(|v| v.as_u64())
            .map(components::format_bytes)
            .unwrap_or_default();
        let stripe_size = layout
            .get("stripeSize")
            .map(|v| v.to_string())
            .unwrap_or_default();
        let quota = layout
            .get("stripeQuotaChunks")
            .and_then(|v| v.as_u64())
            .unwrap_or(0);
        let growth = layout
            .get("stripeGrowthFactor")
            .and_then(|v| v.as_u64())
            .unwrap_or(0);
        let table_id = layout
            .get("tableId")
            .map(|v| v.to_string())
            .unwrap_or_default();
        format!(
            r#"<div class="detail-row"><div class="label">Inode ID</div><div class="value">{inode_id}</div></div>
<div class="detail-row"><div class="label">File Length</div><div class="value">{length}</div></div>
<div class="detail-row"><div class="label">Chunk Size</div><div class="value">{chunk_size}</div></div>
<div class="detail-row"><div class="label">Stripe Size</div><div class="value">{stripe_size}</div></div>
<div class="detail-row"><div class="label">Initial Chunks per Chain (Q)</div><div class="value">{quota}</div></div>
<div class="detail-row"><div class="label">Stripe Growth Factor (G)</div><div class="value">{growth}</div></div>
<div class="detail-row"><div class="label">Chain Table</div><div class="value">{table_id}</div></div>"#,
        )
    } else if let Some(inode_id) = result.parsed.inode_id {
        if inode_id != u64::MAX && inode_id != 0 {
            format!(
                r#"<div class="detail-row"><div class="label">Inode ID</div><div class="value">{} <span style="color:#94a3b8;font-size:11px">(meta unavailable)</span></div></div>"#,
                inode_id
            )
        } else {
            String::new()
        }
    } else {
        String::new()
    };

    let chunk_num_row = match result.parsed.chunk_num {
        Some(n) => detail_row("Chunk Number", &n.to_string()),
        None => String::new(),
    };
    let track_row = match result.parsed.track {
        Some(t) => detail_row("Track (Layout Ver)", &t.to_string()),
        None => String::new(),
    };

    // If this is a standard 16-byte chunk id, link to the blob explorer page
    // for the chunk's blob (Data/Meta/GC + EC fragment family).
    let blob_link = result
        .parsed
        .inode_id
        .and_then(|_| crate::topology::with_chunk_type(&result.parsed.raw_hex, 0))
        .map(|blob_id| {
            format!(
                r#"
  <div class="topo-actions"><a class="btn-secondary" href="{}/blob/{}">Open Blob Explorer</a></div>"#,
                ctx.cluster_prefix, blob_id
            )
        })
        .unwrap_or_default();
    let info_card = format!(
        r#"<div class="detail-card">
  <h3>Chunk Info</h3>
  {}{}{}{}{}{}
</div>"#,
        detail_row(
            "Chunk ID",
            &format!(
                r#"<code style="font-size:12px">{}</code>"#,
                components::html_escape(&result.parsed.raw_hex)
            )
        ),
        chunk_num_row,
        detail_row("Chain ID", &format!("{chain_link}{chain_err}")),
        track_row,
        inode_row,
        blob_link,
    );

    // ── Per-replica cards ─────────────────────────────────────────────────
    // Collect the reference meta from the head replica (first one with data).
    let ref_meta: Option<serde_json::Value> = result
        .replicas
        .iter()
        .find_map(|r| r.rsp.as_ref().ok()?.meta.as_ref()?.get("value").cloned());

    let mut replica_cards = String::new();
    for r in &result.replicas {
        let role = if r.is_head && r.is_tail {
            r#"<span class="badge green">Head+Tail</span>"#
        } else if r.is_head {
            r#"<span class="badge green">Head</span>"#
        } else if r.is_tail {
            r#"<span class="badge gray">Tail</span>"#
        } else {
            r#"<span class="badge gray">Middle</span>"#
        };
        let node_link = format!(
            r#"<a href="{}/nodes/{}" class="id-link">{}</a>"#,
            ctx.cluster_prefix, r.node_id, r.node_id,
        );
        let target_link = format!(
            r#"<a href="{}/targets/{}" class="id-link">{}</a>"#,
            ctx.cluster_prefix, r.target_id, r.target_id,
        );
        let pub_badge = components::status_badge(&r.public_state);
        let loc_badge = components::status_badge(&r.local_state);
        let disk_index_html = components::disk_index_target_link(
            ctx.cluster_prefix,
            Some(r.node_id),
            Some(r.disk_index),
            crate::state::disk_media_at(space_info, r.node_id, r.disk_index),
        );

        let meta_section = render_meta_section(&r.rsp, ref_meta.as_ref());

        // Build parameters for the Check button.
        // chain_ver comes from target.vChainId.chainVer; size from meta.value.size.
        let check_section = {
            let chain_ver = r
                .target_json
                .as_ref()
                .and_then(|t| t.get("vChainId"))
                .and_then(|v| v.get("chainVer"))
                .and_then(|v| v.as_u64())
                .unwrap_or(0);
            let chunk_size = r
                .rsp
                .as_ref()
                .ok()
                .and_then(|rsp| rsp.meta.as_ref())
                .and_then(|m| m.get("value"))
                .and_then(|v| v.get("size"))
                .and_then(|v| v.as_u64())
                .unwrap_or(0);
            if !r.endpoint.is_empty() && chunk_size > 0 {
                let ep = components::html_escape(&r.endpoint);
                let at = components::html_escape(&r.auth_token);
                let cid = components::html_escape(&result.parsed.raw_hex);
                let btn_id = format!("chk-{}", r.target_id);
                let res_id = format!("chkr-{}", r.target_id);
                format!(
                    r#"<div style="margin-top:12px;padding-top:10px;border-top:1px solid #f1f5f9;display:flex;align-items:center;gap:10px">
  <button id="{btn_id}" class="btn"
    data-ep="{ep}" data-at="{at}" data-chain-id="{chain_id}" data-chain-ver="{chain_ver}"
    data-cid="{cid}" data-length="{chunk_size}" data-res="{res_id}" onclick="checkChunk(this)"
    style="font-size:12px;padding:4px 12px">Check</button>
  <span id="{res_id}" style="font-size:12px"></span>
</div>"#,
                    chain_id = result.chain_id,
                )
            } else {
                String::new()
            }
        };

        // Target info: render every field from the raw target JSON.
        let target_info_section = if let Some(tj) = &r.target_json {
            // Ordered list of fields to display (label, json_key, optional formatter).
            // Fields we skip: targetId (already in header), isHead/isTail (role badge).
            let fields: &[(&str, &str)] = &[
                ("Path", "path"),
                ("Chain ID", "chainId"),
                ("vChainId", "vChainId"),
                ("Disk Index", "diskIndex"),
                ("Prefix ID", "prefixId"),
                ("Chunk Engine", "useChunkEngine"),
                ("Disk Error", "diskError"),
                ("Low Space", "lowSpace"),
                ("Reject Create", "rejectCreateChunk"),
                ("Offline (User)", "offlineUponUserRequest"),
                ("Offline (Stop)", "offlineCausedByStop"),
                ("Disabled", "disabled"),
                ("Disabled At", "disabledTimestamp"),
                ("Disabled Persist Until", "disabledPersistTimestamp"),
                ("Last Verify", "lastVerifyTimestamp"),
                ("Move To Chain", "moveToChainId"),
                ("Chain Addresses", "chainAddresses"),
            ];
            let rows: String = fields
                .iter()
                .filter_map(|(label, key)| {
                    let v = tj.get(*key)?;
                    // Server timestamps arrive as epoch/empty when disabled is
                    // unset; render those as a muted dash.
                    if *key == "disabledTimestamp" || *key == "disabledPersistTimestamp" {
                        let value = match v {
                            serde_json::Value::String(s) => {
                                components::format_timestamp_or(s, "—")
                            }
                            serde_json::Value::Null => "—".to_string(),
                            other => components::html_escape(&other.to_string()),
                        };
                        return Some(detail_row(label, &value));
                    }
                    if v.is_null() {
                        return None;
                    }
                    if *key == "diskIndex" {
                        let disk = v
                            .as_u64()
                            .map(|disk| disk as u32)
                            .unwrap_or(r.disk_index);
                        let media = crate::state::disk_media_at(space_info, r.node_id, disk);
                        let html = components::disk_index_target_link(
                            ctx.cluster_prefix,
                            Some(r.node_id),
                            Some(disk),
                            media,
                        );
                        return Some(detail_row(label, &html));
                    }
                    // Format the value sensibly.
                    let display = match v {
                        serde_json::Value::Bool(b) => {
                            if *b {
                                r#"<span class="badge red">yes</span>"#.to_string()
                            } else {
                                r#"<span style="color:#94a3b8">no</span>"#.to_string()
                            }
                        }
                        serde_json::Value::String(s) => {
                            // Detect path-like strings.
                            if *key == "path" {
                                format!(
                                    r#"<span style="font-size:12px;font-family:monospace">{}</span>"#,
                                    components::html_escape(s)
                                )
                            } else {
                                components::html_escape(s)
                            }
                        }
                        serde_json::Value::Array(arr) => {
                            // chainAddresses: list of {targetId, publicState, address}
                            arr.iter()
                                .map(|item| {
                                    let tid = item.get("targetId").map(|v| v.to_string()).unwrap_or_default();
                                    let addr = item.get("address").and_then(|v| v.as_str()).unwrap_or("");
                                    let state = item.get("publicState").and_then(|v| v.as_str()).unwrap_or("");
                                    format!(
                                        r#"<span style="font-size:12px;font-family:monospace">{addr}</span> <span style="color:#64748b;font-size:11px">(target {tid}, {state})</span>"#
                                    )
                                })
                                .collect::<Vec<_>>()
                                .join("<br>")
                        }
                        serde_json::Value::Object(map) => {
                            // vChainId: {chainId, chainVer} → "100 ver 7"
                            if let (Some(cid), Some(ver)) =
                                (map.get("chainId"), map.get("chainVer"))
                            {
                                format!("{cid} ver {ver}")
                            } else {
                                components::html_escape(&v.to_string())
                            }
                        }
                        other => other.to_string(),
                    };
                    Some(detail_row(label, &display))
                })
                .collect();
            format!(
                r#"<div style="margin-top:10px;border-top:1px solid #f1f5f9;padding-top:8px">
<div style="font-size:11px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:6px">Target Info</div>
{rows}</div>"#,
            )
        } else {
            String::new()
        };

        let escaped_hostname = components::html_escape(&r.node_hostname);
        replica_cards.push_str(&format!(
            r#"<div class="detail-card" style="width:{CARD_WIDTH};max-width:100%;flex-shrink:0">
  <h3 style="display:flex;justify-content:space-between;align-items:center">
    <span>Target {target_link}</span>
    {role}
  </h3>
  {}{}{}{}
  {target_info_section}
  {meta_section}
  {check_section}
</div>"#,
            detail_row("Node", &format!("{node_link} ({escaped_hostname})")),
            detail_row("Disk Index", &disk_index_html),
            detail_row("Public State", &pub_badge),
            detail_row("Local State", &loc_badge),
        ));
    }

    // Fixed card width shared between the form and each replica card.
    const CARD_WIDTH: &str = "520px";

    // base_path for the API call (strip trailing cluster prefix from cluster_prefix).
    // cluster_prefix is like "/base/cluster_name"; the API is at /base/api/chunk-check.
    let api_base = ctx
        .cluster_prefix
        .rsplit_once('/')
        .map(|(base, _)| base)
        .unwrap_or("");

    let check_script = format!(
        r#"<script>
function checkChunk(btn) {{
  // values come from data- attributes so that none of them is ever parsed as script
  var d0 = btn.dataset, length = d0.length;
  var res = document.getElementById(d0.res);
  btn.disabled = true;
  res.innerHTML = '<span style="color:#64748b">Checking\u2026</span>';
  var url = '{api_base}/api/chunk-check?endpoint=' + encodeURIComponent(d0.ep)
    + '&auth_token=' + encodeURIComponent(d0.at)
    + '&chain_id=' + d0.chainId
    + '&chain_ver=' + d0.chainVer
    + '&chunk_id=' + encodeURIComponent(d0.cid)
    + '&length=' + length;
  fetch(url).then(function(r){{return r.json();}}).then(function(d){{
    btn.disabled = false;
    if (d.ok) {{
      res.textContent = '';
      var okSpan = document.createElement('span');
      okSpan.style.cssText = 'color:#15803d;font-weight:600';
      okSpan.textContent = '\u2713 OK';
      var detail = document.createElement('span');
      detail.style.color = '#64748b';
      detail.textContent = ' ' + length + ' bytes, ' + d.checksumType + ':' + d.checksumValue;
      res.appendChild(okSpan);
      res.appendChild(detail);
    }} else {{
      res.textContent = '';
      var failSpan = document.createElement('span');
      failSpan.style.cssText = 'color:#dc2626;font-weight:600';
      failSpan.textContent = '\u2717 FAIL';
      var errSpan = document.createElement('span');
      errSpan.style.cssText = 'color:#dc2626;font-size:11px';
      errSpan.textContent = ' ' + (d.error || 'unknown error');
      res.appendChild(failSpan);
      res.appendChild(errSpan);
    }}
  }}).catch(function(e){{
    btn.disabled = false;
    res.textContent = '';
    var errSpan = document.createElement('span');
    errSpan.style.color = '#dc2626';
    errSpan.textContent = 'Error: ' + e;
    res.appendChild(errSpan);
  }});
}}
</script>"#,
    );

    let replica_count = result.replicas.len();
    let content = format!(
        r#"{check_script}
<div style="display:flex;gap:16px;align-items:flex-start;margin-bottom:16px;flex-wrap:wrap">
  <div style="width:{CARD_WIDTH};max-width:100%;flex:1 1 320px;min-width:0">{form}</div>
  <div style="flex:1 1 420px;min-width:0">{info_card}</div>
</div>
<div style="margin-top:4px">
  <h3 style="margin:0 0 12px">Replicas ({replica_count})</h3>
  <div style="display:flex;gap:16px;overflow-x:auto;padding-bottom:4px">
    <div style="display:contents">{replica_cards}</div>
  </div>
</div>{mode_script}"#,
        mode_script = chunk_mode_script(),
    );

    components::layout(ctx, &content)
}
