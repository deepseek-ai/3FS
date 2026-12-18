#!/usr/bin/env bash
#
# per_blob_ec_upgrade_test.sh
# ---------------------------------------------------------------------------
# Test upgrades to per-blob EC groups with old and new admin_cli clients.
# Run the new client both with and without per-blob placement to check compatibility,
# group distribution, deletion, and cleanup of underlying chunks across all chains.
#
# All test operations use admin_cli subcommands.
#
# === Required environment variables ===
#   OLD_CLI         Path to admin_cli without per-blob support
#   NEW_CLI         Path to admin_cli with per-blob support
#   CFG_BASE        Config without per_blob_ec_group, shared by both clients
#   CFG_PERBLOB     Config with enabled=true in [kvcache.table_configs.per_blob_ec_group]
#   CR_CHAIN_TABLE  CR chain table ID for the Phase 6 scan, e.g. 1
#   EC_CHAIN_TABLES Space-separated implicit and per-blob EC table IDs, e.g. "10 11".
#                   Supply both because the client config omits the implicit table ID.
#
# === Optional environment variables and defaults ===
#   TABLE=test4               Table name. Use a test or bench prefix unless ALLOW_ANY_TABLE=1.
#   RUN_TAG=$(date +%s)       Unique tag to isolate this run's prefixes
#   BS=450952                 Payload size in bytes per blob (about 440 KiB)
#   TREES=100                 Number of trees
#   TREE_DEPTH=10             Nodes per tree. Total keys = TREES * TREE_DEPTH.
#   BATCH=32 COROUTINES=4 THREADS=16
#   SAMPLE_KEYS=5             Number of keys sampled with get --detail in each phase
#   SCAN_CHAINS=""            Space-separated chain IDs to scan instead of entire tables
#   PHASES="0 1 2 3 4 5 6"    Space-separated phases to run, optionally a subset
#   DRY_RUN=0                 Set to 1 to print admin_cli commands without running them.
#   LOG_DIR=./per_blob_ec_logs
#   ALLOW_ANY_TABLE=0         Set to 1 to pass --dangerous_allow_any_table to bench.
#
# Usage:
#   OLD_CLI=build-old/bin/admin_cli NEW_CLI=build/bin/admin_cli \
#   CFG_BASE=cfg/base.toml CFG_PERBLOB=cfg/perblob.toml \
#   CR_CHAIN_TABLE=1 EC_CHAIN_TABLES="10 11" \
#   bash tests/kvcache/per_blob_ec_upgrade_test.sh
# ---------------------------------------------------------------------------
set -uo pipefail

# Log to stderr so command substitutions capture only command output.
RED=$'\033[31m'; GRN=$'\033[32m'; YLW=$'\033[33m'; CYN=$'\033[36m'; RST=$'\033[0m'
log()  { printf '%s[%s]%s %s\n' "$CYN" "$(date +%H:%M:%S)" "$RST" "$*" >&2; }
ok()   { printf '%s  PASS%s %s\n' "$GRN" "$RST" "$*" >&2; }
warn() { printf '%s  WARN%s %s\n' "$YLW" "$RST" "$*" >&2; }
# Stop at the first failure. An optional log prefix selects the admin_cli logs to show.
fail() {
  printf '%s  FAIL%s %s\n' "$RED" "$RST" "$1" >&2
  FAILED=1
  if [[ -n "${2:-}" ]]; then dump_admin_log "$2"; fi
  exit 1
}
hdr()  { printf '\n%s========== %s ==========%s\n' "$CYN" "$*" "$RST" >&2; }
die()  { printf '%s[fatal]%s %s\n' "$RED" "$RST" "$*" >&2; exit 2; }

# Show the end of the command output and the admin_cli log for this invocation.
dump_admin_log() {  # <logfile-prefix>
  local lf="$1"
  if [[ -f "$lf" ]]; then
    printf '%s---- admin_cli stdout: %s ----%s\n' "$YLW" "$lf" "$RST" >&2
    tail -n 50 "$lf" >&2
  fi
  if [[ -f "$lf.adminlog" ]]; then
    printf '%s---- admin_cli log: %s.adminlog ----%s\n' "$YLW" "$lf" "$RST" >&2
    tail -n 80 "$lf.adminlog" >&2
  fi
}

# Identify the client version in logs when both executables are named admin_cli.
cli_role() { case "$1" in "$OLD_CLI") echo OLD;; "$NEW_CLI") echo NEW;; *) echo "${1##*/}";; esac; }

# Truncate long commands in logs, especially those listing hundreds of chains.
log_cmd() {  # <bin> <cfg> <tag> <subcmd>
  local bin="$1" cfg="$2" tag="$3" sub="$4"
  if (( ${#sub} > 220 )); then sub="${sub:0:220}…(truncated from ${#sub} characters)"; fi
  log "${tag} [$(cli_role "$bin")] -cfg ${cfg##*/}: \"$sub\""
}

FAILED=0
LAST_RC=0   # Exit status of the last run_cli call

# Validate required inputs.
: "${OLD_CLI:?need OLD_CLI}"; : "${NEW_CLI:?need NEW_CLI}"
: "${CFG_BASE:?need CFG_BASE}"; : "${CFG_PERBLOB:?need CFG_PERBLOB}"
for f in "$OLD_CLI" "$NEW_CLI" "$CFG_BASE" "$CFG_PERBLOB"; do
  [[ -e "$f" ]] || die "not found: $f"
done

# Both clients must verify checksums on reads. This replaces bytewise comparisons
# with bench --verify and lets the test detect corrupt data.
for cfg in "$CFG_BASE" "$CFG_PERBLOB"; do
  if grep -qE '^\s*enable_checksum_on_read\s*=\s*false' "$cfg"; then
    die "$cfg sets enable_checksum_on_read=false. This test requires read checksums."
  fi
  # Phases 2, 3, and 5 need immediate overwrites. Until a blob reaches the configured age,
  # writes return kBlobAlreadyExists. Set overwrite_existing_after to 0s for this test.
  if grep -qE '^\s*overwrite_existing_after\s*=\s*"?0s"?' "$cfg"; then :; else
    warn "Set overwrite_existing_after to \"0s\" in $cfg or phases 2, 3, and 5 may skip overwrites of recent blobs."
  fi
done

# Defaults for optional settings
TABLE="${TABLE:-test4}"
RUN_TAG="${RUN_TAG:-$(date +%s)}"
BS="${BS:-450952}"
TREES="${TREES:-100}"
TREE_DEPTH="${TREE_DEPTH:-10}"
BATCH="${BATCH:-32}"
COROUTINES="${COROUTINES:-4}"
THREADS="${THREADS:-16}"
SAMPLE_KEYS="${SAMPLE_KEYS:-5}"
LIST_LIMIT="${LIST_LIMIT:-500}"   # Limit kvcache-list output when checking implicit placement.
PHASES="${PHASES:-0 1 2 3 4 5 6}"
DRY_RUN="${DRY_RUN:-0}"
LOG_DIR="${LOG_DIR:-./per_blob_ec_logs}"
ALLOW_ANY_TABLE="${ALLOW_ANY_TABLE:-0}"
CR_CHAIN_TABLE="${CR_CHAIN_TABLE:-}"
EC_CHAIN_TABLES="${EC_CHAIN_TABLES:-}"

mkdir -p "$LOG_DIR"

# Give each phase a separate data set.
P1="up${RUN_TAG}p1"   # Phase 1: old client writes
P2="up${RUN_TAG}p2"   # Phase 2: new client writes with per-blob placement off
P3="up${RUN_TAG}p3"   # Phase 3: new client writes with per-blob placement on
P4="up${RUN_TAG}p4"   # Phase 4: new client writes implicit data, old client deletes it
P5="up${RUN_TAG}p5"   # Phase 5: new client overwrites per-blob data with implicit data, old client reads it
ALL_PREFIXES=("$P1" "$P2" "$P3" "$P4" "$P5")
# Scan all five prefixes together using their common stem.
STEM="up${RUN_TAG}p"

ALLOW_ARG=""
[[ "$ALLOW_ANY_TABLE" == "1" ]] && ALLOW_ARG="--dangerous_allow_any_table"

# Preload jemalloc if available.
_jemalloc_so="${JEMALLOC_SO:-build/third_party/jemalloc/lib/libjemalloc.so.2}"
if [[ -f "$_jemalloc_so" ]]; then
  export LD_PRELOAD="${LD_PRELOAD:+$LD_PRELOAD:}$_jemalloc_so"
fi

# ---------------------------------------------------------------------------
# run_cli <bin> <cfg> <tag> <subcommand...>
# Assemble the command and log its output to both the console and disk.
# Return the admin_cli exit status. A dry run only prints the command.
# ---------------------------------------------------------------------------
run_cli() {
  local bin="$1" cfg="$2" tag="$3"; shift 3
  local subcmd="$*"
  # The old client's --verify reports false failures for block sizes unaligned to 4 KiB.
  if [[ "$bin" == "$OLD_CLI" && "$subcmd" == *"--verify"* ]]; then
    subcmd=${subcmd//--verify/}
    warn "Removed --verify for the old client. Use the new client to verify contents."
  fi
  local logf="$LOG_DIR/${RUN_TAG}.${tag}.log"
  local logcfg="INFO:normal; normal=file:path=${logf}.adminlog,async=true,rotate=true,max_file_size=52428800,max_files=3"
  log_cmd "$bin" "$cfg" "$tag" "$subcmd"
  if [[ "$DRY_RUN" == "1" ]]; then
    return 0
  fi
  "$bin" -cfg "$cfg" --config.log="$logcfg" "$subcmd" 2>&1 | tee "$logf"
  LAST_RC="${PIPESTATUS[0]}"   # Save the status for assert_* checks.
  return "$LAST_RC"
}

# Capture stdout for parsing instead of streaming it through tee.
# Usage: out=$(capture_cli bin cfg tag "subcmd")
capture_cli() {
  local bin="$1" cfg="$2" tag="$3"; shift 3
  local subcmd="$*"
  log_cmd "$bin" "$cfg" "$tag" "$subcmd"
  if [[ "$DRY_RUN" == "1" ]]; then
    echo ""; return 0
  fi
  # Use a file handler so logs stay out of the parsed stdout stream.
  # The application registers file and eventlog handlers only.
  local logf="$LOG_DIR/${RUN_TAG}.${tag}.adminlog"
  "$bin" -cfg "$cfg" \
    --config.log="WARN:normal; normal=file:path=${logf},async=false" \
    "$subcmd" 2>>"$LOG_DIR/${RUN_TAG}.${tag}.stderr"
}

# Build the benchmark command.
bench_cmd() {  # <prefix> <rw> [extra...]
  local prefix="$1" rw="$2"; shift 2
  echo "kvcache-bench --table $TABLE --prefix $prefix --trees $TREES --tree_depth $TREE_DEPTH" \
       "--rw $rw --bs $BS --batch $BATCH --coroutines $COROUTINES --threads $THREADS" \
       "$ALLOW_ARG $*"
}

# Parse the benchmark summary: "--- summary: N ops, N not_found, ... ---".
# Require a zero exit status, no fatal markers, and zero not_found and errors counts.
# With enable_checksum_on_read=true, mismatches against the stored meta.checksum
# produce kChecksumMismatch and an error count or a nonzero exit status.
# Stop on failure and show the admin_cli log supplied as the second argument to fail.
assert_bench_clean() {  # <logfile> <what>
  local logf="$1" what="$2"
  [[ "$DRY_RUN" == "1" ]] && return 0
  # 1) Check the exit status.
  if [[ "${LAST_RC:-0}" != "0" ]]; then
    fail "$what: admin_cli exited with status $LAST_RC" "$logf"
  fi
  # 2) Check for fatal markers even if the summary does not count them.
  local marker; marker=$(grep -iE 'ChecksumMismatch|Encounter error|FATAL|uncaught exception' "$logf" 2>/dev/null | head -3)
  if [[ -n "$marker" ]]; then
    fail "$what: failure marker found: $marker" "$logf"
  fi
  # 3) Check not_found and errors in the summary.
  local line; line=$(grep -- '--- summary:' "$logf" | tail -1)
  if [[ -z "$line" ]]; then fail "$what: missing summary line" "$logf"; fi
  local nf err; nf=$(sed -n 's/.* \([0-9]*\) not_found.*/\1/p' <<<"$line")
  err=$(sed -n 's/.* \([0-9]*\) errors.*/\1/p' <<<"$line")
  if [[ "${nf:-0}" == "0" && "${err:-0}" == "0" ]]; then
    ok "$what  ($line)"
  else
    fail "$what  not_found=$nf errors=$err  ($line)" "$logf"
  fi
}

# ---------------------------------------------------------------------------
# Compute the chunk ID range.
#   Prefix the bytes of the physical key (TABLE:logicalKey) with a one-byte type.
#   Hex types: 10=Data 11=Meta 12=Gc 13=ECFragment
#   Return the hexadecimal begin and end arguments for query-chunks.
#   Increment the prefix to get the exclusive upper bound of [begin, end).
# ---------------------------------------------------------------------------
chunk_range_hex() {  # <type_hex> <body_string>  -> "begin_hex end_hex"
  python3 - "$1" "$2" <<'PY'
import sys
t, body = sys.argv[1], sys.argv[2].encode()
begin = t + body.hex()
# Increment the last byte with carry to get the exclusive upper bound.
b = bytearray(body)
i = len(b) - 1
while i >= 0 and b[i] == 0xff:
    b[i] = 0; i -= 1
if i < 0:
    end = chr(int(t,16)+1).encode().hex().rjust(2,'0')  # Fall back to the next type boundary.
else:
    b[i] += 1
    end = t + bytes(b).hex()
print(begin, end)
PY
}

# ---------------------------------------------------------------------------
# Phase 0: Check that each prefix starts empty using the new client.
# ---------------------------------------------------------------------------
phase0() {
  hdr "Phase 0  Check that the new client lists zero blobs"
  for p in "${ALL_PREFIXES[@]}"; do
    local out; out=$(capture_cli "$NEW_CLI" "$CFG_BASE" "p0.$p" "kvcache-list --table $TABLE --prefix $p --limit 10")
    echo "$out"
    if [[ "$DRY_RUN" == "1" ]]; then continue; fi
    if grep -qE -- '--- 0 blobs listed' <<<"$out"; then ok "Empty prefix: $p"; else fail "Prefix $p already contains data. Clean it up or change RUN_TAG."; fi
  done
}

# ---------------------------------------------------------------------------
# Phase 1: Check backward compatibility.
# ---------------------------------------------------------------------------
phase1() {
  hdr "Phase 1  Old client writes, new client reads (backward compatibility)"
  # The old client's --verify uses the second half of a repeating 4 KiB buffer,
  # causing false failures when the block size is unaligned. Both clients use the same
  # seed, fill algorithm, and makeKey, so the new client can validate the old data.
  run_cli "$OLD_CLI" "$CFG_BASE" "p1.write" "$(bench_cmd "$P1" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p1.write.log" "Old client writes P1"

  run_cli "$NEW_CLI" "$CFG_BASE" "p1.read" "$(bench_cmd "$P1" read)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p1.read.log" "New client verifies P1 data from the old client"

  # All existing EC data should use implicit placement.
  local out; out=$(capture_cli "$NEW_CLI" "$CFG_BASE" "p1.list" "kvcache-list --table $TABLE --prefix $P1 --limit $LIST_LIMIT")
  assert_ec_mode_all_impl "$out" "P1 data from the old client should use implicit placement"
}

# Check the EC_GROUP column for implicit placement, ignoring CR rows marked '-'.
assert_ec_mode_all_impl() {  # <list_output> <what>
  local out="$1" what="$2"
  [[ "$DRY_RUN" == "1" ]] && return 0
  # Columns: BLOB_KEY TYPE LENGTH CHAIN_ID MATCH EC_GROUP EC_NEW_WRITE ACCESS#
  local ecn impln bad
  ecn=$(awk 'NR>1 && $2=="EC"{n++} END{print n+0}' <<<"$out")
  impln=$(awk 'NR>1 && $2=="EC" && $6=="impl"{n++} END{print n+0}' <<<"$out")
  bad=$(awk 'NR>1 && $2=="EC" && $6!="impl" && $6!="-" {print}' <<<"$out")
  log "  $what: EC blob=$ecn, impl=$impln"
  if [[ -z "$bad" ]]; then ok "$what"; else printf '%s\n' "$bad" >&2; fail "$what: unexpected EC placement in the rows above"; fi
}

# ---------------------------------------------------------------------------
# Phase 2: Test forward compatibility with per-blob placement off.
# ---------------------------------------------------------------------------
phase2() {
  hdr "Phase 2  New client writes and overwrites with per-blob placement off, old client reads"
  run_cli "$NEW_CLI" "$CFG_BASE" "p2.write" "$(bench_cmd "$P2" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p2.write.log" "New client writes P2 with per-blob placement off"

  # Overwrite the old client's Phase 1 data using the same keys.
  run_cli "$NEW_CLI" "$CFG_BASE" "p2.overwrite" "$(bench_cmd "$P1" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p2.overwrite.log" "New client overwrites P1"

  run_cli "$OLD_CLI" "$CFG_BASE" "p2.read" "$(bench_cmd "$P2" read)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p2.read.log" "Old client reads P2"
  run_cli "$OLD_CLI" "$CFG_BASE" "p2.read1" "$(bench_cmd "$P1" read)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p2.read1.log" "Old client reads P1 after overwrite"

  # Have the new client verify the contents of P2 on read.
  run_cli "$NEW_CLI" "$CFG_BASE" "p2.newread" "$(bench_cmd "$P2" read)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p2.newread.log" "New client verifies P2 contents"

  local out; out=$(capture_cli "$NEW_CLI" "$CFG_BASE" "p2.list" "kvcache-list --table $TABLE --prefix $P2 --limit $LIST_LIMIT")
  assert_ec_mode_all_impl "$out" "P2 should use implicit placement with per-blob placement off"
}

# ---------------------------------------------------------------------------
# Phase 3: Check per-blob placement, distribution, detailed lookups, overwrites, and reads.
# ---------------------------------------------------------------------------
phase3() {
  hdr "Phase 3  New client writes with per-blob placement on and checks distribution"
  run_cli "$NEW_CLI" "$CFG_PERBLOB" "p3.write" "$(bench_cmd "$P3" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p3.write.log" "New client writes P3 with per-blob placement on"

  # Save the listing to a file and summarize placement and EC_NEW_WRITE matches.
  hdr "Phase 3  Distribution for manual review"
  local listf="$LOG_DIR/${RUN_TAG}.p3.list.out"
  capture_cli "$NEW_CLI" "$CFG_PERBLOB" "p3.list" "kvcache-list --table $TABLE --prefix $P3 --limit 100000" > "$listf"
  if [[ "$DRY_RUN" != "1" ]]; then
    # Count entries by EC_GROUP and EC_NEW_WRITE.
    log "EC_GROUP distribution:"
    awk 'NR>1 && $2=="EC"{c[$6]++} END{for(k in c) printf "    %-14s %d\n", k, c[k]}' "$listf"
    log "EC_NEW_WRITE distribution (Y = matches expected placement):"
    awk 'NR>1 && $2=="EC"{m[$7]++} END{for(k in m) printf "    %-4s %d\n", k, m[k]}' "$listf"
    local total perblob badmatch
    total=$(awk 'NR>1 && $2=="EC"{n++} END{print n+0}' "$listf")
    perblob=$(awk 'NR>1 && $2=="EC" && $6 ~ /^g[0-9]/{n++} END{print n+0}' "$listf")
    badmatch=$(awk 'NR>1 && $2=="EC" && $7!="Y" && $7!="-"{n++} END{print n+0}' "$listf")
    log "EC blobs=$total, per-blob(g*)=$perblob, implicit=$((total-perblob))"
    if [[ "$badmatch" == "0" ]]; then ok "All blobs match the write policy and expected group"; else fail "$badmatch blobs have a write policy or group mismatch"; fi
    if [[ "$perblob" -gt 0 ]]; then ok "Per-blob placement is active"; else warn "No blobs use per-blob placement. Check ratio and enabled in CFG_PERBLOB."; fi
  fi

  # Sample get --detail to check per-blob mode, fragment presence, and newWriteMatch.
  hdr "Phase 3  Sample get --detail results"
  sample_get_detail "$NEW_CLI" "$CFG_PERBLOB" "$P3" "p3.detail" "expect-perblob"

  # Check random reads, overwrites, and sequential reads.
  run_cli "$NEW_CLI" "$CFG_PERBLOB" "p3.randread" "$(bench_cmd "$P3" randread)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p3.randread.log" "Verify P3 random reads"
  run_cli "$NEW_CLI" "$CFG_PERBLOB" "p3.overwrite" "$(bench_cmd "$P3" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p3.overwrite.log" "Overwrite P3 with per-blob placement on"
  run_cli "$NEW_CLI" "$CFG_PERBLOB" "p3.read" "$(bench_cmd "$P3" read)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p3.read.log" "Read P3 after overwrite"

  # Never read P3 with the old client. It ignores meta.ec_groups and looks for fragments
  # on the implicit CrEcMapping chains. It may conclude that the blob is unrecoverable
  # and call cleanupUnrecoverableBlob in KvCacheRead.cc, deleting the metadata and
  # orphaning the actual fragments on the per-blob EC chains.
}

# Run get --detail on the first N keys. Pass expect-perblob for extra checks.
sample_get_detail() {  # <bin> <cfg> <prefix> <tag> [expect-perblob]
  local bin="$1" cfg="$2" prefix="$3" tag="$4" expect="${5:-}"
  [[ "$DRY_RUN" == "1" ]] && { log "(dry-run) Skipping sample lookups"; return 0; }
  local out; out=$(capture_cli "$bin" "$cfg" "$tag.list" "kvcache-list --table $TABLE --prefix $prefix --limit $SAMPLE_KEYS")
  local keys; keys=$(awk 'NR>1 && $1 ~ /@/ {print $1}' <<<"$out" | head -n "$SAMPLE_KEYS")
  if [[ -z "$keys" ]]; then warn "$tag: no keys to sample"; return; fi
  local k det
  while IFS= read -r k; do
    [[ -z "$k" ]] && continue
    det=$(capture_cli "$bin" "$cfg" "$tag" "kvcache-get --table $TABLE --blob-key $k --detail")
    echo "----- get --detail $k -----"; echo "$det"
    if [[ "$expect" == "expect-perblob" ]]; then
      if grep -q 'mode:.*per-blob' <<<"$det"; then
        if grep -qE 'newWriteMatch:\s*(yes|Y)' <<<"$det"; then ok "$k per-blob & newWriteMatch"; else
          # Implicit placement is valid when the ratio is below 1.
          if grep -q 'mode:.*implicit' <<<"$det"; then ok "$k implicit (outside the configured ratio)"; else fail "$k uses per-blob placement but newWriteMatch is not Y. Check the selected group."; fi
        fi
      elif grep -q 'mode:.*implicit' <<<"$det"; then ok "$k implicit (outside the configured ratio)"; fi
      if grep -qE 'EXISTS.*\bno\b' <<<"$det" && grep -qE 'EC Fragments' <<<"$det"; then
        warn "$k has fragments with EXISTS=no. Check whether reconstruction is expected."
      fi
    fi
  done <<<"$keys"
}

# ---------------------------------------------------------------------------
# Phase 4: Test forward compatibility for deletions.
# Check that the old client can delete implicit data written by the new client.
# Phase 6 checks the underlying chains for leftover P4 chunks.
# ---------------------------------------------------------------------------
phase4() {
  hdr "Phase 4  New client writes implicit data, old client deletes it"
  run_cli "$NEW_CLI" "$CFG_BASE" "p4.write" "$(bench_cmd "$P4" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p4.write.log" "New client writes P4 with per-blob placement off"

  # The old client supports force-clean for implicit data.
  run_cli "$OLD_CLI" "$CFG_BASE" "p4.del" "kvcache-force-clean --table $TABLE --prefix $P4 --yes"
  if [[ "$DRY_RUN" != "1" && "${LAST_RC:-0}" != "0" ]]; then
    fail "Old client failed to delete P4 (exit status $LAST_RC)" "$LOG_DIR/${RUN_TAG}.p4.del.log"
  fi

  # The new client should now list zero blobs for P4.
  local out; out=$(capture_cli "$NEW_CLI" "$CFG_BASE" "p4.list" "kvcache-list --table $TABLE --prefix $P4 --limit 100")
  if [[ "$DRY_RUN" == "1" ]]; then return 0; fi
  if grep -qE -- '--- 0 blobs listed' <<<"$out"; then
    ok "P4 listing is empty after deletion by the old client. Phase 6 will check the underlying chunks."
  else
    fail "P4 still contains blobs after deletion by the old client" "$LOG_DIR/${RUN_TAG}.p4.list.adminlog"
  fi
}

# ---------------------------------------------------------------------------
# Phase 5: Check rollback compatibility.
# An implicit overwrite should clear ec_groups and restore implicit placement,
# allowing the old client to read the data using CrEcMapping alone.
# ---------------------------------------------------------------------------
phase5() {
  hdr "Phase 5  New client overwrites per-blob data with implicit data, old client reads it"
  run_cli "$NEW_CLI" "$CFG_PERBLOB" "p5.write" "$(bench_cmd "$P5" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p5.write.log" "New client writes P5 with per-blob placement on"

  # Check for per-blob data before overwriting it so the test actually exercises rollback.
  if [[ "$DRY_RUN" != "1" ]]; then
    local pre; pre=$(capture_cli "$NEW_CLI" "$CFG_PERBLOB" "p5.list_pre" "kvcache-list --table $TABLE --prefix $P5 --limit $LIST_LIMIT")
    local pb; pb=$(awk 'NR>1 && $2=="EC" && $6 ~ /^g[0-9]/{n++} END{print n+0}' <<<"$pre")
    if [[ "${pb:-0}" -gt 0 ]]; then ok "P5 contains $pb blobs with per-blob placement"; else warn "P5 has no per-blob data to exercise rollback. Check the ratio in CFG_PERBLOB."; fi
  fi

  # Disable per-blob placement and overwrite the same keys with the new client.
  run_cli "$NEW_CLI" "$CFG_BASE" "p5.overwrite" "$(bench_cmd "$P5" write)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p5.overwrite.log" "New client overwrites P5 with per-blob placement off"

  # All overwritten blobs should now use implicit placement.
  local out; out=$(capture_cli "$NEW_CLI" "$CFG_BASE" "p5.list" "kvcache-list --table $TABLE --prefix $P5 --limit $LIST_LIMIT")
  assert_ec_mode_all_impl "$out" "P5 should return to implicit placement after overwrite"

  # The old client should find every P5 key and verify checksums on read.
  run_cli "$OLD_CLI" "$CFG_BASE" "p5.oldread" "$(bench_cmd "$P5" read)"
  assert_bench_clean "$LOG_DIR/${RUN_TAG}.p5.oldread.log" "Old client reads P5 after overwrite"
}

# ---------------------------------------------------------------------------
# Phase 6: Delete blobs and scan all chains for leftover chunks.
# ---------------------------------------------------------------------------
phase6() {
  hdr "Phase 6  Delete blobs and scan all chains for leftover chunks"

  # Record the EC chains for a sample of P3 fragments before deletion for manual review.
  hdr "Phase 6  Sample P3 fragment placement before deletion"
  sample_get_detail "$NEW_CLI" "$CFG_PERBLOB" "$P3" "p6.pre"

  # First verify that the scan finds existing chunks. An incorrect range or chain list
  # could otherwise make the cleanup check pass even if chunks remained.
  hdr "Phase 6  Validate the scan range by finding chunks before deletion"
  bottom_scan_all pre

  # Count blobs in a dry run.
  for p in "${ALL_PREFIXES[@]}"; do
    run_cli "$NEW_CLI" "$CFG_PERBLOB" "p6.count.$p" "kvcache-force-clean --table $TABLE --prefix $p --dry-run"
  done
  # Delete the blobs.
  for p in "${ALL_PREFIXES[@]}"; do
    run_cli "$NEW_CLI" "$CFG_PERBLOB" "p6.clean.$p" "kvcache-force-clean --table $TABLE --prefix $p --yes"
  done

  # Verify that each listing is empty.
  hdr "Phase 6  Verify empty blob listings"
  for p in "${ALL_PREFIXES[@]}"; do
    local out; out=$(capture_cli "$NEW_CLI" "$CFG_PERBLOB" "p6.list.$p" "kvcache-list --table $TABLE --prefix $p --limit 100")
    if [[ "$DRY_RUN" == "1" ]]; then continue; fi
    if grep -qE -- '--- 0 blobs listed' <<<"$out"; then ok "Empty listing: $p"; else fail "Blobs remain under prefix $p" "$LOG_DIR/${RUN_TAG}.p6.list.$p.adminlog"; fi
  done

  # Repeat the scan after deletion. All relevant chains should be empty.
  hdr "Phase 6  Check for leftover chunks after deletion"
  bottom_scan_all post
}

# ---------------------------------------------------------------------------
# Scan underlying chunks with bottom_scan_all <mode>.
#   pre: Expect grand_total > 0 to validate the scan range and chain list.
#   post: Fail if any chunks remain after deletion.
#   query-chunks --raw -t <ctid> scans every chain in the table.
#   Scan once per chunk type (10/11/12/13) using the shared STEM for P1 through P5.
#   Set SCAN_CHAINS="id1 id2 ..." to pass specific chains with -c instead.
# ---------------------------------------------------------------------------
bottom_scan_all() {
  local mode="$1"
  if [[ -z "$CR_CHAIN_TABLE" ]]; then warn "CR_CHAIN_TABLE is unset. Skipping the CR chain scan."; fi
  if [[ -z "$EC_CHAIN_TABLES" ]]; then warn "EC_CHAIN_TABLES is unset. Skipping the EC chain scan."; fi

  local -a tables=()
  [[ -n "$CR_CHAIN_TABLE" ]] && tables+=("$CR_CHAIN_TABLE")
  for t in $EC_CHAIN_TABLES; do tables+=("$t"); done

  local body="${TABLE}:${STEM}"
  local grand_total=0
  for ctid in "${tables[@]}"; do
    # Scan the entire table (-t) unless SCAN_CHAINS provides an explicit list (-c).
    local chainSel
    if [[ -n "${SCAN_CHAINS:-}" ]]; then
      chainSel="-c $SCAN_CHAINS"
      log "Scanning selected chains (SCAN_CHAINS): $SCAN_CHAINS"
    else
      chainSel="-t $ctid"
    fi

    if [[ "$DRY_RUN" == "1" ]]; then
      local r; r=$(chunk_range_hex 11 "$body")
      log "(dry-run/$mode) query-chunks --raw $chainSel --begin ${r%% *} --end ${r##* } --batch-size 1000"
      continue
    fi
    hdr "Phase 6  [$mode] Scanning chain table $ctid (query-chunks --raw $chainSel)"

    # Each scan returns <chainId> <chunkId> pairs. Match the common STEM for this run.
    local residue_file="$LOG_DIR/${RUN_TAG}.scan.${mode}.${ctid}.txt"; : > "$residue_file"
    local t label range begin end out hits hitcount=0
    for t in 10 11 12 13; do
      case "$t" in 10) label=Data;; 11) label=Meta;; 12) label=Gc;; 13) label=ECFrag;; esac
      range=$(chunk_range_hex "$t" "$body"); begin=${range%% *}; end=${range##* }
      out=$(capture_cli "$NEW_CLI" "$CFG_PERBLOB" "p6.scan.$mode.$ctid.$t" \
              "query-chunks --raw $chainSel --begin $begin --end $end --batch-size 1000")
      hits=$(grep -F "$STEM" <<<"$out")
      local n=0; [[ -n "$hits" ]] && n=$(grep -c . <<<"$hits")
      hitcount=$((hitcount + n))
      if [[ "$n" -gt 0 ]]; then printf '%s\n' "$hits" >> "$residue_file"; fi
      if [[ "$mode" == "post" && "$n" -gt 0 ]]; then
        log "  [$label] Found $n leftover chunks:"; sed 's/^/      /' <<<"$hits"
      else
        log "  [$label] Found $n chunks"
      fi
    done
    grand_total=$((grand_total + hitcount))

    if [[ "$mode" == "post" ]]; then
      if [[ "$hitcount" -eq 0 ]]; then ok "Chain table $ctid is empty for this run"; else fail "Chain table $ctid has $hitcount leftover chunks. See $residue_file."; fi
    else
      log "Chain table $ctid has $hitcount chunks before deletion. See $residue_file."
    fi
  done

  [[ "$DRY_RUN" == "1" ]] && return 0
  if [[ "$mode" == "pre" ]]; then
    if [[ "$grand_total" -gt 0 ]]; then
      ok "Found $grand_total chunks before deletion. The scan covers the test data."
    else
      fail "No chunks found before deletion. Verify the chunk ID range and chain list before checking cleanup."
    fi
  fi
}

# ---------------------------------------------------------------------------
# Run the selected phases.
# ---------------------------------------------------------------------------
hdr "Per-blob EC upgrade test  RUN_TAG=$RUN_TAG  table=$TABLE"
log "OLD_CLI=$OLD_CLI"
log "NEW_CLI=$NEW_CLI"
log "CFG_BASE=$CFG_BASE  CFG_PERBLOB=$CFG_PERBLOB"
log "bs=$BS trees=$TREES depth=$TREE_DEPTH (keys=$((TREES*TREE_DEPTH))) batch=$BATCH coro=$COROUTINES threads=$THREADS"
log "prefixes: P1=$P1 P2=$P2 P3=$P3"
log "phases: $PHASES  dry_run=$DRY_RUN  logs=$LOG_DIR"
[[ "$DRY_RUN" == "1" ]] && warn "DRY_RUN=1: printing commands without executing them"

for ph in $PHASES; do
  case "$ph" in
    0) phase0 ;;
    1) phase1 ;;
    2) phase2 ;;
    3) phase3 ;;
    4) phase4 ;;
    5) phase5 ;;
    6) phase6 ;;
    *) warn "Unknown phase: $ph" ;;
  esac
done

hdr "Finished"
if [[ "$FAILED" == "0" ]]; then
  ok "All assertions passed"
  exit 0
else
  fail "Some assertions failed. See the FAIL lines above and logs in $LOG_DIR."
  exit 1
fi
