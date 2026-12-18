use std::collections::{HashMap, HashSet, VecDeque};

use crate::state::DiskErrorSummary;

const MAX_EVENTS: usize = 256;

#[derive(Clone, Debug, serde::Serialize)]
pub struct DiskAlertEvent {
    pub id: u64,
    pub cluster: String,
    pub previous_count: usize,
    pub count: usize,
    pub detected_at: String,
    pub current_nodes: usize,
    pub stale_nodes: usize,
    pub unavailable_nodes: usize,
}

#[derive(Debug, serde::Serialize)]
pub struct DiskAlertsResponse {
    pub instance: String,
    pub cursor: u64,
    pub reset: bool,
    pub events: Vec<DiskAlertEvent>,
}

/// An in-memory journal shared by all pages, with independent per-cluster baselines.
pub struct DiskAlertJournal {
    instance: String,
    cursor: u64,
    expired_through: u64,
    prod_clusters: HashSet<String>,
    baselines: HashMap<String, usize>,
    events: VecDeque<DiskAlertEvent>,
}

impl DiskAlertJournal {
    pub fn new() -> Self {
        let timestamp = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        Self {
            instance: format!("{timestamp:x}-{:x}", std::process::id()),
            cursor: 0,
            expired_through: 0,
            prod_clusters: HashSet::new(),
            baselines: HashMap::new(),
            events: VecDeque::new(),
        }
    }

    /// Also removes history when a cluster is deleted or changed to a test cluster.
    pub fn retain_prod_clusters(&mut self, clusters: &HashSet<String>) {
        self.baselines.retain(|name, _| clusters.contains(name));
        self.events
            .retain(|event| clusters.contains(&event.cluster));
        self.prod_clusters.clone_from(clusters);
    }

    pub fn forget_cluster(&mut self, name: &str) {
        self.prod_clusters.remove(name);
        self.baselines.remove(name);
        self.events.retain(|event| event.cluster != name);
    }

    pub fn observe(&mut self, cluster: &str, summary: &DiskErrorSummary, detected_at: &str) {
        // Missing data or an entirely stale sample cannot establish a zero baseline.
        if !self.prod_clusters.contains(cluster) || summary.current_nodes == 0 {
            return;
        }
        let Some(previous_count) = self.baselines.get_mut(cluster) else {
            self.baselines
                .insert(cluster.to_string(), summary.failed_disks);
            return;
        };

        if summary.failed_disks > *previous_count {
            self.cursor += 1;
            self.events.push_back(DiskAlertEvent {
                id: self.cursor,
                cluster: cluster.to_string(),
                previous_count: *previous_count,
                count: summary.failed_disks,
                detected_at: detected_at.to_string(),
                current_nodes: summary.current_nodes,
                stale_nodes: summary.stale_nodes,
                unavailable_nodes: summary.unavailable_nodes,
            });
            *previous_count = summary.failed_disks;
            if self.events.len() > MAX_EVENTS {
                self.expired_through = self.events.pop_front().unwrap().id;
            }
        } else if summary.stale_nodes == 0 && summary.unavailable_nodes == 0 {
            // Only a complete fresh sample can confirm recovery. Otherwise missing
            // reports could lower the baseline and turn their return into an alert.
            *previous_count = summary.failed_disks;
        }
    }

    pub fn poll(&self, instance: Option<&str>, after: Option<u64>) -> DiskAlertsResponse {
        let reset = instance != Some(self.instance.as_str())
            || after.is_none_or(|after| after > self.cursor || after < self.expired_through);
        let events = if reset {
            Vec::new()
        } else {
            self.events
                .iter()
                .filter(|event| event.id > after.unwrap())
                .cloned()
                .collect()
        };
        DiskAlertsResponse {
            instance: self.instance.clone(),
            cursor: self.cursor,
            reset,
            events,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn journal() -> DiskAlertJournal {
        let mut journal = DiskAlertJournal::new();
        journal.retain_prod_clusters(&HashSet::from(["prod-a".into(), "prod-b".into()]));
        journal
    }

    fn sample(count: usize) -> DiskErrorSummary {
        DiskErrorSummary {
            failed_disks: count,
            reported_disks: count.max(4),
            current_nodes: 2,
            ..Default::default()
        }
    }

    fn events(journal: &DiskAlertJournal, after: u64) -> DiskAlertsResponse {
        journal.poll(Some(&journal.instance), Some(after))
    }

    #[test]
    fn first_samples_are_silent_and_increases_are_ordered_across_prod_clusters() {
        let mut journal = journal();
        journal.observe("prod-a", &sample(2), "baseline");
        journal.observe("prod-b", &sample(0), "baseline");
        journal.observe("test", &sample(0), "baseline");
        journal.observe("test", &sample(5), "ignored");
        journal.observe("prod-a", &sample(2), "unchanged");
        assert!(events(&journal, 0).events.is_empty());

        journal.observe("prod-b", &sample(1), "first rise");
        journal.observe("prod-a", &sample(4), "second rise");
        let response = events(&journal, 0);
        assert!(!response.reset);
        assert_eq!(response.cursor, 2);
        assert_eq!(response.events.len(), 2);
        assert_eq!(response.events[0].cluster, "prod-b");
        assert_eq!(response.events[0].previous_count, 0);
        assert_eq!(response.events[0].count, 1);
        assert_eq!(response.events[0].detected_at, "first rise");
        assert_eq!(response.events[1].id, 2);
        assert_eq!(response.events[1].cluster, "prod-a");
        assert_eq!(response.events[1].previous_count, 2);
        assert_eq!(response.events[1].count, 4);
        assert_eq!(events(&journal, 1).events.len(), 1);
        assert!(events(&journal, 2).events.is_empty());
    }

    #[test]
    fn failed_samples_do_not_establish_a_baseline_or_simulate_recovery() {
        let mut journal = journal();
        journal.observe("prod-a", &DiskErrorSummary::default(), "missing");
        journal.observe(
            "prod-a",
            &DiskErrorSummary {
                unavailable_nodes: 2,
                ..Default::default()
            },
            "unavailable",
        );
        journal.observe(
            "prod-a",
            &DiskErrorSummary {
                failed_disks: 2,
                stale_nodes: 2,
                ..Default::default()
            },
            "stale",
        );
        journal.observe("prod-a", &sample(3), "first valid");
        assert!(events(&journal, 0).events.is_empty());

        let mut partial = sample(1);
        partial.current_nodes = 1;
        partial.unavailable_nodes = 1;
        journal.observe("prod-a", &partial, "partial decrease");
        journal.observe("prod-a", &sample(3), "coverage restored");
        partial.unavailable_nodes = 0;
        partial.stale_nodes = 1;
        journal.observe("prod-a", &partial, "stale decrease");
        journal.observe("prod-a", &sample(3), "coverage restored");
        assert!(events(&journal, 0).events.is_empty());

        partial.failed_disks = 4;
        journal.observe("prod-a", &partial, "partial increase");
        let response = events(&journal, 0);
        assert_eq!(response.events.len(), 1);
        assert_eq!(response.events[0].previous_count, 3);
        assert_eq!(response.events[0].count, 4);
        assert_eq!(response.events[0].current_nodes, 1);
        assert_eq!(response.events[0].stale_nodes, 1);
    }

    #[test]
    fn complete_recovery_allows_another_alert_at_the_same_count() {
        let mut journal = journal();
        journal.observe("prod-a", &sample(0), "baseline");
        journal.observe("prod-a", &sample(2), "rise");
        journal.observe("prod-a", &sample(1), "recovery");
        journal.observe("prod-a", &sample(2), "new rise");
        let response = events(&journal, 0);
        assert_eq!(response.events.len(), 2);
        assert_eq!(response.events[1].previous_count, 1);
        assert_eq!(response.events[1].count, 2);
    }

    #[test]
    fn scope_changes_remove_history_and_reset_baselines() {
        let mut journal = journal();
        journal.observe("prod-a", &sample(0), "baseline");
        journal.observe("prod-a", &sample(1), "rise");
        journal.observe("prod-b", &sample(0), "baseline");
        journal.observe("prod-b", &sample(1), "rise");
        journal.retain_prod_clusters(&HashSet::from(["prod-b".into()]));
        let response = events(&journal, 0);
        assert_eq!(response.cursor, 2);
        assert_eq!(response.events.len(), 1);
        assert_eq!(response.events[0].cluster, "prod-b");
        journal.observe("prod-a", &sample(2), "now test or deleted");
        journal.retain_prod_clusters(&HashSet::from(["prod-a".into(), "renamed".into()]));
        journal.observe("prod-a", &sample(3), "new baseline");
        journal.observe("renamed", &sample(3), "new name baseline");
        assert!(events(&journal, 0).events.is_empty());
        journal.observe("renamed", &sample(4), "rise");
        journal.forget_cluster("renamed");
        assert!(events(&journal, 0).events.is_empty());
    }

    #[test]
    fn initial_restart_future_and_expired_cursors_reset_without_replaying_history() {
        let mut journal = journal();
        journal.observe("prod-a", &sample(0), "baseline");
        for count in 1..=MAX_EVENTS + 1 {
            journal.observe("prod-a", &sample(count), "rise");
        }
        for response in [
            journal.poll(None, None),
            journal.poll(None, Some(1)),
            journal.poll(Some(&journal.instance), None),
            journal.poll(Some("previous process"), Some(1)),
            events(&journal, (MAX_EVENTS + 2) as u64),
            events(&journal, 0),
        ] {
            assert!(response.reset);
            assert_eq!(response.cursor, (MAX_EVENTS + 1) as u64);
            assert!(response.events.is_empty());
        }
        let response = events(&journal, 1);
        assert!(!response.reset);
        assert_eq!(response.events.len(), MAX_EVENTS);
        assert_eq!(response.events[0].id, 2);
        assert_eq!(response.events[MAX_EVENTS - 1].id, (MAX_EVENTS + 1) as u64);
    }
}
