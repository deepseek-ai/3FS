//! Resolve the cluster named by a full mount path.
//!
//! Path inputs on the Query Chunk and File Topology pages (and the matching
//! JSON API endpoints) accept both meta paths (`/namespace/private/f`) and full
//! mount paths (`/example/test-cluster/3fs-virt/namespace/private/f`). The first
//! two components of a full mount path identify the cluster, so a path for
//! another cluster must not be looked up in the selected one: cluster pages
//! redirect to the right cluster; a path that does not name a configured cluster
//! is treated as a meta path.
//!
//! A leading qualifier on the deployment component (for example
//! `/mnt-example/test-cluster/...`) is ignored when matching cluster names, so
//! the same cluster can be reached through differently named mount points.

use std::collections::HashSet;

use crate::state::ClusterInfo;

/// Deployment and mount directory parsed from a path prefix.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MountPath {
    /// First path component, optionally carrying a leading qualifier before a
    /// `-` (`example` in `/example/...` and `/mnt-example/...`).
    pub deployment: String,
    /// Mount sub-directory naming the cluster (`test-cluster`).
    pub cluster_dir: String,
}

/// Split a path into its first two components (`/<deployment>/<cluster-dir>`).
///
/// Returns `None` for relative paths and paths without two non-empty components.
pub fn parse(path: &str) -> Option<MountPath> {
    let rest = path.strip_prefix('/')?;
    let mut parts = rest.split('/');
    let deployment = parts.next()?;
    let cluster_dir = parts.next()?;
    if deployment.is_empty() || cluster_dir.is_empty() {
        return None;
    }
    Some(MountPath {
        deployment: deployment.to_string(),
        cluster_dir: cluster_dir.to_string(),
    })
}

fn normalize(name: &str) -> String {
    name.replace('-', "_")
}

/// Deployment spellings to try: the full component and each suffix after a
/// `-`, in both raw and normalized form. This tolerates a leading qualifier on
/// the first mount component.
fn deployment_variants(deployment: &str) -> Vec<(String, String)> {
    let mut names = vec![deployment.to_string()];
    for (index, _) in deployment.match_indices('-') {
        let suffix = &deployment[index + 1..];
        if !suffix.is_empty() {
            names.push(suffix.to_string());
        }
    }
    let mut variants: Vec<(String, String)> = Vec::new();
    for name in names {
        let normalized = normalize(&name);
        if !variants.iter().any(|(known_normalized, known_raw)| {
            known_normalized == &normalized && known_raw == &name
        }) {
            variants.push((normalized, name));
        }
    }
    variants
}

/// Configured cluster names a mount root may refer to, canonical first.
///
/// A 3FS cluster id commonly joins the deployment and mount directory with `_`
/// and uses underscores instead of hyphens (`/example/test-cluster` ->
/// `example_test_cluster`). A `/prod` mount directory refers to the deployment's
/// main cluster, whose id is the bare deployment (`example`). The remaining
/// spellings keep the lookup working when a deployment names its clusters after
/// the mount directory or keeps hyphens.
pub fn candidate_names(mount: &MountPath) -> Vec<String> {
    let variants = deployment_variants(&mount.deployment);
    let dir = mount.cluster_dir.as_str();
    let dir_us = normalize(dir);

    let mut names = Vec::new();
    if dir == "prod" {
        for (deployment_us, deployment) in &variants {
            names.push(deployment_us.clone());
            names.push(deployment.clone());
        }
    }
    for (deployment_us, deployment) in &variants {
        names.extend([
            format!("{deployment_us}_{dir_us}"),
            format!("{deployment}_{dir_us}"),
            format!("{deployment_us}_{dir}"),
            format!("{deployment}-{dir_us}"),
            format!("{deployment}-{dir}"),
        ]);
    }
    names.extend([dir.to_string(), dir_us]);

    let mut seen = HashSet::new();
    names.retain(|name| seen.insert(name.clone()));
    names
}

fn matches_configured(mount: &MountPath, clusters: &[ClusterInfo]) -> bool {
    candidate_names(mount)
        .iter()
        .any(|name| clusters.iter().any(|cluster| &cluster.name == name))
}

/// Whether `path` starts with a deployment/cluster pair naming a configured
/// cluster.
pub fn is_mount_path(path: &str, clusters: &[ClusterInfo]) -> bool {
    parse(path).is_some_and(|mount| matches_configured(&mount, clusters))
}

/// What a full mount path says about the selected cluster.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PathCluster {
    /// Not a full mount path: the selected cluster is authoritative.
    NotMountPath,
    /// The path belongs to the selected cluster.
    Selected,
    /// The path belongs to another configured cluster.
    Other(String),
}

/// Classify `path` against the selected cluster and the configured clusters.
pub fn classify(path: &str, selected_cluster: &str, clusters: &[ClusterInfo]) -> PathCluster {
    let Some(mount) = parse(path) else {
        return PathCluster::NotMountPath;
    };
    let candidates = candidate_names(&mount);
    for name in &candidates {
        if let Some(cluster) = clusters.iter().find(|cluster| &cluster.name == name) {
            return if cluster.name == selected_cluster {
                PathCluster::Selected
            } else {
                PathCluster::Other(cluster.name.clone())
            };
        }
    }
    PathCluster::NotMountPath
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cluster(name: &str) -> ClusterInfo {
        ClusterInfo {
            name: name.to_string(),
            endpoints: Vec::new(),
            auth_token: String::new(),
            secondary_auth_token: String::new(),
            meta_token: String::new(),
            filter_nodes: Default::default(),
            is_test: false,
            chain_filter_prefix: String::new(),
            target_filter_prefix: String::new(),
        }
    }

    #[test]
    fn parse_requires_two_path_components() {
        assert_eq!(
            parse("/example/test-cluster/3fs-virt/namespace/f"),
            Some(MountPath {
                deployment: "example".to_string(),
                cluster_dir: "test-cluster".to_string(),
            })
        );
        assert_eq!(
            parse("/example/test-cluster"),
            Some(MountPath {
                deployment: "example".to_string(),
                cluster_dir: "test-cluster".to_string(),
            })
        );
        assert_eq!(parse("/private"), None);
        assert_eq!(parse("example/test-cluster/f"), None);
        assert_eq!(parse("/example/"), None);
        assert_eq!(parse("/"), None);
    }

    #[test]
    fn candidates_use_cluster_id_conventions() {
        let mount = parse("/example/test-cluster/3fs-virt/f").unwrap();
        assert_eq!(
            candidate_names(&mount),
            vec![
                "example_test_cluster".to_string(),
                "example_test-cluster".to_string(),
                "example-test_cluster".to_string(),
                "example-test-cluster".to_string(),
                "test-cluster".to_string(),
                "test_cluster".to_string(),
            ]
        );

        let prod = parse("/example/prod/namespace/f").unwrap();
        assert_eq!(
            candidate_names(&prod),
            vec![
                "example".to_string(),
                "example_prod".to_string(),
                "example-prod".to_string(),
                "prod".to_string(),
            ]
        );

        let cross = parse("/other/data-cluster/f").unwrap();
        assert_eq!(
            candidate_names(&cross),
            vec![
                "other_data_cluster".to_string(),
                "other_data-cluster".to_string(),
                "other-data_cluster".to_string(),
                "other-data-cluster".to_string(),
                "data-cluster".to_string(),
                "data_cluster".to_string(),
            ]
        );

        // A leading qualifier on the deployment component is tolerated.
        let qualified = parse("/mnt-example/test-cluster/f").unwrap();
        let names = candidate_names(&qualified);
        assert!(names.contains(&"example_test_cluster".to_string()));
        let qualified_prod = parse("/mnt-example/prod/f").unwrap();
        assert!(candidate_names(&qualified_prod).contains(&"example".to_string()));
    }

    #[test]
    fn classify_distinguishes_selected_other_and_meta_paths() {
        let clusters = vec![
            cluster("example_cpu"),
            cluster("example_test_cluster"),
            cluster("example"),
            cluster("other_data_cluster"),
        ];

        assert_eq!(
            classify("/example/test-cluster/f", "example_test_cluster", &clusters),
            PathCluster::Selected
        );
        assert_eq!(
            classify("/mnt-example/test-cluster/f", "example_cpu", &clusters),
            PathCluster::Other("example_test_cluster".to_string())
        );
        assert_eq!(
            classify("/example/test-cluster/3fs-virt/f", "example_cpu", &clusters),
            PathCluster::Other("example_test_cluster".to_string())
        );
        assert_eq!(
            classify("/example/cpu/f", "example_test_cluster", &clusters),
            PathCluster::Other("example_cpu".to_string())
        );
        assert_eq!(
            classify("/example/prod/f", "example_cpu", &clusters),
            PathCluster::Other("example".to_string())
        );
        assert_eq!(
            classify("/other/data-cluster/f", "example_cpu", &clusters),
            PathCluster::Other("other_data_cluster".to_string())
        );
        assert_eq!(
            classify("/example/hdd001/f", "example_cpu", &clusters),
            PathCluster::NotMountPath
        );
        assert_eq!(
            classify("/namespace/private/f", "example_cpu", &clusters),
            PathCluster::NotMountPath
        );
    }

    #[test]
    fn classify_falls_back_to_directory_and_deployment_names() {
        let clusters = vec![cluster("cpu")];
        assert_eq!(
            classify("/example/cpu/f", "example_test_cluster", &clusters),
            PathCluster::Other("cpu".to_string())
        );

        let clusters = vec![cluster("example")];
        assert_eq!(
            classify("/example/prod/f", "example_cpu", &clusters),
            PathCluster::Other("example".to_string())
        );
    }
}
