# 实时 resync 元数据分页

`Engine::query_sync_chunk_page` 为一次调用提供协调后的 committed / writing
元数据视图。目标端用它确定完整覆盖的区间，源端用同一接口在该区间内继续分页。
接口只返回 chunk ID 和 `chain_ver`、`chunk_ver`、`checksum`、`uncommitted`。

## 请求和结果

```rust
fn query_sync_chunk_page(
    &self,
    prefix: &[u8],
    begin: &SyncChunkBoundary,
    upper_bound: &SyncChunkBoundary,
    max_committed: u64,
) -> Result<SyncChunkPage>;

pub enum SyncChunkBoundary {
    Start,
    ChunkId(Bytes),
    End,
}

pub struct SyncChunkMeta {
    pub chain_ver: u32,
    pub chunk_ver: u32,
    pub checksum: u32,
    pub uncommitted: bool,
}

pub struct SyncChunkPage {
    pub entries: Vec<(Bytes, SyncChunkMeta)>,
    pub covered_end: SyncChunkBoundary,
    pub reached_upper_bound: bool,
}
```

- `prefix` 必须恰好是 engine 配置的 `prefix_len` 字节。
- **结果 ID 和 `ChunkId` 边界均不包含 `prefix`。** 例如存储 ID 为
  `[0x12, 0x34, 0xff, 0x00]`、prefix 为 `[0x12, 0x34]` 时，返回的 ID 是
  `[0xff, 0x00]`。重新调用普通读写接口时应拼接当地 prefix。
- `Start` 位于所有 ID 之前，`End` 位于所有 ID 之后。二者有独立标签，
  不占用合法 ID；`ChunkId([])` 是合法的空逻辑 ID，与 `Start` 不同。
- `begin` 包含、`upper_bound` 排除。`begin > upper_bound` 是参数错误。
  二者相等时返回空页、`covered_end = upper_bound`、`reached_upper_bound = true`。
- `max_committed = M` 必须大于零，包括空范围请求。**M 只限制 committed
  记录数，合并 writing 后 `entries.len()` 可以超过 M。**
- `entries` 按下述顺序排列，完整表示本次视图中的 `[begin, covered_end)`。
  每个 ID 最多出现一次，writing 元数据覆盖同 ID 的 committed 元数据。
- `covered_end` 是下一页的包含式起点；`reached_upper_bound` 表示已完整覆盖
  请求范围。非结束页的边界严格前进。最后一页也可能有 M 条 committed 记录。

## 排序与可跨副本的 cursor

逻辑 ID 按 V6 committed key 的原生顺序比较。ID 已去掉 namespace prefix，
所以第一个字节就是编码标志：`>= 0x80` 时，该字节减去 `0x80`，后续字节原样；
否则所有字节取反。`compare_sync_chunk_ids` 直接复用 metadata 键的编码规则。

因此，**空 ID 最先，新区域整体按原始字节序升序排列，最后是旧区域**。旧区域
保留原取反字节序：首个不同字节较大的 ID 先出现，但完整前缀仍排在扩展 ID 前。
旧区域的顺序不等于原始 ID 的严格降序。所有返回 ID 都是原始 ID，上层无需取反。

例如，以下 ID 按扫描顺序排列（用十六进制显示）：

```text
[] < [80] < [80 00] < [80 ff] < [81] < [ff] < [ff 00] < [ff ff]
   < [7f] < [7f ff] < [7f 00] < [00] < [00 ff] < [00 00]
```

committed 扫描、writing 过滤与排序、区间比较都使用此规则，支持任意长度、
前缀关系及 `0x00` / `0xff`。无需对固定长度整数加一或减一。
普通 `query_chunks` 禁止一个范围跨新旧区域；这个限制不适用于 resync 页面。
resync 的 `Start` / `End` 以及 ID 边界统一使用上述顺序，可以完整遍历两个区域。

cursor 仅包含逻辑 ID 或首尾标签，不包含 RocksDB key、当地 prefix、target 标识或
迭代器状态。因此目标端返回的边界可以直接作为源端的边界，即使双方当地 prefix
不同，但双方必须采用相同的 V6 排序规则，不能和旧版本的分页顺序混用。边界 ID
随后被删除，仍可从该位置继续扫描；边界不要求指向当前存在的记录。数据库的
`prefix_len` 固定并在打开时校验；不同副本可以分别使用不同的固定长度。

## 页边界与 writing 合并

每次调用最多读取请求范围内的 M+1 条 committed 记录：

1. 如果发现第 M+1 条，其逻辑 ID 成为 `covered_end`。该条仅用于确定边界，
   不进入本页；相同 ID 的 writing 条目也留给下一页。
2. 如果已到请求范围末尾，`covered_end = upper_bound`，保留剩余 committed 记录。
3. 合并 `[begin, covered_end)` 内的 writing 快照，加入 writing-only 条目并覆盖
   同 ID 的 committed 元数据。

committed 为零时仍覆盖整个剩余区间并返回其中的 writing。`abort=true` 的遗留
writing 和未提交删除都参与扫描，后者仍作为 `uncommitted=true` 的条目返回。
checksum 和版本号直接沿用当前元数据的含义；本接口不额外引入删除标志。

## 并发、生命周期与开销

每页先持有相应 prefix 的 writing-list 锁，复制请求范围内 writing 的精简字段，
并在锁内实际建立 committed RocksDB iterator / 读取视图，再释放锁并扫描。
这一顺序保证 commit 后从 writing-list 移除的记录不会因为旧 committed 视图
与新 writing-list 的组合而同时缺席。边界确定后才过滤已复制的 writing 条目。

每次调用都建立新视图，无长期扫描 session，不跨 RPC 保留锁、iterator 或快照。
相同参数重试可能返回不同内容或边界；跨页不保证全局快照。已完成区间内后来新增的
记录由上层正常复制路径处理。

第一版每页遍历该 prefix 的 writing-list，扫描成本为 `O(W)`，writing 临时空间
最多为 `O(W)`，其中 W 为该 prefix 的 writing 条目数。第一版 committed 仍按条完整
反序列化 `ChunkMeta` 并立即投影，不先构建完整元数据数组；跳过无关字段的专用解析器
可作为后续优化。writing 直接投影，不 clone 完整 `ChunkMeta`。
结果不包含数据位置、长度、请求信息、内联数据、fragment checksum 或访问时间，
也不加载 `access_timestamp` / `access_count`。没有新增写入时维护的持久化索引。

iterator 与反序列化失败正常返回错误，不作为 EOF 或成功的部分结果返回。

## Rust 调用示例

以下函数可以扫描整个 prefix，也可以扫描目标端返回的一个区间。回调在页面释放前
消费元数据，并接收该页的完整覆盖区间。

```rust
use chunk_engine::{Engine, Result, SyncChunkBoundary, SyncChunkPage};

fn scan_range(
    engine: &Engine,
    prefix: &[u8],
    mut begin: SyncChunkBoundary,
    upper_bound: SyncChunkBoundary,
    max_committed: u64,
    mut consume: impl FnMut(&SyncChunkBoundary, &SyncChunkPage) -> Result<()>,
) -> Result<()> {
    loop {
        let page = engine.query_sync_chunk_page(
            prefix, &begin, &upper_bound, max_committed,
        )?;
        consume(&begin, &page)?;
        if page.reached_upper_bound {
            return Ok(());
        }
        begin = page.covered_end;
    }
}

fn resync_example(
    target: &Engine,
    source: &Engine,
    target_prefix: &[u8],
    source_prefix: &[u8],
) -> Result<()> {
    let mut begin = SyncChunkBoundary::Start;
    loop {
        let target_page = target.query_sync_chunk_page(
            target_prefix, &begin, &SyncChunkBoundary::End, 1024,
        )?;
        scan_range(
            source,
            source_prefix,
            begin.clone(),
            target_page.covered_end.clone(),
            256,
            |source_begin, source_page| {
                // 比较 source_page 与 target_page 中落在
                // [source_begin, source_page.covered_end) 的条目并完成同步。
                // 此处接入后续 3FS RPC / ResyncWorker 逻辑。
                let _ = (source_begin, source_page, &target_page.entries);
                Ok(())
            },
        )?;
        if target_page.reached_upper_bound {
            return Ok(());
        }
        begin = target_page.covered_end;
    }
}
```

## CXX 调用示例

接口位于 `hf3fs::chunk_engine` namespace。新增的同步类型独立于现有 `RawMeta`。
`RawSyncChunkBoundaryKind` 取值为 `Start=0`、`ChunkId=1`、`End=2`，底层类型为
`uint8_t`。`Start` / `End` 的 `chunk_id` 必须为空；未知 kind 返回参数错误。

`query_raw_sync_chunk_page` 每次先清空 `error`；成功时保持为空，失败时写入错误信息。
**必须先检查 `error`，再消费结果。** 出错时返回的空占位页不是完成页。
`chunk_id(i)` 是借用切片，仅在页存活时有效，且要求 `i < len()`；`chunk_meta(i)`
与 `covered_end()` 按值返回，后者拥有 ID 数据，可以在销毁该页后继续使用。

```cpp
#include "chunk_engine/src/cxx.rs.h"
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

namespace ce = hf3fs::chunk_engine;

void scan_sync_range(const ce::Engine& engine,
                     rust::Slice<const std::uint8_t> prefix,
                     ce::RawSyncChunkBoundary begin,
                     const ce::RawSyncChunkBoundary& upper_bound) {
  for (;;) {
    std::string error;
    auto page = engine.query_raw_sync_chunk_page(
        prefix, begin, upper_bound, 256, error);
    if (!error.empty()) {
      throw std::runtime_error(error);
    }
    for (std::size_t i = 0; i < page->len(); ++i) {
      auto id = page->chunk_id(i);  // 不包含 prefix；需要保留时自行复制。
      auto meta = page->chunk_meta(i);
      // 使用 id、meta.chain_ver、meta.chunk_ver、meta.checksum、meta.uncommitted。
      (void)id;
      (void)meta;
    }
    auto next = page->covered_end();  // 拥有数据。
    if (page->reached_upper_bound()) {
      return;
    }
    begin = std::move(next);
  }
}

void scan_entire_prefix(const ce::Engine& engine,
                        rust::Slice<const std::uint8_t> prefix) {
  ce::RawSyncChunkBoundary begin{ce::RawSyncChunkBoundaryKind::Start, {}};
  ce::RawSyncChunkBoundary end{ce::RawSyncChunkBoundaryKind::End, {}};
  scan_sync_range(engine, prefix, std::move(begin), end);
}
```

源端子分页时，将目标页的 `covered_end()` 原样作为 `upper_bound`，起点使用该目标页
请求的 `begin`，并传入源端当地 `prefix`。整个区间同步完成后，目标端再推进到该终点。
