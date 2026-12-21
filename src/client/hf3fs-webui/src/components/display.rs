use hf3fs_client::{
    ConfigStatus, DiskMediaType, EncodingType, LocalTargetState, NodeStatus, NodeType,
    PublicTargetState, ReleaseVersion,
};
use std::collections::HashMap;

// ---------------------------------------------------------------------------
// HTML escape
// ---------------------------------------------------------------------------

pub fn html_escape(s: &str) -> String {
    s.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
        .replace('\'', "&#39;")
        .replace('\\', "&#92;")
}

/// Percent-encode a string for use in a URL query parameter value.
/// Encodes all characters except unreserved ones (A-Z a-z 0-9 - _ . ~).
pub fn url_encode(s: &str) -> String {
    s.bytes()
        .flat_map(|b| match b {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' | b'~' => {
                vec![b as char]
            }
            _ => format!("%{:02X}", b).chars().collect(),
        })
        .collect()
}

// ---------------------------------------------------------------------------
// Byte formatting
// ---------------------------------------------------------------------------

pub fn format_bytes(bytes: u64) -> String {
    const KIB: u64 = 1024;
    const MIB: u64 = 1024 * KIB;
    const GIB: u64 = 1024 * MIB;
    const TIB: u64 = 1024 * GIB;
    const PIB: u64 = 1024 * TIB;

    if bytes >= PIB {
        format!("{:.2} PiB", bytes as f64 / PIB as f64)
    } else if bytes >= TIB {
        format!("{:.2} TiB", bytes as f64 / TIB as f64)
    } else if bytes >= GIB {
        format!("{:.2} GiB", bytes as f64 / GIB as f64)
    } else if bytes >= MIB {
        format!("{:.2} MiB", bytes as f64 / MIB as f64)
    } else if bytes >= KIB {
        format!("{:.2} KiB", bytes as f64 / KIB as f64)
    } else {
        format!("{bytes} B")
    }
}

/// Format an integer count with thousands separators, e.g. `12,000`.
pub fn format_count(n: usize) -> String {
    let digits = n.to_string();
    let mut out = String::with_capacity(digits.len() + digits.len() / 3);
    for (i, ch) in digits.chars().enumerate() {
        if i > 0 && (digits.len() - i) % 3 == 0 {
            out.push(',');
        }
        out.push(ch);
    }
    out
}

/// Format a server timestamp for display. Empty values and the epoch
/// ("1970-01-01" / "1969-12-31" depending on local offset) mean "never" or
/// "unset" and render as `fallback`; every other value is HTML-escaped.
pub fn format_timestamp_or(raw: &str, fallback: &str) -> String {
    if raw.is_empty() || raw.starts_with("1970-01-01") || raw.starts_with("1969-12-31") {
        fallback.to_string()
    } else {
        html_escape(raw)
    }
}

// ---------------------------------------------------------------------------
// Parse capacity string (e.g. "16TB", "8T", "1.5TB") into bytes
// ---------------------------------------------------------------------------

pub fn parse_capacity(s: &str) -> Option<u64> {
    let s = s.trim().to_uppercase();
    // Find where the digits/period end and the unit begins.
    let num_end = s
        .find(|c: char| !c.is_ascii_digit() && c != '.')
        .unwrap_or(s.len());
    let num_str = &s[..num_end];
    let unit = s[num_end..].trim();

    let value: f64 = num_str.parse().ok()?;
    let multiplier: u64 = match unit {
        "B" => 1,
        "K" | "KB" | "KIB" => 1024,
        "M" | "MB" | "MIB" => 1024u64.pow(2),
        "G" | "GB" | "GIB" => 1024u64.pow(3),
        "T" | "TB" | "TIB" => 1024u64.pow(4),
        "P" | "PB" | "PIB" => 1024u64.pow(5),
        "" => 1,          // bare number = bytes
        _ => return None, // unknown unit
    };

    Some((value * multiplier as f64) as u64)
}

// ---------------------------------------------------------------------------
// Status badge
// ---------------------------------------------------------------------------

/// Canonical badge colour for a status value. Semantics shared by every page:
/// red = failure, crimson = EC group unserviceable, orange = urgent but still
/// serving, yellow = transient attention, green = healthy, gray = neutral.
pub fn status_color(status: &str) -> &'static str {
    match status {
        "SERVING"
        | "HEARTBEAT_CONNECTED"
        | "PRIMARY_MGMTD"
        | "UPTODATE"
        | "ONLINE"
        | "NORMAL"
        | "OK" => "green",
        "HEARTBEAT_FAILED" | "OFFLINE" | "LASTSRV" | "DAMAGED" | "INVALID" | "FAILED"
        | "IO_FAILED" | "UNAVAILABLE" => "red",
        "SYNCING"
        | "WAITING"
        | "HEARTBEAT_CONNECTING"
        | "DIRTY"
        | "STALE"
        | "EVICTING"
        | "EC"
        | "CR+EC"
        | "PARTIAL" => "yellow",
        // EC group without enough serving chains to reconstruct reads: worse
        // than CRITICAL, but the chain itself still has a serving target.
        "UNSERVICEABLE" => "crimson",
        // Urgent but still serving: deeper than the transient yellow states and
        // deliberately distinct from the red failure states.
        "CRITICAL" => "orange",
        _ => "gray",
    }
}

pub fn status_badge(status: &str) -> String {
    let color = status_color(status);
    format!(r#"<span class="badge {color}">{status}</span>"#)
}

/// Render a status badge, turning a `SYNCING` badge into a recovery-progress
/// capsule: the percentage is appended to the label and a green fill (the same
/// green as the `SERVING` badge) grows behind the text up to that percentage.
/// A progress that rounds to `0.0%` renders the plain badge exactly like
/// [`status_badge`], as does every other status.
pub fn status_badge_with_progress(status: &str, sync_progress: Option<f64>) -> String {
    let Some(pct) = sync_progress.filter(|_| status == "SYNCING") else {
        return status_badge(status);
    };
    // Round to the displayed one decimal first: a value that would render as
    // `0.0%` is treated as no measured progress and keeps the plain badge.
    let pct = (pct.clamp(0.0, 100.0) * 10.0).round() / 10.0;
    if pct <= 0.0 {
        return status_badge(status);
    }
    format!(
        r#"<span class="badge yellow badge-sync" style="--sync-progress:{pct:.1}%">SYNCING <span class="badge-sync-pct">{pct:.1}%</span></span>"#
    )
}

// ---------------------------------------------------------------------------
// Truncated, expandable text
// ---------------------------------------------------------------------------

/// Render text as a single-line, ellipsised cell value that expands on click
/// (or Enter/Space) and whose full content is also available in the hover
/// title. `class` selects the max-width preset (e.g. `is-user`, `is-root`).
pub fn truncate_text(text: &str, class: &str) -> String {
    let escaped = html_escape(text);
    format!(
        r#"<span class="truncate-text {class}" role="button" tabindex="0" aria-expanded="false" title="{escaped}">{escaped}</span>"#,
    )
}

// ---------------------------------------------------------------------------
// Cluster kind (SSD / HDD)
// ---------------------------------------------------------------------------

/// Cluster naming rule: any cluster whose name contains `hdd` (case-insensitive)
/// is an HDD cluster; every other cluster is treated as an SSD cluster.
pub fn is_hdd_cluster(name: &str) -> bool {
    name.to_ascii_lowercase().contains("hdd")
}

/// Majority media type among disks with a reported media type. Returns `None`
/// when no disk reports a media type, fewer than half the disks do, SSD and HDD
/// counts tie, so callers fall back to the cluster-name heuristic.
pub fn majority_disk_media(
    media_types: impl IntoIterator<Item = DiskMediaType>,
) -> Option<DiskMediaType> {
    let (mut ssd, mut hdd, mut unknown) = (0usize, 0usize, 0usize);
    for media in media_types {
        match media {
            DiskMediaType::SSD => ssd += 1,
            DiskMediaType::HDD => hdd += 1,
            DiskMediaType::Unknown => unknown += 1,
        }
    }
    let known = ssd + hdd;
    if known == 0 || known <= unknown {
        return None;
    }
    match ssd.cmp(&hdd) {
        std::cmp::Ordering::Greater => Some(DiskMediaType::SSD),
        std::cmp::Ordering::Less => Some(DiskMediaType::HDD),
        std::cmp::Ordering::Equal => None,
    }
}

/// Small disk-kind icon rendered before a cluster name. Uses the actual
/// disk-media majority when known, falling back to the cluster-name heuristic
/// when storage servers do not report media types yet. The icon shape (disk
/// platter vs memory chip) plus the tooltip/aria-label tells SSD and HDD
/// clusters apart without adding textual noise.
pub fn cluster_kind_icon_for(name: &str, media_kind: Option<DiskMediaType>) -> String {
    let is_hdd = match media_kind {
        Some(DiskMediaType::HDD) => true,
        Some(DiskMediaType::SSD) => false,
        _ => is_hdd_cluster(name),
    };
    let (icon, label) = if is_hdd {
        ("hdd", "HDD cluster")
    } else {
        ("ssd", "SSD cluster")
    };
    format!(
        r##"<span class="cluster-kind is-{icon}" role="img" aria-label="{label}" title="{label}"><svg class="icon" aria-hidden="true" focusable="false"><use href="#i-{icon}"/></svg></span>"##,
    )
}

// ---------------------------------------------------------------------------
// Disk media type (SSD / HDD)
// ---------------------------------------------------------------------------

/// Human-readable label of a disk media type reported by `spaceInfo`.
pub fn disk_media_str(media: DiskMediaType) -> &'static str {
    match media {
        DiskMediaType::SSD => "SSD",
        DiskMediaType::HDD => "HDD",
        DiskMediaType::Unknown => "UNKNOWN",
    }
}

/// Compact icon + label pill for a disk media type, shared by server-rendered
/// disk tables. `Unknown` renders nothing so clusters whose storage binaries do
/// not report media types yet show no extra badge.
pub fn disk_media_badge(media: DiskMediaType) -> String {
    let (kind, label, title) = match media {
        DiskMediaType::SSD => ("ssd", "SSD", "Solid-state drive"),
        DiskMediaType::HDD => ("hdd", "HDD", "Hard disk drive"),
        DiskMediaType::Unknown => return String::new(),
    };
    format!(
        r##"<span class="media-badge is-{kind}" title="{title}"><svg class="icon" aria-hidden="true" focusable="false"><use href="#i-{kind}"/></svg>{label}</span>"##,
    )
}

/// Disk media pill placed before a cell value (manufacturer, disk index, ...);
/// when the media type is unknown (older storage servers) only the value is
/// shown.
pub fn disk_media_prefixed(media: DiskMediaType, value_html: &str) -> String {
    let badge = disk_media_badge(media);
    if badge.is_empty() {
        value_html.to_string()
    } else {
        format!(r#"<span class="media-with-label">{badge}<span>{value_html}</span></span>"#)
    }
}

/// Disk media pill placed before the manufacturer text.
pub fn disk_media_manufacturer(media: DiskMediaType, manufacturer_html: &str) -> String {
    disk_media_prefixed(media, manufacturer_html)
}

/// Inline badge for the matched `server.storage.user_qos.disk_rules` entry.
/// `index` is the zero-based `qosRuleIndex` reported by the storage server;
/// the tooltip carries the rule details from the rendered config snapshot.
pub fn qos_rule_badge(
    snapshot: Option<&crate::qos_config::QosConfigSnapshot>,
    index: Option<u32>,
) -> String {
    let Some(index) = index else {
        return r#"<span class="badge green" title="No QoS disk rule matched (qosRuleIndex: null)">NONE</span>"#.to_string();
    };
    let (label, detail) = match snapshot.and_then(|snapshot| snapshot.rule(index)) {
        Some(rule) => (
            format!("#{index} {}", rule.short_match_label()),
            rule.summary(),
        ),
        None => (format!("#{index}"), "rule details unavailable".to_string()),
    };
    let title = html_escape(&format!("disk_rules[{index}]: {detail}"));
    format!(
        r#"<span class="badge blue" title="{title}">{}</span>"#,
        html_escape(&label)
    )
}

/// Href of the Targets page filtered to one disk (`node_id` + `disk_index`).
pub fn disk_targets_href(cluster_prefix: &str, node_id: u32, disk_index: u32) -> String {
    format!("{cluster_prefix}/targets?node_id={node_id}&disk_index={disk_index}")
}

/// Disk index linked to the filtered Targets page and preceded by its media
/// pill when known. A missing node or disk renders the plain disk value.
pub fn disk_index_target_link(
    cluster_prefix: &str,
    node_id: Option<u32>,
    disk_index: Option<u32>,
    media: DiskMediaType,
) -> String {
    match (node_id, disk_index) {
        (Some(node_id), Some(disk_index)) => {
            let href = disk_targets_href(cluster_prefix, node_id, disk_index);
            let link = format!(r#"<a href="{href}" class="id-link">{disk_index}</a>"#);
            disk_media_prefixed(media, &link)
        }
        _ => disk_index.map_or_else(|| "-".to_string(), |index| index.to_string()),
    }
}

// ---------------------------------------------------------------------------
// Base path prefix helper
// ---------------------------------------------------------------------------

pub fn prefixed(base: &str, path: &str) -> String {
    if base.is_empty() {
        path.to_string()
    } else {
        format!("{}{}", base, path)
    }
}

// ---------------------------------------------------------------------------
// Enum-to-string conversions
// ---------------------------------------------------------------------------

pub fn node_status_str(s: &NodeStatus) -> &'static str {
    match s {
        NodeStatus::PrimaryMgmtd => "PRIMARY_MGMTD",
        NodeStatus::HeartbeatConnected => "HEARTBEAT_CONNECTED",
        NodeStatus::HeartbeatConnecting => "HEARTBEAT_CONNECTING",
        NodeStatus::HeartbeatFailed => "HEARTBEAT_FAILED",
        NodeStatus::Disabled => "DISABLED",
    }
}

/// Render a disk/table usage bar with a right-aligned percentage label.
/// Used by every page that shows capacity or chunk-space utilisation, so the
/// visual weight and colour thresholds stay identical across the UI.
pub fn usage_bar(pct: f64) -> String {
    let (bar_color, _, _) = usage_colors(pct);
    format!(
        r#"<div class="usage-bar"><div class="usage-bar-track"><div class="usage-bar-fill" style="width:{pct:.1}%;background:{bar_color}"></div></div><span class="usage-bar-label">{pct:.1}%</span></div>"#,
    )
}

/// Returns (bar_color, text_color, bg_color) for a usage percentage.
/// Used globally for disk usage bars, chain usage bars, and badge colors.
pub fn usage_colors(pct: f64) -> (&'static str, &'static str, &'static str) {
    // (bar/text color, text color for dark-on-light, background color for badges)
    if pct >= 95.0 {
        ("#dc2626", "#991b1b", "#fee2e2") // deep red
    } else if pct >= 90.0 {
        ("#ef4444", "#991b1b", "#fee2e2") // red
    } else if pct >= 80.0 {
        ("#f59e0b", "#92400e", "#fef9c3") // amber
    } else if pct >= 70.0 {
        ("#eab308", "#92400e", "#fef9c3") // yellow
    } else {
        ("#22c55e", "#166534", "#f0fdf4") // green (low usage)
    }
}

pub fn node_type_str(t: &NodeType) -> &'static str {
    match t {
        NodeType::Mgmtd => "MGMTD",
        NodeType::Meta => "META",
        NodeType::Storage => "STORAGE",
        NodeType::Client => "CLIENT",
        NodeType::Fuse => "FUSE",
        NodeType::EcWorker => "EC_WORKER",
        NodeType::GcWorker => "GC_WORKER",
        NodeType::KvCache => "KVCACHE",
        NodeType::VeCache => "VECACHE",
        NodeType::MetaCacheDirectory => "META_CACHE_DIRECTORY",
    }
}

/// Parse a display string back to NodeType (for API params).
pub fn parse_node_type(s: &str) -> Option<NodeType> {
    match s {
        "MGMTD" => Some(NodeType::Mgmtd),
        "META" => Some(NodeType::Meta),
        "STORAGE" => Some(NodeType::Storage),
        "CLIENT" => Some(NodeType::Client),
        "FUSE" => Some(NodeType::Fuse),
        "EC_WORKER" => Some(NodeType::EcWorker),
        "GC_WORKER" => Some(NodeType::GcWorker),
        "KVCACHE" => Some(NodeType::KvCache),
        "VECACHE" => Some(NodeType::VeCache),
        "META_CACHE_DIRECTORY" => Some(NodeType::MetaCacheDirectory),
        _ => None,
    }
}

pub fn public_state_str(s: &PublicTargetState) -> &'static str {
    match s {
        PublicTargetState::Invalid => "INVALID",
        PublicTargetState::Serving => "SERVING",
        PublicTargetState::Lastsrv => "LASTSRV",
        PublicTargetState::Syncing => "SYNCING",
        PublicTargetState::Waiting => "WAITING",
        PublicTargetState::Offline => "OFFLINE",
    }
}

pub fn local_state_str(s: &LocalTargetState) -> &'static str {
    match s {
        LocalTargetState::Invalid => "INVALID",
        LocalTargetState::Uptodate => "UPTODATE",
        LocalTargetState::Online => "ONLINE",
        LocalTargetState::Offline => "OFFLINE",
    }
}

pub fn config_status_str(s: &ConfigStatus) -> &'static str {
    match s {
        ConfigStatus::Normal => "NORMAL",
        ConfigStatus::Dirty => "DIRTY",
        ConfigStatus::Failed => "FAILED",
        ConfigStatus::Unknown => "UNKNOWN",
        ConfigStatus::Stale => "STALE",
    }
}

pub fn encoding_type_str(t: &EncodingType) -> &'static str {
    match t {
        EncodingType::JerasureRsCauchy => "JERASURE_RS_CAUCHY",
        EncodingType::JerasureRsVand => "JERASURE_RS_VAND",
        EncodingType::IsaLRsCauchy => "ISA_L_RS_CAUCHY",
        EncodingType::IsaLRsVand => "ISA_L_RS_VAND",
        EncodingType::LiberasureecodeRsVand => "LIBERASURECODE_RS_VAND",
    }
}

// ---------------------------------------------------------------------------
// Target role
// ---------------------------------------------------------------------------

pub fn target_role(index: usize, total: usize) -> &'static str {
    if total <= 1 {
        "SINGLE"
    } else if index == 0 {
        "HEAD"
    } else if index == total - 1 {
        "TAIL"
    } else {
        "MIDDLE"
    }
}

// ---------------------------------------------------------------------------
// Release version formatting
// ---------------------------------------------------------------------------

pub fn format_release_version(v: &ReleaseVersion) -> String {
    match v.major_version {
        0 => {
            format!(
                "{}.{}.{}-{}-{:08x}",
                v.major_version,
                v.minor_version,
                v.patch_version,
                v.build_pipeline_id,
                v.commit_hash_short
            )
        }
        1 => {
            let tag_date = (v.build_time_in_seconds >> 32) as u32;
            let patch = (v.build_time_in_seconds & 0xFFFF_FFFF) as u32;
            let rel = if v.minor_version != 0 { "rel" } else { "dev" };
            format!(
                "{}-{}-{}-{}-{:08x}",
                tag_date, rel, patch, v.build_pipeline_id, v.commit_hash_short
            )
        }
        _ => {
            format!(
                "{}.{}.{}",
                v.major_version, v.minor_version, v.patch_version
            )
        }
    }
}

// ---------------------------------------------------------------------------
// Middle node CSS class helper
// ---------------------------------------------------------------------------

fn middle_css_class(middle_index: usize) -> &'static str {
    match middle_index % 10 {
        0 => "middle-0",
        1 => "middle-1",
        2 => "middle-2",
        3 => "middle-3",
        4 => "middle-4",
        5 => "middle-5",
        6 => "middle-6",
        7 => "middle-7",
        8 => "middle-8",
        9 => "middle-9",
        _ => "middle-0",
    }
}

/// Get the CSS class for a target at position `index` out of `total`.
pub fn role_css_class(index: usize, total: usize) -> &'static str {
    if total <= 1 || index == 0 {
        "head"
    } else if index == total - 1 {
        "tail"
    } else {
        middle_css_class(index - 1)
    }
}

// ---------------------------------------------------------------------------
// Entity links — cluster-scoped: /{cluster_name}/{entity}/{id}
// ---------------------------------------------------------------------------

/// Build a cluster-scoped link: `/{cluster_name}/{entity}/{id}`.
/// `cluster_prefix` should be `"/{cluster_name}"` (already URL-safe).
pub fn entity_link(cluster_prefix: &str, entity: &str, id: impl std::fmt::Display) -> String {
    format!(r#"<a href="{cluster_prefix}/{entity}/{id}" class="id-link">{id}</a>"#,)
}

pub fn node_link(cluster_prefix: &str, id: u32) -> String {
    entity_link(cluster_prefix, "nodes", id)
}

pub fn target_link(cluster_prefix: &str, id: u64) -> String {
    entity_link(cluster_prefix, "targets", id)
}

pub fn chain_link(cluster_prefix: &str, id: u32) -> String {
    entity_link(cluster_prefix, "chains", id)
}

// ---------------------------------------------------------------------------
// Chain table helpers
// ---------------------------------------------------------------------------

/// Get the latest version ChainTable from a versions map.
pub fn get_latest_chain_table(
    versions: &HashMap<String, hf3fs_client::ChainTable>,
) -> Option<&hf3fs_client::ChainTable> {
    versions
        .iter()
        .max_by_key(|(k, _)| k.parse::<u32>().unwrap_or(0))
        .map(|(_, v)| v)
}

/// Render a chain visualization (HEAD -> MIDDLE -> TAIL) with optional highlight.
pub fn chain_viz(
    targets: &[hf3fs_client::ChainTargetInfo],
    highlight_target_id: Option<u64>,
) -> String {
    let total = targets.len();
    let mut parts = Vec::new();
    for (i, ct) in targets.iter().enumerate() {
        if i > 0 {
            parts.push(r#"<span class="arrow">&rarr;</span>"#.to_string());
        }
        let hl = match highlight_target_id {
            Some(ht) if ct.target_id == ht => " highlight",
            _ => "",
        };
        let role_str = target_role(i, total);
        let css_class = role_css_class(i, total);
        let tid = ct.target_id;
        parts.push(format!(
            r#"<span class="node{hl} {css_class}">{role_str}<br>{tid}</span>"#,
        ));
    }
    parts.join("\n")
}

/// Render the chain targets table for a given chain.
pub fn render_chain_targets_table(
    chain: &hf3fs_client::ChainInfo,
    info: &hf3fs_client::RoutingInfo,
    health: &crate::chain_health::ChainHealth,
    space_info: &HashMap<u32, crate::state::StorageNodeSpaceInfo>,
    highlight_target_id: Option<u64>,
    cluster_prefix: &str,
    chain_status: &'static str,
) -> String {
    let total = chain.targets.len();
    let mut rows = String::new();
    for (i, ct) in chain.targets.iter().enumerate() {
        let role = target_role(i, total);
        let ct_pub_str = public_state_str(&ct.public_state);
        let highlight = match highlight_target_id {
            Some(ht) if ct.target_id == ht => " style=\"font-weight:bold\"",
            _ => "",
        };
        let css_class = role_css_class(i, total);

        let ct_tid_str = ct.target_id.to_string();
        let target_info = info.targets.get(&ct_tid_str);
        let node_cell = target_info
            .and_then(|t| t.node_id)
            .map(|nid| node_link(cluster_prefix, nid))
            .unwrap_or_else(|| "-".to_string());
        let disk_index_value = target_info.and_then(|t| t.disk_index);
        let disk_index = disk_index_value
            .map(|d| d.to_string())
            .unwrap_or_else(|| "-".to_string());
        let disk_index_cell = match (target_info.and_then(|t| t.node_id), disk_index_value) {
            (Some(node_id), Some(di)) => disk_index_target_link(
                cluster_prefix,
                Some(node_id),
                Some(di),
                crate::state::disk_media_at(space_info, node_id, di),
            ),
            _ => disk_index,
        };
        let used_size = target_info
            .map(|t| format_bytes(t.used_size))
            .unwrap_or_else(|| "-".to_string());

        let tid = ct.target_id;
        let badge_ct = status_badge_with_progress(ct_pub_str, health.target_sync_progress(tid));
        // The chain's derived status repeated per target: a target of a
        // CRITICAL/UNSERVICEABLE chain is marked here too, even when the target
        // itself is still SERVING.
        let badge_chain = status_badge(chain_status);

        rows.push_str(&format!(
            r#"<tr{highlight}>
  <td class="role-cell role-{css_class}">{role}</td>
  <td style="white-space:nowrap">{}</td>
  <td>{badge_ct}</td>
  <td>{badge_chain}</td>
  <td style="white-space:nowrap">{node_cell}</td>
  <td style="white-space:nowrap">{disk_index_cell}</td>
  <td style="white-space:nowrap">{used_size}</td>
</tr>"#,
            target_link(cluster_prefix, tid),
        ));
    }

    format!(
        r#"<table><thead><tr>
  <th>Role</th><th>Target ID</th><th>State</th><th>Chain Status</th><th>Node ID</th><th>Disk Index</th><th>Used Size</th>
</tr></thead>
<tbody>{rows}</tbody></table>"#,
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn disk_media_badge_renders_ssd_hdd_and_omits_unknown() {
        assert!(disk_media_badge(DiskMediaType::SSD).contains(r#"class="media-badge is-ssd""#));
        assert!(disk_media_badge(DiskMediaType::SSD).contains(">SSD</span>"));
        assert!(disk_media_badge(DiskMediaType::HDD).contains(r#"class="media-badge is-hdd""#));
        assert!(disk_media_badge(DiskMediaType::HDD).contains(">HDD</span>"));
        assert_eq!(disk_media_badge(DiskMediaType::Unknown), "");

        let known = disk_media_manufacturer(DiskMediaType::SSD, "Vendor");
        assert!(known.contains(r#"class="media-with-label""#));
        assert!(known.contains(">Vendor</span>"));
        assert_eq!(
            disk_media_manufacturer(DiskMediaType::Unknown, "Vendor"),
            "Vendor"
        );

        let indexed = disk_media_prefixed(DiskMediaType::HDD, "3");
        assert!(indexed.contains(r#"class="media-with-label""#));
        assert!(indexed.contains(r#"class="media-badge is-hdd""#));
        assert!(indexed.contains("<span>3</span>"));
        assert_eq!(disk_media_prefixed(DiskMediaType::Unknown, "3"), "3");
    }

    #[test]
    fn majority_disk_media_picks_the_dominant_known_media() {
        assert_eq!(
            majority_disk_media([DiskMediaType::HDD, DiskMediaType::HDD, DiskMediaType::SSD]),
            Some(DiskMediaType::HDD)
        );
        assert_eq!(
            majority_disk_media([DiskMediaType::SSD, DiskMediaType::SSD, DiskMediaType::HDD]),
            Some(DiskMediaType::SSD)
        );
        // No reported media types or mostly-unknown samples fall back.
        assert_eq!(
            majority_disk_media([DiskMediaType::Unknown, DiskMediaType::Unknown]),
            None
        );
        assert_eq!(
            majority_disk_media([DiskMediaType::SSD, DiskMediaType::Unknown]),
            None
        );
        // Ties fall back as well.
        assert_eq!(
            majority_disk_media([DiskMediaType::SSD, DiskMediaType::HDD]),
            None
        );
    }

    #[test]
    fn qos_rule_badge_shows_index_match_and_tooltip() {
        let snapshot = crate::qos_config::QosConfigSnapshot {
            rules: vec![crate::qos_config::QosDiskRule {
                media_type: Some("HDD".to_string()),
                model_prefix: Some("MODEL-HDD".to_string()),
                read_bytes_per_disk: Some("10MB".to_string()),
                read_iops_per_disk: Some(10),
                ..Default::default()
            }],
            config_version: 50,
            fetched_at: std::time::Instant::now(),
            last_error: None,
        };
        let html = qos_rule_badge(Some(&snapshot), Some(0));
        assert!(html.contains(r#"class="badge blue""#));
        assert!(html.contains(">#0 HDD MODEL-HDD*</span>"));
        assert!(html.contains("disk_rules[0]: media_type=HDD, model_prefix=MODEL-HDD"));
        assert!(html.contains("read 10MB / 10 IOPS"));

        let missing = qos_rule_badge(Some(&snapshot), Some(3));
        assert!(missing.contains(">#3</span>"));
        assert!(missing.contains("rule details unavailable"));
        let unmatched = qos_rule_badge(None, None);
        assert!(unmatched.contains(r#"class="badge green""#));
        assert!(unmatched.contains("No QoS disk rule matched"));
        assert!(unmatched.contains(">NONE</span>"));
    }

    #[test]
    fn disk_index_target_link_prefixes_media_and_links_to_filtered_targets() {
        let link = disk_index_target_link("/c", Some(4), Some(1), DiskMediaType::HDD);
        assert!(link.contains(r#"href="/c/targets?node_id=4&disk_index=1""#));
        assert!(link.contains(r#"class="media-with-label""#));
        assert!(link.contains(r#"class="media-badge is-hdd""#));
        assert!(link.contains(r#"class="id-link">1</a>"#));

        let unknown = disk_index_target_link("/c", Some(4), Some(1), DiskMediaType::Unknown);
        assert!(unknown.contains(r#"href="/c/targets?node_id=4&disk_index=1""#));
        assert!(!unknown.contains("media-badge"));

        assert_eq!(
            disk_index_target_link("/c", None, Some(2), DiskMediaType::HDD),
            "2"
        );
        assert_eq!(
            disk_index_target_link("/c", Some(4), None, DiskMediaType::HDD),
            "-"
        );
    }

    #[test]
    fn cluster_kind_icon_prefers_reported_media_over_the_name() {
        let hdd = cluster_kind_icon_for("my_ssd_named_cluster", Some(DiskMediaType::HDD));
        assert!(hdd.contains("is-hdd"));
        assert!(hdd.contains("HDD cluster"));
        let ssd = cluster_kind_icon_for("my_hdd_cluster", Some(DiskMediaType::SSD));
        assert!(ssd.contains("is-ssd"));
        assert!(ssd.contains("SSD cluster"));
        let fallback = cluster_kind_icon_for("my_hdd_cluster", None);
        assert!(fallback.contains("is-hdd"));
    }

    #[test]
    fn lastsrv_uses_the_offline_failure_colour() {
        assert_eq!(status_color("LASTSRV"), status_color("OFFLINE"));
        assert_eq!(status_color("LASTSRV"), "red");
    }

    #[test]
    fn syncing_badge_shows_progress_when_known() {
        let html = status_badge_with_progress("SYNCING", Some(42.34));
        assert!(html.contains(r#"class="badge yellow badge-sync""#));
        assert!(html.contains("--sync-progress:42.3%"));
        assert!(html.contains("SYNCING"));
        assert!(html.contains("42.3%"));
        assert_eq!(
            status_badge_with_progress("SERVING", Some(50.0)),
            status_badge("SERVING"),
            "only a SYNCING badge carries progress"
        );
        assert_eq!(
            status_badge_with_progress("SYNCING", None),
            status_badge("SYNCING")
        );
        assert_eq!(
            status_badge_with_progress("SYNCING", Some(0.0)),
            status_badge("SYNCING"),
            "a 0% progress keeps the plain badge"
        );
        assert_eq!(
            status_badge_with_progress("SYNCING", Some(0.04)),
            status_badge("SYNCING"),
            "a progress that rounds to 0.0% keeps the plain badge"
        );
    }

    #[test]
    fn format_count_uses_thousands_separators() {
        assert_eq!(format_count(0), "0");
        assert_eq!(format_count(999), "999");
        assert_eq!(format_count(1000), "1,000");
        assert_eq!(format_count(330_000), "330,000");
    }

    #[test]
    fn truncate_text_is_escaped_and_expandable() {
        let html = truncate_text("a<b> & \"quoted\" long-user", "is-user");
        assert!(html.contains(r#"class="truncate-text is-user""#));
        assert!(html.contains(r#"role="button""#));
        assert!(html.contains(r#"tabindex="0""#));
        assert!(html.contains(r#"aria-expanded="false""#));
        assert!(html.contains("a&lt;b&gt; &amp; &quot;quoted&quot; long-user"));
        assert!(html.contains(r#"title="a&lt;b&gt; &amp; &quot;quoted&quot; long-user""#));
    }

    #[test]
    fn format_timestamp_or_handles_epoch_empty_and_escapes() {
        assert_eq!(format_timestamp_or("", "—"), "—");
        assert_eq!(format_timestamp_or("1970-01-01 00:00:00", "—"), "—");
        assert_eq!(format_timestamp_or("1969-12-31 16:00:00", "—"), "—");
        assert_eq!(
            format_timestamp_or("2025-01-02 03:04:05", "—"),
            "2025-01-02 03:04:05"
        );
        assert_eq!(
            format_timestamp_or("<b> & \"x\"", "—"),
            "&lt;b&gt; &amp; &quot;x&quot;"
        );
        assert_eq!(format_timestamp_or("", "Never"), "Never");
    }
}
