use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};
use crate::views::diff::{self, DiffTag};
use crate::views::highlight;

/// Configs list page — per-node-type summary of config versions and statuses.
pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    params: &HashMap<String, String>,
    config_versions: &HashMap<String, u64>,
    client_sessions: Option<&hf3fs_client::ListClientSessionsRsp>,
) -> String {
    let base_url = format!("{}/configs", ctx.cluster_prefix);
    let current_path = components::full_query_path(&base_url, params);

    let type_order: &[hf3fs_client::NodeType] = &[
        hf3fs_client::NodeType::Mgmtd,
        hf3fs_client::NodeType::Meta,
        hf3fs_client::NodeType::Storage,
        hf3fs_client::NodeType::Client,
        hf3fs_client::NodeType::Fuse,
        hf3fs_client::NodeType::EcWorker,
        hf3fs_client::NodeType::GcWorker,
        hf3fs_client::NodeType::KvCache,
        hf3fs_client::NodeType::VeCache,
        hf3fs_client::NodeType::MetaCacheDirectory,
    ];

    struct TypeSummary {
        count: usize,
        config_versions: std::collections::BTreeSet<u64>,
        normal: usize,
        dirty: usize,
        failed: usize,
        stale: usize,
        unknown: usize,
    }

    let mut summaries: HashMap<&'static str, TypeSummary> = HashMap::new();

    for node in info.nodes.values() {
        let type_str = components::node_type_str(&node.node_type);
        let entry = summaries.entry(type_str).or_insert_with(|| TypeSummary {
            count: 0,
            config_versions: std::collections::BTreeSet::new(),
            normal: 0,
            dirty: 0,
            failed: 0,
            stale: 0,
            unknown: 0,
        });
        entry.count += 1;
        entry.config_versions.insert(node.config_version);
        match node.config_status {
            hf3fs_client::ConfigStatus::Normal => entry.normal += 1,
            hf3fs_client::ConfigStatus::Dirty => entry.dirty += 1,
            hf3fs_client::ConfigStatus::Failed => entry.failed += 1,
            hf3fs_client::ConfigStatus::Stale => entry.stale += 1,
            hf3fs_client::ConfigStatus::Unknown => entry.unknown += 1,
        }
    }

    // Supplement with client session data (FUSE clients register as clients,
    // not as nodes, so they only appear in list-clients).
    if let Some(rsp) = client_sessions {
        for session in &rsp.sessions {
            let type_str = components::node_type_str(&session.node_type);
            let entry = summaries.entry(type_str).or_insert_with(|| TypeSummary {
                count: 0,
                config_versions: std::collections::BTreeSet::new(),
                normal: 0,
                dirty: 0,
                failed: 0,
                stale: 0,
                unknown: 0,
            });
            entry.count += 1;
            if session.config_version > 0 {
                entry.config_versions.insert(session.config_version);
            }
            match session.config_status {
                hf3fs_client::ConfigStatus::Normal => entry.normal += 1,
                hf3fs_client::ConfigStatus::Dirty => entry.dirty += 1,
                hf3fs_client::ConfigStatus::Failed => entry.failed += 1,
                hf3fs_client::ConfigStatus::Stale => entry.stale += 1,
                hf3fs_client::ConfigStatus::Unknown => entry.unknown += 1,
            }
        }
    }

    let mut rows = String::new();
    for nt in type_order {
        let type_str = components::node_type_str(nt);
        let summary = summaries.get(type_str);
        let mgmtd_ver = config_versions.get(type_str).copied();

        // Skip node types with no online nodes and no config in mgmtd.
        if summary.is_none() && mgmtd_ver.unwrap_or(0) == 0 {
            continue;
        }

        let latest_url = format!("{}/{}/latest", base_url, type_str);
        let node_count = summary.map(|s| s.count).unwrap_or(0);

        // Build version links.  The highest observed version that equals the
        // mgmtd latest is shown as "N (latest)" to avoid duplicate entries.
        let latest_ver = mgmtd_ver.unwrap_or(0);
        let versions_str = if let Some(s) = summary {
            let mut parts: Vec<String> = Vec::new();
            for v in s.config_versions.iter().rev() {
                if *v == latest_ver {
                    parts.push(format!(
                        r##"<a href="{latest_url}" class="id-link" >{v} (latest)</a>"##
                    ));
                } else {
                    let detail_url = format!("{}/{}/{}", base_url, type_str, v);
                    parts.push(format!(
                        r##"<a href="{detail_url}" class="id-link" >{v}</a>"##
                    ));
                }
            }
            // If none of the observed versions matched latest, add a latest link.
            if latest_ver > 0 && !s.config_versions.contains(&latest_ver) {
                parts.insert(
                    0,
                    format!(
                        r##"<a href="{latest_url}" class="id-link" >{latest_ver} (latest)</a>"##
                    ),
                );
            }
            parts.join(", ")
        } else if latest_ver > 0 {
            format!(r##"<a href="{latest_url}" class="id-link" >{latest_ver} (latest)</a>"##)
        } else {
            String::new()
        };

        let (normal_badge, dirty_badge, failed_badge, stale_badge, unknown_badge) =
            if let Some(s) = summary {
                (
                    if s.normal > 0 {
                        format!(
                            r##"<span class="badge green" >{} normal</span> "##,
                            s.normal
                        )
                    } else {
                        String::new()
                    },
                    if s.dirty > 0 {
                        format!(r##"<span class="badge yellow" >{} dirty</span> "##, s.dirty)
                    } else {
                        String::new()
                    },
                    if s.failed > 0 {
                        format!(r##"<span class="badge red" >{} failed</span> "##, s.failed)
                    } else {
                        String::new()
                    },
                    if s.stale > 0 {
                        format!(r##"<span class="badge yellow" >{} stale</span> "##, s.stale)
                    } else {
                        String::new()
                    },
                    if s.unknown > 0 {
                        format!(
                            r##"<span class="badge gray" >{} unknown</span> "##,
                            s.unknown
                        )
                    } else {
                        String::new()
                    },
                )
            } else {
                (
                    String::new(),
                    String::new(),
                    String::new(),
                    String::new(),
                    String::new(),
                )
            };

        rows.push_str(&format!(
            r##"<tr>
  <td>{type_str}</td>
  <td>{node_count}</td>
  <td>{versions_str}</td>
  <td>{normal_badge}{dirty_badge}{failed_badge}{stale_badge}{unknown_badge}</td>
</tr>"##,
        ));
    }

    let content = format!(
        r##"<table>
<thead><tr>
  <th>Node Type</th><th>Nodes</th><th>Config Versions</th><th>Status Breakdown</th>
</tr></thead>
<tbody>{rows}</tbody>
</table>"##,
    );

    let ctx = LayoutContext {
        current_path: &current_path,
        ..ctx.clone()
    };
    components::layout(&ctx, &content)
}

/// Parameters for the config detail page.
pub struct ConfigDetailParams {
    pub node_type_str: String,
    pub version_str: String,
    pub config_content: String,
    pub config_desc: String,
    /// If diff is requested, the other config.
    pub diff_version_str: Option<String>,
    pub diff_content: Option<String>,
    pub diff_desc: Option<String>,
    /// Latest version number for this node type (for dropdown).
    pub latest_version: u64,
    /// Error message (if any).
    pub error: Option<String>,
}

/// Config detail page — shows config content with version selector and
/// optional diff view.
pub fn detail_page(ctx: &LayoutContext, p: &ConfigDetailParams) -> String {
    let back_url = format!("{}/configs", ctx.cluster_prefix);
    let base_detail_url = format!("{}/{}", back_url, p.node_type_str);
    let escaped_type = components::html_escape(&p.node_type_str);
    let escaped_ver = components::html_escape(&p.version_str);

    // Build version dropdown options (latest .. 1, descending).
    let version_options = build_version_options(p.latest_version, &p.version_str);
    let diff_current = p.diff_version_str.as_deref().unwrap_or("none");
    let diff_options = build_diff_options(p.latest_version, diff_current);

    // JS to navigate on dropdown change.
    let controls = format!(
        r##"<div style="display:flex;gap:16px;align-items:center;margin-bottom:16px;flex-wrap:wrap">
  <label style="font-size:13px;color:#64748b;font-weight:500">Version:
    <select id="cfg-version" style="margin-left:4px;padding:4px 8px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">{version_options}</select>
  </label>
  <label style="font-size:13px;color:#64748b;font-weight:500">Diff with:
    <select id="cfg-diff" style="margin-left:4px;padding:4px 8px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">{diff_options}</select>
  </label>
</div>
<script>
(function() {{
  var base = '{base_detail_url}';
  function nav() {{
    var v = document.getElementById('cfg-version').value;
    var d = document.getElementById('cfg-diff').value;
    var url = base + '/' + v;
    if (d !== 'none') url += '?diff=' + encodeURIComponent(d);
    window.location.href = url;
  }}
  document.getElementById('cfg-version').addEventListener('change', nav);
  document.getElementById('cfg-diff').addEventListener('change', nav);
}})();
</script>"##,
    );

    // Description line(s).
    let desc_html = if let Some(ref _diff_content) = p.diff_content {
        // Diff mode: show desc for both versions.
        let diff_ver = p.diff_version_str.as_deref().unwrap_or("?");
        let diff_desc = p.diff_desc.as_deref().unwrap_or("");
        let mut parts = Vec::new();
        if !diff_desc.is_empty() {
            parts.push(format!(
                "Version {} desc: {}",
                components::html_escape(diff_ver),
                components::html_escape(diff_desc)
            ));
        }
        if !p.config_desc.is_empty() {
            parts.push(format!(
                "Version {} desc: {}",
                components::html_escape(&p.version_str),
                components::html_escape(&p.config_desc)
            ));
        }
        if parts.is_empty() {
            String::new()
        } else {
            format!(
                r##"<div style="font-size:12px;color:#94a3b8;margin-bottom:10px">{}</div>"##,
                parts.join(" &nbsp;|&nbsp; ")
            )
        }
    } else if !p.config_desc.is_empty() {
        format!(
            r##"<div style="font-size:12px;color:#94a3b8;margin-bottom:10px">desc: {}</div>"##,
            components::html_escape(&p.config_desc)
        )
    } else {
        String::new()
    };

    let body = if let Some(ref err) = p.error {
        format!(
            r##"<div style="color:#ef4444;padding:16px;background:#fee2e2;border-radius:8px;border:1px solid #fca5a5">{}</div>"##,
            components::html_escape(err)
        )
    } else if let Some(ref diff_content) = p.diff_content {
        let diff_ver = p.diff_version_str.as_deref().unwrap_or("?");
        format!(
            "{desc_html}{}",
            render_diff_view(&p.version_str, &p.config_content, diff_ver, diff_content)
        )
    } else {
        let mut rows = String::new();
        for (i, line) in p.config_content.lines().enumerate() {
            let num = i + 1;
            let highlighted = highlight::highlight_toml_line(line);
            rows.push_str(&format!(
                r##"<tr><td class="cfg-num">{num}</td><td class="cfg-line">{highlighted}</td></tr>"##,
            ));
        }
        format!(
            r##"{desc_html}
<div style="overflow-x:auto">
<table class="cfg-code"><tbody>{rows}</tbody></table>
</div>"##,
        )
    };

    let content = format!(
        r##"<div class="header">
  <h1>Config: {escaped_type} / {escaped_ver}</h1>
  <div class="meta"><a href="{back_url}" class="id-link" >&larr; Back to Configs</a></div>
</div>
<div class="detail-card" style="grid-column: 1 / -1">
{controls}
{body}
</div>"##,
    );

    components::layout(ctx, &content)
}

fn build_version_options(latest: u64, current: &str) -> String {
    let mut opts = String::new();
    // "latest" and the latest version number share one entry.
    let latest_sel = if current == "latest" || current == latest.to_string() {
        " selected"
    } else {
        ""
    };
    opts.push_str(&format!(
        r##"<option value="latest"{latest_sel}>{latest} (latest)</option>"##,
    ));
    // Older versions in descending order.
    for v in (1..latest).rev() {
        let sel = if current == v.to_string() {
            " selected"
        } else {
            ""
        };
        opts.push_str(&format!(r##"<option value="{v}"{sel}>{v}</option>"##,));
    }
    opts
}

fn build_diff_options(latest: u64, current: &str) -> String {
    let mut opts = String::new();
    let sel_none = if current == "none" || current.is_empty() {
        " selected"
    } else {
        ""
    };
    opts.push_str(&format!(
        r##"<option value="none"{sel_none}>none</option>"##,
    ));
    let latest_sel = if current == "latest" || current == latest.to_string() {
        " selected"
    } else {
        ""
    };
    opts.push_str(&format!(
        r##"<option value="latest"{latest_sel}>{latest} (latest)</option>"##,
    ));
    for v in (1..latest).rev() {
        let sel = if current == v.to_string() {
            " selected"
        } else {
            ""
        };
        opts.push_str(&format!(r##"<option value="{v}"{sel}>{v}</option>"##,));
    }
    opts
}

/// Number of unchanged context lines to show around each change.
const DIFF_CONTEXT: usize = 3;
/// Number of extra lines revealed per click on a fold separator.
const DIFF_EXPAND_STEP: usize = 10;

/// Render diff view with collapsible unchanged regions.
fn render_diff_view(
    left_label: &str,
    left_content: &str,
    right_label: &str,
    right_content: &str,
) -> String {
    let lines = diff::diff_lines(right_content, left_content);
    let n = lines.len();

    // For each line, compute whether it should be visible (within CONTEXT
    // lines of a changed line).
    let mut visible = vec![false; n];
    for (i, dl) in lines.iter().enumerate() {
        if dl.tag != DiffTag::Equal {
            let lo = i.saturating_sub(DIFF_CONTEXT);
            let hi = (i + DIFF_CONTEXT + 1).min(n);
            for v in &mut visible[lo..hi] {
                *v = true;
            }
        }
    }

    let mut rows = String::new();
    let mut fold_id = 0u32;
    let mut i = 0usize;

    while i < n {
        if visible[i] {
            // Render a visible line.
            let dl = &lines[i];
            let (cls, diff_num, sel_num) = match dl.tag {
                DiffTag::Equal => (
                    "",
                    dl.left_num.map(|m| m.to_string()).unwrap_or_default(),
                    dl.right_num.map(|m| m.to_string()).unwrap_or_default(),
                ),
                DiffTag::Delete => (
                    " diff-del",
                    dl.left_num.map(|m| m.to_string()).unwrap_or_default(),
                    String::new(),
                ),
                DiffTag::Insert => (
                    " diff-ins",
                    String::new(),
                    dl.right_num.map(|m| m.to_string()).unwrap_or_default(),
                ),
            };
            let highlighted = highlight::highlight_toml_line(&dl.text);
            rows.push_str(&format!(
                r##"<tr class="{cls}"><td class="cfg-num">{diff_num}</td><td class="cfg-num">{sel_num}</td><td class="cfg-line">{highlighted}</td></tr>"##,
            ));
            i += 1;
        } else {
            // Collect a run of hidden equal lines.
            let run_start = i;
            while i < n && !visible[i] {
                i += 1;
            }
            let run_len = i - run_start;

            // Emit hidden rows with a fold group id.
            for dl in &lines[run_start..i] {
                let diff_num = dl.left_num.map(|m| m.to_string()).unwrap_or_default();
                let sel_num = dl.right_num.map(|m| m.to_string()).unwrap_or_default();
                let highlighted = highlight::highlight_toml_line(&dl.text);
                rows.push_str(&format!(
                    r##"<tr class=" cfg-fold-line" data-fold="{fold_id}" style="display:none"><td class="cfg-num">{diff_num}</td><td class="cfg-num">{sel_num}</td><td class="cfg-line">{highlighted}</td></tr>"##,
                ));
            }

            // Emit a fold separator row.
            rows.push_str(&format!(
                r##"<tr class=" cfg-fold-sep" data-fold="{fold_id}"><td colspan="3" class="cfg-fold-btn" title="Click to expand">&#x2195; {run_len} unchanged lines</td></tr>"##,
            ));
            fold_id += 1;
        }
    }

    let escaped_left = components::html_escape(left_label);
    let escaped_right = components::html_escape(right_label);
    format!(
        r##"<div style="font-size:12px;color:#64748b;margin-bottom:8px">Comparing version <strong>{escaped_right}</strong> &rarr; <strong>{escaped_left}</strong></div>
<div style="overflow-x:auto">
<table class="cfg-code" id="diff-table">
<thead><tr><th style="width:1%;white-space:nowrap">{escaped_right}</th><th style="width:1%;white-space:nowrap">{escaped_left}</th><th></th></tr></thead>
<tbody>{rows}</tbody>
</table>
</div>
<script>
(function() {{
  var STEP = {DIFF_EXPAND_STEP};
  document.getElementById('diff-table').addEventListener('click', function(e) {{
    var sep = e.target.closest('.cfg-fold-sep');
    if (!sep) return;
    var fid = sep.getAttribute('data-fold');
    var hidden = sep.parentNode.querySelectorAll('.cfg-fold-line[data-fold="' + fid + '"][style*="display:none"]');
    if (hidden.length === 0) {{
      // All expanded — hide the separator.
      sep.style.display = 'none';
      return;
    }}
    // Reveal STEP lines from the top and STEP from the bottom of the hidden range.
    var arr = Array.prototype.slice.call(hidden);
    var topN = Math.min(STEP, arr.length);
    var botN = Math.min(STEP, arr.length - topN);
    for (var i = 0; i < topN; i++) arr[i].style.display = '';
    for (var i = 0; i < botN; i++) arr[arr.length - 1 - i].style.display = '';
    // Update remaining count.
    var remaining = sep.parentNode.querySelectorAll('.cfg-fold-line[data-fold="' + fid + '"][style*="display:none"]');
    if (remaining.length === 0) {{
      sep.style.display = 'none';
    }} else {{
      sep.querySelector('.cfg-fold-btn').innerHTML = '&#x2195; ' + remaining.length + ' unchanged lines';
    }}
  }});
}})();
</script>"##,
    )
}
