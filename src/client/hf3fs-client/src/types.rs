use serde::{Deserialize, Serialize};
use std::collections::HashMap;

// ---------------------------------------------------------------------------
// Strong-typed IDs (transparent newtypes)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize, Default)]
#[serde(transparent)]
pub struct NodeId(pub u32);

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize, Default)]
#[serde(transparent)]
pub struct TargetId(pub u64);

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize, Default)]
#[serde(transparent)]
pub struct ChainId(pub u32);

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize, Default)]
#[serde(transparent)]
pub struct ChainTableId(pub u32);

// ---------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
#[derive(Default)]
pub enum NodeType {
    Mgmtd,
    Meta,
    Storage,
    #[default]
    Client,
    Fuse,
    EcWorker,
    GcWorker,
    #[serde(rename = "KVCACHE")]
    KvCache,
    #[serde(rename = "VECACHE")]
    VeCache,
    MetaCacheDirectory,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
#[derive(Default)]
pub enum NodeStatus {
    PrimaryMgmtd,
    HeartbeatConnected,
    #[default]
    HeartbeatConnecting,
    HeartbeatFailed,
    Disabled,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
#[derive(Default)]
pub enum PublicTargetState {
    #[default]
    Invalid,
    Serving,
    Lastsrv,
    Syncing,
    Waiting,
    Offline,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
#[derive(Default)]
pub enum LocalTargetState {
    #[default]
    Invalid,
    Uptodate,
    Online,
    Offline,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
#[derive(Default)]
pub enum ConfigStatus {
    Normal,
    Dirty,
    Failed,
    #[default]
    Unknown,
    Stale,
}

// ---------------------------------------------------------------------------
// Data structs
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct TagPair {
    pub key: String,
    pub value: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ReleaseVersion {
    pub major_version: u8,
    pub minor_version: u8,
    pub patch_version: u8,
    pub commit_hash_short: u32,
    pub build_time_in_seconds: u64,
    pub build_pipeline_id: u32,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ServiceGroupInfo {
    pub services: Vec<String>,
    pub endpoints: Vec<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct AppInfo {
    pub node_id: u32,
    pub hostname: String,
    pub pid: u32,
    pub service_groups: Vec<ServiceGroupInfo>,
    pub release_version: ReleaseVersion,
    pub podname: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct NodeInfo {
    pub app: AppInfo,
    #[serde(rename = "type")]
    pub node_type: NodeType,
    pub status: NodeStatus,
    pub last_heartbeat_ts: String,
    pub tags: Vec<TagPair>,
    pub config_version: u64,
    pub config_status: ConfigStatus,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ChainTargetInfo {
    pub target_id: u64,
    pub public_state: PublicTargetState,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ChainInfo {
    pub chain_id: u32,
    pub chain_version: u32,
    pub targets: Vec<ChainTargetInfo>,
    pub preferred_target_order: Vec<u64>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct TargetInfo {
    pub target_id: u64,
    pub public_state: PublicTargetState,
    pub local_state: LocalTargetState,
    pub chain_id: u32,
    pub node_id: Option<u32>,
    pub disk_index: Option<u32>,
    pub used_size: u64,
    pub disabled: bool,
    pub disabled_timestamp: String,
    pub disabled_persist_timestamp: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ChainTable {
    pub chain_table_id: u32,
    pub chain_table_version: u32,
    pub chains: Vec<u32>,
    pub desc: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
#[derive(Default)]
pub enum EncodingType {
    #[default]
    JerasureRsCauchy,
    JerasureRsVand,
    IsaLRsCauchy,
    IsaLRsVand,
    LiberasureecodeRsVand,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct EncodingArgs {
    pub encoding_type: EncodingType,
    pub data_fragments: u32,
    pub parity_fragments: u32,
    pub word_size: u32,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct CrEcMappingInfo {
    pub cr_ec_mapping_id: u32,
    pub cr_chain_table_id: u32,
    pub cr_chain_table_version: u32,
    pub ec_chain_table_id: u32,
    pub ec_chain_table_version: u32,
    pub cr_group_size: u32,
    pub encoding_args: EncodingArgs,
}

/// Full routing information snapshot from mgmtd.
///
/// Note: C++ serializes `robin_hood::unordered_map<uint32_t, T>` with string
/// keys (e.g. `"10001"`), so all maps use `HashMap<String, T>`.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct RoutingInfo {
    pub routing_info_version: u64,
    pub bootstrapping: bool,
    pub nodes: HashMap<String, NodeInfo>,
    pub chain_tables: HashMap<String, HashMap<String, ChainTable>>,
    pub chains: HashMap<String, ChainInfo>,
    pub targets: HashMap<String, TargetInfo>,
    pub cr_ec_mappings: HashMap<String, CrEcMappingInfo>,
}

// ---------------------------------------------------------------------------
// RPC Request / Response types
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetRoutingInfoReq {
    pub cluster_id: String,
    pub routing_info_version: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetRoutingInfoRsp {
    pub info: Option<RoutingInfo>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetConfigReq {
    pub cluster_id: String,
    pub node_type: NodeType,
    pub config_version: u64,
    pub exact_version: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ConfigInfo {
    pub config_version: u64,
    pub content: String,
    pub desc: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetConfigRsp {
    pub info: Option<ConfigInfo>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ListClientSessionsReq {
    pub cluster_id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ClientSession {
    pub client_id: String,
    pub service_groups: Vec<ServiceGroupInfo>,
    pub session_id: String,
    pub create_time: String,
    pub expire_time: String,
    pub config_version: u64,
    pub start: String,
    pub last_extend: String,
    pub universal_id: String,
    pub description: String,
    pub release_version: ReleaseVersion,
    pub config_status: ConfigStatus,
    #[serde(rename = "type")]
    pub node_type: NodeType,
    pub client_start: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ListClientSessionsRsp {
    pub sessions: Vec<ClientSession>,
    pub bootstrapping: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct SetConfigReq {
    pub cluster_id: String,
    pub node_type: NodeType,
    pub content: String,
    pub desc: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct SetConfigRsp {
    pub config_version: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct EnableTargetReq {
    pub cluster_id: String,
    pub target_id: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct EnableTargetRsp {}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct DisableTargetReq {
    pub cluster_id: String,
    pub target_id: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct DisableTargetRsp {}

// ---------------------------------------------------------------------------
// Storage service types
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
pub enum DiskMediaType {
    HDD,
    SSD,
    #[default]
    #[serde(other, rename = "UNKNOWN")]
    Unknown,
}

/// Storage::spaceInfo response
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct SpaceInfo {
    pub path: String,
    pub capacity: u64,
    pub free: u64,
    pub available: u64,
    pub target_ids: Vec<u64>,
    pub manufacturer: String,
    pub firmware: String,
    pub media_type: DiskMediaType,
    /// Zero-based index of the last matching rule in `disk_rules`, if any.
    pub qos_rule_index: Option<u32>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct SpaceInfoReq {
    pub force: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct SpaceInfoRsp {
    pub space_infos: Vec<SpaceInfo>,
}

/// Storage::queryTargets response
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct StorageTarget {
    pub target_id: u64,
    pub path: String,
    pub disk_error: bool,
    pub low_space: bool,
    pub reject_create_chunk: bool,
    pub is_head: bool,
    pub is_tail: bool,
    pub v_chain_id: u64,
    pub local_state: LocalTargetState,
    pub public_state: PublicTargetState,
    pub successor: String,
    pub disk_index: u32,
    pub chain_id: u32,
    pub offline_upon_user_request: bool,
    pub use_chunk_engine: bool,
    pub offline_caused_by_stop: bool,
    pub chain_addresses: Vec<String>,
    pub prefix_id: u32,
    pub last_verify_timestamp: String,
    pub disabled: bool,
    pub disabled_timestamp: String,
    pub disabled_persist_timestamp: String,
    pub move_to_chain_id: Option<u32>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct QueryTargetsReq {}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct QueryTargetsRsp {
    pub targets: Vec<StorageTarget>,
}

// ---------------------------------------------------------------------------
// GC Worker types
// ---------------------------------------------------------------------------

// GcDiskStatus types (getDiskStatus RPC, service method #3)

/// TDigest-based distribution with min, percentiles, and max.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct Distribution {
    pub min: f32,
    pub p25: f32,
    pub p50: f32,
    pub p75: f32,
    pub p90: f32,
    pub p99: f32,
    pub max: f32,
}

/// A single hotspot root entry: the root key, blob count, total size, and user tag.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct HotspotEntry {
    pub root: String,
    pub blob_count: u64,
    pub total_size: u64,
    pub user: String,
    /// Blob age distribution (seconds).
    pub age_distribution: Distribution,
    /// Blob access count distribution.
    pub access_count_distribution: Distribution,
    /// Fraction in [0, 1] of this hotspot's blobs with a zero merged access count.
    pub zero_access_count_ratio: f32,
}

/// Per-table blob count and size within a chain.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GcTableStats {
    pub table: String,
    pub blob_count: u64,
    pub total_size: u64,
    /// Oldest access timestamp among retained blobs in this table.
    pub oldest_access_time: String,
    /// Newest access timestamp among retained blobs in this table.
    pub newest_access_time: String,
    /// Blob count grouped by blob size (bytes).  Key = blob size as string, value = count.
    pub blob_count_by_size: HashMap<String, u64>,
    /// Top-K hotspot root keys for this table, ranked by total size.
    pub hotspots: Vec<HotspotEntry>,
    /// Distribution (seconds) of each blob's (accessTime - createTime): how long
    /// a blob had already existed when it was last reused ("reuse age").
    pub reuse_age_distribution: Distribution,
    /// Reuse age distribution (seconds) for accessed STATE blobs, using only the
    /// primary access timestamp merged across replicas. Ages are clamped to zero;
    /// blobs without a create time contribute zero, and an empty distribution is zero.
    pub state_reuse_age_distribution: Distribution,
    /// Distribution of the merged access count over every scanned blob of the
    /// table, including blobs never accessed on any replica (count 0).
    pub access_count_distribution: Distribution,
    /// Fraction in [0, 1] of the table's scanned blobs with a zero merged access
    /// count. Exact count ratio, complementary to the distribution percentiles.
    pub zero_access_count_ratio: f32,
    /// Number of scanned blobs behind `access_count_distribution` and
    /// `zero_access_count_ratio` (the ratio's denominator). Not reduced by
    /// eviction, unlike `blob_count`, so ratios can be merged across chains as
    /// a sample-count weighted mean.
    pub access_count_samples: u64,
}

/// Per-chain GC summary within a disk.
/// For local-head chains, all status fields are populated;
/// for non-head chains, only chain_id and is_local_head are meaningful.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GcChainSummary {
    pub chain_id: u32,
    pub is_local_head: bool,
    /// Current processing state: 0=IDLE, 1=LISTING, 2=MERGING, 3=EVICTING.
    pub state: String,
    pub scan_start_time: String,
    pub total_blobs: u64,
    pub total_size: u64,
    /// Per-table breakdown of blob count and size.
    pub table_stats: Vec<GcTableStats>,
    pub capacity_limit: u64,
    /// Phase 1 (list) duration in milliseconds.
    pub last_list_duration_ms: i64,
    /// Phase 2 (merge) duration in milliseconds.
    pub last_merge_duration_ms: i64,
    pub last_gc_start_time: String,
    /// Phase 3 (evict) duration in milliseconds.
    pub last_gc_duration_ms: i64,
    pub evicted_blobs: u64,
    pub evicted_size: u64,
    pub skipped_blobs: u64,
    pub last_gc_time: String,
    pub last_error: String,
    pub last_error_time: String,
    /// Whether boost mode engaged in the last round because the bytes marked for
    /// eviction exceeded gc_evict_size_limit_per_chain.
    pub delete_boost_active: bool,
    /// Effective delete batch size reached by boost mode; 0 when not boosted.
    pub delete_boost_batch_size: u32,
    /// Number of concurrent conditional-remove batches used by boost mode;
    /// 0 when not boosted.
    pub delete_boost_concurrency: u32,
    /// Per-round eviction budget used by boost mode after applying
    /// evict_size_limit_multiplier; 0 when not boosted.
    pub delete_boost_evict_size_limit: u64,
    /// Backlog-ratio cap applied to the base delete batch size by boost mode
    /// (gc_delete_boost.max_batch_ratio); 0 when not boosted.
    pub delete_boost_max_batch_ratio: f64,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GcDiskStatus {
    pub node_id: u32,
    pub disk_index: u32,
    pub disk_path: String,
    pub disk_capacity: u64,
    pub disk_free: u64,
    pub total_chains: u32,
    pub local_head_chains: u32,
    /// Sum of usedSize for all EC targets on this disk.
    pub ec_target_used_size: u64,
    pub chains: Vec<GcChainSummary>,
    pub last_update_time: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetDiskStatusReq {
    pub node_ids: Vec<u32>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetDiskStatusRsp {
    pub disks: Vec<GcDiskStatus>,
}

// ---------------------------------------------------------------------------
// ChunkEngine observability types (StorageSerde method #21)
// ---------------------------------------------------------------------------

/// Per-chunk-size usage statistics within a single disk.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ChunkEngineUsageBySize {
    pub chunk_size: u64,
    pub position_count: u64,
    pub allocated_size: u64,
    pub reserved_size: u64,
    pub full_groups: u64,
    pub active_groups: u64,
    pub empty_groups: u64,
}

/// Per-disk chunk engine usage snapshot.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ChunkEngineUsagePerDisk {
    pub disk_index: u32,
    pub disk_path: String,
    pub usage_by_size: Vec<ChunkEngineUsageBySize>,
    /// At least one local target on this disk carries the disk-error offline flag.
    pub disk_error: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ChunkEngineUsageRsp {
    pub disks: Vec<ChunkEngineUsagePerDisk>,
}

// ---------------------------------------------------------------------------
// Mgmtd additional types
// ---------------------------------------------------------------------------

/// Config versions
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ConfigVersion {
    pub config_version: u64,
    pub desc: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetConfigVersionsReq {
    pub cluster_id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct GetConfigVersionsRsp {
    /// Maps node type string (e.g. "STORAGE") to latest config version number.
    /// The C++ side serialises ConfigVersion (a StrongTypedef<uint32_t>) as a
    /// plain integer, so we deserialise as u64 here.
    pub versions: HashMap<String, u64>,
}

/// Orphan targets
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ListOrphanTargetsReq {
    pub cluster_id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ListOrphanTargetsRsp {
    pub targets: Vec<TargetInfo>,
}

// ---------------------------------------------------------------------------
// QueryChunk types (StorageSerde method #12)
// ---------------------------------------------------------------------------

/// Request to query chunk metadata from a single storage target.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct QueryChunkReq {
    pub chain_id: u32,
    /// Chunk ID as the readable dash-separated hex string, e.g.
    /// "00000000-00000000-03E80000-00000000"
    pub chunk_id: String,
}

/// Per-chunk metadata returned by a single storage target.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct ChunkMeta {
    pub commit_ver: u64,
    pub update_ver: u64,
    pub chain_ver: u64,
    pub size: u64,
    pub chunk_state: serde_json::Value, // raw from server (enum u8)
    pub recycle_state: serde_json::Value,
    pub checksum_type: serde_json::Value,
    pub checksum_value: u32,
    pub last_node_id: u32,
    pub inner_offset: u64,
    pub timestamp: serde_json::Value,
    pub access_count: u32,
    pub access_timestamp: serde_json::Value,
    pub fragment_checksums: Vec<u32>,
}

/// Response from a single storage target for queryChunk.
/// `target` is kept as raw JSON so every field from the server is preserved.
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct QueryChunkRsp {
    pub target: serde_json::Value,
    /// None if the target doesn't have the chunk or returned an error.
    pub meta: Option<serde_json::Value>,
}

// ---------------------------------------------------------------------------
// BatchStat types (MetaSerde method #20) — look up inode by ID
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct UserInfo {
    pub uid: u32,
    pub gid: u32,
    pub gids: Vec<u32>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct BatchStatReq {
    pub user: UserInfo,
    #[serde(rename = "inodeIds")]
    pub inode_ids: Vec<u64>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct InodeLayout {
    pub table_id: u32,
    pub table_version: u32,
    pub chunk_size: u64,
    pub stripe_size: u32,
    /// Q: initial chunks per chain (1..254), not bytes; (0,0) is legacy mapping.
    /// Directory templates reserve (255,255) for force-disable; files store resolved values.
    pub stripe_quota_chunks: u8,
    /// G: cumulative width multiplier (2..254). Exactly one 255 is invalid.
    pub stripe_growth_factor: u8,
}

/// Simplified inode representation (file-relevant fields only).
#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct InodeInfo {
    pub id: u64,
    pub parent: u64,
    pub layout: InodeLayout,
    pub length: serde_json::Value, // VersionedLength or u64
    pub mtime: serde_json::Value,
    pub ctime: serde_json::Value,
    pub nlink: u32,
    pub uid: u32,
    pub gid: u32,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(default, rename_all = "camelCase")]
pub struct BatchStatRsp {
    pub inodes: Vec<Option<serde_json::Value>>,
}

// ---------------------------------------------------------------------------
// RPC Result envelope
// ---------------------------------------------------------------------------

/// Error detail returned by the server inside `{"error": {...}}`.
#[derive(Debug, Clone, Deserialize)]
pub struct RpcError {
    pub code: u16,
    #[serde(default)]
    pub msg: String,
    /// Human-readable status code name (e.g. "RPC::InvalidMessageType").
    /// Informational only; not used for dispatch.
    #[serde(default, rename = "type")]
    pub error_type: String,
}

/// Generic RPC response envelope that directly mirrors the C++ `Result<T>`
/// serialization format.
///
/// - On success the server returns `{"value": {...}}`.
/// - On error it returns `{"error": {"code": N, "msg": "...", "type": "..."}}`.
#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum RpcResult<T> {
    Value(T),
    Error(RpcError),
}

#[cfg(test)]
mod tests {
    use super::*;

    #[derive(Debug, Clone, Deserialize, PartialEq)]
    struct TestRsp {
        val: String,
    }

    #[test]
    fn kvcache_session_types_round_trip() {
        for (name, node_type) in [
            ("KVCACHE", NodeType::KvCache),
            ("VECACHE", NodeType::VeCache),
        ] {
            let session: ClientSession = serde_json::from_value(serde_json::json!({
                "type": name,
                "configVersion": 42
            }))
            .unwrap();
            assert_eq!(session.node_type, node_type);
            assert_eq!(session.config_version, 42);
            assert_eq!(serde_json::to_value(session).unwrap()["type"], name);
        }
    }

    #[test]
    fn space_info_preserves_disk_media_and_qos_rule_and_accepts_legacy_responses() {
        let rsp: SpaceInfoRsp = serde_json::from_value(serde_json::json!({
            "spaceInfos": [
                {"path": "/hdd", "mediaType": "HDD", "qosRuleIndex": 0},
                {"path": "/ssd", "mediaType": "SSD", "qosRuleIndex": null},
                {"path": "/legacy"},
                {"path": "/new-media", "mediaType": "FUTURE_MEDIA", "qosRuleIndex": 2}
            ]
        }))
        .unwrap();

        assert_eq!(
            rsp.space_infos
                .iter()
                .map(|disk| disk.media_type)
                .collect::<Vec<_>>(),
            [
                DiskMediaType::HDD,
                DiskMediaType::SSD,
                DiskMediaType::Unknown,
                DiskMediaType::Unknown,
            ]
        );
        assert_eq!(
            rsp.space_infos
                .iter()
                .map(|disk| disk.qos_rule_index)
                .collect::<Vec<_>>(),
            [Some(0), None, None, Some(2)]
        );
        let serialized = serde_json::to_value(rsp).unwrap();
        assert_eq!(serialized["spaceInfos"][0]["mediaType"], "HDD");
        assert_eq!(serialized["spaceInfos"][1]["mediaType"], "SSD");
        assert_eq!(serialized["spaceInfos"][2]["mediaType"], "UNKNOWN");
        assert_eq!(serialized["spaceInfos"][0]["qosRuleIndex"], 0);
    }

    #[test]
    fn chunk_engine_usage_without_disk_error_defaults_to_false() {
        let disk: ChunkEngineUsagePerDisk = serde_json::from_value(serde_json::json!({
            "diskIndex": 3,
            "diskPath": "/storage/3",
            "usageBySize": [{"chunkSize": 4096, "allocatedSize": 8192}]
        }))
        .unwrap();

        assert!(!disk.disk_error);
        assert_eq!(disk.disk_index, 3);
        assert_eq!(disk.disk_path, "/storage/3");
        assert_eq!(disk.usage_by_size[0].allocated_size, 8192);
    }

    #[test]
    fn chunk_engine_usage_preserves_disk_errors() {
        let result: RpcResult<ChunkEngineUsageRsp> = serde_json::from_value(serde_json::json!({
            "value": {"disks": [
                {"diskIndex": 0, "diskPath": "/storage/0", "diskError": true},
                {"diskIndex": 1, "diskPath": "/storage/1", "diskError": false}
            ]}
        }))
        .unwrap();
        let RpcResult::Value(rsp) = result else {
            panic!("expected Value");
        };

        assert!(rsp.disks[0].disk_error);
        assert!(!rsp.disks[1].disk_error);
        let serialized = serde_json::to_value(rsp).unwrap();
        assert_eq!(serialized["disks"][0]["diskError"], true);
        assert_eq!(serialized["disks"][1]["diskError"], false);
    }

    #[test]
    fn gc_table_stats_without_state_reuse_age_defaults_to_zero() {
        let stats: GcTableStats = serde_json::from_value(serde_json::json!({
            "table": "legacy",
            "reuseAgeDistribution": {"max": 120.0}
        }))
        .unwrap();

        assert_eq!(stats.reuse_age_distribution.max, 120.0);
        assert_eq!(
            serde_json::to_value(stats.state_reuse_age_distribution).unwrap(),
            serde_json::json!({
                "min": 0.0, "p25": 0.0, "p50": 0.0, "p75": 0.0,
                "p90": 0.0, "p99": 0.0, "max": 0.0
            })
        );
    }

    #[test]
    fn disk_status_preserves_state_reuse_age_distribution() {
        let distribution = serde_json::json!({
            "min": 1.0, "p25": 2.0, "p50": 3.0, "p75": 4.0,
            "p90": 5.0, "p99": 6.0, "max": 7.0
        });
        let result: RpcResult<GetDiskStatusRsp> = serde_json::from_value(serde_json::json!({
            "value": {"disks": [{"chains": [{"tableStats": [{
                "table": "state-table",
                "reuseAgeDistribution": {"max": 120.0},
                "stateReuseAgeDistribution": distribution
            }]}]}]}
        }))
        .unwrap();
        let RpcResult::Value(rsp) = result else {
            panic!("expected Value");
        };

        let stats = &rsp.disks[0].chains[0].table_stats[0];
        assert_eq!(stats.reuse_age_distribution.max, 120.0);
        assert_eq!(stats.state_reuse_age_distribution.max, 7.0);
        let serialized = serde_json::to_value(rsp).unwrap();
        assert_eq!(
            serialized["disks"][0]["chains"][0]["tableStats"][0]["stateReuseAgeDistribution"],
            distribution
        );
    }

    #[test]
    fn gc_table_stats_without_access_count_stats_defaults_to_zero() {
        let stats: GcTableStats = serde_json::from_value(serde_json::json!({
            "table": "legacy",
            "reuseAgeDistribution": {"max": 120.0}
        }))
        .unwrap();

        assert_eq!(stats.access_count_distribution.max, 0.0);
        assert_eq!(stats.zero_access_count_ratio, 0.0);
        assert_eq!(stats.access_count_samples, 0);
    }

    #[test]
    fn disk_status_preserves_access_count_stats() {
        let distribution = serde_json::json!({
            "min": 0.0, "p25": 0.0, "p50": 1.0, "p75": 2.0,
            "p90": 3.0, "p99": 4.0, "max": 5.0
        });
        let result: RpcResult<GetDiskStatusRsp> = serde_json::from_value(serde_json::json!({
            "value": {"disks": [{"chains": [{"tableStats": [{
                "table": "table",
                "accessCountDistribution": distribution,
                "zeroAccessCountRatio": 0.25,
                "accessCountSamples": 7,
                "hotspots": [{
                    "root": "root",
                    "zeroAccessCountRatio": 0.5
                }]
            }]}]}]}
        }))
        .unwrap();
        let RpcResult::Value(rsp) = result else {
            panic!("expected Value");
        };

        let stats = &rsp.disks[0].chains[0].table_stats[0];
        assert_eq!(stats.access_count_distribution.max, 5.0);
        assert_eq!(stats.zero_access_count_ratio, 0.25);
        assert_eq!(stats.access_count_samples, 7);
        assert_eq!(stats.hotspots[0].zero_access_count_ratio, 0.5);
        let serialized = serde_json::to_value(rsp).unwrap();
        let table = &serialized["disks"][0]["chains"][0]["tableStats"][0];
        assert_eq!(table["accessCountDistribution"], distribution);
        assert_eq!(table["zeroAccessCountRatio"], serde_json::json!(0.25));
        assert_eq!(table["accessCountSamples"], serde_json::json!(7));
        assert_eq!(
            table["hotspots"][0]["zeroAccessCountRatio"],
            serde_json::json!(0.5)
        );
    }

    #[test]
    fn rpc_result_value() {
        let json = r#"{"value":{"val":"hello"}}"#;
        let result: RpcResult<TestRsp> = serde_json::from_str(json).unwrap();
        match result {
            RpcResult::Value(rsp) => assert_eq!(rsp.val, "hello"),
            RpcResult::Error(_) => panic!("expected Value"),
        }
    }

    #[test]
    fn rpc_result_error() {
        let json = r#"{"error":{"code":2000,"msg":"failed","type":"RPC::InvalidMessageType"}}"#;
        let result: RpcResult<TestRsp> = serde_json::from_str(json).unwrap();
        match result {
            RpcResult::Value(_) => panic!("expected Error"),
            RpcResult::Error(err) => {
                assert_eq!(err.code, 2000);
                assert_eq!(err.msg, "failed");
                assert_eq!(err.error_type, "RPC::InvalidMessageType");
            }
        }
    }

    #[test]
    fn rpc_result_error_no_type() {
        // The "type" field is optional (serde(default)).
        let json = r#"{"error":{"code":1,"msg":"oops"}}"#;
        let result: RpcResult<TestRsp> = serde_json::from_str(json).unwrap();
        match result {
            RpcResult::Value(_) => panic!("expected Error"),
            RpcResult::Error(err) => {
                assert_eq!(err.code, 1);
                assert_eq!(err.msg, "oops");
                assert_eq!(err.error_type, "");
            }
        }
    }

    #[test]
    fn rpc_result_error_empty_msg() {
        let json = r#"{"error":{"code":42}}"#;
        let result: RpcResult<TestRsp> = serde_json::from_str(json).unwrap();
        match result {
            RpcResult::Value(_) => panic!("expected Error"),
            RpcResult::Error(err) => {
                assert_eq!(err.code, 42);
                assert_eq!(err.msg, "");
                assert_eq!(err.error_type, "");
            }
        }
    }
}
