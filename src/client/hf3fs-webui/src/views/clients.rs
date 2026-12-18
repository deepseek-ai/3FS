use hf3fs_client::ListClientSessionsRsp;
use std::collections::HashMap;

use crate::components::{self, LayoutContext};

/// JSON-escape a string for embedding in a JS string literal.
fn js_str(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

/// Trim the sub-second fraction from a `YYYY-MM-DD HH:MM:SS.mmm` timestamp for
/// the compact list view; the lexicographic order used for sorting is kept.
fn short_timestamp(raw: &str) -> String {
    raw.split('.').next().unwrap_or(raw).to_string()
}

pub fn list_page(
    ctx: &LayoutContext,
    sessions_rsp: Option<&ListClientSessionsRsp>,
    _params: &HashMap<String, String>,
) -> String {
    let Some(rsp) = sessions_rsp else {
        let content = r#"<div class="header"><h1>Clients</h1></div>
<div class="error-box">Client session data not yet available. Waiting for first refresh.</div>"#;
        return components::layout(ctx, content);
    };

    // Sort sessions: non-empty universalId first (alphabetically), then by description, then clientId.
    let mut sessions = rsp.sessions.clone();
    sessions.sort_by(|a, b| {
        // Empty universalId goes last
        match (a.universal_id.is_empty(), b.universal_id.is_empty()) {
            (true, false) => std::cmp::Ordering::Greater,
            (false, true) => std::cmp::Ordering::Less,
            _ => {
                let uid_cmp = a.universal_id.cmp(&b.universal_id);
                if uid_cmp != std::cmp::Ordering::Equal {
                    return uid_cmp;
                }
                let desc_cmp = match (a.description.is_empty(), b.description.is_empty()) {
                    (true, false) => std::cmp::Ordering::Greater,
                    (false, true) => std::cmp::Ordering::Less,
                    _ => a.description.cmp(&b.description),
                };
                if desc_cmp != std::cmp::Ordering::Equal {
                    return desc_cmp;
                }
                a.client_id.cmp(&b.client_id)
            }
        }
    });

    let mut rows_json = String::from("[");
    for (i, session) in sessions.iter().enumerate() {
        let client_id = js_str(&session.client_id);
        let config_status = components::config_status_str(&session.config_status);
        let node_type_str = components::node_type_str(&session.node_type);
        let config_version = session.config_version;
        let config_link = if config_version > 0 {
            let url = format!(
                "{}/configs/{}/{}",
                ctx.cluster_prefix, node_type_str, config_version
            );
            js_str(&format!(
                r##"<a href="{url}" class="id-link" >{config_version}</a>"##
            ))
        } else {
            format!("{config_version}")
        };
        let client_start = js_str(&short_timestamp(&session.client_start));
        let session_start = js_str(&short_timestamp(&session.start));
        let last_extend = js_str(&short_timestamp(&session.last_extend));
        let universal_id = js_str(if session.universal_id.is_empty() {
            "N/A"
        } else {
            &session.universal_id
        });
        let description = js_str(if session.description.is_empty() {
            "N/A"
        } else {
            &session.description
        });
        let release = js_str(&components::format_release_version(
            &session.release_version,
        ));

        if i > 0 {
            rows_json.push(',');
        }
        rows_json.push_str(&format!(
            concat!(
                r#"{{"#,
                r#""client_id":"{client_id}","#,
                r#""client_start":"{client_start}","#,
                r#""session_start":"{session_start}","#,
                r#""last_extend":"{last_extend}","#,
                r#""config_version":"{config_link}","#,
                r#""hostname":"{hostname}","#,
                r#""config_status":"{config_status}","#,
                r#""description":"{description}","#,
                r#""release":"{release}""#,
                r#"}}"#
            ),
            client_id = client_id,
            hostname = universal_id,
            config_link = config_link,
            config_status = config_status,
            client_start = client_start,
            session_start = session_start,
            last_extend = last_extend,
            description = description,
            release = release,
        ));
    }
    rows_json.push(']');

    let bootstrapping_banner = if rsp.bootstrapping {
        r#"<div class="filter-banner" style="background:#fef3c7;color:#92400e;border-color:#fde68a">
  ⚠ Mgmtd is bootstrapping — client list may be incomplete.
</div>"#
    } else {
        ""
    };

    let columns_json = concat!(
        r#"["#,
        r#"{"key":"client_id","label":"Client ID","type":"text","truncate":130},"#,
        r#"{"key":"client_start","label":"Client Start","type":"text","style":"white-space:nowrap"},"#,
        r#"{"key":"session_start","label":"Session Start","type":"text","style":"white-space:nowrap"},"#,
        r#"{"key":"last_extend","label":"Last Extend","type":"text","style":"white-space:nowrap"},"#,
        r#"{"key":"config_version","label":"Config Ver","type":"html"},"#,
        r#"{"key":"hostname","label":"Universal ID","type":"text","truncate":150},"#,
        r#"{"key":"config_status","label":"Config Status","type":"enum","values":["NORMAL","DIRTY","FAILED","UNKNOWN","STALE"]},"#,
        r#"{"key":"description","label":"Description","type":"text","truncate":180},"#,
        r#"{"key":"release","label":"Release","type":"text","truncate":150}"#,
        r#"]"#
    );

    let cluster_prefix = js_str(ctx.cluster_prefix);

    let content = format!(
        r#"{bootstrapping_banner}<script>window.__CT_TABLE__={{"columns":{columns_json},"rows":{rows_json},"cluster_prefix":"{cluster_prefix}","compact":true}};</script>
<div id="ct-root">
<table>
<thead><tr></tr></thead>
<tbody></tbody>
</table>
<div class="ct-footer"></div>
</div>"#,
    );

    components::layout(ctx, &content)
}
