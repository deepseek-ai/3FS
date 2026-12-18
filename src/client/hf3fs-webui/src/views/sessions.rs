use hf3fs_client::RoutingInfo;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};

/// Sessions page.
///
/// Note: Client sessions are not part of RoutingInfo; they require a separate
/// `listClientSessions` RPC. This page shows a summary of node-level session
/// information derived from the routing info (nodes with HEARTBEAT_CONNECTED
/// status represent active sessions). A future enhancement can add a dedicated
/// session list fetched via the mgmtd client.
pub fn list_page(
    ctx: &LayoutContext,
    info: &RoutingInfo,
    params: &HashMap<String, String>,
) -> String {
    let base_url = format!("{}/sessions", ctx.cluster_prefix);
    let current_path = components::full_query_path(&base_url, params);

    // Show nodes that have active heartbeat connections as "sessions".
    let mut sessions: Vec<(u32, &hf3fs_client::NodeInfo)> = info
        .nodes
        .iter()
        .map(|(k, v)| (k.parse::<u32>().unwrap_or(0), v))
        .filter(|(_, node)| {
            matches!(
                node.status,
                hf3fs_client::NodeStatus::HeartbeatConnected
                    | hf3fs_client::NodeStatus::PrimaryMgmtd
            )
        })
        .collect();
    sessions.sort_by_key(|(id, _)| *id);

    let total = sessions.len();

    let mut rows = String::new();
    for (node_id, node) in &sessions {
        let type_str = components::node_type_str(&node.node_type);
        let status_str = components::node_status_str(&node.status);
        let escaped_hostname = components::html_escape(&node.app.hostname);
        let escaped_heartbeat = components::html_escape(&node.last_heartbeat_ts);
        let badge = components::status_badge(status_str);
        let escaped_podname = components::html_escape(&node.app.podname);
        let release = components::format_release_version(&node.app.release_version);
        let escaped_release = components::html_escape(&release);

        rows.push_str(&format!(
            r#"<tr>
  <td>{}</td>
  <td>{escaped_hostname}</td>
  <td>{type_str}</td>
  <td>{badge}</td>
  <td>{escaped_heartbeat}</td>
  <td>{escaped_podname}</td>
  <td style="font-size:12px">{escaped_release}</td>
</tr>"#,
            components::node_link(ctx.cluster_prefix, *node_id),
        ));
    }

    let content = format!(
        r#"<div class="count-info">{total} connected nodes</div>
<table>
<thead><tr>
  <th>Node ID</th><th>Hostname</th><th>Type</th><th>Status</th><th>Last Heartbeat</th><th>Podname</th><th>Release</th>
</tr></thead>
<tbody>{rows}</tbody>
</table>"#,
    );

    let ctx = LayoutContext {
        current_path: &current_path,
        ..ctx.clone()
    };
    components::layout(&ctx, &content)
}
