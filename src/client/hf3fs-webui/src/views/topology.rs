//! HTML pages for file / blob topology inspection.
//!
//! Both pages share the renderers in this module: a compact "hero" row of
//! headline numbers, the chain flow (HEAD → MIDDLE → TAIL target cards), the
//! per-replica chunk metadata tables, the decoded inline `BlobMeta` card and
//! the EC fragment matrix.

use crate::components::{self, LayoutContext};
use crate::state::StorageNodeSpaceInfo;
use crate::topology::{
    BlobInspection, BlobState, ChainTopology, ChunkProbe, ChunkReplica, FileDistribution,
    LayoutInfo, TargetPlacement,
};
use std::collections::HashMap;

// ---------------------------------------------------------------------------
// Small formatting helpers
// ---------------------------------------------------------------------------

fn esc(value: &str) -> String {
    components::html_escape(value)
}

fn bytes(value: u64) -> String {
    components::format_bytes(value)
}

fn opt_bytes(value: Option<u64>) -> String {
    value.map(bytes).unwrap_or_else(|| "—".to_string())
}

fn opt_num(value: Option<u64>) -> String {
    value
        .map(|value| value.to_string())
        .unwrap_or_else(|| "—".to_string())
}

fn detail_row(label: &str, value: &str) -> String {
    format!(
        r#"<div class="detail-row"><div class="label">{label}</div><div class="value">{value}</div></div>"#
    )
}

fn code(value: &str) -> String {
    format!(r#"<code class="mono-chip">{}</code>"#, esc(value))
}

/// Link to the JSON API endpoint backing the current HTML result.
fn json_api_link(ctx: &LayoutContext, path_and_query: &str) -> String {
    format!(
        r#"<a class="btn-secondary" href="{}/api/v1/clusters/{}/{path_and_query}" target="_blank" rel="noopener">JSON API</a>"#,
        ctx.base_path,
        ctx.cluster_name.unwrap_or_default(),
    )
}

fn role_badge(role: &str) -> String {
    match role {
        "HEAD" => r#"<span class="badge green">HEAD</span>"#.to_string(),
        "TAIL" => r#"<span class="badge gray">TAIL</span>"#.to_string(),
        "HEAD+TAIL" => r#"<span class="badge green">HEAD+TAIL</span>"#.to_string(),
        "MIDDLE" => r#"<span class="badge gray">MIDDLE</span>"#.to_string(),
        other => format!(r#"<span class="badge gray">{}</span>"#, esc(other)),
    }
}

fn state_badges(public_state: &str, local_state: &str) -> String {
    format!(
        "{}{}",
        components::status_badge(public_state),
        components::status_badge(local_state)
    )
}

/// Hero tile with a headline value and an optional caption.
fn tile(label: &str, value: &str, sub: &str, accent: &str) -> String {
    let accent = if accent.is_empty() {
        String::new()
    } else {
        format!(" tile-{accent}")
    };
    let sub = if sub.is_empty() {
        String::new()
    } else {
        format!(r#"<div class="s">{sub}</div>"#)
    };
    format!(
        r#"<div class="topo-tile{accent}"><div class="k">{label}</div><div class="v">{value}</div>{sub}</div>"#
    )
}

fn state_pill(state: BlobState) -> String {
    let (class, label) = match state {
        BlobState::Cr => ("cr", "CR · replicated"),
        BlobState::Ec => ("ec", "EC · erasure coded"),
        BlobState::Encoding => ("encoding", "ENCODING · in flight"),
        BlobState::Absent => ("absent", "ABSENT · no chunk"),
        BlobState::Unknown => ("unknown", "UNKNOWN · RPC error"),
    };
    format!(r#"<span class="state-pill {class}">{label}</span>"#)
}

fn state_explanation(state: BlobState) -> &'static str {
    match state {
        BlobState::Cr => {
            "Only the DataChunk exists on the CR chain: the blob is stored with chain replication."
        }
        BlobState::Ec => {
            "The MetaChunk exists and the DataChunk is gone: the blob was erasure-coded. Readers read the inline BlobMeta from the MetaChunk and reconstruct the data from the EC fragments below."
        }
        BlobState::Encoding => {
            "A GcChunk exists: an encode or GC transition is in flight for this blob. Retry after it completes."
        }
        BlobState::Absent => {
            "None of Data/Meta/GC chunks exists on the CR chain. The file chunk has no blob state yet (never written, or already removed)."
        }
        BlobState::Unknown => {
            "Some replica probes failed with an unexpected error; the blob state cannot be determined."
        }
    }
}

// ---------------------------------------------------------------------------
// Chain flow (HEAD → MIDDLE → TAIL targets)
// ---------------------------------------------------------------------------

fn target_card(
    ctx: &LayoutContext,
    target: &TargetPlacement,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let node = components::node_link(ctx.cluster_prefix, target.node_id);
    let target_link = components::target_link(ctx.cluster_prefix, target.target_id);
    let disk = match target.disk_index {
        Some(index) => {
            let href = components::disk_targets_href(ctx.cluster_prefix, target.node_id, index);
            components::disk_media_prefixed(
                crate::state::disk_media_at(space_info, target.node_id, index),
                &format!(r#"<a href="{href}" class="id-link">disk {index}</a>"#),
            )
        }
        None => "disk —".to_string(),
    };
    let disabled = if target.disabled {
        r#"<span class="badge red">DISABLED</span>"#.to_string()
    } else {
        String::new()
    };
    format!(
        r#"<div class="topo-node role-{role_class}">
  <div class="topo-node-head">{role}{disabled}</div>
  <div class="topo-host">{node}<span class="topo-hostname">{hostname}</span></div>
  <div class="topo-node-meta">
    <span>target {target_link}</span>
    <span>{disk}</span>
    <span>{used} used</span>
  </div>
  <div class="topo-node-states">{states}</div>
</div>"#,
        role_class = target.role.to_ascii_lowercase().replace(['+', ' '], "-"),
        role = role_badge(target.role),
        node = node,
        hostname = esc(&target.hostname),
        target_link = target_link,
        disk = disk,
        used = bytes(target.used_size_bytes),
        states = state_badges(target.public_state, target.local_state),
    )
}

fn chain_flow(
    ctx: &LayoutContext,
    chain: &ChainTopology,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let mut cards = String::new();
    for (index, target) in chain.targets.iter().enumerate() {
        if index > 0 {
            cards.push_str(r#"<div class="topo-link" aria-hidden="true"></div>"#);
        }
        cards.push_str(&target_card(ctx, target, space_info));
    }
    if chain.targets.is_empty() {
        cards.push_str(
            r#"<div class="topo-empty">no target of this chain is in the routing info</div>"#,
        );
    }
    let table = match (chain.chain_table_id, chain.chain_table_version) {
        (Some(id), Some(version)) => {
            let version_link = format!(
                r#"<a class="id-link" href="{}/chain-tables">table {id}@{version}</a>"#,
                ctx.cluster_prefix
            );
            format!(r#"<span class="topo-chain-meta">chain table {version_link}</span>"#)
        }
        _ => r#"<span class="topo-chain-meta">chain table —</span>"#.to_string(),
    };
    format!(
        r#"<div class="topo-chain">
  <div class="topo-chain-head">
    <span class="topo-chain-title">Chain {} {chain_link}</span>
    <span class="topo-chain-meta">version {}</span>
    {table}
    <span class="topo-chain-meta">{} target(s)</span>
  </div>
  <div class="topo-flow">{cards}</div>
</div>"#,
        chain.chain_id,
        chain.chain_version,
        chain.targets.len(),
        chain_link = components::chain_link(ctx.cluster_prefix, chain.chain_id),
    )
}

// ---------------------------------------------------------------------------
// Chunk probe tables
// ---------------------------------------------------------------------------

fn replica_row(
    ctx: &LayoutContext,
    replica: &ChunkReplica,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let target = if replica.target_id == 0 {
        "—".to_string()
    } else {
        components::target_link(ctx.cluster_prefix, replica.target_id)
    };
    let node = if replica.node_id == 0 {
        "—".to_string()
    } else {
        format!(
            r#"{}<span class="cell-sub">{}</span>"#,
            components::node_link(ctx.cluster_prefix, replica.node_id),
            esc(&replica.hostname)
        )
    };
    let result = if replica.present {
        let state = replica
            .chunk_state
            .clone()
            .unwrap_or_else(|| "—".to_string());
        format!(r#"<span class="badge blue">present</span><span class="cell-sub">{state}</span>"#,)
    } else if replica
        .error
        .as_deref()
        .is_some_and(|error| error.contains("ChunkMetadataNotFound"))
    {
        r#"<span class="cell-muted" title="Storage::ChunkMetadataNotFound">not present</span>"#
            .to_string()
    } else {
        let error = replica
            .error
            .clone()
            .unwrap_or_else(|| "missing".to_string());
        format!(r#"<span class="cell-error">{}</span>"#, esc(&error))
    };
    format!(
        r#"<tr>
  <td>{role}</td>
  <td>{target}</td>
  <td>{node}</td>
  <td class="num">{disk}</td>
  <td>{states}</td>
  <td class="num">{size}</td>
  <td>{result}</td>
  <td class="mono-cell">{versions}</td>
  <td class="mono-cell">{checksum}</td>
  <td class="mono-cell">{etag}</td>
</tr>"#,
        role = role_badge(replica.role),
        target = target,
        node = node,
        disk = match replica.disk_index {
            Some(index) if replica.node_id != 0 => components::disk_index_target_link(
                ctx.cluster_prefix,
                Some(replica.node_id),
                Some(index),
                crate::state::disk_media_at(space_info, replica.node_id, index),
            ),
            Some(index) => index.to_string(),
            None => "—".to_string(),
        },
        states = state_badges(replica.public_state, replica.local_state),
        size = opt_bytes(replica.size_bytes),
        result = result,
        versions = match (replica.commit_ver, replica.update_ver) {
            (Some(commit), Some(update)) => format!("c{commit} / u{update}"),
            (Some(commit), None) => format!("c{commit}"),
            _ => "—".to_string(),
        },
        checksum = match (&replica.checksum_type, replica.checksum_value) {
            (Some(kind), Some(value)) => format!("{kind} · {value:#010X}"),
            _ => "—".to_string(),
        },
        etag = replica.etag.clone().unwrap_or_else(|| "—".to_string()),
    )
}

fn probe_card(
    ctx: &LayoutContext,
    title: &str,
    probe: &ChunkProbe,
    note: &str,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let present = probe.present();
    let summary = match (present, probe.size_bytes()) {
        (true, Some(size)) => format!(
            r#"<span class="badge blue">present</span> <span class="cell-sub">{} · {size} B</span>"#,
            bytes(size)
        ),
        (true, None) => r#"<span class="badge blue">present</span>"#.to_string(),
        (false, _) => r#"<span class="badge gray">not present</span>"#.to_string(),
    };
    let mut rows = String::new();
    for replica in &probe.replicas {
        rows.push_str(&replica_row(ctx, replica, space_info));
    }
    let note = if note.is_empty() {
        String::new()
    } else {
        format!(r#"<div class="topo-note">{note}</div>"#)
    };
    format!(
        r#"<div class="detail-card">
  <h3>{title} <span class="count">{}</span> {summary}</h3>
  {note}
  <div class="table-wrap table-slim">
    <table>
      <thead><tr>
        <th>Role</th><th>Target</th><th>Node / Host</th><th>Disk</th><th>State</th>
        <th class="num">Size</th><th>Result</th><th>Ver</th><th>Checksum</th><th>ETag</th>
      </tr></thead>
      <tbody>{rows}</tbody>
    </table>
  </div>
</div>"#,
        probe.kind,
        note = note,
    )
}

// ---------------------------------------------------------------------------
// Blob meta card
// ---------------------------------------------------------------------------

fn blob_meta_card(ctx: &LayoutContext, blob: &BlobInspection) -> String {
    let state_line = detail_row("Blob state", &state_pill(blob.state));
    let explanation = format!(
        r#"<div class="topo-note">{}</div>"#,
        esc(state_explanation(blob.state))
    );
    let ids = format!(
        "{}{}{}{}",
        detail_row("Blob id (DataChunk)", &code(&blob.chunk_ids.data)),
        detail_row("MetaChunk", &code(&blob.chunk_ids.meta)),
        detail_row("GcChunk", &code(&blob.chunk_ids.gc)),
        detail_row("ECFragmentChunk", &code(&blob.chunk_ids.ec_fragment)),
    );

    let meta = match &blob.blob_meta {
        Some(meta) => {
            let checksum = format!(
                "{} · {:#010X}",
                meta.checksum_type_name, meta.checksum_value
            );
            let shuffle = if meta.shuffle_seed == 0 {
                "0 (EC chains in table order)".to_string()
            } else {
                format!("{:#018X} (MT19937-64 chain shuffle)", meta.shuffle_seed)
            };
            let mut rows = String::new();
            rows.push_str(&detail_row(
                "Original blob length",
                &bytes(u64::from(meta.length)),
            ));
            rows.push_str(&detail_row(
                "Encoding",
                &format!("{} ({})", esc(meta.encoding_name), meta.encoding),
            ));
            rows.push_str(&detail_row(
                "Fragments (k + m)",
                &format!(
                    "{} data + {} parity = {} chains",
                    meta.data_fragments,
                    meta.parity_fragments,
                    meta.total_fragments()
                ),
            ));
            rows.push_str(&detail_row(
                "EC chain table",
                &format!("table {}@{}", meta.ec_table_id, meta.ec_table_version),
            ));
            rows.push_str(&detail_row(
                "EC chain start",
                &format!(
                    "{} ({} fragment chains)",
                    meta.ec_chain_start,
                    meta.total_fragments()
                ),
            ));
            rows.push_str(&detail_row(
                "Fragment length",
                &format!("{} (padded)", bytes(meta.fragment_length())),
            ));
            rows.push_str(&detail_row("Checksum", &esc(&checksum)));
            rows.push_str(&detail_row("Shuffle seed", &esc(&shuffle)));
            rows
        }
        None => {
            if let Some(error) = &blob.blob_meta_error {
                format!(
                    r#"<div class="error-box">BlobMeta decode failed: {}</div>"#,
                    esc(error)
                )
            } else if blob.state == BlobState::Ec {
                r#"<div class="topo-note">This MetaChunk carries no inline payload.</div>"#
                    .to_string()
            } else {
                r#"<div class="topo-note">No MetaChunk on the CR chain, so this blob has no BlobMeta (only EC blobs carry one).</div>"#.to_string()
            }
        }
    };

    let mapping = match &blob.ec_mapping {
        Some(mapping) => detail_row(
            "CR↔EC mapping",
            &format!(
                r#"<a class="id-link" href="{}/ec-mappings/{}">mapping {}</a> · CR table {}@{} → EC table {}@{} · {} · {} data + {} parity · {} CR chains per group"#,
                ctx.cluster_prefix,
                mapping.mapping_id,
                mapping.mapping_id,
                mapping.cr_chain_table_id,
                mapping.cr_chain_table_version,
                mapping.ec_chain_table_id,
                mapping.ec_chain_table_version,
                esc(&mapping.encoding),
                mapping.data_fragments,
                mapping.parity_fragments,
                mapping.cr_group_size,
            ),
        ),
        None => String::new(),
    };

    // Inline payload size (the bytes the MetaChunk holds).
    let inline = blob
        .meta
        .first_present()
        .and_then(|replica| replica.inline_data_bytes)
        .map(|size| detail_row("Inline MetaChunk payload", &format!("{size} B")))
        .unwrap_or_default();

    format!(
        r#"<div class="detail-card">
  <h3>Blob state &amp; metadata</h3>
  {state_line}
  {ids}
  {explanation}
  {meta}
  {inline}
  {mapping}
</div>"#
    )
}

// ---------------------------------------------------------------------------
// EC fragment matrix
// ---------------------------------------------------------------------------

fn ec_card(ctx: &LayoutContext, blob: &BlobInspection) -> String {
    let Some(ec) = &blob.ec else {
        let note = match &blob.ec_error {
            Some(error) => format!(r#"<div class="error-box">{}</div>"#, esc(error)),
            None => r#"<div class="topo-note">No EC placement for this blob.</div>"#.to_string(),
        };
        return format!(r#"<div class="detail-card"><h3>EC fragments</h3>{note}</div>"#);
    };
    let present = ec
        .fragments
        .iter()
        .filter(|fragment| fragment.chunk.present())
        .count();
    let total = ec.fragments.len();
    let mut tiles = String::new();
    for fragment in &ec.fragments {
        let index = fragment.fragment_index;
        let is_data = fragment.kind == "Data";
        let label = if is_data {
            format!("D{index}")
        } else {
            format!("P{}", index - u32::from(ec.data_fragments))
        };
        let present = fragment.chunk.present();
        let size = fragment.chunk.size_bytes().map(bytes);
        let host = fragment
            .chunk
            .first_present()
            .map(|replica| replica.hostname.clone())
            .unwrap_or_else(|| "—".to_string());
        let state = fragment
            .chunk
            .first_present()
            .and_then(|replica| replica.chunk_state.clone())
            .unwrap_or_else(|| "missing".to_string());
        let missing_class = if present { "" } else { " missing" };
        let kind_class = if is_data { "data" } else { "parity" };
        tiles.push_str(&format!(
            r#"<div class="ec-tile {kind_class}{missing_class}">
  <div class="ec-tile-head"><span class="ec-index">{label}</span><span class="ec-kind">{kind}</span></div>
  <div class="ec-chain">{chain}</div>
  <div class="ec-host">{host}</div>
  <div class="ec-foot"><span>{state}</span><span>{size}</span></div>
</div>"#,
            kind = if is_data { "data" } else { "parity" },
            chain = components::chain_link(ctx.cluster_prefix, fragment.chain_id),
            host = esc(&host),
            state = esc(&state),
            size = size.unwrap_or_else(|| "—".to_string()),
        ));
    }
    let shuffle = if ec.shuffle_seed == 0 {
        "EC chain table order".to_string()
    } else {
        format!("an MT19937-64 shuffle with seed {:#X}", ec.shuffle_seed)
    };
    let missing = total.saturating_sub(present);
    let health = if present == total {
        format!(r#"<span class="badge green">all {total} fragments present</span>"#)
    } else {
        format!(r#"<span class="badge red">{missing} fragment(s) missing</span>"#)
    };
    format!(
        r#"<div class="detail-card">
  <h3>EC fragments <span class="count">{} data + {} parity</span> {health}</h3>
  <div class="topo-note">Each fragment is an ECFragmentChunk (<code>0x03</code>) on a chain of EC table <a class="id-link" href="{}/chain-tables">{}@{}</a>, {} bytes each; chain order uses {shuffle}.</div>
  <div class="ec-grid">{tiles}</div>
</div>"#,
        ec.data_fragments,
        ec.parity_fragments,
        ctx.cluster_prefix,
        ec.ec_table_id,
        ec.ec_table_version,
        bytes(ec.fragment_length_bytes),
    )
}

// ---------------------------------------------------------------------------
// Blob result header (shared by the Blob Explorer page)
// ---------------------------------------------------------------------------

fn state_class(state: BlobState) -> &'static str {
    match state {
        BlobState::Cr => "cr",
        BlobState::Ec => "ec",
        BlobState::Encoding => "encoding",
        BlobState::Absent => "absent",
        BlobState::Unknown => "unknown",
    }
}

fn state_label_short(state: BlobState) -> &'static str {
    match state {
        BlobState::Cr => "CR",
        BlobState::Ec => "EC",
        BlobState::Encoding => "ENCODING",
        BlobState::Absent => "ABSENT",
        BlobState::Unknown => "UNKNOWN",
    }
}

fn blob_header(blob: &BlobInspection) -> String {
    let mut tiles = String::new();
    tiles.push_str(&tile(
        "Blob state",
        &format!(
            r#"<span class="state-pill-inline {}">{}</span>"#,
            state_class(blob.state),
            state_label_short(blob.state)
        ),
        &format!("chain {}", blob.chain.chain_id),
        "",
    ));
    if let Some(meta) = &blob.blob_meta {
        tiles.push_str(&tile(
            "Blob length",
            &bytes(u64::from(meta.length)),
            &format!(
                "{} + {} EC fragments",
                meta.data_fragments, meta.parity_fragments
            ),
            "ec",
        ));
    } else if let Some(size) = blob.data.size_bytes() {
        tiles.push_str(&tile("Blob length", &bytes(size), "DataChunk size", "cr"));
    } else {
        tiles.push_str(&tile("Blob length", "—", "no chunk data", ""));
    }
    if let Some(ec) = &blob.ec {
        let present = ec
            .fragments
            .iter()
            .filter(|fragment| fragment.chunk.present())
            .count();
        tiles.push_str(&tile(
            "EC fragments",
            &format!("{present}/{}", ec.fragments.len()),
            &format!("{} each", bytes(ec.fragment_length_bytes)),
            "ec",
        ));
    }
    format!(r#"<div class="topo-hero">{tiles}</div>"#)
}

// ---------------------------------------------------------------------------
// File Topology page: whole-file distribution over chains / nodes / disks
// ---------------------------------------------------------------------------

fn layout_table(layouts: &[LayoutInfo]) -> String {
    if layouts.is_empty() {
        return r#"<div class="topo-note">No readable file layout.</div>"#.to_string();
    }
    let mut rows = String::new();
    for layout in layouts {
        let selected = if layout.selected {
            r#"<span class="badge blue">selected</span>"#.to_string()
        } else {
            String::new()
        };
        rows.push_str(&format!(
            r#"<tr>
  <td class="num">{version}</td>
  <td>{primary}</td>
  <td class="num">{table}@{table_version}</td>
  <td class="num">{chunk_size}</td>
  <td class="num">{stripe}</td>
  <td class="num">{quota}</td>
  <td class="num">{growth}</td>
  <td>{chains}</td>
  <td>{selected}</td>
</tr>"#,
            version = layout.version,
            primary = if layout.primary {
                r#"<span class="badge green">primary</span>"#
            } else {
                r#"<span class="badge gray">secondary</span>"#
            },
            table = layout.table_id,
            table_version = layout.table_version,
            chunk_size = bytes(layout.chunk_size_bytes),
            stripe = layout.stripe_size,
            quota = layout.stripe_quota_chunks,
            growth = layout.stripe_growth_factor,
            chains = esc(&layout.chains_kind),
            selected = selected,
        ));
    }
    format!(
        r#"<div class="table-wrap table-slim">
  <table>
    <thead><tr>
      <th class="num">Track</th><th>Role</th><th class="num">Table</th><th class="num">Chunk size</th>
      <th class="num">Stripe</th><th class="num">Q</th><th class="num">G</th><th>Chains</th><th></th>
    </tr></thead>
    <tbody>{rows}</tbody>
  </table>
</div>"#
    )
}

fn file_stat_card(ctx: &LayoutContext, dist: &FileDistribution) -> String {
    let inode = &dist.inode;
    let flags = if inode.flags.is_empty() {
        "—".to_string()
    } else {
        inode.flags.join(", ")
    };
    let physical = inode
        .physical_size_bytes
        .map(bytes)
        .unwrap_or_else(|| "—".to_string());
    let _ = ctx;
    format!(
        r#"<div class="detail-card">
  <h3>File stat <span class="count">{}</span></h3>
  {path_row}
  {inode_row}
  {type_row}
  {length_row}
  {physical_row}
  {truncate_row}
  {dyn_row}
  {flags_row}
  <h3 class="topo-subhead">Immutable layouts</h3>
  {layouts}
</div>"#,
        esc(&dist.path),
        path_row = detail_row("Path", &code(&dist.path)),
        inode_row = detail_row("Inode", &format!("{:#018x}", inode.inode_id)),
        type_row = detail_row("Type", &esc(&inode.file_type)),
        length_row = detail_row("Length", &opt_bytes(inode.length_bytes)),
        physical_row = detail_row("Physical size", &physical),
        truncate_row = detail_row("Truncate version", &opt_num(inode.truncate_version)),
        dyn_row = detail_row(
            "Dynamic stripe",
            &if inode.dyn_stripe == 0 {
                "disabled".to_string()
            } else {
                inode.dyn_stripe.to_string()
            },
        ),
        flags_row = detail_row("File flags", &esc(&flags)),
        layouts = layout_table(&inode.layouts),
    )
}

fn layout_card(ctx: &LayoutContext, dist: &FileDistribution) -> String {
    let descriptor = match dist.chains_kind.as_str() {
        "ChainRange" => format!(
            "ChainRange · base {}{}",
            dist.chains_base_index
                .map(|base| base.to_string())
                .unwrap_or_else(|| "—".to_string()),
            dist.chains_seed
                .map(|seed| format!(" · seed {seed:#X}"))
                .unwrap_or_default()
        ),
        other => esc(other),
    };
    let table_link = format!(
        r#"<a class="id-link" href="{}/chain-tables">table {}@{} ({} chains)</a>"#,
        ctx.cluster_prefix,
        dist.chain_table_id,
        dist.chain_table_version,
        dist.chain_table_chain_count
    );
    format!(
        r#"<div class="detail-card">
  <h3>Layout &amp; chain mapping <span class="count">track {track}</span></h3>
  {table_row}
  {descriptor_row}
  {chunk_size_row}
  {stripe_row}
  {qg_row}
  {chunks_row}
  {chains_row}
  <div class="topo-note">The whole file is mapped chunk-by-chunk through the layout's stripe slots (`chain_slot`); each slot resolves to one CR chain, and each chain has its own target set. Blob-level detail (Data/Meta/GC chunk state, inline BlobMeta, EC fragments) is in the Blob Explorer.</div>
</div>"#,
        track = dist.track,
        table_row = detail_row("Chain table", &table_link),
        descriptor_row = detail_row("Chains descriptor", &descriptor),
        chunk_size_row = detail_row("Chunk size", &bytes(dist.chunk_size_bytes)),
        stripe_row = detail_row("Stripe size (W)", &dist.layout.stripe_size.to_string()),
        qg_row = detail_row(
            "Progressive stripe (Q, G)",
            &format!(
                "Q = {}, G = {}",
                dist.layout.stripe_quota_chunks, dist.layout.stripe_growth_factor
            ),
        ),
        chunks_row = detail_row(
            "File chunks",
            &format!("{} chunks · {}", dist.total_chunks, bytes(dist.total_bytes)),
        ),
        chains_row = detail_row(
            "CR chains / targets",
            &format!(
                "{} chains · {} target(s)",
                dist.cr_chains.len(),
                dist.cr_chains
                    .iter()
                    .map(|chain| chain.targets.len())
                    .sum::<usize>()
            ),
        ),
    )
}

fn offset_chunk_card(ctx: &LayoutContext, dist: &FileDistribution) -> String {
    let Some(chunk) = &dist.offset_chunk else {
        return String::new();
    };
    let blob_page = format!(
        r#"<a class="btn-secondary" href="{}/blob/{}">Open Blob Explorer</a>"#,
        ctx.cluster_prefix, chunk.blob_id
    );
    let chunk_page = format!(
        r#"<a class="btn-secondary" href="{}/chunks?chunk_id={}&chain_id={}">Query Chunk page</a>"#,
        ctx.cluster_prefix, chunk.chunk_id, chunk.chain_id
    );
    let api_query = format!(
        "file-topology?path={}&offset={}&track={}",
        components::url_encode(&dist.path),
        chunk.offset,
        dist.track
    );
    let api_link = json_api_link(ctx, &api_query);
    let targets: String = chunk
        .targets
        .iter()
        .map(|target| {
            format!(
                r#"<div class="dist-target">{} {} <span class="muted">{}</span></div>"#,
                role_badge(target.role),
                components::node_link(ctx.cluster_prefix, target.node_id),
                esc(&target.hostname),
            )
        })
        .collect();
    format!(
        r#"<div class="detail-card">
  <h3>Chunk at offset {}</h3>
  {chunk_id_row}
  {blob_id_row}
  {index_row}
  {in_chunk_row}
  {chain_row}
  <div class="dist-targets">{targets}</div>
  <div class="topo-actions">{blob_page}{chunk_page}{api_link}</div>
</div>"#,
        chunk.offset,
        chunk_id_row = detail_row("Chunk id (DataChunk)", &code(&chunk.chunk_id)),
        blob_id_row = detail_row(
            "Blob id",
            &format!(
                r#"<a class="id-link mono-link" href="{}/blob/{}">{}</a>"#,
                ctx.cluster_prefix,
                chunk.blob_id,
                esc(&chunk.blob_id)
            )
        ),
        index_row = detail_row("Chunk index", &chunk.chunk_index.to_string()),
        in_chunk_row = detail_row("Offset in chunk", &format!("{} B", chunk.offset_in_chunk)),
        chain_row = detail_row(
            "CR chain",
            &format!(
                "{} (version {})",
                components::chain_link(ctx.cluster_prefix, chunk.chain_id),
                chunk.chain_version
            )
        ),
    )
}

/// Slot map: one uniform chip per layout stripe slot with its CR chain
/// (link to the chain page) and the number of file chunks in that slot.
fn slot_map_card(ctx: &LayoutContext, dist: &FileDistribution) -> String {
    let mut chips = String::new();
    for (slot, chain_id) in dist.slot_chains.iter().enumerate() {
        let chunks = dist
            .slot_chunk_counts
            .get(slot)
            .copied()
            .unwrap_or_default();
        let (class, chunk_label) = if chunks == 0 {
            ("slot-chip empty", "—".to_string())
        } else if chunks == 1 {
            ("slot-chip active", "1 chunk".to_string())
        } else {
            ("slot-chip active", format!("{chunks} chunks"))
        };
        chips.push_str(&format!(
            r#"<a class="{class}" href="{}/chains/{}" title="stripe slot {slot} → chain {chain_id}"><span class="slot-slot">slot {slot}</span><span class="slot-chain">{chain_id}</span><span class="slot-chunks">{chunk_label}</span></a>"#,
            ctx.cluster_prefix, chain_id,
        ));
    }
    format!(
        r#"<div class="detail-card">
  <h3>Stripe slot map <span class="count">{} slots · {} chains with chunks</span></h3>
  <div class="topo-note">Each chip is one layout stripe slot: the chain id links to the chain page and the badge is the number of file chunks in that slot. Empty slots are dimmed.</div>
  <div class="slot-grid">{chips}</div>
</div>"#,
        dist.slot_chains.len(),
        dist.cr_chains.len(),
    )
}

/// Independent EC map: where the file's EC fragment chunks land, aggregated
/// per (node, disk) and sorted by fragment count (highest first).
fn ec_placement_card(
    ctx: &LayoutContext,
    dist: &FileDistribution,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> String {
    let Some(ec) = &dist.ec_placement else {
        return String::new();
    };
    let mut chips = String::new();
    for node in &ec.nodes {
        let disk_text = node
            .disk_index
            .map(|disk| disk.to_string())
            .unwrap_or_else(|| "—".to_string());
        let disk = match node.disk_index {
            Some(disk) => {
                let href = components::disk_targets_href(ctx.cluster_prefix, node.node_id, disk);
                components::disk_media_prefixed(
                    crate::state::disk_media_at(space_info, node.node_id, disk),
                    &format!(r#"<a href="{href}" class="id-link">disk {disk}</a>"#),
                )
            }
            None => "disk —".to_string(),
        };
        let node_href = format!("{}/nodes/{}", ctx.cluster_prefix, node.node_id);
        chips.push_str(&format!(
            r#"<div class="slot-chip ec-chip" title="node {} ({}) · disk {} · {} fragment chunks from {} EC chains"><a class="slot-slot" href="{node_href}">node {}</a><span class="slot-chain">{disk}</span><span class="slot-chunks">{} frag</span></div>"#,
            node.node_id,
            esc(&node.hostname),
            disk_text,
            node.fragment_chunks,
            node.ec_chain_count,
            node.node_id,
            node.fragment_chunks,
        ));
    }
    let empty_note = if ec.nodes.is_empty() {
        r#"<div class="topo-note">The mapping exists but no EC chain target is in the routing info.</div>"#
    } else {
        ""
    };
    format!(
        r#"<div class="detail-card">
  <h3>EC node / disk frequency <span class="count">{} node/disk · {} fragment chunks</span></h3>
  <div class="topo-note">Independent from the stripe slot map: every file chunk is erasure-coded into {} data + {} parity fragments (CR→EC mapping, CR group of {} chains), and this map counts how many of the file's fragment chunks land on each (node, disk) — sorted by chunk count, highest first. Each chip links to the node page; counts come from the layout's CR→EC mapping and the cached routing info.</div>
  {empty_note}
  <div class="slot-grid">{chips}</div>
</div>"#,
        ec.nodes.len(),
        ec.total_fragment_chunks,
        ec.data_fragments,
        ec.parity_fragments,
        ec.cr_group_size,
    )
}

/// The file-topology page (form + optional whole-file distribution).
pub fn file_topology_page(
    ctx: &LayoutContext,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    path: &str,
    offset: &str,
    track: &str,
    result: Option<&Result<FileDistribution, String>>,
) -> String {
    let action = format!("{}/file-topology", ctx.cluster_prefix);
    let form = format!(
        r#"<div class="detail-card topo-form-card">
  <form method="GET" action="{action}" class="stack-form">
    <div class="form-row">
      <div class="field-grow">
        <label class="form-label" for="tp-path">File path</label>
        <input type="text" id="tp-path" name="path" value="{path}" class="form-input mono" required
               placeholder="/<deployment>/<cluster-dir>/path/to/file">
      </div>
    </div>
    <div class="form-row">
      <div class="field-narrow">
        <label class="form-label" for="tp-offset">Offset <span class="opt">optional</span></label>
        <input type="text" id="tp-offset" name="offset" value="{offset}" class="form-input"
               placeholder="—">
      </div>
      <div class="field-narrow">
        <label class="form-label" for="tp-track">Track <span class="opt">optional</span></label>
        <input type="text" id="tp-track" name="track" value="{track}" class="form-input"
               placeholder="primary">
      </div>
    </div>
    <div class="form-actions">
      <button type="submit" class="btn">Inspect file topology</button>
      <span class="form-hint">Whole-file distribution across CR chains from one meta stat. For a single blob's chunk state and EC fragments use the Blob Explorer.</span>
    </div>
  </form>
</div>"#,
        action = action,
        path = esc(path),
        offset = esc(offset),
        track = esc(track),
    );

    let body = match result {
        None => String::new(),
        Some(Err(error)) => format!(
            r#"<div class="error-box"><strong>File topology inspection failed.</strong><br>{}</div>"#,
            esc(error)
        ),
        Some(Ok(dist)) => {
            let total_targets: usize = dist.cr_chains.iter().map(|chain| chain.targets.len()).sum();
            let mut tiles = String::new();
            tiles.push_str(&tile(
                "File length",
                &bytes(dist.total_bytes),
                &format!("inode {:#x}", dist.inode.inode_id),
                "",
            ));
            tiles.push_str(&tile(
                "Chunk size",
                &bytes(dist.chunk_size_bytes),
                &format!("track {}", dist.track),
                "",
            ));
            tiles.push_str(&tile(
                "Chunks",
                &dist.total_chunks.to_string(),
                &format!("{} stripe slots", dist.slot_chains.len()),
                "",
            ));
            tiles.push_str(&tile(
                "CR chains",
                &dist.cr_chains.len().to_string(),
                &format!(
                    "{} / {} chain table chains",
                    dist.cr_chains.len(),
                    dist.chain_table_chain_count
                ),
                "ec",
            ));
            tiles.push_str(&tile(
                "Targets",
                &total_targets.to_string(),
                "chain replica placements",
                "",
            ));
            tiles.push_str(&tile(
                "Track",
                &dist.track.to_string(),
                "immutable layout version",
                "",
            ));
            let notes = if dist.notes.is_empty() {
                String::new()
            } else {
                format!(
                    r#"<div class="topo-note">{}</div>"#,
                    dist.notes
                        .iter()
                        .map(|note| esc(note))
                        .collect::<Vec<_>>()
                        .join(" · ")
                )
            };
            format!(
                r#"<div class="topo-hero">{tiles}</div>
{notes}
<div class="detail-grid">
  {file_stat}
  {layout}
</div>
{offset_chunk}
{slot_map}
{ec_placement}"#,
                file_stat = file_stat_card(ctx, dist),
                layout = layout_card(ctx, dist),
                offset_chunk = offset_chunk_card(ctx, dist),
                slot_map = slot_map_card(ctx, dist),
                ec_placement = ec_placement_card(ctx, dist, space_info),
            )
        }
    };
    components::layout(ctx, &format!("{form}{body}"))
}

// ---------------------------------------------------------------------------
// Blob page
// ---------------------------------------------------------------------------

/// The blob-explorer page (form + optional result).
pub fn blob_page(
    ctx: &LayoutContext,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    blob_id: &str,
    chain_id: &str,
    result: Option<&Result<BlobInspection, String>>,
) -> String {
    let action = format!("{}/blob", ctx.cluster_prefix);
    let form = format!(
        r#"<div class="detail-card card-narrow topo-form-card">
  <form method="GET" action="{action}" class="stack-form">
    <div class="form-row">
      <div class="field-grow">
        <label class="form-label" for="blob-id">Blob / chunk id</label>
        <input type="text" id="blob-id" name="blob_id" value="{blob_id}" class="form-input mono" required
               placeholder="00000000-00000000-03E80000-00000000">
        <div class="form-hint">Any 16-byte file chunk id (DataChunk, MetaChunk, GcChunk or ECFragmentChunk); it is normalized to the blob's DataChunk id.</div>
      </div>
      <div class="field-narrow">
        <label class="form-label" for="blob-chain">Chain ID <span class="opt">optional</span></label>
        <input type="text" id="blob-chain" name="chain_id" value="{chain_id}" class="form-input"
               placeholder="auto">
      </div>
    </div>
    <div class="form-actions">
      <button type="submit" class="btn">Inspect blob</button>
      <span class="form-hint">Reads Data/Meta/GC chunk metadata from the CR chain and, for EC blobs, every fragment chunk from the EC chains.</span>
    </div>
  </form>
</div>"#,
        action = action,
        blob_id = esc(blob_id),
        chain_id = esc(chain_id),
    );

    let body = match result {
        None => String::new(),
        Some(Err(error)) => format!(
            r#"<div class="error-box"><strong>Blob inspection failed.</strong><br>{}</div>"#,
            esc(error)
        ),
        Some(Ok(blob)) => format!(
            r#"{header}
<div class="topo-actions">{api_link}</div>
<div class="detail-card">
  <h3>CR chain topology</h3>
  {chain_flow}
</div>
<div class="detail-grid">
  {blob_meta}
  {ec}
</div>
{probe_data}
{probe_meta}
{probe_gc}"#,
            header = blob_header(blob),
            api_link = json_api_link(ctx, &format!("blobs/{}", blob.blob_id)),
            chain_flow = chain_flow(ctx, &blob.chain, space_info),
            blob_meta = blob_meta_card(ctx, blob),
            ec = ec_card(ctx, blob),
            probe_data = probe_card(ctx, "DataChunk", &blob.data, "", space_info),
            probe_meta = probe_card(
                ctx,
                "MetaChunk",
                &blob.meta,
                "Inline blob metadata chunk; its payload is the serialized BlobMeta.",
                space_info,
            ),
            probe_gc = probe_card(
                ctx,
                "GcChunk",
                &blob.gc,
                "Transient marker written during an encode / GC transition.",
                space_info,
            ),
        ),
    };
    components::layout(ctx, &format!("{form}{body}"))
}
