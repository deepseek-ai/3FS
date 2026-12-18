//! Per-cluster META config snapshot used by the dashboard Space column.
//!
//! mgmtd stores a node type's config as the raw Jinja2 template that the
//! daemons render locally with their own `AppInfo` (see
//! `src/common/utils/RenderConfig.cc`). The META config is therefore not
//! directly parseable as TOML: the dashboard first renders it for the cluster
//! (cluster id + a serving META node's release version) and then parses the
//! rendered text as TOML.
//!
//! Only `server.meta.balanced_chain_allocator` space thresholds are consumed.
//! The expensive `getConfig` RPC plus render is cached per cluster in
//! `state::CachedClusterData` and refreshed at most once per
//! [`META_CONFIG_TTL`].

use std::cmp::Ordering;
use std::collections::BTreeMap;
use std::time::{Duration, Instant};

use hf3fs_client::{MgmtdClient, NodeInfo, NodeStatus, NodeType, ReleaseVersion, RoutingInfo};

/// How long a rendered META config snapshot is reused before another
/// `getConfig` RPC is issued. Config edits are rare, so one minute of staleness
/// keeps the dashboard free of per-refresh mgmtd traffic.
pub const META_CONFIG_TTL: Duration = Duration::from_secs(60);

/// `low_threshold` default from `BalancedChainAllocator::Config`
/// (`src/meta/components/BalancedChainAllocator.h`), used when the allocator is
/// enabled but the config omits the item.
const DEFAULT_LOW_THRESHOLD: f64 = 0.90;
/// `emergency_threshold` default from the same config.
const DEFAULT_EMERGENCY_THRESHOLD: f64 = 0.95;

/// Disk-space thresholds of `server.meta.balanced_chain_allocator`.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct AllocatorThresholds {
    /// `enable`; the allocator defaults to disabled when the table is absent.
    pub enabled: bool,
    /// Fraction of disk usage above which a disk enters the `LOW` state.
    pub low: Option<f64>,
    /// Fraction of disk usage above which a disk enters the `EMERGENCY` state.
    pub emergency: Option<f64>,
}

/// One rendered `getConfig` result for the META node type.
#[derive(Debug, Clone)]
pub struct MetaConfigSnapshot {
    pub thresholds: AllocatorThresholds,
    /// mgmtd config version the snapshot was rendered from; 0 when unknown.
    pub config_version: u64,
    pub fetched_at: Instant,
    /// Set when the RPC or template rendering failed. `thresholds` is then the
    /// default (disabled) value and must not be presented as authoritative.
    pub last_error: Option<String>,
}

impl MetaConfigSnapshot {
    pub fn is_fresh(&self, now: Instant) -> bool {
        now.saturating_duration_since(self.fetched_at) < META_CONFIG_TTL
    }

    fn failed(now: Instant, error: String) -> Self {
        Self {
            thresholds: AllocatorThresholds::default(),
            config_version: 0,
            fetched_at: now,
            last_error: Some(error),
        }
    }
}

/// Pick the META node whose `AppInfo` renders the config template.
///
/// A serving (`HEARTBEAT_CONNECTED`) META node is preferred because that is the
/// build the cluster actually runs. During a partial outage any META node is
/// accepted as a fallback; only the release version and host tags are used, so
/// a non-serving node renders the same config branch.
pub fn render_meta_node(info: &RoutingInfo) -> Option<&NodeInfo> {
    select_render_node(info, NodeType::Meta)
}

/// Pick the serving node of `node_type` whose `AppInfo` renders its config
/// template, preferring the newest release version. Falls back to any node of
/// that type during a partial outage.
pub fn select_render_node<'a>(info: &'a RoutingInfo, node_type: NodeType) -> Option<&'a NodeInfo> {
    let matches = |node: &&NodeInfo| node.node_type == node_type;
    let by_newest = |a: &&NodeInfo, b: &&NodeInfo| {
        compare_release_versions(&a.app.release_version, &b.app.release_version)
            .then_with(|| a.app.node_id.cmp(&b.app.node_id))
    };
    info.nodes
        .values()
        .filter(matches)
        .filter(|node| node.status == NodeStatus::HeartbeatConnected)
        .max_by(by_newest)
        .or_else(|| info.nodes.values().filter(matches).max_by(by_newest))
}

/// Fetch the latest META config from mgmtd, render it for `cluster` with
/// `node`'s `AppInfo` and extract the balanced-chain-allocator thresholds.
///
/// Failures are reported through [`MetaConfigSnapshot::last_error`] instead of
/// propagating, so a transient mgmtd problem only hides one dashboard line.
pub async fn fetch_snapshot(
    client: &MgmtdClient,
    cluster: &str,
    node: &NodeInfo,
) -> MetaConfigSnapshot {
    let now = Instant::now();
    match client.get_config(NodeType::Meta, 0).await {
        Ok(rsp) => match rsp.info {
            Some(config) => match extract_thresholds(&config.content, cluster, node) {
                Ok(thresholds) => MetaConfigSnapshot {
                    thresholds,
                    config_version: config.config_version,
                    fetched_at: now,
                    last_error: None,
                },
                Err(error) => MetaConfigSnapshot::failed(now, error),
            },
            None => MetaConfigSnapshot::failed(now, "mgmtd returned no META config".to_string()),
        },
        Err(err) => MetaConfigSnapshot::failed(now, format!("getConfig(META) failed: {err}")),
    }
}

/// Render `template` for one cluster and pull the allocator thresholds out of
/// the resulting TOML.
fn extract_thresholds(
    template: &str,
    cluster: &str,
    node: &NodeInfo,
) -> Result<AllocatorThresholds, String> {
    let rendered = render_config_template(template, cluster, node)?;
    let root: toml::Value = toml::from_str(&rendered)
        .map_err(|err| format!("rendered META config is not valid TOML: {err}"))?;
    let Some(section) = root
        .get("server")
        .and_then(|server| server.get("meta"))
        .and_then(|meta| meta.get("balanced_chain_allocator"))
    else {
        // No table at all: the allocator keeps its `enable = false` default.
        return Ok(AllocatorThresholds::default());
    };
    let enabled = section
        .get("enable")
        .and_then(toml::Value::as_bool)
        .unwrap_or(false);
    if !enabled {
        return Ok(AllocatorThresholds::default());
    }
    Ok(AllocatorThresholds {
        enabled: true,
        low: Some(threshold_value(section.get("low_threshold")).unwrap_or(DEFAULT_LOW_THRESHOLD)),
        emergency: Some(
            threshold_value(section.get("emergency_threshold"))
                .unwrap_or(DEFAULT_EMERGENCY_THRESHOLD),
        ),
    })
}

fn threshold_value(value: Option<&toml::Value>) -> Option<f64> {
    match value? {
        toml::Value::Float(v) => Some(*v),
        toml::Value::Integer(v) => Some(*v as f64),
        _ => None,
    }
}

/// Render the META config template the way a META daemon would: `app` carries
/// the cluster id and the node's `AppInfo`, and the template helpers come from
/// `RenderConfig.cc`.
pub(crate) fn render_config_template(
    template: &str,
    cluster: &str,
    node: &NodeInfo,
) -> Result<String, String> {
    let version = node.app.release_version.clone();
    let tags: BTreeMap<String, String> = node
        .tags
        .iter()
        .map(|tag| (tag.key.clone(), tag.value.clone()))
        .collect();

    let mut env = minijinja::Environment::new();
    // `releaseVersionCompare` is the only helper the current templates use for
    // version gating. `relaseVersionCompare` is the historical misspelling kept
    // by RenderConfig.cc so both spellings are registered here.
    for name in ["releaseVersionCompare", "relaseVersionCompare"] {
        let actual = version.clone();
        env.add_function(
            name,
            move |_app: minijinja::Value,
                  relation: String,
                  arg: String|
                  -> Result<bool, minijinja::Error> {
                compare_release_version(&actual, &relation, &arg).map_err(|err| {
                    minijinja::Error::new(minijinja::ErrorKind::InvalidOperation, err)
                })
            },
        );
    }
    // Tag helpers. The current META template does not call them, but a future
    // template edit may; supplying them keeps rendering faithful.
    let has_tag = tags.clone();
    env.add_function("hasTag", move |_app: minijinja::Value, key: String| {
        has_tag.contains_key(&key)
    });
    let tag_value = tags.clone();
    env.add_function(
        "hasTagValue",
        move |_app: minijinja::Value, key: String, value: String| {
            tag_value.get(&key) == Some(&value)
        },
    );

    env.add_template("meta_main", template)
        .map_err(|err| format!("config template is invalid: {err}"))?;
    let template = env
        .get_template("meta_main")
        .map_err(|err| format!("config template is invalid: {err}"))?;

    let app = serde_json::json!({
        "clusterId": cluster,
        "nodeId": node.app.node_id,
        "hostname": node.app.hostname,
        "pid": node.app.pid,
        "tags": tags,
    });
    // The daemon renders with its process environment; the webui does not share
    // the META nodes' environment and current templates never read `env`, so an
    // empty map is passed instead of this process's environment.
    template
        .render(serde_json::json!({ "app": app, "env": {} }))
        .map_err(|err| format!("failed to render config template: {err}"))
}

// ---------------------------------------------------------------------------
// Release version comparison (mirrors RenderConfig.cc / flat::ReleaseVersion)
// ---------------------------------------------------------------------------

/// Comparison key of one release version, following
/// `flat::ReleaseVersion::operator<=>` and `parseReleaseVersion`.
///
/// For `major == 1`, `minor` carries the release-branch flag (C++ keeps
/// `isReleaseVersion` in the minor byte) and `patch` is the low 32 bits of the
/// build time. For `major == 0`, the legacy semantic version fields are used.
#[derive(Debug, Clone, Copy)]
struct VersionKey {
    major: u8,
    minor: u8,
    patch: u32,
    pipeline: u32,
    build_time: u64,
    commit: u32,
}

impl VersionKey {
    fn from_release(version: &ReleaseVersion) -> Self {
        if version.major_version == 1 {
            Self {
                major: 1,
                minor: version.minor_version,
                patch: (version.build_time_in_seconds & 0xffff_ffff) as u32,
                pipeline: version.build_pipeline_id,
                build_time: version.build_time_in_seconds,
                commit: version.commit_hash_short,
            }
        } else {
            Self {
                major: version.major_version,
                minor: version.minor_version,
                patch: u32::from(version.patch_version),
                pipeline: version.build_pipeline_id,
                build_time: version.build_time_in_seconds,
                commit: version.commit_hash_short,
            }
        }
    }

    /// `flat::ReleaseVersion::HelperV1::getTagDate`.
    fn tag_date(&self) -> u32 {
        (self.build_time >> 32) as u32
    }

    /// `flat::ReleaseVersion::HelperV1::getIsReleaseVersion`.
    fn is_release(&self) -> bool {
        if self.major == 0 {
            true
        } else {
            self.minor != 0
        }
    }

    /// `flat::ReleaseVersion::HelperV1::getPatchVersion`.
    fn patch(&self) -> u32 {
        self.patch
    }

    fn compare(&self, other: &Self) -> Ordering {
        if self.major != other.major {
            return self.major.cmp(&other.major);
        }
        if self.major == 0 {
            // Legacy semantic version: major, minor, patch, pipeline, build
            // time, commit hash.
            (
                self.major,
                self.minor,
                self.patch as u8,
                self.pipeline,
                self.build_time,
                self.commit,
            )
                .cmp(&(
                    other.major,
                    other.minor,
                    other.patch as u8,
                    other.pipeline,
                    other.build_time,
                    other.commit,
                ))
        } else {
            // Date-based version: tag date, release before dev, patch.
            (self.tag_date(), !self.is_release(), self.patch).cmp(&(
                other.tag_date(),
                !other.is_release(),
                other.patch,
            ))
        }
    }
}

/// Build the V1 key produced by `flat::ReleaseVersion(isRelease, tagDate,
/// patch, pipeline, commit)`; the constructor narrows the patch to `uint16_t`.
fn v1_key(tag_date: u32, is_release: bool, patch: u32, pipeline: u32, commit: u32) -> VersionKey {
    let patch = patch & 0xffff;
    VersionKey {
        major: 1,
        minor: u8::from(is_release),
        patch,
        pipeline,
        build_time: (u64::from(tag_date) << 32) | u64::from(patch),
        commit,
    }
}

/// Build the V0 key produced by `flat::ReleaseVersion::fromV0`, which keeps the
/// actual version's build time and commit hash.
fn v0_key(major: u8, minor: u8, patch: u8, pipeline: u32, actual: &VersionKey) -> VersionKey {
    VersionKey {
        major,
        minor,
        patch: u32::from(patch),
        pipeline,
        build_time: actual.build_time,
        commit: actual.commit,
    }
}

/// `parseReleaseVersion` from `src/common/utils/RenderConfig.cc`.
fn parse_expected_version(arg: &str, actual: &VersionKey) -> Result<VersionKey, String> {
    // A tag date alone inherits the branch and patch from the actual version.
    if !arg.is_empty() && arg.bytes().all(|b| b.is_ascii_digit()) {
        let tag_date = arg
            .parse::<u32>()
            .map_err(|_| format!("release version tag date out of range: '{arg}'"))?;
        return Ok(v1_key(
            tag_date,
            actual.is_release(),
            actual.patch(),
            actual.pipeline,
            actual.commit,
        ));
    }

    // <tag date>-rel-<patch> or <tag date>-dev-<patch>.
    for (branch, is_release) in [("rel", true), ("dev", false)] {
        let marker = format!("-{branch}-");
        if let Some(index) = arg.find(&marker) {
            let (tag_date, patch) = (&arg[..index], &arg[index + marker.len()..]);
            if is_uint(tag_date) && is_uint(patch) {
                return Ok(v1_key(
                    parse_uint(tag_date)?,
                    is_release,
                    parse_uint(patch)?,
                    actual.pipeline,
                    actual.commit,
                ));
            }
        }
    }

    // <tag date>-<branch> inherits the actual patch. Only "rel" denotes a release.
    if let Some(index) = arg.find('-') {
        let (tag_date, branch) = (&arg[..index], &arg[index + 1..]);
        if is_uint(tag_date) && !branch.is_empty() {
            return Ok(v1_key(
                parse_uint(tag_date)?,
                branch == "rel",
                actual.patch(),
                actual.pipeline,
                actual.commit,
            ));
        }
    }

    // "0.1.2-100" and "0.1.2".
    let (semver, pipeline) = match arg.split_once('-') {
        Some((semver, pipeline)) => (semver, Some(parse_uint(pipeline)?)),
        None => (arg, None),
    };
    if let Some((major, minor, patch)) = parse_semver(semver) {
        return Ok(v0_key(
            major,
            minor,
            patch,
            pipeline.unwrap_or(actual.pipeline),
            actual,
        ));
    }

    Err(format!("unsupported release version '{arg}'"))
}

fn is_uint(value: &str) -> bool {
    !value.is_empty() && value.bytes().all(|b| b.is_ascii_digit())
}

fn parse_uint(value: &str) -> Result<u32, String> {
    value
        .parse::<u32>()
        .map_err(|_| format!("release version number out of range: '{value}'"))
}

fn parse_semver(value: &str) -> Option<(u8, u8, u8)> {
    let mut parts = value.split('.');
    let major = parts.next()?;
    let minor = parts.next()?;
    let patch = parts.next()?;
    if parts.next().is_some() || !is_uint(major) || !is_uint(minor) || !is_uint(patch) {
        return None;
    }
    Some((
        major.parse().ok()?,
        minor.parse().ok()?,
        patch.parse().ok()?,
    ))
}

/// `releaseVersionCompare(app, relation, arg)` from RenderConfig.cc.
fn compare_release_version(
    actual: &ReleaseVersion,
    relation: &str,
    arg: &str,
) -> Result<bool, String> {
    let actual = VersionKey::from_release(actual);
    let expected = parse_expected_version(arg, &actual)?;
    let ordering = actual.compare(&expected);
    match relation {
        "<" => Ok(ordering == Ordering::Less),
        "<=" => Ok(ordering != Ordering::Greater),
        "==" => Ok(ordering == Ordering::Equal),
        ">" => Ok(ordering == Ordering::Greater),
        ">=" => Ok(ordering != Ordering::Less),
        "!=" => Ok(ordering != Ordering::Equal),
        other => Err(format!("unsupported version relation '{other}'")),
    }
}

fn compare_release_versions(a: &ReleaseVersion, b: &ReleaseVersion) -> Ordering {
    VersionKey::from_release(a).compare(&VersionKey::from_release(b))
}

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::AppInfo;

    // Use January 2020 dates for synthetic release tags.
    fn release(tag_date: u32, is_release: bool, patch: u32) -> ReleaseVersion {
        ReleaseVersion {
            major_version: 1,
            minor_version: u8::from(is_release),
            build_time_in_seconds: (u64::from(tag_date) << 32) | u64::from(patch),
            build_pipeline_id: 9,
            commit_hash_short: 0xabcdef12,
            ..Default::default()
        }
    }

    fn node(version: ReleaseVersion) -> NodeInfo {
        node_with_id(1, NodeStatus::HeartbeatConnected, version)
    }

    fn node_with_id(node_id: u32, status: NodeStatus, version: ReleaseVersion) -> NodeInfo {
        NodeInfo {
            app: AppInfo {
                node_id,
                hostname: format!("meta-{node_id}"),
                release_version: version,
                ..Default::default()
            },
            node_type: NodeType::Meta,
            status,
            ..Default::default()
        }
    }

    const TEMPLATE: &str = r#"
[server.meta]
{% if app.clusterId in ['cluster_a', 'cluster_b'] and releaseVersionCompare(app, ">=", "200105") %}
{% if app.clusterId == 'cluster_a' %}
[server.meta.balanced_chain_allocator]
enable = true
low_threshold = 0.60
emergency_threshold = 0.85
{% else %}
[server.meta.balanced_chain_allocator]
enable = true
low_threshold = 0.65
emergency_threshold = 0.90
{% endif %}
{% elif app.clusterId == 'cluster_test' %}
[server.meta.balanced_chain_allocator]
min_resync_target_id = 1000
max_resync_target_id = 2000
{% else %}
[server.meta.other]
value = 1
{% endif %}
"#;

    #[test]
    fn renders_cluster_branch_and_extracts_thresholds() {
        let node = node(release(200107, true, 0));
        let cluster_a = extract_thresholds(TEMPLATE, "cluster_a", &node).unwrap();
        assert_eq!(
            cluster_a,
            AllocatorThresholds {
                enabled: true,
                low: Some(0.60),
                emergency: Some(0.85),
            }
        );
        let cluster_b = extract_thresholds(TEMPLATE, "cluster_b", &node).unwrap();
        assert_eq!(
            cluster_b,
            AllocatorThresholds {
                enabled: true,
                low: Some(0.65),
                emergency: Some(0.90),
            }
        );
    }

    #[test]
    fn disabled_allocator_yields_no_thresholds() {
        let node = node(release(200107, true, 0));
        let thresholds = extract_thresholds(TEMPLATE, "cluster_test", &node).unwrap();
        assert!(!thresholds.enabled);
        assert_eq!(thresholds.low, None);
        assert_eq!(thresholds.emergency, None);
    }

    #[test]
    fn old_release_version_misses_the_new_branch() {
        // 200104 is older than the template's "200105" gate, so the else branch
        // renders and the allocator stays at its disabled default.
        let node = node(release(200104, true, 0));
        let thresholds = extract_thresholds(TEMPLATE, "cluster_a", &node).unwrap();
        assert!(!thresholds.enabled);
    }

    #[test]
    fn enabled_allocator_without_explicit_thresholds_uses_source_defaults() {
        let template = r#"
[server.meta.balanced_chain_allocator]
enable = true
"#;
        let thresholds =
            extract_thresholds(template, "any", &node(release(200107, true, 0))).unwrap();
        assert_eq!(
            thresholds,
            AllocatorThresholds {
                enabled: true,
                low: Some(DEFAULT_LOW_THRESHOLD),
                emergency: Some(DEFAULT_EMERGENCY_THRESHOLD),
            }
        );
    }

    #[test]
    fn renders_cluster_id_into_string_expressions() {
        let template = r#"
path = '{{ "/var/log/hf3fs/" + app.clusterId + "/meta_main.log" }}'
"#;
        let rendered =
            render_config_template(template, "cluster_a", &node(release(200107, true, 0))).unwrap();
        assert!(rendered.contains("path = '/var/log/hf3fs/cluster_a/meta_main.log'"));
    }

    #[test]
    fn disabled_section_wins_over_present_thresholds() {
        let template = r#"
[server.meta.balanced_chain_allocator]
enable = false
low_threshold = 0.70
emergency_threshold = 0.80
"#;
        let thresholds =
            extract_thresholds(template, "any", &node(release(200107, true, 0))).unwrap();
        assert_eq!(thresholds, AllocatorThresholds::default());
    }

    #[test]
    fn template_and_render_errors_are_reported() {
        let node = node(release(200107, true, 0));
        assert!(extract_thresholds("{% if %}", "any", &node).is_err());
        assert!(extract_thresholds("{% if true %}", "any", &node).is_err());
        assert!(extract_thresholds(
            "{% if releaseVersionCompare(app, \">=\", \"bogus\") %}\na = 1\n{% endif %}",
            "any",
            &node
        )
        .is_err());
    }

    #[test]
    fn date_release_versions_compare_like_render_config() {
        let actual = release(200107, true, 0);
        for (relation, arg) in [
            (">=", "200105"),
            (">", "200105"),
            ("<", "200108"),
            ("<=", "200107"),
            ("==", "200107"),
            ("!=", "200106"),
            (">=", "200103-rel-512"),
            ("<", "200107-rel-1"),
        ] {
            assert!(
                compare_release_version(&actual, relation, arg).unwrap(),
                "{relation} {arg}"
            );
        }
        assert!(!compare_release_version(&actual, ">=", "200109").unwrap());
        assert!(!compare_release_version(&actual, "<", "200105").unwrap());
    }

    #[test]
    fn release_patch_orders_after_tag_date() {
        let base = release(200103, true, 256);
        assert!(compare_release_version(&base, ">=", "200103-rel-256").unwrap());
        assert!(compare_release_version(&base, "<", "200103-rel-257").unwrap());
        let newer = release(200103, true, 1024);
        assert!(compare_release_version(&newer, ">=", "200103-rel-512").unwrap());
    }

    #[test]
    fn dev_sorts_after_rel_of_the_same_tag_date() {
        let rel = release(200105, true, 0);
        let dev = release(200105, false, 0);
        assert!(compare_release_version(&rel, "<", "200105-dev").unwrap());
        assert!(compare_release_version(&dev, ">", "200105-rel").unwrap());
        assert!(compare_release_version(&dev, ">=", "200105").unwrap());
        assert!(!compare_release_version(&rel, ">", "200105-dev").unwrap());
    }

    #[test]
    fn legacy_semver_versions_compare_numerically() {
        let actual = ReleaseVersion {
            major_version: 0,
            minor_version: 1,
            patch_version: 2,
            build_pipeline_id: 100,
            build_time_in_seconds: 5,
            commit_hash_short: 1,
        };
        for (relation, arg) in [
            ("==", "0.1.2"),
            ("<=", "0.1.2-100"),
            (">=", "0.1.2"),
            (">", "0.1.2-99"),
            ("<", "0.1.3"),
            ("!=", "0.1.3"),
        ] {
            assert!(
                compare_release_version(&actual, relation, arg).unwrap(),
                "{relation} {arg}"
            );
        }
        assert!(!compare_release_version(&actual, ">", "0.1.2-100").unwrap());
        // A date-based expected version never matches a legacy actual version.
        assert!(!compare_release_version(&actual, ">=", "200101").unwrap());
    }

    #[test]
    fn unsupported_version_arguments_are_errors() {
        let actual = release(200107, true, 0);
        for arg in ["", "v1.2.3", "rel-200107", "1.2", "1.2.3.4"] {
            assert!(
                compare_release_version(&actual, ">=", arg).is_err(),
                "{arg}"
            );
        }
        assert!(compare_release_version(&actual, "~=", "200105").is_err());
    }

    #[test]
    fn newest_serving_meta_node_is_selected() {
        let mut info = RoutingInfo::default();
        info.nodes.insert(
            "1".into(),
            node_with_id(1, NodeStatus::HeartbeatFailed, release(200109, true, 0)),
        );
        info.nodes.insert(
            "2".into(),
            node_with_id(2, NodeStatus::HeartbeatConnected, release(200107, true, 0)),
        );
        info.nodes.insert(
            "3".into(),
            NodeInfo {
                node_type: NodeType::Storage,
                ..node_with_id(3, NodeStatus::HeartbeatConnected, release(200110, true, 0))
            },
        );
        // The serving META node wins even though a failed META node has a newer
        // build.
        let selected = render_meta_node(&info).unwrap();
        assert_eq!(selected.app.node_id, 2);

        // Among serving META nodes the newest release version is picked.
        info.nodes.insert(
            "4".into(),
            node_with_id(4, NodeStatus::HeartbeatConnected, release(200110, true, 0)),
        );
        assert_eq!(render_meta_node(&info).unwrap().app.node_id, 4);

        // With no serving META node left, any META node is used as a fallback.
        info.nodes.retain(|_, node| {
            node.node_type != NodeType::Meta || node.status != NodeStatus::HeartbeatConnected
        });
        assert_eq!(render_meta_node(&info).unwrap().app.node_id, 1);

        info.nodes
            .retain(|_, node| node.node_type != NodeType::Meta);
        assert!(render_meta_node(&info).is_none());
    }
}
