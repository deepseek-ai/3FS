use super::{app_js, html_escape, prefixed, stylesheet, table_js};

// ---------------------------------------------------------------------------
// Routing info freshness status, extracted from CachedClusterData.
// ---------------------------------------------------------------------------

#[derive(Clone, Default)]
pub struct RoutingInfoStatus {
    pub version: u64,
    pub version_since: String,
    pub last_success: String,
    pub is_stale: bool,
    pub last_error: Option<String>,
}

// ---------------------------------------------------------------------------
// ClusterNavItem — a cluster entry for the navigation/selector dropdown
// ---------------------------------------------------------------------------

/// A cluster as shown in the cluster selector dropdown.
#[derive(Clone, Debug)]
pub struct ClusterNavItem {
    pub name: String,
    pub is_test: bool,
    /// Majority disk media type when the cluster's storage servers report it.
    pub media_kind: Option<hf3fs_client::DiskMediaType>,
}

// ---------------------------------------------------------------------------
// LayoutContext
// ---------------------------------------------------------------------------

#[derive(Clone)]
pub struct LayoutContext<'a> {
    pub title: &'a str,
    pub active_page: &'a str,
    /// The currently selected cluster name (None for global pages).
    pub cluster_name: Option<&'a str>,
    /// All registered clusters (for the cluster selector).
    pub clusters: &'a [ClusterNavItem],
    /// Whether SSO sign-in is enabled for this deployment.
    pub sso_enabled: bool,
    /// Display name of the signed-in SSO user, when there is one.
    pub sso_user: Option<String>,
    pub routing_status: Option<RoutingInfoStatus>,
    /// The current page path (used for active-page highlight and redirects).
    pub current_path: &'a str,
    /// Whether to show the cluster selector dropdown in the topbar.
    pub show_cluster_selector: bool,
    /// Base path for reverse-proxy deployment (e.g. "/3fs/webui").
    pub base_path: &'a str,
    /// The cluster prefix for building cluster-scoped links.
    /// For cluster pages this is "/{cluster_name}" (with base_path prepended).
    /// For global pages this is empty.
    pub cluster_prefix: &'a str,
    /// Fallback cluster prefix for sidebar navigation on global pages.
    /// When `cluster_name` is None (e.g. /dashboard page), sidebar links use
    /// this prefix so that clicking "Dashboard" navigates to a real cluster.
    /// Determined from the `hf3fs_cluster` cookie (last-used cluster) or the
    /// first cluster in the list.  Empty if no clusters exist.
    pub default_cluster_prefix: &'a str,
    /// Optional extra HTML rendered in the topbar (e.g. the dashboard's
    /// prod/test selector).
    pub topbar_extra: Option<String>,
}

// ---------------------------------------------------------------------------
// Shared markup fragments
// ---------------------------------------------------------------------------

/// Inline SVG icon set (stroke style, 24×24). Rendered once per page as a
/// hidden sprite; every icon is then a cheap `<use>` reference.
const ICON_SPRITE: &str = r#"<svg xmlns="http://www.w3.org/2000/svg" style="display:none" aria-hidden="true">
  <symbol id="i-dashboard" viewBox="0 0 24 24"><rect x="3" y="3" width="7" height="9" rx="1.6"/><rect x="14" y="3" width="7" height="5" rx="1.6"/><rect x="14" y="12" width="7" height="9" rx="1.6"/><rect x="3" y="16" width="7" height="5" rx="1.6"/></symbol>
  <symbol id="i-nodes" viewBox="0 0 24 24"><rect x="3" y="3.5" width="18" height="7" rx="2"/><rect x="3" y="13.5" width="18" height="7" rx="2"/><path d="M7 7h.01M7 17h.01"/></symbol>
  <symbol id="i-storages" viewBox="0 0 24 24"><path d="M22 12H2"/><path d="M5.2 5.5h13.6L22 12v5a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2v-5l3.2-6.5Z"/><path d="M6 16h.01M10 16h.01"/></symbol>
  <symbol id="i-gc" viewBox="0 0 24 24"><path d="M3 12a9 9 0 0 1 15-6.7L21 8"/><path d="M21 3v5h-5"/><path d="M21 12a9 9 0 0 1-15 6.7L3 16"/><path d="M3 21v-5h5"/></symbol>
  <symbol id="i-targets" viewBox="0 0 24 24"><circle cx="12" cy="12" r="9"/><circle cx="12" cy="12" r="4.5"/><circle cx="12" cy="12" r="1"/></symbol>
  <symbol id="i-chains" viewBox="0 0 24 24"><path d="M10 13a5 5 0 0 0 7.5.5l2-2a5 5 0 0 0-7-7l-1.2 1.2"/><path d="M14 11a5 5 0 0 0-7.5-.5l-2 2a5 5 0 0 0 7 7l1.2-1.2"/></symbol>
  <symbol id="i-chain-tables" viewBox="0 0 24 24"><rect x="3" y="4" width="18" height="16" rx="2"/><path d="M3 10h18M3 15h18M9 4v16"/></symbol>
  <symbol id="i-ec" viewBox="0 0 24 24"><path d="m12 3 8.5 5v8L12 21l-8.5-5V8L12 3Z"/><path d="M12 12v9M12 12 3.5 7M12 12l8.5-5"/></symbol>
  <symbol id="i-clients" viewBox="0 0 24 24"><rect x="2" y="4" width="20" height="13" rx="2"/><path d="M8 21h8M12 17v4"/></symbol>
  <symbol id="i-configs" viewBox="0 0 24 24"><path d="M4 6h16M4 12h16M4 18h16"/><circle cx="9" cy="6" r="2"/><circle cx="15" cy="12" r="2"/><circle cx="7" cy="18" r="2"/></symbol>
  <symbol id="i-topology" viewBox="0 0 24 24"><rect x="3" y="3" width="6" height="5" rx="1.4"/><rect x="15" y="3" width="6" height="5" rx="1.4"/><rect x="9" y="16" width="6" height="5" rx="1.4"/><path d="M6 8v4.5h12V8M12 12.5V16"/></symbol>
  <symbol id="i-blob" viewBox="0 0 24 24"><circle cx="7" cy="8" r="3"/><circle cx="17" cy="8" r="3"/><circle cx="12" cy="17" r="3"/><path d="M9.5 9.7 11 14m3.5-4.3L13 14"/></symbol>
  <symbol id="i-chunk" viewBox="0 0 24 24"><path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8Z"/><path d="M14 2v6h6"/><circle cx="11" cy="14" r="2.5"/><path d="m13.2 16.2 1.8 1.8"/></symbol>
  <symbol id="i-api" viewBox="0 0 24 24"><path d="M4 19.5A2.5 2.5 0 0 1 6.5 17H20V3H6.5A2.5 2.5 0 0 0 4 5.5v14Z"/><path d="M4 19.5A2.5 2.5 0 0 0 6.5 22H20v-5"/></symbol>
  <symbol id="i-settings" viewBox="0 0 24 24"><circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 1 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 1 1-4 0v-.09A1.65 1.65 0 0 0 9 19.4a1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 1 1-2.83-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 1 1 0-4h.09A1.65 1.65 0 0 0 4.6 9a1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 1 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33H9a1.65 1.65 0 0 0 1-1.51V3a2 2 0 1 1 4 0v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 1 1 2.83 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82V9a1.65 1.65 0 0 0 1.51 1H21a2 2 0 1 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1Z"/></symbol>
  <symbol id="i-menu" viewBox="0 0 24 24"><path d="M4 7h16M4 12h16M4 17h16"/></symbol>
  <symbol id="i-close" viewBox="0 0 24 24"><path d="m6 6 12 12M18 6 6 18"/></symbol>
  <symbol id="i-refresh" viewBox="0 0 24 24"><path d="M3 12a9 9 0 0 1 15-6.7L21 8"/><path d="M21 3v5h-5"/><path d="M21 12a9 9 0 0 1-15 6.7L3 16"/><path d="M3 21v-5h5"/></symbol>
  <symbol id="i-chevron" viewBox="0 0 24 24"><path d="m6 9 6 6 6-6"/></symbol>
  <symbol id="i-alert" viewBox="0 0 24 24"><path d="M12 3 2.5 20h19L12 3Z"/><path d="M12 9v5M12 17.5h.01"/></symbol>
  <symbol id="i-info" viewBox="0 0 24 24"><circle cx="12" cy="12" r="9"/><path d="M12 11v5M12 8h.01"/></symbol>
  <symbol id="i-check" viewBox="0 0 24 24"><path d="m5 12.5 4.5 4.5L19 7"/></symbol>
  <symbol id="i-hdd" viewBox="0 0 24 24"><rect x="3" y="4" width="18" height="16" rx="2.5"/><circle cx="9.8" cy="12" r="4.8"/><circle cx="9.8" cy="12" r="1"/><path d="M17.5 6.5V12h-4.2"/></symbol>
  <symbol id="i-ssd" viewBox="0 0 24 24"><rect x="4" y="4" width="16" height="16" rx="3"/><rect x="8.5" y="8.5" width="7" height="7" rx="1"/><path d="M8.5 2v2M15.5 2v2M8.5 20v2M15.5 20v2M2 8.5h2M2 15.5h2M20 8.5h2M20 15.5h2"/></symbol>
</svg>"#;

/// The 3FS logo mark (brand gradient tile).
const LOGO_MARK: &str = r##"<svg class="logo-mark" viewBox="0 0 32 32" xmlns="http://www.w3.org/2000/svg" aria-hidden="true"><defs><linearGradient id="brand-grad" x1="0" y1="0" x2="1" y2="1"><stop offset="0%" stop-color="#60a5fa"/><stop offset="100%" stop-color="#8b5cf6"/></linearGradient></defs><rect width="32" height="32" rx="8" fill="url(#brand-grad)"/><text x="16" y="22" text-anchor="middle" font-family="Arial,Helvetica,sans-serif" font-weight="800" font-size="13.5" fill="#fff">3FS</text></svg>"##;

fn icon(name: &str, class: &str) -> String {
    format!(
        r##"<svg class="icon {class}" aria-hidden="true" focusable="false"><use href="#i-{name}"/></svg>"##
    )
}

/// One-line description shown under the page title on list pages.
fn page_subtitle(active_page: &str) -> &'static str {
    match active_page {
        "dashboard" => "Cluster health, capacity and anomaly overview across all deployments",
        "nodes" => "All nodes registered in the selected cluster",
        "storages" => "Disk status, capacity and chunk-engine usage",
        "targets" => "Storage targets and their serving state",
        "chains" => "Replication chains and their target membership",
        "chain_tables" => "Chain tables and target used-size breakdown by chain type",
        "ec_mappings" => "Erasure-coding mappings and their chain tables",
        "clients" => "Clients currently connected to the cluster",
        "configs" => "Component configurations grouped by node type and version",
        "chunks" => "Look up chunk placement and replication details by chunk ID",
        "file_topology" => {
            "Map a file's chunks to layout stripe slots and CR chains from its immutable layout"
        }
        "blob" => {
            "Inspect one blob: Data/Meta/GC chunk state, the inline BlobMeta and EC fragments"
        }
        "gc" => "GC workers, hotspot roots and active chains",
        "api_docs" => "Use the WebUI APIs from scripts and CI",
        "settings" => "Manage registered clusters and refresh behaviour",
        _ => "",
    }
}

/// Pages whose main content is a wide data table. On large monitors the shell
/// drops its reading-width cap for these pages so the table fills the window
/// instead of scrolling inside the centered column.
fn wide_layout_page(active_page: &str) -> bool {
    matches!(
        active_page,
        "nodes"
            | "storages"
            | "targets"
            | "chains"
            | "clients"
            | "gc"
            | "chain_tables"
            | "ec_mappings"
    )
}

// ---------------------------------------------------------------------------
// Layout rendering
// ---------------------------------------------------------------------------

pub fn layout(ctx: &LayoutContext, content: &str) -> String {
    // ── Sidebar navigation ──────────────────────────────────────────────
    // Cluster-scoped pages use /{cluster_name}/... paths.
    // If no cluster is selected, links go to the global clusters page.
    #[allow(clippy::type_complexity)]
    let nav_groups: &[(&str, &[(&str, &str, &str)])] = &[
        ("Overview", &[("dashboard", "dashboard", "Dashboard")]),
        (
            "Cluster",
            &[
                ("nodes", "nodes", "Nodes"),
                ("storages", "storages", "Disks"),
                ("gc", "gc", "GC Status"),
                ("targets", "targets", "Targets"),
                ("chains", "chains", "Chains"),
            ],
        ),
        (
            "Topology",
            &[
                ("file_topology", "topology", "File Topology"),
                ("chain_tables", "chain-tables", "Chain Tables"),
                ("ec_mappings", "ec", "EC Mappings"),
            ],
        ),
        (
            "Operations",
            &[
                ("clients", "clients", "Clients"),
                ("configs", "configs", "Configs"),
                ("chunks", "chunk", "Query Chunk"),
                ("blob", "blob", "Blob Explorer"),
            ],
        ),
        ("Help", &[("api_docs", "api", "API Access")]),
    ];

    // Map page key to its URL path segment
    fn page_path(key: &str) -> &str {
        match key {
            "dashboard" => "",
            "nodes" => "nodes",
            "storages" => "storages",
            "targets" => "targets",
            "chains" => "chains",
            "file_topology" => "file-topology",
            "blob" => "blob",
            "chain_tables" => "chain-tables",
            "ec_mappings" => "ec-mappings",
            "clients" => "clients",
            "configs" => "configs",
            "gc" => "gc",
            "chunks" => "chunks",
            _ => key,
        }
    }

    let bp = ctx.base_path;

    let mut sidebar_links = String::new();
    for (group_label, items) in nav_groups {
        sidebar_links.push_str(&format!(
            r#"  <div class="nav-group"><div class="nav-group-label">{group_label}</div>
"#,
        ));
        for (key, icon_name, label) in *items {
            let active = *key == ctx.active_page;
            let active_class = if active { "active" } else { "" };
            let aria_current = if active {
                r#" aria-current="page""#
            } else {
                ""
            };
            // Build link: the dashboard is global, every other page is
            // cluster-scoped.  On global pages (cluster_name is None), use the
            // default cluster prefix (from cookie or first cluster).  If no
            // clusters exist at all, fall back to /settings.
            let link_href = if *key == "dashboard" {
                prefixed(bp, "/dashboard")
            } else if *key == "api_docs" {
                prefixed(bp, "/api-docs/")
            } else {
                match ctx.cluster_name {
                    Some(name) => {
                        let seg = page_path(key);
                        if seg.is_empty() {
                            prefixed(bp, &format!("/{}", html_escape(name)))
                        } else {
                            prefixed(bp, &format!("/{}/{}", html_escape(name), seg))
                        }
                    }
                    None if !ctx.default_cluster_prefix.is_empty() => {
                        let seg = page_path(key);
                        if seg.is_empty() {
                            ctx.default_cluster_prefix.to_string()
                        } else {
                            format!("{}/{}", ctx.default_cluster_prefix, seg)
                        }
                    }
                    None => prefixed(bp, "/settings"),
                }
            };
            let svg = icon(icon_name, "");
            sidebar_links.push_str(&format!(
                r#"    <a href="{link_href}" class="{active_class}"{aria_current}>{svg}<span>{label}</span></a>
"#,
            ));
        }
        sidebar_links.push_str("  </div>\n");
    }

    // Management group at the bottom: cluster settings and refresh interval.
    {
        let active = ctx.active_page == "settings";
        let st_active = if active { "active" } else { "" };
        let aria_current = if active {
            r#" aria-current="page""#
        } else {
            ""
        };
        let settings_href = prefixed(bp, "/settings");
        let svg = icon("settings", "");
        sidebar_links.push_str(&format!(
            r#"  <div class="nav-group"><div class="nav-group-label">Management</div>
    <a href="{settings_href}" class="{st_active}"{aria_current}>{svg}<span>Settings</span></a>
  </div>
"#,
        ));
    }

    // ── Topbar ──────────────────────────────────────────────────────────

    let escaped_path = html_escape(ctx.current_path);
    let refresh_action = prefixed(bp, "/api/refresh");
    let body_class = if wide_layout_page(ctx.active_page) {
        r#" class="wide-layout""#
    } else {
        ""
    };

    // Cluster selector: dropdown that navigates to /{selected_cluster}/current_page.
    // Non-test clusters are listed first, test clusters after, each in its own
    // labeled <optgroup>.
    let cluster_selector_html = if ctx.show_cluster_selector {
        let mut prod_options = String::new();
        let mut test_options = String::new();
        for item in ctx.clusters {
            let selected = match ctx.cluster_name {
                Some(name) if name == item.name => " selected",
                _ => "",
            };
            let escaped_name = html_escape(&item.name);
            let option =
                format!(r#"<option value="{escaped_name}"{selected}>{escaped_name}</option>"#,);
            if item.is_test {
                test_options.push_str(&option);
            } else {
                prod_options.push_str(&option);
            }
        }

        let mut cluster_options = String::from(r#"<option value="">Select cluster…</option>"#);
        if !prod_options.is_empty() {
            cluster_options.push_str(&format!(
                r#"<optgroup label="Clusters">{prod_options}</optgroup>"#,
            ));
        }
        if !test_options.is_empty() {
            cluster_options.push_str(&format!(
                r#"<optgroup label="Test clusters">{test_options}</optgroup>"#,
            ));
        }

        // The current sub-path (e.g. "/nodes", "/chains/123").
        // When switching clusters, we navigate to /{new_cluster}/{sub_path}.
        let sub_path = if let Some(name) = ctx.cluster_name {
            // Current path is like /{cluster_name}/nodes — extract the part after cluster_name
            let cluster_segment = format!("/{}", name);
            let bp_cluster = prefixed(bp, &cluster_segment);
            if ctx.current_path.starts_with(&bp_cluster) {
                ctx.current_path[bp_cluster.len()..].to_string()
            } else {
                String::new()
            }
        } else {
            String::new()
        };
        let escaped_sub_path = html_escape(&sub_path);
        let escaped_bp = html_escape(bp);

        // Kind icon for the currently selected cluster, so the selector itself
        // shows whether the active cluster is SSD or HDD.
        let kind_icon = ctx
            .cluster_name
            .map(|name| {
                let media_kind = ctx
                    .clusters
                    .iter()
                    .find(|cluster| cluster.name == name)
                    .and_then(|cluster| cluster.media_kind);
                crate::components::cluster_kind_icon_for(name, media_kind)
            })
            .unwrap_or_default();
        format!(
            r#"{kind_icon}<label class="info-item" for="cluster-select">Cluster</label>
  <select id="cluster-select" class="cluster-select" aria-label="Select cluster" onchange="if(this.value){{window.location.href='{escaped_bp}/'+encodeURIComponent(this.value)+'{escaped_sub_path}'}}else{{window.location.href='{escaped_bp}/dashboard'}}">
    {cluster_options}
  </select>"#,
        )
    } else {
        String::new()
    };

    // Build the middle of the topbar using the routing info status component.
    let topbar_info = if !ctx.show_cluster_selector {
        String::new()
    } else {
        match &ctx.routing_status {
            Some(status) => routing_info_topbar(status),
            None if ctx.cluster_name.is_some() => {
                r#"<span class="info-item topbar-loading">Loading routing info…</span>"#.to_string()
            }
            None => {
                r#"<span class="info-item topbar-loading">Select a cluster to view info</span>"#
                    .to_string()
            }
        }
    };

    // SSO identity and sign-out. When SSO is enabled but the request is not
    // authenticated (only reachable on the callback error pages) offer a
    // direct sign-in link.
    let sso_html = match (&ctx.sso_user, ctx.sso_enabled) {
        (Some(user), _) => {
            let sign_out = prefixed(bp, "/sso/logout");
            format!(
                r#"<span class="sso-user" title="Signed in with SSO">{}</span>
  <form method="POST" action="{sign_out}" style="display:inline">
    <button type="submit" class="btn-secondary btn-sm">Sign out</button>
  </form>"#,
                html_escape(user)
            )
        }
        (None, true) => format!(
            r#"<a href="{}" class="login-link">Sign in</a>"#,
            prefixed(bp, "/sso/login")
        ),
        (None, false) => String::new(),
    };

    let escaped_title = html_escape(ctx.title);
    let topbar_extra = ctx.topbar_extra.as_deref().unwrap_or("");
    let css_str = stylesheet();

    // Inline SVG favicon: "3FS" on a blue-purple gradient rounded rectangle.
    let favicon_svg = "%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 32 32'%3E\
%3Cdefs%3E%3ClinearGradient id='g' x1='0' y1='0' x2='1' y2='1'%3E\
%3Cstop offset='0%25' stop-color='%233b82f6'/%3E\
%3Cstop offset='100%25' stop-color='%237c3aed'/%3E\
%3C/linearGradient%3E%3C/defs%3E\
%3Crect width='32' height='32' rx='7' fill='url(%23g)'/%3E\
%3Ctext x='16' y='23' text-anchor='middle' font-family='Arial,Helvetica,sans-serif' \
font-weight='800' font-size='15' fill='white'%3E3FS%3C/text%3E\
%3C/svg%3E";

    // If a base path is set, inject a small JS that rewrites all internal
    // href/action attributes on page load.
    let base_path_script = if bp.is_empty() {
        String::new()
    } else {
        let escaped_bp = html_escape(bp);
        format!(
            r#"<script>
document.addEventListener('DOMContentLoaded',function(){{
  var bp='{escaped_bp}';
  document.querySelectorAll('a[href^="/"],form[action^="/"]').forEach(function(el){{
    if(el.tagName==='A'){{var h=el.getAttribute('href');if(h&&h.charAt(0)==='/'&&!h.startsWith(bp))el.setAttribute('href',bp+h);}}
    if(el.tagName==='FORM'){{var a=el.getAttribute('action');if(a&&a.charAt(0)==='/'&&!a.startsWith(bp))el.setAttribute('action',bp+a);}}
  }});
}});
</script>"#,
        )
    };

    // Combined script: dropdown engine + client-side table engine (loaded from table.js).
    let js_str = table_js();
    let table_script = format!("<script>\n{js_str}\n</script>");
    let app_script = format!("<script>\n{}\n</script>", app_js());
    let disk_alert_script = include_str!("../disk_alerts.js");
    let disk_alert_api = html_escape(&prefixed(bp, "/api/disk-alerts"));
    let disk_alert_base = html_escape(bp);

    let version = env!("CARGO_PKG_VERSION");

    // Page heading for list pages. Detail and form pages render their own
    // <h1> inside a card, so avoid duplicating the title there.
    let page_head = if content.contains("<h1") {
        String::new()
    } else {
        let subtitle = page_subtitle(ctx.active_page);
        let sub_html = if subtitle.is_empty() {
            String::new()
        } else {
            format!(r#"<p class="page-sub">{subtitle}</p>"#)
        };
        format!(
            r#"<div class="page-head">
  <div><h1>{escaped_title}</h1>{sub_html}</div>
</div>"#
        )
    };

    // Mobile header shows the brand and a compact refresh action.
    let mobile_header = format!(
        r#"<header class="mobile-header">
  <button type="button" class="menu-btn" id="menu-btn" aria-label="Open navigation" aria-controls="sidebar" aria-expanded="false">{menu_icon}</button>
  <span class="mobile-brand">{LOGO_MARK}<span>3FS WebUI</span></span>
  <form method="POST" action="{refresh_action}" class="mobile-refresh-form">
    <input type="hidden" name="redirect" value="{escaped_path}">
    <button type="submit" class="icon-btn" aria-label="Refresh routing info" title="Refresh">{refresh_icon}</button>
  </form>
</header>"#,
        menu_icon = icon("menu", ""),
        refresh_icon = icon("refresh", ""),
        refresh_action = refresh_action,
        escaped_path = escaped_path,
    );

    let footer = format!(
        r#"<footer class="app-footer">
  <span>hf3fs-webui v{version}</span>
  <span aria-hidden="true">·</span>
  <span>Read-only cluster dashboard</span>
</footer>"#,
    );

    format!(
        r##"<!DOCTYPE html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<meta name="color-scheme" content="light">
<meta name="theme-color" content="#101a2e">
<title>{escaped_title} - 3FS WebUI</title>
<link rel="icon" type="image/svg+xml" href="data:image/svg+xml,{favicon_svg}">
<style>{css_str}</style>
{base_path_script}
{table_script}
{app_script}
<script>{disk_alert_script}</script>
</head>
<body data-page="{active_page}"{body_class}>
{ICON_SPRITE}
<a class="skip-link" href="#main-content">Skip to content</a>
<div class="app">
<div class="sidebar-backdrop" id="sidebar-backdrop" hidden></div>
<aside class="sidebar" id="sidebar" aria-label="Main navigation">
  <div class="brand">
    {LOGO_MARK}
    <div class="brand-text">
      <h2>3FS WebUI <span class="version">v{version}</span></h2>
      <span class="subtitle">Distributed Storage</span>
    </div>
    <button type="button" class="sidebar-close" id="sidebar-close" aria-label="Close navigation">{close_icon}</button>
  </div>
  <nav class="sidebar-nav">
{sidebar_links}  </nav>
  <div class="sidebar-footer">
    <span>hf3fs-webui v{version}</span>
    <span>Cluster telemetry dashboard</span>
  </div>
</aside>
<div class="main">
{mobile_header}
<div class="topbar-wrap">
  <div class="topbar">
    <div class="topbar-left">
      {cluster_selector_html}
      {topbar_extra}
    </div>
    <div class="topbar-mid">{topbar_info}</div>
    <div class="topbar-right">
      <div class="disk-alert-controls">
        <span id="disk-alert-status" title="Watching abnormal disk counts in all Prod clusters">Disk alerts: connecting…</span>
        <button id="disk-alert-desktop" type="button" class="disk-alert-desktop">Notify me</button>
      </div>
      <form method="POST" action="{refresh_action}" class="topbar-refresh">
        <input type="hidden" name="redirect" value="{escaped_path}">
        <button type="submit" class="btn-refresh">{refresh_icon}<span>Refresh</span></button>
      </form>
      {sso_html}
    </div>
  </div>
</div>
<main class="main-inner" id="main-content" tabindex="-1">
{page_head}
{content}
</main>
{footer}
</div>
</div>
<div id="disk-alerts" class="disk-alerts" data-api="{disk_alert_api}" data-base-path="{disk_alert_base}" aria-label="Disk failure notifications"></div>
</body></html>"##,
        escaped_title = escaped_title,
        favicon_svg = favicon_svg,
        css_str = css_str,
        base_path_script = base_path_script,
        table_script = table_script,
        app_script = app_script,
        disk_alert_script = disk_alert_script,
        active_page = html_escape(ctx.active_page),
        ICON_SPRITE = ICON_SPRITE,
        LOGO_MARK = LOGO_MARK,
        escaped_path = escaped_path,
        cluster_selector_html = cluster_selector_html,
        topbar_extra = topbar_extra,
        topbar_info = topbar_info,
        refresh_action = refresh_action,
        refresh_icon = icon("refresh", "icon-sm"),
        sso_html = sso_html,
        page_head = page_head,
        content = content,
        footer = footer,
        sidebar_links = sidebar_links,
        mobile_header = mobile_header,
        close_icon = icon("close", ""),
        version = version,
        disk_alert_api = disk_alert_api,
        disk_alert_base = disk_alert_base,
        body_class = body_class,
    )
}

// ---------------------------------------------------------------------------
// Routing info status component — topbar
// ---------------------------------------------------------------------------

pub fn routing_info_topbar(status: &RoutingInfoStatus) -> String {
    let version = status.version;
    let escaped_since = html_escape(&status.version_since);
    let escaped_success = html_escape(&status.last_success);

    let freshness = if status.is_stale {
        let err_detail = match &status.last_error {
            Some(e) => format!(" — {}", html_escape(e)),
            None => String::new(),
        };
        format!(
            r#"<span class="badge red" title="Last success: {escaped_success}{err_detail}" style="cursor:help">STALE</span>"#,
        )
    } else if status.last_error.is_some() {
        let e = html_escape(status.last_error.as_deref().unwrap_or(""));
        format!(
            r#"<span class="badge yellow" title="Last attempt failed: {e}" style="cursor:help">WARN</span>"#,
        )
    } else {
        r#"<span class="badge green" title="Routing info is current">OK</span>"#.to_string()
    };

    format!(
        r#"<span class="info-item" title="Routing info version">Routing <strong>v{version}</strong> <span class="topbar-loading">since {escaped_since}</span></span>
  <span class="info-item" title="Last successful background refresh">Refreshed <strong>{escaped_success}</strong> {freshness}</span>"#,
    )
}

// ---------------------------------------------------------------------------
// Routing info status component — table cells
// ---------------------------------------------------------------------------

pub fn routing_info_table_cells(status: &RoutingInfoStatus) -> String {
    let version_html = if status.version > 0 {
        format!(
            "<strong>v{}</strong> <span style=\"color:#94a3b8;font-size:11px\">since {}</span>",
            status.version,
            html_escape(&status.version_since)
        )
    } else {
        "<span style=\"color:#94a3b8\">-</span>".to_string()
    };

    let refresh_html = if status.last_success.is_empty() {
        "<span style=\"color:#94a3b8\">waiting…</span>".to_string()
    } else {
        let escaped = html_escape(&status.last_success);
        let indicator = if status.is_stale {
            let err = status.last_error.as_deref().unwrap_or("unknown");
            format!(
                r#" <span class="badge red" title="{}" style="cursor:help;font-size:10px">STALE</span>"#,
                html_escape(err)
            )
        } else if status.last_error.is_some() {
            let err = html_escape(status.last_error.as_deref().unwrap_or(""));
            format!(
                r#" <span class="badge yellow" title="{err}" style="cursor:help;font-size:10px">WARN</span>"#,
            )
        } else {
            String::new()
        };
        format!("{escaped}{indicator}")
    };

    format!("<td>{version_html}</td><td style=\"font-size:12px\">{refresh_html}</td>")
}

// ---------------------------------------------------------------------------
// Error page
// ---------------------------------------------------------------------------

pub fn error_page(ctx: &LayoutContext, message: &str) -> String {
    let escaped_msg = html_escape(message);
    let dashboard_href = html_escape(&prefixed(ctx.base_path, "/dashboard"));
    let content = format!(
        r#"<div class="header"><h1>Error</h1>
<div class="meta">The cluster did not return usable routing information.</div></div>
<div class="meta" style="margin-bottom:10px"><a href="{dashboard_href}">&larr; Back to Dashboard</a></div>
<div class="error-box"><strong>Failed to fetch routing info</strong><br>{escaped_msg}</div>"#,
    );
    layout(ctx, &content)
}

// ---------------------------------------------------------------------------
// Helper: not-found page
// ---------------------------------------------------------------------------

pub fn not_found_page(ctx: &LayoutContext, entity_type: &str, id: &str) -> String {
    let dashboard_href = html_escape(&prefixed(ctx.base_path, "/dashboard"));
    let content = format!(
        r#"<div class="header"><h1>{et} {id}</h1>
<div class="meta">{et} not found in the current routing info.</div></div>
<div class="meta" style="margin-bottom:10px"><a href="{dashboard_href}">&larr; Back to Dashboard</a></div>
<div class="error-box">{et} <strong>{id}</strong> not found in routing info.</div>"#,
        et = html_escape(entity_type),
        id = html_escape(id),
    );
    layout(ctx, &content)
}
