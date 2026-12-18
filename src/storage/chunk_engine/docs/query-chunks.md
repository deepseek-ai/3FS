# 透明 chunk ID 编码与范围查询

现有 `query_chunks` / `batch_query_chunks` 以及 CXX
`query_raw_chunks` / `batch_query_raw_chunks` 自动根据 chunk ID 选择查询方式。
写入、普通读取、查询边界和返回结果都使用原始 ID。CXX batch 继续使用
`BatchQueryRange { begin, end, max_count }`。
跨实例高区间归并使用下文的 `merge_query_chunks` / `merge_query_raw_chunks`。

## 编码规则

完整 ID 写作 `P | m | S`，`P` 是固定长度为 `prefix_len` 的 namespace，`m`
是紧随其后的第一个字节。metadata 和 access timestamp/count 的键使用以下编码：

| 区域 | 逻辑标志 `m` | 编码后的 ID，不含 metadata 类型前缀 |
|---|---|---|
| 旧区 | `< 0x80` | `!P | !m | !S` |
| 新区 | `>= 0x80` | `!P | (m - 0x80) | S` |

新区标志落在 `0x00..0x7f`，旧区标志落在 `0x80..0xff`，二者没有冲突。新区
整体保持原始字节的字典序，包括跨标志字节、变长 ID、前缀关系及 `0x00/0xff`。
没有标志字节的 namespace ID 或较短前缀只对已有字节取反。

这只改变 metadata 类型前缀 1 和 12 下的 ID 编码。timestamp 索引前缀 6 使用
原始 namespace 和 ID suffix，保持原编码。WAL、position-to-chunk、dirty/backfill
记录，以及缓存和所有公开返回结果仍使用原始 ID。

## 范围契约

每个普通范围查询表示原始 ID 空间的 `[begin, end)`，begin 包含、end 排除：

- 两个边界都必须至少包含 `prefix_len` 个字节，并具有相同的 namespace。
- 通过上述校验后，`begin >= end` 返回空结果。
- 非空范围实际跨越新旧区域时返回 `InvalidArg`，即使 `max_count = 0` 也会报错。
- `[旧区起点, P | 0x80)` 合法：排他上界刚好是新区起点，范围仍只覆盖旧区。
  如果 end 是 `P | 0x80 | 0x00`，范围则已包含新区的 `P | 0x80`，属于跨区错误。
- 对合法范围，`max_count = 0` 返回空结果。边界不需要对应现存 chunk。
- `[id, id + [0x00])` 只包含 id，可用于精确点查；不存在的 id 返回空结果，
  不会返回其现存的排他端点。

batch 可以同时包含旧区 range 和新区 range，但每个 range 必须单独满足这些规则。
外层结果顺序对应输入顺序，每个范围分别应用自己的 `max_count`。所有范围的
metadata、access timestamp 和 access count 使用同一个 iterator 快照。
任意范围参数非法或读取失败时，整个调用返回错误，没有成功的部分结果。

新区从编码后的 begin 正向扫描，返回原始 ID 升序结果。旧区保留原查询顺序和
范围处理逻辑；旧 V3 取反并不是任意变长 ID 的严格逆序，已有的变长范围局限仍然
存在。前缀枚举使用精确编码前缀匹配，`batch_remove` 不会扫描相邻前缀。

普通范围的空字节串上界仍按普通 ID 解释。枚举整个 namespace 时，
`query_all_chunks` 可以跨区进行全量读取，`query_chunk_metadata_page` 可以跨区分页导出。
resync 使用 `query_sync_chunk_page` 和 `covered_end` 续页，见
[resync 分页说明](sync-pagination.md)。

## 查询和续页示例

以下示例假设 engine 的 `prefix_len = 1`，namespace 为 `p`：

```rust
let results = engine.batch_query_chunks([
    // 新区：从标志 0x80、后缀 a 开始，到标志 0x81 的区域之前。
    (b"p\x80a".as_slice(), b"p\x81".as_slice(), 100),
    // 旧区：保留原查询方式。
    (b"pa".as_slice(), b"pb".as_slice(), 100),
])?;
```

新区每页结束后，以最后一个原始 ID 追加一个 `0x00` 作为下一页的 begin；end 保持
不变。这是任意变长字节串的紧邻后继，可以避免重复返回最后一条：

```rust
let mut begin = b"p\x80".to_vec();
let end = b"p\x81";
loop {
    let page = engine.query_chunks(&begin, end, 100)?;
    let Some((last_id, _)) = page.last() else { break };
    begin = last_id.to_vec();
    begin.push(0);
    // 消费 page；其中所有 ID 均为原始 ID。
}
```

旧区沿用旧分页方式，不能把旧的 `end = last_id` 用于新区升序结果。每次查询建立
新的快照，跨页调用并不保证长期快照一致。

CXX 同样传入原始边界，保证边界缓冲区在调用期间存活。传入空的 `error`，先检查
其是否仍为空，再读取返回的 `RawChunks` / `RawBatchChunks`；借用的 ID 切片仅在
结果对象存活时有效。

## 按页导出一个 namespace 的元数据

`Engine::query_chunk_metadata_page(prefix, begin, max_count)` 和 CXX
`Engine::query_raw_chunk_metadata_page` 按存储键顺序遍历整个 namespace。
`prefix` 长度须等于 engine 的 `prefix_len`。第一页传空 `begin`，后续传包含该
prefix 的完整原始 ID。起点是包含式的，游标记录已删除时，从该位置之后的首条现存记录
继续。prefix 长度错误或非空游标属于其他 namespace 时返回错误。对合法参数，
`max_count = 0` 返回空页。

`max_count` 可传 `u32::MAX`。一次调用最多返回 4,194,304 个不同 ID，pending
与 committed 的同一 ID 计为一条。实际结果超过上限时停止扫描并返回 `InvalidArg`，
CXX 的 `invalid_arg` 为真。较大的 namespace 可以用较小的页面遍历。

当页大小小于上限时，每页额外取一条，只消费前 `PAGE_SIZE` 条，把第一条未消费记录的完整 ID 原样作为
下一页的 `begin`。这也适用于变长旧区 ID。例如旧区连续三个 ID 可以是
`pa`、`pa\xff`、`pa\x00`，给 `pa` 追加零字节会跳过中间一条。

```rust
const PAGE_SIZE: u32 = 100;
let mut begin = Vec::new();
loop {
    let page = engine.query_chunk_metadata_page(b"p", &begin, PAGE_SIZE + 1)?;
    for (id, meta) in page.iter().take(PAGE_SIZE as usize) {
        export(id, meta)?;
    }
    match page.get(PAGE_SIZE as usize) {
        Some((next_id, _)) => begin = next_id.to_vec(),
        None => break,
    }
}
```

每次调用读取新的 committed 和 writing 视图。已进入 writing list 的记录会覆盖同 ID
的 committed 版本，只有 writing 版本的 ID 也会返回。尚未提交的删除和仍保留在表中的
aborted 写均以 `uncommitted = true` 返回，结果没有单独的删除或中止标志。

分页结果保留全部物理 extent，`capacity()` 和 CXX `chunk_capacity(i)` 计算全部
extent 的总容量。结果省略 inline 内容和逐片 checksum。即使 `is_inline()` 为真，
`inline_data` 也为 `None`，CXX `chunk_inline_data(i)` 和 `chunk_fragment_checksums(i)`
都返回空切片。逻辑长度 `len`、整块 checksum、ETag 和访问统计仍可读取。
CXX 调用方先检查 `error`，并在释放 `RawChunks` 前复制用作续页游标的 `chunk_id(i)`。

## 跨 Engine 归并查询

每个输入源指定 `(engine, namespace_prefix)`，所有源共用不含 namespace 的
`[begin, end)` 和一个全局 `max_count`。返回 `Vec<(Bytes, ChunkMeta)>` 中的 Bytes
仍是完整原始 ID，排序只比较 `id[prefix_len..]`，不比较 namespace：

```rust
let chunks = Engine::merge_query_chunks(
    &[(&engine_a, b"z:".as_slice()), (&engine_b, b"a:".as_slice())],
    b"\x80", // suffix 包含高区间 marker，但不包含 namespace
    b"\x82", // 排他上界
    100,     // 所有 Engine 合计最多 100 条
)?;
```

例如两个源分别包含 `z:|80|a, z:|80|c` 和 `a:|80|b`，返回顺序为
`z:|80|a, a:|80|b, z:|80|c`。

- 所有 Engine 的 `prefix_len` 必须一致，每个源的 prefix 长度必须精确匹配。
  同一 Engine 可提供多个 namespace，也可重复提供同一个源。
- begin、end 都必须非空，首字节均须 `>= 0x80`；空 end 不表示无限上界。
  参数校验包括所有输入源，即使 `max_count = 0` 或范围为空也会执行。
- 合法的 `begin >= end`、`max_count = 0` 或空源列表返回空结果。
  `[id, id + [0])` 对每个源执行精确查询。
- 相同 suffix 的记录全部保留，按输入源顺序打破平局；重复源也会重复返回记录。
  上限可能截断一组相同 suffix。因此仅当 suffix 跨源唯一时，才可直接使用
  `last_id[prefix_len..] + [0]` 续页；否则这样做会跳过尚未返回的同 suffix 记录。
  当前接口没有携带 source 位置的归并游标。
- 只查询已提交 metadata，access timestamp/count 和默认 ETag 行为与
  `query_chunks` 相同。任何读取失败使整个调用失败，不返回部分结果。
- 每个输入源持有一个 iterator，metadata 和 access metadata 使用该源的同一个
  快照。跨独立数据库没有统一的原子快照；重复 Engine 的多个源也分别建立快照。

实现为 K 路最小堆归并：先 seek 每个源，再每次推进产生最小 suffix 的源。
堆只保存各源当前的 suffix 和源编号，只对获胜的记录解析 metadata。得到 N 条
结果时，归并比较次数为 `O(K + N log K)`，额外内存为 `O(K + N)`（不含 RocksDB
iterator 自身的缓存），不会为每个磁盘预先物化 `max_count` 条 metadata。
访问字段在选出结果后，按源使用原 iterator 批量合并。各源保留自动 readahead，
不按全局大 limit 为每块盘预读固定的 4 MiB。

CXX 提供 namespace 自由函数 `hf3fs::chunk_engine::merge_query_raw_chunks`，
输入 `MergeQuerySource` 数组，返回已有的 `rust::Box<RawChunks>`：

```cpp
#include "chunk_engine/src/cxx.rs.h"
#include <stdexcept>

namespace ce = hf3fs::chunk_engine;

rust::Box<ce::RawChunks> query_two_disks(
    const ce::Engine& engine_a, const ce::Engine& engine_b) {
  const uint8_t prefix_a[] = {'z', ':'};
  const uint8_t prefix_b[] = {'a', ':'};
  const uint8_t begin[] = {0x80};
  const uint8_t end[] = {0x82};
  const ce::MergeQuerySource sources[] = {
      {engine_a, {prefix_a, sizeof(prefix_a)}},
      {engine_b, {prefix_b, sizeof(prefix_b)}},
  };
  std::string error;
  auto chunks = ce::merge_query_raw_chunks(
      {sources, 2}, {begin, sizeof(begin)}, {end, sizeof(end)}, 100, error);
  if (!error.empty()) {
    throw std::runtime_error(error);
  }
  return chunks;
}
```

`MergeQuerySource` 的字段为 `const Engine& engine` 和
`rust::Slice<const uint8_t> prefix`。调用期间 Engine、源数组、prefix 和边界缓冲区
必须有效；函数不保留这些借用。返回的 `RawChunks` 独立拥有结果，可通过
`len()`、`chunk_id(i)`、`chunk_meta(i)` 及 access/ETag 等 getter 读取。
getter 返回的引用/切片在结果对象存活期间有效。该新函数开始时清空 `error`，
失败时填入错误并返回空 `RawChunks`，应先检查 `error` 再消费结果。

## 格式升级与兼容

数据库格式版本为 `V6_MIXED_CHUNK_ID_KEYS = 6`。`prefix_len` 随格式版本持久化，
打开时在解码和迁移之前校验，不允许用不同长度重新打开同一数据库。

从 V0..V3 升级前，引擎检查 metadata 和 access timestamp/count 的旧编码键，
确认原始 ID 的标志字节均 `< 0x80`。检查通过 seek 跳过每个 namespace 的安全
区域，无需逐条遍历所有 chunk。发现 `>= 0x80`（包括 `0x80`）时，最多报告十条
非法 key，每条诊断同时写入 stderr 和 `tracing::error!`，包含数据库 key 和原始
ID 的十六进制表示，然后返回错误；
不会执行升级写入或发布 V6。通过检查的已有 key 无需重编码。
V0/V1 的 etag 迁移、V0/V1/V2 的 checksum backfill 入队仍会在发布 V6 前完成。
版本号 4 和 5 保留，引擎拒绝打开这两个版本的数据库。

升级旧数据库需要可写打开；完成升级后可以只读打开 V6。旧二进制不支持 V6，
不能直接用于回退，也不能仅修改版本号来绕过格式检查。副本之间的 resync 必须
采用一致的 V6 比较规则。
