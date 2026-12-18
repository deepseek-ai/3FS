# 持续读写 / GC 压测

`chunk_continuous_stress` 持续并发写入新的 chunk，同时由独立读线程读取已提交的 chunk、GC 线程删除已提交的 chunk。每个 chunk 的 ID 长度为 32 B，前 4 B 固定为 `load`，其余部分由本次运行的随机标识和递增序号组成。Engine 的 `prefix_len` 为 4。

每个写线程复用一个起始地址按 4 KiB 对齐的缓冲区，逻辑数据长度默认为 29 KiB（29,696 B），可用 `--chunk-size` 修改。29 KiB 本身不是 4 KiB 的整数倍；Engine 负责写入所需的对齐与容量填充。默认使用 64 KiB 标准 slot，传入 `--exact` 后使用 32 KiB exact slot。

传入 `--patch-size` 会进入 **prepare-then-overwrite 模式**：先创建 `--max-chunks` 个 `--chunk-size` 大小的 chunk 并提交，随后写线程改为对这些已有 chunk 做随机偏移的 `--patch-size` 字节部分覆盖（偏移按 `--offset-align` 对齐），不再创建新 chunk。该模式不启动 GC 线程（prepared chunk 需要一直保留），读线程仍可读取并校验；启动输出会先打印一行 `PREPARE ...`，包含准备阶段的 chunk 数、耗时和吞吐。

写入和删除默认对同一批执行 `persist_chunks(..., sync=true)` 后紧跟 `commit_chunks(..., sync=true)`（`--commit-only` 时跳过 persist，只做一次 commit）。一个 batch 在自己的线程里先完成全部 chunk 的 update，再对这批做 persist/commit，**不与其他 batch 交错、也不等待后续 batch**；启动输出显示 `mode`（`create`/`overwrite`）、`batch_size`、`commit_only` 和 `write_sync=true`。这会启用 RocksDB 的同步写选项；使用 `--use-direct-io-for-wal` 时，实际同步行为遵循当前 RocksDB 的 Direct I/O WAL 实现，不保证每次调用都执行 `fsync`。chunk 数据文件仍由下述每 10 秒及退出时的 flush 同步。

## 运行

在仓库目录构建并运行：

```bash
cargo build --release --example chunk_continuous_stress
./target/release/examples/chunk_continuous_stress /data/chunk-stress-run001 \
  --write-threads 8 --read-threads 4 --gc-threads 2 --max-chunks 50000000
```

目标目录必须不存在或为空。工具拒绝打开非空目录，不支持续跑，也不会清理目录中的已有数据。每次运行请使用新的目录。

默认持续运行，按 Ctrl-C 或发送 SIGTERM 停止。也可以指定运行时长：

```bash
./target/release/examples/chunk_continuous_stress /data/chunk-stress-run002 \
  --write-threads 16 --read-threads 8 --gc-threads 4 --exact --duration 2h \
  --read-update-primary-ts --batch-size 32
```

短时功能检查示例（持续 12 秒，覆盖一次周期 flush）：

```bash
stress_dir=$(mktemp -d /tmp/chunk-continuous.XXXXXX)
./target/release/examples/chunk_continuous_stress "$stress_dir" \
  --write-threads 2 --read-threads 2 --gc-threads 2 --max-chunks 64 --duration 12s
```

prepare-then-overwrite 对比示例（2 MiB chunk + 13 KiB 随机覆盖，开关 `use_64kib_extents`）：

```bash
for flag in "" "--use-64kib-extents"; do
  dir=$(mktemp -d /tmp/chunk-overwrite.XXXXXX)
  ./target/release/examples/chunk_continuous_stress "$dir" \
    --chunk-size 2097152 --patch-size 13312 --offset-align 1 \
    --max-chunks 256 --write-threads 8 --read-threads 0 --gc-threads 2 \
    --batch-size 32 --duration 20s $flag
done
```

| 参数 | 默认值 | 含义 |
| --- | --- | --- |
| `PATH` | 必填 | 新建或空的 Engine 目录 |
| `--write-threads` | `8` | 写线程数，必须大于 0 |
| `--read-threads` | `4` | Direct I/O 读线程数，设为 0 可关闭 |
| `--read-update-primary-ts` | 关闭 | 读取时更新 primary timestamp，并递增 access count |
| `--gc-threads` | `2` | GC 线程数，必须大于 0；overwrite 模式下被忽略 |
| `--chunk-size` | `29696` | 每个 chunk 的逻辑数据长度（字节），必须大于 0 且不超过 64 MiB |
| `--patch-size` | 关闭 | 设置后进入 prepare-then-overwrite 模式，值为每次覆盖的字节数 |
| `--offset-align` | `1` | 覆盖写随机偏移的对齐字节数（overwrite 模式），`1` 表示任意偏移 |
| `--batch-size` | `1` | 每个写线程和 GC 线程独立积攒的批大小，必须大于 0 |
| `--max-chunks` | `50000000` | 在途与尚未删除的 chunk 总数上限，范围为 1–50,000,000 |
| `--duration` | 不限时 | 时长，例如 `30s`、`2h`，必须大于 0 |
| `--exact` | 关闭 | 使用按 4 KiB 对齐的 exact slot，最小 32 KiB，优先于 `--use-64kib-extents` |
| `--use-64kib-extents` | 关闭 | 使用 64 KiB 分段布局 |
| `--use-direct-io-for-wal` | 关闭 | 对 RocksDB WAL 启用 Direct I/O |
| `--meta-cache-max-size` | `1000000` | 元数据缓存条目上限，必须大于 0 |

每个写线程和 GC 线程独立组批，不跨线程合并。积攒到 `--batch-size` 后，本线程先完成这批全部 chunk 的 `update_chunk`，然后对**同一批**依次 persist、commit（`--commit-only` 时只 commit），是一个自包含的批处理，不跨批流水线等待。写入成功提交后才加入待读 / GC 队列；删除成功提交且释放 GC 持有的 chunk 引用后才归还配额。没有可用写入配额、GC 队列为空或停止时，会提交本线程剩余的未满批，避免互相等待造成停滞。

overwrite 模式下每个写线程分到一段互不重叠的 prepared chunk 序号并顺序轮转，保证同一 chunk 在上一批 commit 前不会被再次 update；prepared chunk 在启动时一次性占用全部 `--max-chunks` 配额（`outstanding`/`peak` 等于该值），准备阶段写入的 chunk 数也计入 `live`。

GC 从第一个 chunk 提交成功后就开始删除，不会先填满 5,000 万个 chunk。写线程在写入前预占配额；正在写入、已排队等待 GC、以及 GC 正在删除的 chunk 都占用配额。达到上限时写线程先提交本线程积攒的操作，再等待配额，因此 GC 跟不上时也不会越过上限。

读线程从已提交、等待 GC 的队列中随机选择 chunk，不取走队列元素；队列为空时等待。若 GC 在元数据查询前删除了该 chunk，计为一次正常的 read miss。获取成功后，读线程持有 chunk 引用直到读取完成，即使同时被 GC 删除，其磁盘位置也会保留到读引用释放。`--max-chunks` 限制逻辑 chunk 及写入/删除配额；读引用可能额外保留最多 `--read-threads` 个已删除 chunk 的物理 slot。

默认读取不修改访问时间戳和访问次数。传入 `--read-update-primary-ts` 后，每次元数据查询命中都会将 primary timestamp 更新为原值与当前秒级时间戳的较大值，同时将 access count 饱和加 1，secondary timestamp 保持不变。更新通过 Engine 现有后台线程异步写入 RocksDB，退出时等待待写更新处理完成。该参数不改变 Direct I/O 读取方式。

每个读线程复用一个地址按 4 KiB 对齐、长度为 `ceil(chunk_size, 4 KiB)` 的缓冲区，从 offset 0 读取整块，适用于默认及 exact slot。启动读任务前检查实际使用的 size class 的全部 256 个数据文件描述符是否具有 `O_DIRECT` 标志；不满足时退出报错，`--read-threads 0` 时跳过该检查。读取使用 Engine 的 Direct I/O 接口；读取完成后校验前 `chunk_size` 字节的 checksum，创建模式还会校验 chunk 序号（overwrite 模式下内容会被改写，只校验 checksum），I/O 或校验错误会停止压测。

一个独立 allocate group 线程只维护本次使用的 size class。启动时预分配 8 个空 group，运行期间每隔 100 ms 检查一次，以 4–8 个空 group 为目标补充或回收，每次调用最多处理 1 个 group。该范围是后台调节目标，并发写入、删除及磁盘分配期间可能短暂超出范围；每秒输出实际的 `free_groups`。

另一个独立线程每 10 秒调用一次 `Engine::sync_and_clear_dirty_chunks()`，同步所在文件系统并清理已同步的 dirty chunk 标记。这里的 flush 使用 Engine 现有同步接口，不强制将 RocksDB memtable 刷为 SST。停止时等待工作线程退出，然后再同步一次。退出不会强制清空 GC 队列，目录可能保留已提交的 chunk。

## 每秒输出

运行期间每秒输出一行对齐的多列表格，包含 `STATS` 状态、吞吐和各步骤的延迟分布。列宽按表头和实际值调整，不额外预留空白。首次输出时打印表头，之后距上次表头满 10 秒才重新打印；列宽变化不会触发额外表头，新增延迟列随下一次定时表头一起显示。报告延迟时只打印一次表头，不补打错过的表头。退出时按相同格式输出 `FINAL` 行，表示最后一个区间，随后单独一行给出累计写入 / 删除 / 排队 / 覆盖写数量（`overwrites`），以及成功读取数 `reads` 和未命中数 `read_misses`。

状态字段含义：

| 字段 | 含义 |
| --- | --- |
| `kind` | 周期输出为 `STATS`，退出输出为 `FINAL` |
| `t(s)` | 本次运行已经过的秒数 |
| `write/s`、`MiB/s` | 本区间成功提交的速率；创建模式按新建 chunk 计，overwrite 模式按完成的覆盖写计；MiB/s 分别按 `chunk_size` / `patch_size` 折算 |
| `read/s`、`rMiB/s` | 本区间成功读取的速率；rMiB/s 按每次读取的 `ceil(chunk_size, 4 KiB)` 计算 |
| `rmiss/s` | 本区间因并发 GC 导致元数据未命中的速率 |
| `gc/s` | 本区间成功删除的速率（overwrite 模式恒为 0） |
| `overwrites` | 累计成功的覆盖写次数（仅 overwrite 模式显示） |
| `live` | 累计提交数减累计删除数；overwrite 模式为 prepared chunk 数 |
| `outstanding` | 当前占用配额的数量，包含在途操作；overwrite 模式为 prepared chunk 数 |
| `peak` | 本次运行的配额占用峰值 |
| `free_groups` | 目标 size class 的空 group 数 |
| `flushes` | 已完成的周期同步与退出同步次数 |
| `n` | 本区间成功写入的延迟样本数 |

每个延迟列按 `p50/p90/p99/max` 给出四个值，单位均为微秒（`us`）。每次输出后清空区间统计；分位数使用有界内存直方图，近似误差小于 0.8%，max 为精确值。

| 延迟字段 | 来源 / 范围 |
| --- | --- |
| `write` | 每个 chunk 从计算 checksum 到**本批 commit 完成**的总耗时（含本批组批等待，不含等待后续 batch）；线程没有待提交操作时等待配额的时间不计入 |
| `read` | 单次成功读取的元数据查询与数据读取总耗时；启用时间戳更新时包含更新入队及等待队列空间的耗时，不等待后台数据库写入完成，不包含等待待读队列和读取后的校验 |
| `read.io` | 单次成功读取的数据读取耗时 |
| `lock`、`lookup` | `UpdateReq` 已有的元数据锁与元数据查询 latency |
| `alloc` | `UpdateReq.allocate_latency` |
| `pread`、`pwrite` | `UpdateReq` 已有的读写 latency，pwrite 包含 slot 尾部填零 |
| `cow`、`cow.read` | `UpdateReq` 已有的 CoW 及 CoW 读取 latency |
| `persist.prep`、`persist.end` | 批量调用返回的 `RocksDBMetrics.persist_prepare_latency` / `persist_finish_latency` |
| `commit.prep`、`commit.end` | 批量调用返回的 `RocksDBMetrics.commit_prepare_latency` / `commit_finish_latency` |
| `batch.db` | 每次批量调用返回的 `RocksDBMetrics.update_latency`（含同步写等待）；默认每批有 persist、commit 两次，`--commit-only` 时只有一次 |
| `persist.db` / `commit.db` | 分别对应 persist / commit 那次数据库写的 `update_latency`，便于分开对比两阶段成本 |
| `db/chunk` | `batch.db / 本批 chunk 数`，归一化为每次数据库写的每 chunk 成本 |
| `db/op` | `batch.db / write_batch_len`，归一化为每个 WriteBatch op 的提交成本 |
| `batch.ops` / `gc.batch.ops` | 每次数据库写的 `write_batch_len`（WriteBatch 操作数），用于验证 operand 合并效果 |
| `gc.persist.prep`、`gc.commit.prep`、`gc.batch.db`、`gc.db/chunk`、`gc.db/op` | GC 线程的批提交指标，口径同上（与写线程分开统计） |
| `checksum` | 每个 chunk 的 checksum 计算耗时 |
| `update` | `Engine::update_chunk` 总耗时（含 checksum 之外的更新路径） |
| `update.out` | `update` 减去 `UpdateReq` 已记录的分段 latency，即更新路径里的未分段开销 |
| `wait.batch` | 每个 chunk 从 update 结束到其所在批开始提交的等待（本批组批等待） |
| `wait.pipe` | 历史列，恒为 0（旧版双缓冲流水线的 persist→commit 间隔；现已不存在） |
| `submit` | 本批提交总耗时（默认 persist + commit 两次写，`--commit-only` 时一次写） |
| `submit.out` | 批量提交总耗时减去 RocksDB 已记录阶段，即批量 API 自身开销；按每次批提交采样一次 |

写入内部步骤直接使用现有 latency；checksum 单独计时。`write` 和 `UpdateReq` 内部步骤按每个 chunk 记录，后者为该请求内的累计耗时；RocksDB 阶段按每次批量 API 调用记录一次，不重复计入批内每个 chunk。`write ≈ checksum + update + wait.batch + submit`，其中 `submit` 默认含 persist、commit 两次数据库写；跨 batch 比较提交成本应使用 `batch.db` / `db/chunk` / `db/op` / `persist.db` / `commit.db`，不要用 `write`。没有发生操作的步骤不记录零样本；从未出现过样本的步骤不显示对应列，已显示的列会一直保留，后续区间没有样本时显示 `-`。本工具持续创建新 chunk，通常不会出现写入路径的 `pread`、`cow` 和 `cow.read`；读线程的数据读取耗时单独记为 `read.io`，read miss 不记录成功读取的延迟样本。已发生操作但耗时不足 1 微秒的样本仍会记录为 0。
