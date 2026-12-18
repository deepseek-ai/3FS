use crate::components::{self, LayoutContext, RoutingInfoStatus};
use crate::state::ClusterInfo;
use std::collections::HashMap;

fn message_box(msg: &str) -> String {
    if msg.is_empty() {
        return String::new();
    }
    let escaped = components::html_escape(msg);
    if msg.contains("successfully") || msg.starts_with("Settings") {
        format!(
            r#"<div style="background:#dcfce7;color:#15803d;padding:12px 16px;border-radius:8px;margin-bottom:16px;border:1px solid #86efac">{escaped}</div>"#
        )
    } else {
        format!(
            r#"<div style="background:#fee2e2;color:#991b1b;padding:12px 16px;border-radius:8px;margin-bottom:16px;border:1px solid #fca5a5">{escaped}</div>"#
        )
    }
}

pub fn page(
    ctx: &LayoutContext,
    clusters: &[ClusterInfo],
    cluster_statuses: &HashMap<String, RoutingInfoStatus>,
    current_refresh_interval: u64,
    message: Option<&str>,
) -> String {
    let msg_html = message.map(message_box).unwrap_or_default();

    // ── Clusters section ─────────────────────────────────────────────────

    let mut cluster_rows = String::new();
    for c in clusters {
        let escaped_name = components::html_escape(&c.name);
        let endpoints_str = c
            .endpoints
            .iter()
            .map(|e| components::html_escape(e))
            .collect::<Vec<_>>()
            .join(", ");
        let masked_token = if c.auth_token.is_empty() {
            "<span style=\"color:#94a3b8\">none</span>".to_string()
        } else {
            "••••••••".to_string()
        };
        let masked_secondary_token = if c.secondary_auth_token.is_empty() {
            "<span style=\"color:#94a3b8\">uses Auth Token</span>"
        } else {
            "••••••••"
        };

        let status_cells = match cluster_statuses.get(&c.name) {
            Some(status) => components::routing_info_table_cells(status),
            None => {
                let empty = RoutingInfoStatus::default();
                components::routing_info_table_cells(&empty)
            }
        };

        // Cluster name links directly to its Nodes page (the dashboard is the
        // deployment-wide overview, not a cluster landing page).
        let cluster_href = components::prefixed(ctx.base_path, &format!("/{escaped_name}/nodes"));
        let edit_url = components::prefixed(
            ctx.base_path,
            &format!("/settings/clusters/{escaped_name}/edit"),
        );
        let delete_url = components::prefixed(
            ctx.base_path,
            &format!("/settings/clusters/{escaped_name}/delete"),
        );

        let actions = format!(
            r#"<a href="{edit_url}" class="id-link" style="margin-right:8px">Edit</a>
<form method="POST" action="{delete_url}" class="delete-cluster-form" style="display:inline" data-cluster-name="{escaped_name}">
  <button type="submit" style="background:none;border:none;color:#dc2626;cursor:pointer;font-size:13px;font-weight:500;padding:0">Delete</button>
</form>"#,
        );

        let media_kind = ctx
            .clusters
            .iter()
            .find(|nav| nav.name == c.name)
            .and_then(|nav| nav.media_kind);
        cluster_rows.push_str(&format!(
            r#"<tr>
  <td class="cluster-name-cell">{}<a href="{cluster_href}" class="id-link"><strong>{escaped_name}</strong></a></td>
  <td style="font-size:12px">{endpoints_str}</td>
  <td>{masked_token}</td>
  <td>{masked_secondary_token}</td>
  {status_cells}
  <td>{actions}</td>
</tr>
"#,
            components::cluster_kind_icon_for(&c.name, media_kind),
        ));
    }

    let add_btn_href = components::prefixed(ctx.base_path, "/settings/clusters/add");
    let add_btn = format!(r#"<a href="{add_btn_href}" class="btn">Add Cluster</a>"#);

    let clusters_section = format!(
        r#"<div class="detail-card" style="grid-column: 1 / -1">
  <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:14px">
    <h3 style="margin:0">Clusters <span style="font-size:13px;font-weight:400;color:#94a3b8">({count})</span></h3>
    {add_btn}
  </div>
  <table>
  <thead><tr>
    <th>Name</th><th>Endpoints</th><th>Auth Token</th><th>Secondary HTTP Auth Token</th>
    <th>Routing Version</th><th>Last Refresh</th><th>Actions</th>
  </tr></thead>
  <tbody>{cluster_rows}</tbody>
  </table>
</div>"#,
        count = clusters.len(),
    );

    // ── Refresh settings section ─────────────────────────────────────────

    let update_action = components::prefixed(ctx.base_path, "/settings/update");
    let admin_section = format!(
        r#"<div class="detail-card" style="max-width:520px">
  <h3>Refresh Settings</h3>
  <form method="POST" action="{update_action}" style="display:flex;flex-direction:column;gap:16px">
    <div class="form-group">
      <label class="form-label" for="refresh-interval">Routing Info Refresh Interval (seconds)</label>
      <input type="number" id="refresh-interval" name="refresh_interval" value="{current_refresh_interval}"
             min="1" max="3600" class="form-input" required />
      <div class="form-hint">
        Interval between background refreshes of routing information from mgmtd.<br/>
        Minimum: 1 second | Maximum: 3600 seconds (1 hour) | Default: 3 seconds
      </div>
    </div>
    <div><button type="submit" class="btn">Save</button></div>
  </form>
</div>"#,
    );

    let delete_script = r#"<script>
document.querySelectorAll('form.delete-cluster-form').forEach(function(form) {
  form.addEventListener('submit', function(e) {
    var name = form.getAttribute('data-cluster-name') || '';
    if (!confirm('Delete cluster ' + name + '?')) {
      e.preventDefault();
    }
  });
});
</script>"#;

    let content = format!(
        r#"{msg_html}<div class="detail-grid">
  {clusters_section}
  {admin_section}
</div>
{delete_script}"#,
    );

    components::layout(ctx, &content)
}

pub fn add_cluster_form(ctx: &LayoutContext) -> String {
    let action = components::prefixed(ctx.base_path, "/settings/clusters/add");
    let cancel_href = components::prefixed(ctx.base_path, "/settings");
    let content = format!(
        r##"<div class="header">
  <h1>Add Cluster</h1>
  <div class="meta">Register a new 3FS cluster</div>
</div>

<div class="detail-card" style="max-width:600px">
<form method="POST" action="{action}">
  <div style="margin-bottom:14px">
    <label for="add-cluster-name" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Name *</label>
    <input type="text" id="add-cluster-name" name="name" required style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="add-cluster-endpoint1" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Endpoint 1 *</label>
    <input type="text" id="add-cluster-endpoint1" name="endpoint1" required placeholder="http://10.0.0.1:8020" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="add-cluster-endpoint2" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Endpoint 2</label>
    <input type="text" id="add-cluster-endpoint2" name="endpoint2" placeholder="http://10.0.0.2:8020" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="add-cluster-endpoint3" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Endpoint 3</label>
    <input type="text" id="add-cluster-endpoint3" name="endpoint3" placeholder="http://10.0.0.3:8020" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="add-cluster-auth-token" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Auth Token</label>
    <input type="password" id="add-cluster-auth-token" name="auth_token" placeholder="Optional" autocomplete="off" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
    <div style="font-size:11px;color:#94a3b8;margin-top:4px">Always used for mgmtd; also used for other components when no secondary token is configured.</div>
  </div>
  <div style="margin-bottom:14px">
    <label for="add-cluster-secondary-token" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Secondary HTTP Auth Token</label>
    <input type="password" id="add-cluster-secondary-token" name="secondary_auth_token" placeholder="Optional" autocomplete="off" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
    <div style="font-size:11px;color:#94a3b8;margin-top:4px">Used for all components except mgmtd. Leave blank to use Auth Token.</div>
  </div>
  <div style="margin-bottom:20px">
    <label for="add-cluster-meta-token" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Meta Token <span style="font-weight:400;text-transform:none;color:#94a3b8">— for Query Chunk inode lookup (optional)</span></label>
    <input type="password" id="add-cluster-meta-token" name="meta_token" placeholder="Optional" autocomplete="off" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="display:flex;gap:10px;align-items:center">
    <button type="submit" class="btn">Add Cluster</button>
    <a href="{cancel_href}" style="color:#64748b;font-size:13px">Cancel</a>
  </div>
</form>
</div>"##,
    );

    components::layout(ctx, &content)
}

pub fn edit_cluster_form(ctx: &LayoutContext, cluster: &ClusterInfo) -> String {
    let escaped_name = components::html_escape(&cluster.name);
    let ep1 = cluster.endpoints.first().map(|s| s.as_str()).unwrap_or("");
    let ep2 = cluster.endpoints.get(1).map(|s| s.as_str()).unwrap_or("");
    let ep3 = cluster.endpoints.get(2).map(|s| s.as_str()).unwrap_or("");
    let escaped_ep1 = components::html_escape(ep1);
    let escaped_ep2 = components::html_escape(ep2);
    let escaped_ep3 = components::html_escape(ep3);
    let action = components::prefixed(
        ctx.base_path,
        &format!("/settings/clusters/{escaped_name}/edit"),
    );
    let cancel_href = components::prefixed(ctx.base_path, "/settings");

    let content = format!(
        r##"<div class="header">
  <h1>Edit Cluster</h1>
  <div class="meta">Modify cluster &ldquo;{escaped_name}&rdquo;</div>
</div>

<div class="detail-card" style="max-width:600px">
<form method="POST" action="{action}">
  <div style="margin-bottom:14px">
    <label for="edit-cluster-name" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Name *</label>
    <input type="text" id="edit-cluster-name" name="name" required value="{escaped_name}" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="edit-cluster-endpoint1" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Endpoint 1 *</label>
    <input type="text" id="edit-cluster-endpoint1" name="endpoint1" required value="{escaped_ep1}" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="edit-cluster-endpoint2" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Endpoint 2</label>
    <input type="text" id="edit-cluster-endpoint2" name="endpoint2" value="{escaped_ep2}" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="edit-cluster-endpoint3" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Endpoint 3</label>
    <input type="text" id="edit-cluster-endpoint3" name="endpoint3" value="{escaped_ep3}" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
  </div>
  <div style="margin-bottom:14px">
    <label for="edit-cluster-auth-token" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Auth Token</label>
    <input type="password" id="edit-cluster-auth-token" name="auth_token" placeholder="Leave blank to keep current token" autocomplete="off" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
    <div style="font-size:11px;color:#94a3b8;margin-top:4px">Always used for mgmtd; also used for other components when no secondary token is configured. Leave blank to keep the existing value.</div>
  </div>
  <div style="margin-bottom:14px">
    <label for="edit-cluster-secondary-token" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Secondary HTTP Auth Token</label>
    <input type="password" id="edit-cluster-secondary-token" name="secondary_auth_token" placeholder="Leave blank to keep current token" autocomplete="off" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
    <div style="font-size:11px;color:#94a3b8;margin-top:4px">Used for all components except mgmtd. Leave blank to keep the existing value.</div>
    <label for="edit-clear-secondary-token" style="display:flex;align-items:center;gap:6px;font-size:12px;color:#64748b;margin-top:8px">
      <input type="checkbox" id="edit-clear-secondary-token" name="clear_secondary_auth_token" value="true"> Clear secondary token and use Auth Token for all components
    </label>
  </div>
  <div style="margin-bottom:20px">
    <label for="edit-cluster-meta-token" style="display:block;font-size:12px;font-weight:600;color:#64748b;text-transform:uppercase;margin-bottom:4px">Meta Token <span style="font-weight:400;text-transform:none;color:#94a3b8">— for Query Chunk inode lookup (optional)</span></label>
    <input type="password" id="edit-cluster-meta-token" name="meta_token" placeholder="Leave blank to keep current token" autocomplete="off" style="width:100%;padding:8px 12px;border:1px solid #e2e8f0;border-radius:6px;font-size:13px">
    <div style="font-size:11px;color:#94a3b8;margin-top:4px">Leave blank to keep the existing value.</div>
  </div>
  <div style="display:flex;gap:10px;align-items:center">
    <button type="submit" class="btn">Save Changes</button>
    <a href="{cancel_href}" style="color:#64748b;font-size:13px">Cancel</a>
  </div>
</form>
</div>"##,
    );

    components::layout(ctx, &content)
}
