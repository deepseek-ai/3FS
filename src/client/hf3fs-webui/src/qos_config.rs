//! Rendered Storage config snapshot for per-disk QoS rules.
//!
//! Storage nodes report `SpaceInfo.qosRuleIndex` (zero-based index of the last
//! matching entry in `server.storage.user_qos.disk_rules`). The rule
//! definitions live in the mgmtd Storage config template, so this module
//! renders that template for one cluster using a serving STORAGE node's
//! `AppInfo` (mirroring [`crate::meta_config`]) and parses the rule list. The
//! snapshot is cached per cluster and refreshed at most once per
//! [`QOS_CONFIG_TTL`].

use std::time::{Duration, Instant};

use hf3fs_client::{MgmtdClient, NodeInfo};

/// How long a rendered Storage QoS config snapshot is reused before another
/// `getConfig(STORAGE)` RPC is issued.
pub const QOS_CONFIG_TTL: Duration = Duration::from_secs(60);

/// One `[[server.storage.user_qos.disk_rules]]` entry.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct QosDiskRule {
    pub media_type: Option<String>,
    pub model: Option<String>,
    pub model_prefix: Option<String>,
    pub read_bytes_per_disk: Option<String>,
    pub read_iops_per_disk: Option<u64>,
    pub write_bytes_per_disk: Option<String>,
    pub write_iops_per_disk: Option<u64>,
    pub share_read_write_bucket: bool,
}

impl QosDiskRule {
    /// Human-readable list of the match conditions of this rule.
    pub fn match_summary(&self) -> String {
        let mut parts = Vec::new();
        if let Some(media) = &self.media_type {
            parts.push(format!("media_type={media}"));
        }
        if let Some(model) = &self.model {
            parts.push(format!("model={model}"));
        }
        if let Some(prefix) = &self.model_prefix {
            parts.push(format!("model_prefix={prefix}"));
        }
        if parts.is_empty() {
            "all disks".to_string()
        } else {
            parts.join(", ")
        }
    }

    /// Compact match label for the inline badge (`HDD MODEL-HDD*`, etc.).
    pub fn short_match_label(&self) -> String {
        let mut parts = Vec::new();
        if let Some(media) = &self.media_type {
            parts.push(media.clone());
        }
        if let Some(model) = &self.model {
            parts.push(model.clone());
        }
        if let Some(prefix) = &self.model_prefix {
            parts.push(format!("{prefix}*"));
        }
        if parts.is_empty() {
            "all".to_string()
        } else {
            parts.join(" ")
        }
    }

    fn format_budget(bytes: &Option<String>, iops: &Option<u64>) -> Option<String> {
        let mut parts = Vec::new();
        if let Some(bytes) = bytes {
            parts.push(bytes.clone());
        }
        if let Some(iops) = iops {
            parts.push(format!("{iops} IOPS"));
        }
        (!parts.is_empty()).then(|| parts.join(" / "))
    }

    pub fn read_budget(&self) -> Option<String> {
        Self::format_budget(&self.read_bytes_per_disk, &self.read_iops_per_disk)
    }

    pub fn write_budget(&self) -> Option<String> {
        Self::format_budget(&self.write_bytes_per_disk, &self.write_iops_per_disk)
    }

    /// Full rule description for tooltips and the rules table.
    pub fn summary(&self) -> String {
        let mut parts = vec![self.match_summary()];
        if let Some(read) = self.read_budget() {
            parts.push(format!("read {read}"));
        }
        if let Some(write) = self.write_budget() {
            parts.push(format!("write {write}"));
        }
        if self.read_budget().is_none() && self.write_budget().is_none() {
            parts.push("no per-disk limit".to_string());
        }
        if self.share_read_write_bucket {
            parts.push("share read/write bucket".to_string());
        }
        parts.join(" · ")
    }
}

/// One rendered Storage config snapshot together with its parsed disk rules.
#[derive(Debug, Clone)]
pub struct QosConfigSnapshot {
    pub rules: Vec<QosDiskRule>,
    pub config_version: u64,
    pub fetched_at: Instant,
    /// Set when the RPC or template rendering failed; `rules` is then empty and
    /// must not be presented as authoritative.
    pub last_error: Option<String>,
}

impl QosConfigSnapshot {
    pub fn is_fresh(&self, now: Instant) -> bool {
        now.saturating_duration_since(self.fetched_at) < QOS_CONFIG_TTL
    }

    pub fn rule(&self, index: u32) -> Option<&QosDiskRule> {
        self.rules.get(index as usize)
    }

    fn failed(now: Instant, error: String) -> Self {
        Self {
            rules: Vec::new(),
            config_version: 0,
            fetched_at: now,
            last_error: Some(error),
        }
    }
}

/// Fetch the latest Storage config from mgmtd, render it for `cluster` with
/// `node`'s `AppInfo`, and extract `server.storage.user_qos.disk_rules`.
pub async fn fetch_snapshot(
    client: &MgmtdClient,
    cluster: &str,
    node: &NodeInfo,
) -> QosConfigSnapshot {
    let now = Instant::now();
    match client.get_config(hf3fs_client::NodeType::Storage, 0).await {
        Ok(rsp) => match rsp.info {
            Some(config) => match extract_rules(&config.content, cluster, node) {
                Ok(rules) => QosConfigSnapshot {
                    rules,
                    config_version: config.config_version,
                    fetched_at: now,
                    last_error: None,
                },
                Err(error) => QosConfigSnapshot::failed(now, error),
            },
            None => QosConfigSnapshot::failed(now, "mgmtd returned no STORAGE config".to_string()),
        },
        Err(err) => QosConfigSnapshot::failed(now, format!("getConfig(STORAGE) failed: {err}")),
    }
}

fn extract_rules(
    template: &str,
    cluster: &str,
    node: &NodeInfo,
) -> Result<Vec<QosDiskRule>, String> {
    let rendered = crate::meta_config::render_config_template(template, cluster, node)?;
    let root: toml::Value = toml::from_str(&rendered)
        .map_err(|err| format!("rendered Storage config is not valid TOML: {err}"))?;
    let Some(rules) = root
        .get("server")
        .and_then(|value| value.get("storage"))
        .and_then(|value| value.get("user_qos"))
        .and_then(|value| value.get("disk_rules"))
        .and_then(toml::Value::as_array)
    else {
        return Ok(Vec::new());
    };
    rules
        .iter()
        .enumerate()
        .map(|(index, rule)| {
            parse_rule(rule).map_err(|error| format!("disk_rules[{index}]: {error}"))
        })
        .collect()
}

fn parse_rule(value: &toml::Value) -> Result<QosDiskRule, String> {
    let table = value
        .as_table()
        .ok_or_else(|| "expected a table".to_string())?;
    Ok(QosDiskRule {
        media_type: string_field(table, "media_type"),
        model: string_field(table, "model"),
        model_prefix: string_field(table, "model_prefix"),
        read_bytes_per_disk: size_field(table, "read_bytes_per_disk"),
        read_iops_per_disk: u64_field(table, "read_iops_per_disk"),
        write_bytes_per_disk: size_field(table, "write_bytes_per_disk"),
        write_iops_per_disk: u64_field(table, "write_iops_per_disk"),
        share_read_write_bucket: table
            .get("share_read_write_bucket")
            .and_then(toml::Value::as_bool)
            .unwrap_or(false),
    })
}

fn string_field(table: &toml::value::Table, key: &str) -> Option<String> {
    table
        .get(key)
        .and_then(toml::Value::as_str)
        .map(str::to_string)
}

fn size_field(table: &toml::value::Table, key: &str) -> Option<String> {
    match table.get(key)? {
        toml::Value::String(value) => Some(value.clone()),
        toml::Value::Integer(value) => Some(value.to_string()),
        _ => None,
    }
}

fn u64_field(table: &toml::value::Table, key: &str) -> Option<u64> {
    table
        .get(key)
        .and_then(toml::Value::as_integer)
        .and_then(|value| u64::try_from(value).ok())
}

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::{AppInfo, NodeStatus, ReleaseVersion};

    fn node() -> NodeInfo {
        NodeInfo {
            app: AppInfo {
                node_id: 10001,
                hostname: "storage-1".to_string(),
                release_version: ReleaseVersion {
                    major_version: 1,
                    minor_version: 1,
                    build_time_in_seconds: 200111u64 << 32,
                    build_pipeline_id: 9,
                    commit_hash_short: 0xabcdef12,
                    ..Default::default()
                },
                ..Default::default()
            },
            node_type: hf3fs_client::NodeType::Storage,
            status: NodeStatus::HeartbeatConnected,
            ..Default::default()
        }
    }

    const TEMPLATE: &str = r#"
{% set port = 8002 + app.nodeId % 2 %}
[server.storage]
port = {{ port }}

[server.storage.user_qos]
{% if app.clusterId in ['cluster_hdd_test'] and releaseVersionCompare(app, ">=", "200111") %}
{% if "hdd" in app.clusterId %}
[[server.storage.user_qos.disk_rules]]
media_type = 'HDD'
read_bytes_per_disk = '10MB'
read_iops_per_disk = 10
share_read_write_bucket = true

[[server.storage.user_qos.disk_rules]]
media_type = 'HDD'
model_prefix = 'MODEL-HDD'
write_bytes_per_disk = '20MB'
write_iops_per_disk = 20
{% endif %}
{% endif %}
"#;

    #[test]
    fn renders_cluster_and_version_branch_and_parses_disk_rules() {
        let rules = extract_rules(TEMPLATE, "cluster_hdd_test", &node()).unwrap();
        assert_eq!(
            rules,
            vec![
                QosDiskRule {
                    media_type: Some("HDD".to_string()),
                    read_bytes_per_disk: Some("10MB".to_string()),
                    read_iops_per_disk: Some(10),
                    share_read_write_bucket: true,
                    ..Default::default()
                },
                QosDiskRule {
                    media_type: Some("HDD".to_string()),
                    model_prefix: Some("MODEL-HDD".to_string()),
                    write_bytes_per_disk: Some("20MB".to_string()),
                    write_iops_per_disk: Some(20),
                    ..Default::default()
                },
            ]
        );
        assert_eq!(rules[0].short_match_label(), "HDD");
        assert!(rules[0].summary().contains("media_type=HDD"));
        assert!(rules[0].summary().contains("read 10MB / 10 IOPS"));
        assert!(rules[0].summary().contains("share read/write bucket"));
        assert_eq!(rules[1].short_match_label(), "HDD MODEL-HDD*");
        assert!(rules[1].summary().contains("model_prefix=MODEL-HDD"));
        assert!(rules[1].summary().contains("write 20MB / 20 IOPS"));
    }

    #[test]
    fn missing_disk_rules_are_empty_and_rendered_config_must_be_toml() {
        assert!(
            extract_rules("[server.storage]\na = 1\n", "cluster_hdd_test", &node())
                .unwrap()
                .is_empty()
        );
        let old = NodeInfo {
            app: AppInfo {
                release_version: ReleaseVersion {
                    major_version: 1,
                    minor_version: 1,
                    build_time_in_seconds: 200107u64 << 32,
                    ..Default::default()
                },
                ..node().app
            },
            ..node()
        };
        assert!(extract_rules(TEMPLATE, "cluster_hdd_test", &old)
            .unwrap()
            .is_empty());
        assert!(extract_rules("{% if %}", "cluster_hdd_test", &node()).is_err());
    }

    #[test]
    fn snapshot_rule_lookup_and_summary() {
        let snapshot = QosConfigSnapshot {
            rules: vec![QosDiskRule {
                media_type: Some("HDD".to_string()),
                model_prefix: Some("MODEL-HDD".to_string()),
                read_bytes_per_disk: Some("10MB".to_string()),
                read_iops_per_disk: Some(10),
                ..Default::default()
            }],
            config_version: 50,
            fetched_at: Instant::now(),
            last_error: None,
        };
        assert_eq!(
            snapshot.rule(0).unwrap().short_match_label(),
            "HDD MODEL-HDD*"
        );
        assert!(snapshot.rule(1).is_none());
    }
}
