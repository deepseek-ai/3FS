//! EC mapping and EC bucket-space API.
//!
//! Endpoints (all mounted under `/api/v1/clusters/{cluster}`):
//!
//! * `GET /ec-mappings` — every CR↔EC mapping of the routing-info snapshot.
//! * `GET /ec-mappings/{mapping_id}` — one mapping, or `404` when absent.
//! * `GET /ec-mappings/{mapping_id}/space` — bucket-space analysis of a mapping.
//!
//! # Data source
//!
//! Everything is served from the cached routing-info snapshot
//! ([`RoutingInfo`]) plus the cached per-node `Storage::spaceInfo` results
//! (`CachedClusterData::space_info`); the handlers never issue RPCs. The
//! `space` computation is a copy of the pure part of the HTML page
//! ([`crate::views::ec_space`]) — that view is deliberately not modified.
//!
//! # Required differences from the HTML page
//!
//! * `buckets[].cr_chain_start` / `cr_chain_end` are **1-based, both inclusive**
//!   (`start = bucket_index * bucket_size + 1`, `end = (bucket_index + 1) *
//!   bucket_size`), like `BalancedChainAllocator`; the page renders the same
//!   range as a string.
//! * EC chain ids are **clamped** to the EC chain-table length
//!   (`ec_end = min(ec_start + k + m, ec_len)`), exactly as the page does and
//!   as the contract requires. Note that C++ `BalancedChainAllocator` wraps
//!   modulo the EC table length instead, so with a short EC table the tail
//!   buckets list fewer EC chains than C++ would actually place.
//! * Percentages are raw `f64` values in `0..=100`; bucket statistics are not
//!   rounded to four decimals (the page formats them for display).
//! * The page suppresses the "heaviest/lightest disk" cells when the bucket
//!   spread is at most 0.5 percentage points; the API always returns the actual
//!   extremes (all disks within 0.1 pp of the extreme are listed, matching the
//!   page's tie rule).
//! * `focus_bucket` is returned together with `buckets` and `disks`
//!   (the page's `view` selector is ignored); an out-of-range `focus_bucket`
//!   yields `focus_bucket: null` (the page simply omits the section).
//! * Disk labels are `"{node_id}/{path without leading '/'}"`; the original
//!   `path` (usually with a leading `/`) is exposed separately.
//! * `used = capacity - free` (never `available`), saturating at zero.
//! * `buckets[].cr_chain_ids` always lists the bucket's CR chains (they define
//!   the bucket range) while `ec_chain_ids` only lists the EC chains that
//!   actually contribute under the effective mode (empty in `cr_only` mode).
//! * `bucket_count = crChainCount / bucket_size` exactly; a `bucket_size` that
//!   does not divide the CR chain count is a `400` listing the CR chain count
//!   and all valid divisors.
//! * A missing mapping or a missing CR chain table is a `404`; a missing/empty
//!   EC chain table is not an error (it contributes no EC chains).
//! * The mapping id is parsed as a number, so `/ec-mappings/7` and
//!   `/ec-mappings/007` address the same mapping (`400` when not numeric).
//!   The HTML detail page looks the raw path string up instead.
//!
//! # Deviations from the page's parameter handling (documented choices)
//!
//! * `exclude_non_serving` defaults to `true`; any present value that is not a
//!   truthy boolean (`1`/`true`/`yes`/`on`) disables it, matching the page's
//!   hidden `0` field.
//! * `mode` must be `both`, `cr_only` or `ec_only` (absent/empty means `both`);
//!   anything else is a `400` (the page silently falls back to `both`).
//! * `bucket_size=0` (or absent) selects the default: the mapping's
//!   `crGroupSize`, otherwise 8.
//! * `expected_capacity` is validated: a non-empty value that
//!   [`components::parse_capacity`] cannot parse is a `400` (the page ignores
//!   it). `capacity_margin` is a percentage in `0..=50`, default 5, clamped;
//!   a non-finite or non-numeric value is a `400`.
//! * `capacity_source` is `"manual"` whenever `expected_capacity` was supplied
//!   (the page prints "auto" when the manual value happens to equal the
//!   detected one), `"auto"` when only the modal capacity was detected and
//!   `"na"` when neither exists.
//! * The modal ("dominant") CR-disk capacity breaks ties by the larger
//!   capacity so that responses are deterministic (the page's iteration order
//!   over a `HashMap` makes ties arbitrary).
//! * A mapping with `crGroupSize == 0` cannot be analysed (EC group boundaries
//!   are undefined) and yields a `400` (the page renders an error box).
//!
//! # Deterministic ordering
//!
//! * `EC mappings` list: ascending parsed mapping id, ties broken by the raw
//!   map key; `paging` applies.
//! * `buckets`: ascending `bucket_index`; `cr_chain_ids` follow CR chain-table
//!   order; `ec_chain_ids` follow EC chain-table order; `heaviest_disks` /
//!   `lightest_disks` are ordered by label ascending.
//! * `disks`: `used_pct` descending, ties by label ascending; each `buckets`
//!   array is ascending by `bucket_index`.
//! * `focus_bucket.disks`: `used_pct` descending, ties by label ascending;
//!   `chain_ids` ascending and deduplicated; `cr_chain_ids` / `ec_chain_ids`
//!   follow chain-table order.

use std::cmp::Ordering;
use std::collections::{hash_map::Entry, HashMap, HashSet};
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::{ChainTable, CrEcMappingInfo, EncodingArgs, PublicTargetState, RoutingInfo};
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;
use crate::state::StorageNodeSpaceInfo;

use super::schemas::{meta as meta_of, ErrorBody, Meta};
use super::{
    cluster_scope, paginate, paging, path_id, query_bool, routing_info, ApiError, ApiResult,
};

// ---------------------------------------------------------------------------
// Response models
// ---------------------------------------------------------------------------

/// Encoding parameters of a CR↔EC mapping.
#[derive(Debug, Serialize, ToSchema)]
pub struct EncodingInfo {
    /// Encoding type wire string (`JERASURE_RS_CAUCHY`, ...).
    #[serde(rename = "type")]
    #[schema(value_type = String)]
    pub encoding_type: &'static str,
    pub data_fragments: u32,
    pub parity_fragments: u32,
    pub word_size: u32,
}

/// Chain-table reference of a mapping: table id plus pinned version.
#[derive(Debug, Serialize, ToSchema)]
pub struct MappingChainTableRef {
    pub id: u32,
    pub version: u32,
}

/// The mapping object shared by the detail and space responses.
#[derive(Debug, Serialize, ToSchema)]
pub struct MappingDetail {
    pub mapping_id: u32,
    pub cr_chain_table: MappingChainTableRef,
    pub ec_chain_table: MappingChainTableRef,
    pub cr_group_size: u32,
    /// `dataFragments + parityFragments`.
    pub ec_group_size: u64,
    pub encoding: EncodingInfo,
}

/// One row of the `ec-mappings` list.
#[derive(Debug, Serialize, ToSchema)]
pub struct EcMappingRow {
    pub mapping_id: u32,
    pub cr_chain_table_id: u32,
    pub cr_chain_table_version: u32,
    pub ec_chain_table_id: u32,
    pub ec_chain_table_version: u32,
    pub cr_group_size: u32,
    pub encoding: EncodingInfo,
    /// Fragment summary formatted as `"{data}+{parity}"`.
    pub data_parity: String,
}

/// `GET /api/v1/clusters/{cluster}/ec-mappings` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct EcMappingListResponse {
    pub meta: Meta,
    /// Number of mappings (before pagination).
    pub total: usize,
    pub offset: usize,
    pub limit: usize,
    /// Mappings, ascending by parsed mapping id (ties by raw map key).
    pub items: Vec<EcMappingRow>,
}

/// `GET /api/v1/clusters/{cluster}/ec-mappings/{mapping_id}` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct EcMappingDetailResponse {
    pub meta: Meta,
    pub mapping: MappingDetail,
}

/// Resolved chain table used by the bucket-space analysis.
#[derive(Debug, Serialize, ToSchema)]
pub struct CrChainTableSpace {
    pub id: u32,
    /// Resolved table version (pinned version, else the latest).
    pub version: u32,
    pub chain_count: usize,
}

/// Resolved EC chain table used by the bucket-space analysis.
#[derive(Debug, Serialize, ToSchema)]
pub struct EcChainTableSpace {
    pub id: u32,
    /// Resolved table version (pinned version, else the latest).
    pub version: u32,
    /// `0` when the EC chain table is missing or empty.
    pub chain_count: usize,
}

/// One disk of a bucket's heaviest/lightest extremes.
#[derive(Debug, Serialize, ToSchema)]
pub struct ExtremeDisk {
    pub label: String,
    /// Usage fraction as a percentage in `0..=100`.
    pub used_pct: f64,
    /// Origins of the disk's bucket membership: `CR`, `EC` or both.
    #[schema(value_type = Vec<String>)]
    pub origins: Vec<&'static str>,
}

/// One bucket of the CR-chain partition.
#[derive(Debug, Serialize, ToSchema)]
pub struct SpaceBucket {
    pub bucket_index: usize,
    /// 1-based, inclusive first CR chain index.
    pub cr_chain_start: usize,
    /// 1-based, inclusive last CR chain index.
    pub cr_chain_end: usize,
    /// CR chains of the bucket, in CR chain-table order.
    pub cr_chain_ids: Vec<u32>,
    /// EC chains contributing to the bucket (empty in `cr_only` mode).
    pub ec_chain_ids: Vec<u32>,
    pub disk_count: usize,
    pub max_pct: f64,
    pub min_pct: f64,
    pub avg_pct: f64,
    pub max_diff_pct: f64,
    /// Disks within 0.1 pp of `max_pct`, ordered by label.
    pub heaviest_disks: Vec<ExtremeDisk>,
    /// Disks within 0.1 pp of `min_pct`, ordered by label.
    pub lightest_disks: Vec<ExtremeDisk>,
}

/// One bucket of the disk→bucket reverse table.
#[derive(Debug, Serialize, ToSchema)]
pub struct DiskBucketRef {
    pub bucket_index: usize,
    /// `CR`, `EC` or both.
    #[schema(value_type = Vec<String>)]
    pub origins: Vec<&'static str>,
}

/// One disk of the disk→bucket reverse table.
#[derive(Debug, Serialize, ToSchema)]
pub struct SpaceDisk {
    pub label: String,
    pub node_id: u32,
    pub path: String,
    /// Usage percentage in `0..=100`.
    pub used_pct: f64,
    pub bucket_count: usize,
    /// Buckets the disk serves, ascending by index.
    pub buckets: Vec<DiskBucketRef>,
}

/// One disk of the focused bucket drill-down.
#[derive(Debug, Serialize, ToSchema)]
pub struct SpaceFocusDisk {
    pub label: String,
    pub node_id: u32,
    pub path: String,
    pub used_pct: f64,
    pub capacity_bytes: u64,
    pub used_bytes: u64,
    pub free_bytes: u64,
    /// Contributing chain ids, ascending and deduplicated.
    pub chain_ids: Vec<u32>,
}

/// Focused bucket drill-down; `null` when `focus_bucket` is out of range.
#[derive(Debug, Serialize, ToSchema)]
pub struct SpaceFocusBucket {
    pub bucket_index: usize,
    pub cr_chain_ids: Vec<u32>,
    pub ec_chain_ids: Vec<u32>,
    pub disks: Vec<SpaceFocusDisk>,
}

/// Effective filters of the bucket-space analysis.
#[derive(Debug, Serialize, ToSchema)]
pub struct SpaceFilters {
    pub exclude_non_serving: bool,
    /// Manual capacity centre in bytes; `null` when not supplied.
    pub expected_capacity_bytes: Option<u64>,
    /// Tolerance as a percentage (`0..=50`).
    pub capacity_margin_pct: f64,
    /// Modal CR-disk capacity detected from the cached space samples.
    pub detected_capacity_bytes: Option<u64>,
    /// `manual` (request), `auto` (detected) or `na` (neither).
    #[schema(value_type = String)]
    pub capacity_source: &'static str,
}

/// `GET /api/v1/clusters/{cluster}/ec-mappings/{mapping_id}/space` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct EcSpaceResponse {
    pub mapping: MappingDetail,
    pub cr_chain_table: CrChainTableSpace,
    pub ec_chain_table: EcChainTableSpace,
    pub encoding: EncodingInfo,
    pub cr_group_size: u32,
    pub ec_group_size: usize,
    pub bucket_size: usize,
    pub bucket_count: usize,
    /// Effective mode after degradation: `both`, `cr_only` or `ec_only`.
    #[schema(value_type = String)]
    pub mode: &'static str,
    pub filters: SpaceFilters,
    /// Buckets, ascending by index.
    pub buckets: Vec<SpaceBucket>,
    /// Disk→bucket reverse table: `used_pct` descending, ties by label.
    pub disks: Vec<SpaceDisk>,
    pub focus_bucket: Option<SpaceFocusBucket>,
    pub meta: Meta,
}

// ---------------------------------------------------------------------------
// Lookup / serialization helpers
// ---------------------------------------------------------------------------

fn mapping_not_found(mapping_id: u32) -> ApiError {
    ApiError::not_found(format!("EC mapping {mapping_id} not found in routing info"))
}

/// Find an EC mapping by its numeric id.
///
/// The routing-info map is keyed by strings; the canonical decimal key is
/// preferred, and a numeric scan (lowest raw key wins) covers keys with
/// leading zeros so list and detail address the same mapping.
fn find_mapping(info: &RoutingInfo, mapping_id: u32) -> Option<&CrEcMappingInfo> {
    if let Some(mapping) = info.cr_ec_mappings.get(&mapping_id.to_string()) {
        return Some(mapping);
    }
    info.cr_ec_mappings
        .iter()
        .filter(|(key, _)| key.parse::<u32>().ok() == Some(mapping_id))
        .min_by(|(key_a, _), (key_b, _)| key_a.cmp(key_b))
        .map(|(_, mapping)| mapping)
}

/// Resolve the ordered chain list of a chain table.
///
/// The pinned version is used when it exists, otherwise the latest version
/// (numeric maximum of the version keys) is used — the page's
/// `get_chain_table_chains` fallback. Returns the resolved version and table;
/// `None` only when the chain-table id is absent from routing info.
fn resolved_chain_table<'a>(
    info: &'a RoutingInfo,
    table_id: u32,
    pinned_version: u32,
) -> Option<(u32, &'a ChainTable)> {
    let versions = info.chain_tables.get(&table_id.to_string())?;
    if let Some(table) = versions.get(&pinned_version.to_string()) {
        return Some((pinned_version, table));
    }
    versions
        .iter()
        .max_by(|(key_a, _), (key_b, _)| {
            key_a
                .parse::<u32>()
                .unwrap_or(0)
                .cmp(&key_b.parse::<u32>().unwrap_or(0))
                .then_with(|| key_a.cmp(key_b))
        })
        .map(|(key, table)| (key.parse::<u32>().unwrap_or(0), table))
}

fn encoding_json(args: &EncodingArgs) -> EncodingInfo {
    EncodingInfo {
        encoding_type: components::encoding_type_str(&args.encoding_type),
        data_fragments: args.data_fragments,
        parity_fragments: args.parity_fragments,
        word_size: args.word_size,
    }
}

fn ec_group_size(args: &EncodingArgs) -> u64 {
    u64::from(args.data_fragments) + u64::from(args.parity_fragments)
}

/// The `mapping` object shared by the `detail` and `space` responses.
fn mapping_json(mapping_id: u32, mapping: &CrEcMappingInfo) -> MappingDetail {
    MappingDetail {
        mapping_id,
        cr_chain_table: MappingChainTableRef {
            id: mapping.cr_chain_table_id,
            version: mapping.cr_chain_table_version,
        },
        ec_chain_table: MappingChainTableRef {
            id: mapping.ec_chain_table_id,
            version: mapping.ec_chain_table_version,
        },
        cr_group_size: mapping.cr_group_size,
        ec_group_size: ec_group_size(&mapping.encoding_args),
        encoding: encoding_json(&mapping.encoding_args),
    }
}

/// One row of the `ec-mappings` list.
fn mapping_row_json(mapping_id: u32, mapping: &CrEcMappingInfo) -> EcMappingRow {
    EcMappingRow {
        mapping_id,
        cr_chain_table_id: mapping.cr_chain_table_id,
        cr_chain_table_version: mapping.cr_chain_table_version,
        ec_chain_table_id: mapping.ec_chain_table_id,
        ec_chain_table_version: mapping.ec_chain_table_version,
        cr_group_size: mapping.cr_group_size,
        encoding: encoding_json(&mapping.encoding_args),
        data_parity: format!(
            "{}+{}",
            mapping.encoding_args.data_fragments, mapping.encoding_args.parity_fragments
        ),
    }
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

/// `GET /api/v1/clusters/{cluster}/ec-mappings`
///
/// All CR↔EC mappings, ascending by the parsed mapping id (ties by raw map
/// key). Supports `offset`/`limit` like every other list endpoint.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/ec-mappings",
    tag = "EC mappings",
    summary = "List CR/EC mappings",
    description = "Every CR↔EC mapping of the cached routing-info snapshot with its CR/EC chain-table ids and pinned versions, CR group size and encoding parameters. Ascending by parsed mapping id (ties by raw map key), paginated server-side.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("offset" = Option<usize>, Query, description = "Number of items to skip (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 200, clamped to 1..=2000)."),
    ),
    responses(
        (status = 200, description = "EC mapping page.", body = EcMappingListResponse),
        (status = 400, description = "Invalid offset or limit.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn list(
    State(state): State<Arc<WrappedState>>,
    Path(cluster): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    cluster_scope(&state, &cluster, |cluster_info, entry| {
        let info = routing_info(entry)?;
        let paging = paging(&query)?;

        let mut mappings: Vec<(u32, &str, &CrEcMappingInfo)> = info
            .cr_ec_mappings
            .iter()
            .map(|(key, mapping)| (key.parse::<u32>().unwrap_or(0), key.as_str(), mapping))
            .collect();
        mappings.sort_by(|a, b| a.0.cmp(&b.0).then_with(|| a.1.cmp(b.1)));

        let (total, page) = paginate(mappings, paging);
        let items: Vec<EcMappingRow> = page
            .iter()
            .map(|(mapping_id, _, mapping)| mapping_row_json(*mapping_id, mapping))
            .collect();

        Ok(EcMappingListResponse {
            meta: meta_of(cluster_info, entry),
            total,
            offset: paging.offset,
            limit: paging.limit,
            items,
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/ec-mappings/{mapping_id}`
///
/// `400` when the id is not numeric, `404` when the mapping is absent.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/ec-mappings/{mapping_id}",
    tag = "EC mappings",
    summary = "One CR/EC mapping",
    description = "One CR↔EC mapping with its CR/EC chain-table ids and pinned versions, CR group size and encoding parameters (including word size). The mapping id is parsed as a number, so /ec-mappings/7 and /ec-mappings/007 address the same mapping.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("mapping_id" = String, Path, description = "EC mapping id (decimal; non-numeric ids return 400)."),
    ),
    responses(
        (status = 200, description = "EC mapping detail.", body = EcMappingDetailResponse),
        (status = 400, description = "Invalid mapping id.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster or mapping not present in routing info.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn detail(
    State(state): State<Arc<WrappedState>>,
    Path((cluster, mapping_id)): Path<(String, String)>,
    Query(_query): Query<HashMap<String, String>>,
) -> ApiResult {
    let mapping_id = path_id::<u32>(&mapping_id, "EC mapping id")?;
    cluster_scope(&state, &cluster, |cluster_info, entry| {
        let info = routing_info(entry)?;
        let mapping =
            find_mapping(info, mapping_id).ok_or_else(|| mapping_not_found(mapping_id))?;
        Ok(EcMappingDetailResponse {
            meta: meta_of(cluster_info, entry),
            mapping: mapping_json(mapping_id, mapping),
        })
    })
    .await
}

/// `GET /api/v1/clusters/{cluster}/ec-mappings/{mapping_id}/space`
///
/// Bucket-space analysis of one mapping. Parameters:
///
/// * `bucket_size` (`usize`, default: the mapping's `crGroupSize`, else 8; `0`
///   means "default") — the number of consecutive CR chains per bucket; it
///   must divide the CR chain-table chain count.
/// * `mode` — `both` (default), `cr_only` or `ec_only`; `ec_only` degrades to
///   CR only when the EC chain table is missing/empty.
/// * `exclude_non_serving` (bool, default `true`) — drop disks hosting any
///   non-`SERVING` target of the bucket.
/// * `expected_capacity` — disk capacity filter centre (`16TB`, `1GiB`, bare
///   bytes, ...; see [`components::parse_capacity`]).
/// * `capacity_margin` — filter tolerance in percent, default 5, clamped to
///   `0..=50`.
/// * `focus_bucket` — optional bucket index for the drill-down section.
///
/// The page's `view` selector is ignored: `buckets`, `disks` and
/// `focus_bucket` are always returned together.
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/ec-mappings/{mapping_id}/space",
    tag = "EC mappings",
    summary = "Bucket-space analysis of one CR/EC mapping",
    description = "Splits the mapping's CR chain table into buckets of consecutive CR chains and attributes each bucket's disks (CR and overlapping EC groups) from the cached per-node spaceInfo samples. Returns bucket usage statistics (min/max/avg/spread percentages and the heaviest/lightest disks), a disk→bucket reverse table, the effective filters and an optional focus-bucket drill-down. cr_chain_start/cr_chain_end are 1-based and inclusive; EC chain ids are clamped to the EC chain-table length. bucket_size defaults to the mapping's crGroupSize (else 8) and must divide the CR chain count (400 lists the valid divisors); a mapping with crGroupSize 0 is a 400; a missing mapping or CR chain table is a 404 while a missing EC chain table is not an error.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("mapping_id" = String, Path, description = "EC mapping id (decimal; non-numeric ids return 400)."),
        ("bucket_size" = Option<usize>, Query, description = "Consecutive CR chains per bucket; 0 or absent means the mapping's crGroupSize, else 8. Must divide the CR chain count."),
        ("mode" = Option<String>, Query, description = "Which chains contribute: both (default), cr_only or ec_only. ec_only degrades to cr_only when the EC chain table is missing or empty."),
        ("exclude_non_serving" = Option<bool>, Query, description = "Drop disks hosting any non-SERVING target of the bucket (default true; any value other than 1/true/yes/on disables it)."),
        ("expected_capacity" = Option<String>, Query, description = "Capacity filter centre, e.g. 16TB, 8T, 1GiB or a bare byte count; absent or empty means no manual filter."),
        ("capacity_margin" = Option<f64>, Query, description = "Capacity filter tolerance in percent (default 5, clamped to 0..=50)."),
        ("focus_bucket" = Option<usize>, Query, description = "Bucket index to drill down into; out of range yields focus_bucket null."),
    ),
    responses(
        (status = 200, description = "Bucket-space analysis.", body = EcSpaceResponse),
        (status = 400, description = "Invalid parameter, CR group size 0, or bucket_size not dividing the CR chain count.", body = ErrorBody),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster, mapping, or CR chain table.", body = ErrorBody),
        (status = 503, description = "Routing info is not available yet.", body = ErrorBody),
    )
)]
pub async fn space(
    State(state): State<Arc<WrappedState>>,
    Path((cluster, mapping_id)): Path<(String, String)>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    let mapping_id = path_id::<u32>(&mapping_id, "EC mapping id")?;
    cluster_scope(&state, &cluster, |cluster_info, entry| {
        let info = routing_info(entry)?;
        let mapping =
            find_mapping(info, mapping_id).ok_or_else(|| mapping_not_found(mapping_id))?;
        let params = parse_space_params(&query, mapping)?;
        // No cache was populated when routing info is `None`, which
        // `routing_info` already turned into a 503.
        let empty_space_info = HashMap::new();
        let space_info = entry
            .map(|cached| &cached.space_info)
            .unwrap_or(&empty_space_info);

        compute_space(
            info,
            space_info,
            mapping_id,
            mapping,
            &params,
            meta_of(cluster_info, entry),
        )
    })
    .await
}

// ---------------------------------------------------------------------------
// Space parameters
// ---------------------------------------------------------------------------

/// Validated and defaulted parameters of the bucket-space analysis.
#[derive(Debug)]
struct SpaceParams {
    /// Number of consecutive CR chains per bucket.
    bucket_size: usize,
    /// Validated request mode (`both` / `cr_only` / `ec_only`).
    mode: &'static str,
    exclude_non_serving: bool,
    /// Capacity filter centre in bytes.
    expected_capacity: Option<u64>,
    /// Capacity filter tolerance as a fraction (`0.0..=0.5`).
    capacity_margin: f64,
    focus_bucket: Option<usize>,
}

fn parse_space_params(
    query: &HashMap<String, String>,
    mapping: &CrEcMappingInfo,
) -> Result<SpaceParams, ApiError> {
    let bucket_size = match query
        .get("bucket_size")
        .map(|value| value.trim())
        .filter(|value| !value.is_empty())
    {
        Some(raw) => raw.parse::<usize>().map_err(|_| {
            ApiError::bad_request(format!(
                "invalid bucket_size '{raw}' (expected a positive integer)"
            ))
        })?,
        None => 0,
    };
    // `0` (and an absent value) selects the default: CR group size, else 8.
    let bucket_size = if bucket_size > 0 {
        bucket_size
    } else if mapping.cr_group_size > 0 {
        mapping.cr_group_size as usize
    } else {
        8
    };

    let mode = match query
        .get("mode")
        .map(|value| value.trim())
        .filter(|value| !value.is_empty())
    {
        None | Some("both") => "both",
        Some("cr_only") => "cr_only",
        Some("ec_only") => "ec_only",
        Some(other) => {
            return Err(ApiError::bad_request(format!(
                "invalid mode '{other}', allowed values: both, cr_only, ec_only"
            )))
        }
    };

    let exclude_non_serving = query_bool(query, "exclude_non_serving").unwrap_or(true);

    let expected_capacity = match query
        .get("expected_capacity")
        .map(|value| value.trim())
        .filter(|value| !value.is_empty())
    {
        Some(raw) => Some(components::parse_capacity(raw).ok_or_else(|| {
            ApiError::bad_request(format!(
                "invalid expected_capacity '{raw}' (examples: 16TB, 8T, 1GiB, or a bare byte count)"
            ))
        })?),
        None => None,
    };

    let capacity_margin_pct = match query
        .get("capacity_margin")
        .map(|value| value.trim())
        .filter(|value| !value.is_empty())
    {
        Some(raw) => raw.parse::<f64>().map_err(|_| {
            ApiError::bad_request(format!(
                "invalid capacity_margin '{raw}' (expected a percentage between 0 and 50)"
            ))
        })?,
        None => 5.0,
    };
    if !capacity_margin_pct.is_finite() {
        return Err(ApiError::bad_request(
            "invalid capacity_margin (expected a finite percentage between 0 and 50)",
        ));
    }
    let capacity_margin = capacity_margin_pct.clamp(0.0, 50.0) / 100.0;

    let focus_bucket = match query
        .get("focus_bucket")
        .map(|value| value.trim())
        .filter(|value| !value.is_empty())
    {
        Some(raw) => Some(raw.parse::<usize>().map_err(|_| {
            ApiError::bad_request(format!(
                "invalid focus_bucket '{raw}' (expected a bucket index)"
            ))
        })?),
        None => None,
    };

    Ok(SpaceParams {
        bucket_size,
        mode,
        exclude_non_serving,
        expected_capacity,
        capacity_margin,
        focus_bucket,
    })
}

// ---------------------------------------------------------------------------
// Bucket-space computation (pure)
// ---------------------------------------------------------------------------

/// Per-disk accumulation for the disk→bucket reverse table.
struct DiskBucketUsage {
    label: String,
    node_id: u32,
    path: String,
    /// Fractional usage (`0.0..=1.0`).
    used_pct: f64,
    /// `(bucket index, has CR origin, has EC origin)`, ascending by bucket.
    buckets: Vec<(usize, bool, bool)>,
}

/// One disk of the focused bucket drill-down.
struct FocusDiskEntry {
    label: String,
    node_id: u32,
    path: String,
    used_pct: f64,
    capacity: u64,
    free: u64,
    chain_ids: Vec<u32>,
}

/// The focused bucket drill-down.
struct FocusBucket {
    bucket_index: usize,
    cr_chain_ids: Vec<u32>,
    ec_chain_ids: Vec<u32>,
    disks: Vec<FocusDiskEntry>,
}

fn disk_label(node_id: u32, path: &str) -> String {
    format!("{node_id}/{}", path.trim_start_matches('/'))
}

fn chain_has_target(info: &RoutingInfo, chain_id: u32, target_id: u64) -> bool {
    info.chains
        .get(&chain_id.to_string())
        .map(|chain| {
            chain
                .targets
                .iter()
                .any(|target| target.target_id == target_id)
        })
        .unwrap_or(false)
}

/// Collect `(node_id, target_id, is_ec, is_serving)` for the targets of the
/// given chains. Unknown chains, unknown targets and targets without a node id
/// are skipped (same as the page's `collect_targets_for_chains`).
fn collect_targets(
    chain_ids: &[u32],
    info: &RoutingInfo,
    is_ec: bool,
    out: &mut Vec<(u32, u64, bool, bool)>,
) {
    for chain_id in chain_ids {
        let Some(chain) = info.chains.get(&chain_id.to_string()) else {
            continue;
        };
        for chain_target in &chain.targets {
            let is_serving = chain_target.public_state == PublicTargetState::Serving;
            let Some(target) = info.targets.get(&chain_target.target_id.to_string()) else {
                continue;
            };
            if let Some(node_id) = target.node_id {
                out.push((node_id, chain_target.target_id, is_ec, is_serving));
            }
        }
    }
}

/// The modal ("dominant") CR-disk capacity: for every target of every CR chain
/// in `cr_chains`, count the capacity of every disk that hosts it. Returns the
/// capacity with the highest disk count; ties are broken by the larger capacity
/// (deterministic, unlike the page's `HashMap` iteration order).
fn detect_dominant_capacity(
    cr_chains: &[u32],
    info: &RoutingInfo,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
) -> Option<(u64, usize)> {
    let mut capacity_counts: HashMap<u64, usize> = HashMap::new();
    for chain_id in cr_chains {
        let Some(chain) = info.chains.get(&chain_id.to_string()) else {
            continue;
        };
        for chain_target in &chain.targets {
            let Some(target) = info.targets.get(&chain_target.target_id.to_string()) else {
                continue;
            };
            let Some(node_id) = target.node_id else {
                continue;
            };
            let Some(node_space) = space_info.get(&node_id) else {
                continue;
            };
            for disk in &node_space.disks {
                if disk.target_ids.contains(&chain_target.target_id) && disk.capacity > 0 {
                    *capacity_counts.entry(disk.capacity).or_default() += 1;
                }
            }
        }
    }
    capacity_counts
        .into_iter()
        .max_by_key(|(capacity, count)| (*count, *capacity))
}

/// All divisors of `n` in ascending order (`0` has none).
fn divisors(n: usize) -> Vec<usize> {
    let mut out = Vec::new();
    let mut divisor = 1;
    while divisor * divisor <= n {
        if n % divisor == 0 {
            out.push(divisor);
            if divisor != n / divisor {
                out.push(n / divisor);
            }
        }
        divisor += 1;
    }
    out.sort_unstable();
    out
}

fn origins(has_cr: bool, has_ec: bool) -> Vec<&'static str> {
    let mut origins = Vec::new();
    if has_cr {
        origins.push("CR");
    }
    if has_ec {
        origins.push("EC");
    }
    origins
}

/// All disks within the page's 0.1 pp tie tolerance of `target` (fraction),
/// ordered by label (the caller passes entries sorted by label).
fn extreme_disks(entries: &[(&str, f64, bool, bool)], target: f64) -> Vec<ExtremeDisk> {
    entries
        .iter()
        .filter(|entry| (entry.1 - target).abs() < 0.001)
        .map(|entry| ExtremeDisk {
            label: entry.0.to_string(),
            used_pct: entry.1 * 100.0,
            origins: origins(entry.2, entry.3),
        })
        .collect()
}

/// Compute the full `space` response body, including the `meta` envelope.
fn compute_space(
    info: &RoutingInfo,
    space_info: &HashMap<u32, StorageNodeSpaceInfo>,
    mapping_id: u32,
    mapping: &CrEcMappingInfo,
    params: &SpaceParams,
    meta: Meta,
) -> Result<EcSpaceResponse, ApiError> {
    let data_fragments = mapping.encoding_args.data_fragments;
    let parity_fragments = mapping.encoding_args.parity_fragments;
    let ec_group_size = (u64::from(data_fragments) + u64::from(parity_fragments)) as usize;
    let cr_group_size = mapping.cr_group_size as usize;
    if cr_group_size == 0 {
        // EC group boundaries are undefined; the HTML page renders an error box.
        return Err(ApiError::bad_request(format!(
            "CR group size is 0 for EC mapping {mapping_id}; the bucket space cannot be computed"
        )));
    }

    let (cr_table_version, cr_table) = resolved_chain_table(
        info,
        mapping.cr_chain_table_id,
        mapping.cr_chain_table_version,
    )
    .ok_or_else(|| {
        ApiError::not_found(format!(
            "CR chain table {} v{} of EC mapping {mapping_id} not found in routing info",
            mapping.cr_chain_table_id, mapping.cr_chain_table_version
        ))
    })?;
    let cr_chains: &[u32] = &cr_table.chains;

    // A missing EC chain table is not an error: it contributes no EC chains.
    let (ec_table_version, ec_chains): (u32, &[u32]) = match resolved_chain_table(
        info,
        mapping.ec_chain_table_id,
        mapping.ec_chain_table_version,
    ) {
        Some((version, table)) => (version, &table.chains),
        None => (mapping.ec_chain_table_version, &[]),
    };

    let cr_total = cr_chains.len();
    if params.bucket_size == 0 || cr_total % params.bucket_size != 0 {
        let valid = divisors(cr_total);
        let valid_text = if valid.is_empty() {
            "(none: the CR chain table is empty)".to_string()
        } else {
            valid
                .iter()
                .map(usize::to_string)
                .collect::<Vec<_>>()
                .join(", ")
        };
        return Err(ApiError::bad_request(format!(
            "CR chain count ({cr_total}) is not divisible by bucket_size ({}); \
             valid bucket sizes are the divisors of {cr_total}: {valid_text}",
            params.bucket_size
        )));
    }
    let bucket_count = cr_total / params.bucket_size;

    // ── Capacity filter (auto-detected modal CR-disk capacity) ───────────
    let detected_capacity = detect_dominant_capacity(cr_chains, info, space_info);
    let effective_capacity = params
        .expected_capacity
        .or_else(|| detected_capacity.map(|(capacity, _)| capacity));
    let capacity_source = if params.expected_capacity.is_some() {
        "manual"
    } else if detected_capacity.is_some() {
        "auto"
    } else {
        "na"
    };
    let capacity_bounds = effective_capacity.map(|expected| {
        let expected = expected as f64;
        let low = (expected * (1.0 - params.capacity_margin)) as u64;
        let high = (expected * (1.0 + params.capacity_margin)) as u64;
        (low, high)
    });

    // ── CR / EC mode resolution (ec_only without an EC table → cr_only) ──
    let (use_cr, use_ec) = {
        let (cr, ec) = match params.mode {
            "cr_only" => (true, false),
            "ec_only" => (false, true),
            _ => (true, true),
        };
        if ec && !cr && ec_chains.is_empty() {
            (true, false)
        } else {
            (cr, ec)
        }
    };
    let effective_mode = match (use_cr, use_ec) {
        (true, false) => "cr_only",
        (false, true) => "ec_only",
        _ => "both",
    };

    // ── Per-bucket computation ───────────────────────────────────────────
    let mut buckets: Vec<SpaceBucket> = Vec::with_capacity(bucket_count);
    let mut disk_bucket_map: HashMap<String, DiskBucketUsage> = HashMap::new();
    let mut focus: Option<FocusBucket> = None;

    for bucket_index in 0..bucket_count {
        let cr_start = bucket_index * params.bucket_size;
        let cr_end = cr_start + params.bucket_size;
        let cr_chain_ids = &cr_chains[cr_start..cr_end];

        // Gather targets of this bucket: CR chains plus every overlapping EC
        // group's full EC chain range (clamped to the EC table length).
        let mut targets: Vec<(u32, u64, bool, bool)> = Vec::new();
        if use_cr {
            collect_targets(cr_chain_ids, info, false, &mut targets);
        }
        let mut ec_chain_ids: Vec<u32> = Vec::new();
        if use_ec && !ec_chains.is_empty() {
            let first_group = cr_start / cr_group_size;
            let last_group = (cr_end - 1) / cr_group_size;
            for group in first_group..=last_group {
                let ec_start = group * ec_group_size;
                if ec_start >= ec_chains.len() {
                    continue;
                }
                let ec_end = (ec_start + ec_group_size).min(ec_chains.len());
                let group_chains = &ec_chains[ec_start..ec_end];
                ec_chain_ids.extend_from_slice(group_chains);
                collect_targets(group_chains, info, true, &mut targets);
            }
        }
        // EC groups do not overlap, so this only defends against a degenerate
        // EC group size of 0.
        ec_chain_ids.dedup();

        let is_focus = params.focus_bucket == Some(bucket_index);
        if is_focus {
            focus = Some(FocusBucket {
                bucket_index,
                cr_chain_ids: cr_chain_ids.to_vec(),
                ec_chain_ids: ec_chain_ids.clone(),
                disks: Vec::new(),
            });
        }

        // Deduplicate targets by (node id, target id): `is_ec` is OR-ed,
        // `is_serving` is AND-ed (any non-serving replica wins).
        let mut seen_targets: HashMap<(u32, u64), usize> = HashMap::new();
        let mut deduped: Vec<(u32, u64, bool, bool)> = Vec::with_capacity(targets.len());
        for (node_id, target_id, is_ec, is_serving) in targets {
            match seen_targets.entry((node_id, target_id)) {
                Entry::Occupied(occupied) => {
                    let index = *occupied.get();
                    deduped[index].2 |= is_ec;
                    deduped[index].3 &= is_serving;
                }
                Entry::Vacant(vacant) => {
                    vacant.insert(deduped.len());
                    deduped.push((node_id, target_id, is_ec, is_serving));
                }
            }
        }

        // Disks that host any non-serving replica are excluded entirely.
        let unstable_disks: HashSet<String> = if params.exclude_non_serving {
            let mut set = HashSet::new();
            for &(node_id, target_id, _, is_serving) in &deduped {
                if is_serving {
                    continue;
                }
                let Some(node_space) = space_info.get(&node_id) else {
                    continue;
                };
                if let Some(disk) = node_space
                    .disks
                    .iter()
                    .find(|disk| disk.target_ids.contains(&target_id))
                {
                    set.insert(disk_label(node_id, &disk.path));
                }
            }
            set
        } else {
            HashSet::new()
        };

        // label -> (used fraction, has CR origin, has EC origin)
        let mut bucket_disks: HashMap<String, (f64, bool, bool)> = HashMap::new();
        for &(node_id, target_id, is_ec, _) in &deduped {
            let Some(node_space) = space_info.get(&node_id) else {
                continue;
            };
            // The page resolves the target to the first disk that lists it.
            let Some(disk) = node_space
                .disks
                .iter()
                .find(|disk| disk.target_ids.contains(&target_id))
            else {
                continue;
            };
            if let Some((low, high)) = capacity_bounds {
                if disk.capacity < low || disk.capacity > high {
                    continue;
                }
            }
            if disk.capacity == 0 {
                continue;
            }
            let label = disk_label(node_id, &disk.path);
            if params.exclude_non_serving && unstable_disks.contains(&label) {
                continue;
            }
            let used = disk.capacity.saturating_sub(disk.free);
            let used_pct = used as f64 / disk.capacity as f64;

            let entry = bucket_disks
                .entry(label.clone())
                .or_insert((used_pct, false, false));
            entry.0 = used_pct;
            entry.1 |= !is_ec;
            entry.2 |= is_ec;

            let disk_entry =
                disk_bucket_map
                    .entry(label.clone())
                    .or_insert_with(|| DiskBucketUsage {
                        label: label.clone(),
                        node_id,
                        path: disk.path.clone(),
                        used_pct,
                        buckets: Vec::new(),
                    });
            disk_entry.used_pct = used_pct;
            if let Some(last) = disk_entry.buckets.last_mut() {
                if last.0 == bucket_index {
                    last.1 |= !is_ec;
                    last.2 |= is_ec;
                } else {
                    disk_entry.buckets.push((bucket_index, !is_ec, is_ec));
                }
            } else {
                disk_entry.buckets.push((bucket_index, !is_ec, is_ec));
            }

            if let (true, Some(focus)) = (is_focus, focus.as_mut()) {
                let mut chain_ids: Vec<u32> = Vec::new();
                for chain_id in &focus.cr_chain_ids {
                    if chain_has_target(info, *chain_id, target_id) {
                        chain_ids.push(*chain_id);
                    }
                }
                for chain_id in &focus.ec_chain_ids {
                    if chain_has_target(info, *chain_id, target_id) {
                        chain_ids.push(*chain_id);
                    }
                }
                if let Some(existing) = focus.disks.iter_mut().find(|disk| disk.label == label) {
                    for chain_id in chain_ids {
                        if !existing.chain_ids.contains(&chain_id) {
                            existing.chain_ids.push(chain_id);
                        }
                    }
                } else {
                    focus.disks.push(FocusDiskEntry {
                        label: label.clone(),
                        node_id,
                        path: disk.path.clone(),
                        used_pct,
                        capacity: disk.capacity,
                        free: disk.free,
                        chain_ids,
                    });
                }
            }
        }

        // Bucket aggregates over the deduplicated disks, deterministic order.
        let mut entries: Vec<(&str, f64, bool, bool)> = bucket_disks
            .iter()
            .map(|(label, (used_pct, has_cr, has_ec))| {
                (label.as_str(), *used_pct, *has_cr, *has_ec)
            })
            .collect();
        entries.sort_by(|a, b| a.0.cmp(b.0));

        let (min_pct, max_pct, avg_pct) = if entries.is_empty() {
            (0.0, 0.0, 0.0)
        } else {
            let mut min_pct = f64::INFINITY;
            let mut max_pct = f64::NEG_INFINITY;
            let mut sum = 0.0;
            for entry in &entries {
                min_pct = min_pct.min(entry.1);
                max_pct = max_pct.max(entry.1);
                sum += entry.1;
            }
            (min_pct, max_pct, sum / entries.len() as f64)
        };
        let max_diff_pct = max_pct - min_pct;

        buckets.push(SpaceBucket {
            bucket_index,
            // 1-based, both inclusive (page shows the same range as a string).
            cr_chain_start: cr_start + 1,
            cr_chain_end: cr_end,
            cr_chain_ids: cr_chain_ids.to_vec(),
            ec_chain_ids,
            disk_count: entries.len(),
            max_pct: max_pct * 100.0,
            min_pct: min_pct * 100.0,
            avg_pct: avg_pct * 100.0,
            max_diff_pct: max_diff_pct * 100.0,
            heaviest_disks: extreme_disks(&entries, max_pct),
            lightest_disks: extreme_disks(&entries, min_pct),
        });
    }

    // ── Disk → bucket reverse table ──────────────────────────────────────
    let mut disks: Vec<&DiskBucketUsage> = disk_bucket_map.values().collect();
    disks.sort_by(|a, b| {
        b.used_pct
            .partial_cmp(&a.used_pct)
            .unwrap_or(Ordering::Equal)
            .then_with(|| a.label.cmp(&b.label))
    });
    let disks_json: Vec<SpaceDisk> = disks
        .iter()
        .map(|disk| {
            let mut bucket_refs = disk.buckets.clone();
            bucket_refs.sort_by_key(|(bucket_index, _, _)| *bucket_index);
            SpaceDisk {
                label: disk.label.clone(),
                node_id: disk.node_id,
                path: disk.path.clone(),
                used_pct: disk.used_pct * 100.0,
                bucket_count: bucket_refs.len(),
                buckets: bucket_refs
                    .iter()
                    .map(|(bucket_index, has_cr, has_ec)| DiskBucketRef {
                        bucket_index: *bucket_index,
                        origins: origins(*has_cr, *has_ec),
                    })
                    .collect(),
            }
        })
        .collect();

    // ── Focused bucket drill-down (null when out of range) ───────────────
    let focus_bucket = match focus {
        None => None,
        Some(focus) => {
            let mut focus_disks = focus.disks;
            focus_disks.sort_by(|a, b| {
                b.used_pct
                    .partial_cmp(&a.used_pct)
                    .unwrap_or(Ordering::Equal)
                    .then_with(|| a.label.cmp(&b.label))
            });
            let mut cr_chain_ids = focus.cr_chain_ids;
            cr_chain_ids.sort_unstable();
            cr_chain_ids.dedup();
            let mut ec_chain_ids = focus.ec_chain_ids;
            ec_chain_ids.sort_unstable();
            ec_chain_ids.dedup();
            Some(SpaceFocusBucket {
                bucket_index: focus.bucket_index,
                cr_chain_ids,
                ec_chain_ids,
                disks: focus_disks
                    .iter()
                    .map(|disk| {
                        let mut chain_ids = disk.chain_ids.clone();
                        chain_ids.sort_unstable();
                        chain_ids.dedup();
                        SpaceFocusDisk {
                            label: disk.label.clone(),
                            node_id: disk.node_id,
                            path: disk.path.clone(),
                            used_pct: disk.used_pct * 100.0,
                            capacity_bytes: disk.capacity,
                            used_bytes: disk.capacity.saturating_sub(disk.free),
                            free_bytes: disk.free,
                            chain_ids,
                        }
                    })
                    .collect(),
            })
        }
    };

    Ok(EcSpaceResponse {
        mapping: mapping_json(mapping_id, mapping),
        cr_chain_table: CrChainTableSpace {
            id: mapping.cr_chain_table_id,
            version: cr_table_version,
            chain_count: cr_total,
        },
        ec_chain_table: EcChainTableSpace {
            id: mapping.ec_chain_table_id,
            version: ec_table_version,
            chain_count: ec_chains.len(),
        },
        encoding: encoding_json(&mapping.encoding_args),
        cr_group_size: mapping.cr_group_size,
        ec_group_size,
        bucket_size: params.bucket_size,
        bucket_count,
        mode: effective_mode,
        filters: SpaceFilters {
            exclude_non_serving: params.exclude_non_serving,
            expected_capacity_bytes: params.expected_capacity,
            capacity_margin_pct: params.capacity_margin * 100.0,
            detected_capacity_bytes: detected_capacity.map(|(capacity, _)| capacity),
            capacity_source,
        },
        buckets,
        disks: disks_json,
        focus_bucket,
        meta,
    })
}

// ---------------------------------------------------------------------------
// Tests — pure bucket / space math with synthetic routing info
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::{
        ChainInfo, ChainTable, ChainTargetInfo, CrEcMappingInfo, EncodingArgs, EncodingType,
        PublicTargetState, SpaceInfo, TargetInfo,
    };
    use serde_json::{json, Value};
    use std::collections::HashMap;

    struct Fixture {
        info: RoutingInfo,
        space: HashMap<u32, StorageNodeSpaceInfo>,
    }

    impl Fixture {
        fn new() -> Self {
            Self {
                info: RoutingInfo::default(),
                space: HashMap::new(),
            }
        }

        fn set_chain_table(&mut self, table_id: u32, version: u32, chains: Vec<u32>) {
            self.info.chain_tables.insert(
                table_id.to_string(),
                HashMap::from([(
                    version.to_string(),
                    ChainTable {
                        chain_table_id: table_id,
                        chain_table_version: version,
                        chains,
                        desc: String::new(),
                    },
                )]),
            );
        }

        /// Add a chain with `(target_id, node_id, state)` replicas.
        fn add_chain(&mut self, chain_id: u32, targets: &[(u64, u32, PublicTargetState)]) {
            let mut chain_targets = Vec::new();
            for (target_id, node_id, state) in targets {
                chain_targets.push(ChainTargetInfo {
                    target_id: *target_id,
                    public_state: *state,
                });
                self.info.targets.insert(
                    target_id.to_string(),
                    TargetInfo {
                        target_id: *target_id,
                        public_state: *state,
                        chain_id,
                        node_id: Some(*node_id),
                        ..Default::default()
                    },
                );
            }
            self.info.chains.insert(
                chain_id.to_string(),
                ChainInfo {
                    chain_id,
                    chain_version: 1,
                    targets: chain_targets,
                    preferred_target_order: Vec::new(),
                },
            );
        }

        fn add_disk(
            &mut self,
            node_id: u32,
            path: &str,
            capacity: u64,
            free: u64,
            target_ids: Vec<u64>,
        ) {
            let node_space = self
                .space
                .entry(node_id)
                .or_insert_with(|| StorageNodeSpaceInfo {
                    disks: Vec::new(),
                    fetched_at: String::new(),
                    last_error: None,
                });
            node_space.disks.push(SpaceInfo {
                path: path.to_string(),
                capacity,
                free,
                available: free,
                target_ids,
                ..Default::default()
            });
        }

        fn set_mapping(&mut self, mapping: CrEcMappingInfo) {
            self.info
                .cr_ec_mappings
                .insert(mapping.cr_ec_mapping_id.to_string(), mapping);
        }

        fn compute(&self, params: &SpaceParams) -> Result<Value, ApiError> {
            let mapping = find_mapping(&self.info, 7).expect("mapping 7");
            compute_space(&self.info, &self.space, 7, mapping, params, empty_meta())
                .map(|body| serde_json::to_value(body).expect("space response serializes"))
        }
    }

    /// The tests only inspect the body fields; the envelope is irrelevant.
    fn empty_meta() -> Meta {
        Meta {
            cluster: String::new(),
            is_test: false,
            generated_at: String::new(),
            routing: None,
        }
    }

    fn mapping() -> CrEcMappingInfo {
        CrEcMappingInfo {
            cr_ec_mapping_id: 7,
            cr_chain_table_id: 1,
            cr_chain_table_version: 3,
            ec_chain_table_id: 2,
            ec_chain_table_version: 4,
            cr_group_size: 2,
            encoding_args: EncodingArgs {
                encoding_type: EncodingType::JerasureRsCauchy,
                data_fragments: 2,
                parity_fragments: 1,
                word_size: 8,
            },
        }
    }

    fn default_params() -> SpaceParams {
        SpaceParams {
            bucket_size: 2,
            mode: "both",
            exclude_non_serving: true,
            expected_capacity: None,
            capacity_margin: 0.05,
            focus_bucket: None,
        }
    }

    fn query(pairs: &[(&str, &str)]) -> HashMap<String, String> {
        pairs
            .iter()
            .map(|(key, value)| (key.to_string(), value.to_string()))
            .collect()
    }

    /// 4 CR chains, one EC group of 3 chains; every disk is 100 bytes with
    /// 60 used.
    fn simple_fixture() -> Fixture {
        let mut fixture = Fixture::new();
        fixture.set_mapping(mapping());
        fixture.set_chain_table(1, 3, vec![10, 11, 12, 13]);
        fixture.set_chain_table(2, 4, vec![20, 21, 22]);
        for (chain_id, target_id, node_id) in
            [(10, 1001, 1), (11, 1002, 2), (12, 1003, 3), (13, 1004, 4)]
        {
            fixture.add_chain(
                chain_id,
                &[(target_id, node_id, PublicTargetState::Serving)],
            );
            fixture.add_disk(node_id, "/data/disk0", 100, 40, vec![target_id]);
        }
        for (chain_id, target_id, node_id) in [(20, 2001, 5), (21, 2002, 6), (22, 2003, 7)] {
            fixture.add_chain(
                chain_id,
                &[(target_id, node_id, PublicTargetState::Serving)],
            );
            fixture.add_disk(node_id, "/data/disk0", 100, 40, vec![target_id]);
        }
        fixture
    }

    #[test]
    fn buckets_use_one_based_inclusive_cr_ranges() {
        let fixture = simple_fixture();
        let body = fixture.compute(&default_params()).expect("space");

        assert_eq!(body["bucket_count"], 2);
        assert_eq!(body["bucket_size"], 2);
        assert_eq!(body["cr_chain_table"]["version"], 3);
        assert_eq!(body["cr_chain_table"]["chain_count"], 4);
        assert_eq!(body["ec_chain_table"]["version"], 4);
        assert_eq!(body["ec_chain_table"]["chain_count"], 3);
        assert_eq!(body["ec_group_size"], 3);

        let buckets = body["buckets"].as_array().unwrap();
        assert_eq!(buckets.len(), 2);
        assert_eq!(buckets[0]["bucket_index"], 0);
        assert_eq!(buckets[0]["cr_chain_start"], 1);
        assert_eq!(buckets[0]["cr_chain_end"], 2);
        assert_eq!(buckets[0]["cr_chain_ids"], json!([10, 11]));
        // Chain indices 0..2 → EC group 0 → the whole EC table (clamped).
        assert_eq!(buckets[0]["ec_chain_ids"], json!([20, 21, 22]));
        assert_eq!(buckets[0]["disk_count"], 5); // 2 CR disks + 3 EC disks

        assert_eq!(buckets[1]["cr_chain_start"], 3);
        assert_eq!(buckets[1]["cr_chain_end"], 4);
        assert_eq!(buckets[1]["cr_chain_ids"], json!([12, 13]));
        // EC group 1 starts at EC chain index 3 == table length → clamped out.
        assert_eq!(buckets[1]["ec_chain_ids"], json!([]));
        assert_eq!(buckets[1]["disk_count"], 2);

        // Raw percentages (not rounded) in 0..=100.
        assert_eq!(buckets[0]["max_pct"], 60.0);
        assert_eq!(buckets[0]["min_pct"], 60.0);
        assert_eq!(buckets[0]["avg_pct"], 60.0);
        assert_eq!(buckets[0]["max_diff_pct"], 0.0);
    }

    #[test]
    fn ec_ids_are_clamped_to_the_ec_table_length() {
        let mut fixture = simple_fixture();
        // Short EC table: only 2 of the 3 expected chains exist.
        fixture.set_chain_table(2, 4, vec![20, 21]);
        let mut params = default_params();
        params.bucket_size = 2;
        let body = fixture.compute(&params).expect("space");
        assert_eq!(body["buckets"][0]["ec_chain_ids"], json!([20, 21]));
        assert_eq!(body["ec_chain_table"]["chain_count"], 2);
    }

    #[test]
    fn bucket_size_must_divide_cr_chain_count() {
        let fixture = simple_fixture();
        let mut params = default_params();
        params.bucket_size = 3;
        let error = fixture.compute(&params).expect_err("expected 400");
        assert_eq!(error.status, axum::http::StatusCode::BAD_REQUEST);
        assert!(
            error.message.contains("CR chain count (4)"),
            "{}",
            error.message
        );
        assert!(
            error.message.contains("1, 2, 4"),
            "valid divisors missing: {}",
            error.message
        );
    }

    #[test]
    fn missing_cr_chain_table_is_not_found() {
        let mut fixture = simple_fixture();
        fixture.info.chain_tables.remove("1");
        let error = fixture
            .compute(&default_params())
            .expect_err("expected 404");
        assert_eq!(error.status, axum::http::StatusCode::NOT_FOUND);
    }

    #[test]
    fn exclude_non_serving_drops_disks_with_non_serving_targets() {
        let mut fixture = simple_fixture();
        // Re-add chain 11 with a SYNCING replica; the disk must be excluded
        // from bucket 0 (which contains chains 10 and 11).
        fixture.add_chain(11, &[(1002, 2, PublicTargetState::Syncing)]);
        let body = fixture.compute(&default_params()).expect("space");
        // 1 CR disk (node 1) + 3 EC disks; the node 2 disk is dropped.
        assert_eq!(body["buckets"][0]["disk_count"], 4);
        assert!(body["buckets"][0]["heaviest_disks"]
            .as_array()
            .unwrap()
            .iter()
            .all(|disk| disk["label"] != "2/data/disk0"));

        // Without the filter the disk is counted again.
        let mut params = default_params();
        params.exclude_non_serving = false;
        let body = fixture.compute(&params).expect("space");
        assert_eq!(body["buckets"][0]["disk_count"], 5);
    }

    #[test]
    fn focus_bucket_is_inclusive_and_sorted() {
        let mut fixture = simple_fixture();
        // Give the CR disk of node 1 and the EC disk of node 5 different usage
        // so the drill-down ordering is observable.
        fixture.space.insert(
            1,
            StorageNodeSpaceInfo {
                disks: vec![SpaceInfo {
                    path: "/data/disk0".to_string(),
                    capacity: 100,
                    free: 10,
                    available: 10,
                    target_ids: vec![1001],
                    ..Default::default()
                }],
                fetched_at: String::new(),
                last_error: None,
            },
        );
        let mut params = default_params();
        params.focus_bucket = Some(0);
        let body = fixture.compute(&params).expect("space");

        let focus = &body["focus_bucket"];
        assert_eq!(focus["bucket_index"], 0);
        assert_eq!(focus["cr_chain_ids"], json!([10, 11]));
        assert_eq!(focus["ec_chain_ids"], json!([20, 21, 22]));
        let disks = focus["disks"].as_array().unwrap();
        assert_eq!(disks.len(), 5);
        // Highest usage first: node 1 (90 %) before node 5 (60 %).
        assert_eq!(disks[0]["label"], "1/data/disk0");
        assert_eq!(disks[0]["used_pct"], 90.0);
        assert_eq!(disks[0]["used_bytes"], 90);
        assert_eq!(disks[0]["free_bytes"], 10);
        assert_eq!(disks[0]["chain_ids"], json!([10]));

        // Out of range → null, exactly like the page omitting the section.
        let mut params = default_params();
        params.focus_bucket = Some(99);
        let body = fixture.compute(&params).expect("space");
        assert_eq!(body["focus_bucket"], Value::Null);
    }

    #[test]
    fn modal_capacity_detection_and_manual_override() {
        let mut fixture = simple_fixture();
        // Move the last CR replica onto a heterogeneous 200-byte disk: three
        // 100-byte disks must still win the mode over that single 200 disk.
        fixture.add_chain(13, &[(1004, 8, PublicTargetState::Serving)]);
        fixture.add_disk(8, "/data/disk0", 200, 0, vec![1004]);
        let body = fixture.compute(&default_params()).expect("space");
        assert_eq!(body["filters"]["detected_capacity_bytes"], 100);
        assert_eq!(body["filters"]["capacity_source"], "auto");
        assert_eq!(body["filters"]["expected_capacity_bytes"], Value::Null);
        // The auto filter keeps only capacity ∈ [95, 105]: the 200 disk is out.
        assert_eq!(body["buckets"][1]["disk_count"], 1);

        // A manual centre wins and is reported as such.
        let mut manual = default_params();
        manual.expected_capacity = Some(200);
        let body = fixture.compute(&manual).expect("space");
        assert_eq!(body["filters"]["expected_capacity_bytes"], 200);
        assert_eq!(body["filters"]["detected_capacity_bytes"], 100);
        assert_eq!(body["filters"]["capacity_source"], "manual");
        let margin = body["filters"]["capacity_margin_pct"].as_f64().unwrap();
        assert!((margin - 5.0).abs() < 1e-9, "margin {margin}");
        // capacity ∈ [190, 210] → only the 200-byte disk survives.
        assert_eq!(body["buckets"][0]["disk_count"], 0);
        assert_eq!(body["buckets"][1]["disk_count"], 1);
    }

    #[test]
    fn ec_only_without_ec_table_degrades_to_cr_only() {
        let mut fixture = Fixture::new();
        fixture.set_mapping(mapping());
        fixture.set_chain_table(1, 3, vec![10, 11]);
        fixture.add_chain(10, &[(1001, 1, PublicTargetState::Serving)]);
        fixture.add_chain(11, &[(1002, 2, PublicTargetState::Serving)]);
        fixture.add_disk(1, "/data/disk0", 100, 50, vec![1001]);
        fixture.add_disk(2, "/data/disk0", 100, 50, vec![1002]);

        let mut params = default_params();
        params.mode = "ec_only";
        let body = fixture.compute(&params).expect("space");
        assert_eq!(body["mode"], "cr_only");
        assert_eq!(body["ec_chain_table"]["chain_count"], 0);
        assert_eq!(body["buckets"][0]["ec_chain_ids"], json!([]));
        assert_eq!(body["buckets"][0]["disk_count"], 2);
    }

    #[test]
    fn disks_reverse_table_is_sorted_and_counts_buckets() {
        let fixture = simple_fixture();
        let mut params = default_params();
        // bucket_size == crGroupSize → each EC group belongs to one bucket; a
        // CR-only mapping keeps the reverse table simple and deterministic.
        params.mode = "cr_only";
        let body = fixture.compute(&params).expect("space");
        let disks = body["disks"].as_array().unwrap();
        assert_eq!(disks.len(), 4);
        // All disks have the same usage → label ascending.
        assert_eq!(disks[0]["label"], "1/data/disk0");
        assert_eq!(disks[0]["node_id"], 1);
        assert_eq!(disks[0]["path"], "/data/disk0");
        assert_eq!(disks[0]["bucket_count"], 1);
        assert_eq!(
            disks[0]["buckets"],
            json!([{"bucket_index": 0, "origins": ["CR"]}])
        );
        assert_eq!(disks[3]["label"], "4/data/disk0");
    }

    #[test]
    fn params_validation_and_defaults() {
        let mapping = mapping();
        let default = parse_space_params(&HashMap::new(), &mapping).expect("defaults");
        assert_eq!(default.bucket_size, 2); // mapping crGroupSize
        assert_eq!(default.mode, "both");
        assert!(default.exclude_non_serving);
        assert_eq!(default.expected_capacity, None);
        assert!((default.capacity_margin - 0.05).abs() < 1e-9);
        assert_eq!(default.focus_bucket, None);

        let parsed = parse_space_params(
            &query(&[
                ("bucket_size", "4"),
                ("mode", "ec_only"),
                ("exclude_non_serving", "0"),
                ("expected_capacity", "16TB"),
                ("capacity_margin", "90"),
                ("focus_bucket", "3"),
            ]),
            &mapping,
        )
        .expect("valid params");
        assert_eq!(parsed.bucket_size, 4);
        assert_eq!(parsed.mode, "ec_only");
        assert!(!parsed.exclude_non_serving);
        assert_eq!(parsed.expected_capacity, Some(16 * 1024u64.pow(4)));
        // Clamped to 50 %.
        assert!((parsed.capacity_margin - 0.5).abs() < 1e-9);
        assert_eq!(parsed.focus_bucket, Some(3));

        // bucket_size 0 means "use the default".
        let zero = parse_space_params(&query(&[("bucket_size", "0")]), &mapping).expect("zero");
        assert_eq!(zero.bucket_size, 2);
        // crGroupSize 0 → fallback 8.
        let mut zero_group = mapping.clone();
        zero_group.cr_group_size = 0;
        let fallback = parse_space_params(&HashMap::new(), &zero_group).expect("fallback");
        assert_eq!(fallback.bucket_size, 8);

        for bad in [
            query(&[("mode", "bogus")]),
            query(&[("bucket_size", "abc")]),
            query(&[("expected_capacity", "16XB")]),
            query(&[("capacity_margin", "abc")]),
            query(&[("focus_bucket", "-1")]),
        ] {
            let error = parse_space_params(&bad, &mapping).expect_err("expected 400");
            assert_eq!(error.status, axum::http::StatusCode::BAD_REQUEST, "{bad:?}");
        }
    }

    #[test]
    fn zero_cr_group_size_is_rejected() {
        let mut fixture = Fixture::new();
        let mut bad_mapping = mapping();
        bad_mapping.cr_group_size = 0;
        fixture.set_mapping(bad_mapping);
        fixture.set_chain_table(1, 3, vec![10, 11]);
        let error = fixture
            .compute(&default_params())
            .expect_err("expected 400");
        assert_eq!(error.status, axum::http::StatusCode::BAD_REQUEST);
        assert!(error.message.contains("CR group size is 0"));
    }

    #[test]
    fn mapping_lookup_is_numeric() {
        let mut info = RoutingInfo::default();
        info.cr_ec_mappings.insert("007".to_string(), mapping());
        let found = find_mapping(&info, 7).expect("leading zero key resolves");
        assert_eq!(found.cr_chain_table_id, 1);
        assert!(find_mapping(&info, 8).is_none());
    }

    #[test]
    fn divisors_are_listed_in_ascending_order() {
        assert_eq!(divisors(12), vec![1, 2, 3, 4, 6, 12]);
        assert_eq!(divisors(7), vec![1, 7]);
        assert!(divisors(0).is_empty());
    }
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

/// `/api/v1` routes of this module, collected into the OpenAPI document by
/// `utoipa-axum`.
pub fn routes() -> utoipa_axum::router::OpenApiRouter<std::sync::Arc<crate::context::WrappedState>>
{
    use utoipa_axum::routes;
    utoipa_axum::router::OpenApiRouter::new()
        .routes(routes!(list))
        .routes(routes!(detail))
        .routes(routes!(space))
}
