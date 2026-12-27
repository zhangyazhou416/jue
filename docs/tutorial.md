# jue 入门教程

jue 是一个 PSRDADA 风格的共享内存环形缓冲区库：**单写者、多读者、任意观测者（viewer）**，数据走 System V 共享内存（零拷贝），热路径同步走原子票据 + futex，生命周期事件走 System V 信号量。本教程从命令行工具走到 C++ / Python API，读完即可搭建一条"生产进程 → 环 → 消费进程"的最小管线。

API 细节（全部方法签名、失败契约、线程模型）见 [api.md](api.md)；架构图见
[design_overview.png](design_overview.png)。

---

## 1. 核心概念

**环对**。一个 jue 环是一对共享内存组，共用一个十六进制 key：

```
key      → 数据环：N 个 buffer 段（每段一个独立 shm 段）+ 同步段
key + 1  → 头环：8 个固定 ASCII 头 buffer + 同步段
```

写者往数据环填块，读者消耗块并把槽位还回去；viewer 只看不还，永不阻塞管线。

**三角色**（每个进程一个角色）：

| 角色 | 类 | 动作 |
| --- | --- | --- |
| 写者 writer | `DataBlockWrite` / `IpcBuf` 写者操作 | 拿空块 → 填数据 → 发布 |
| 读者 reader | `DataBlockRead` / `IpcBuf` 读者操作 | 拿满块 → 消费 → 归还槽位 |
| 观测者 viewer | `DataBlockView` / `get_next_readable` | 跟随最慢读者，不消耗 |

**背压**。默认策略（`DropPolicy::NEVER`）下，环满且读者未归还时写者**阻塞**而不是覆盖——数据永不丢失。读者崩溃不会死锁写者（由信号量 `SEM_UNDO` 检出存活状态，其票据作废）。

**transfer（传送）**。一次连续的数据流（SOD → … → EOD）称为一个 transfer。写者 `enable_sod` 开流、`enable_eod` 关流；读者在 EOD 处 `get_next_read` 返回空。clients 层把这一切打包进 `lock()/close()/unlock()`。

**随块元数据（布局 v3）**。写者发布每块时可附带 32 字节元数据（序号 + 两个 64 位自定义字段 + flags），读者拿到块的同时读到它——无需额外同步。

**落后策略**。默认永远背压；也可让写者越过落后过远的读者（`LAGGING`），被越过的读者在下次读取时感知（`was_dropped()`）。

---

## 2. 准备

```bash
# 大缓冲需要调大共享内存上限（默认值通常不够）
sudo sysctl -w kernel.shmmax=68719476736
sudo sysctl -w kernel.shmmni=4096

# 构建（自动探测 python3；CUDA / hwloc 可选）
cmake -S . -B build && cmake --build build -j
```

## 3. 第一条管线：只用命令行工具

三个终端，演示"创建 → 写 → 读 → 监视 → 清理"：

```bash
# 终端 1：创建环对（key=dada，8 块 × 64 MiB，2 个读者槽）
./build/apps/dada_db -k dada -n 8 -b 67108864 -r 2

# 终端 2：写者（10 秒后自动 EOD；缺省一直写到 Ctrl-C）
./build/test/test_write dada 10

# 终端 3：读者 + 监视 + 头查看
./build/test/test_read dada
./build/apps/dada_monitor -k dada      # FRE/FUL/CLR/LAG/W/R 实时表
./build/apps/dada_header -k dada       # 打印 ASCII 头（-a 持续跟踪）

# 收尾（或崩溃后的孤儿回收）
./build/apps/dada_cleanup dada
```

`dada_monitor` 各列含义：`FRE` 空闲块、`FUL` 已填充待读、`CLR` 已归还、
`LAG` 落后读者与写者的最大距离（块数）、`W` 写者累计块数、`R` 读者累计块数。

浏览器动画版：`python3 apps/dada_view.py -k dada` 后打开
`http://127.0.0.1:8765/`（`--once` 打印一次文本快照）。

基准测试（写者吞吐 fill / 端到端 e2e，逐块序号校验）：

```bash
./build/apps/dada_speed -t 3 -n 3 -b 67108864 -r 4
```

---

## 4. C++ 教程

推荐用 clients 层（`DataBlock*`），它把数据环 + 头环打包成一个对象并自动管理
SOD/EOD；需要更细控制时再用低层 `IpcBuf`。CMake 集成见
[api.md](api.md)。

### 4.1 写者：DataBlockWrite

```cpp
#include "clients/blockwrite.h"
using namespace jue;

DataBlockWrite w("dada");          // 连接 key 0xdada（数据）与 0xdadb（头）
w.lock();                          // 获取写者锁
w.write_header("NBIT 8\nNPOL 2\nTSAMP 1.28e-6\n");   // 发布 ASCII 头
w.open();                          // 打开数据流（等价 ipcio open('W')）

for (int i = 0; i < 100; ++i) {
    char* buf = static_cast<char*>(w.open_block());  // 拿空块（满环时阻塞）
    // —— 直接往 buf 里填 data_bufsz 字节，零拷贝 ——
    std::fill(buf, buf + w.get_data_bufsz(), static_cast<char>(i));
    w.close_block(w.get_data_bufsz());               // 发布给读者
}

w.close();                         // 关流（发 EOD）
w.unlock();                        // 释放写者锁
```

变体：

- **流式写入**（任意长度，库内部切块）：`w.write_data(ptr, bytes)`，需要先 `open()`。
- **部分写**：块还没填满就要暂停时 `w.update_block(n)` 记录进度，下次继续，最终仍以 `close_block(n)` 发布。
- **填零块**（占位/填充）：`w.zero_next_block()`。

### 4.2 读者：DataBlockRead

```cpp
#include "clients/blockread.h"

DataBlockRead r("dada");
r.lock();                          // 拿读者槽 + 等待 SOD（阻塞）
char* hdr = r.read_header();       // 读 ASCII 头（阻塞到写者发布）
printf("header: %s\n", hdr);

for (int i = 0; i < 100; ++i) {
    void* buf = r.open_block();    // 拿满块（无数据时阻塞）
    // —— 就地处理，零拷贝；合法字节数用 r.get_buf_bytes() ——
    consume(buf, r.get_buf_bytes());
    r.close_block(r.get_buf_bytes());  // 归还槽位（必须！否则写者最终停住）
}

r.unlock();
```

> **忘记 `close_block` 是最常见的"管线卡住"原因**：默认背压策略下写者会一直等槽位归还。`dada_monitor` 里看到 `FUL` 涨满、`W` 不动即是此症状。

变体：流式读 `r.read(ptr, bytes)` / 定位 `r.seek(offset, whence)`（0/1/2 = SET/CUR/END）。

### 4.3 观测者：DataBlockView（不消耗）

```cpp
#include "clients/blockview.h"

DataBlockView v("dada");
v.lock();                          // viewer 角色
while (!done) {
    void* buf = v.open_block();    // 只读，不推进环位置，不还槽
    peek(buf, v.get_data_bufsz());
    v.close_block(0);              // 对 viewer 是 no-op
}
v.unlock();
```

viewer 跟随"最慢的真实读者"，因此不影响写者与读者；没有读者时它反复看到同一块。`v.lag_blocks()` 返回所有读者槽中的最大落后距离。

### 4.4 随块元数据

写者在 `close_block` 之前给当前块附元数据；读者拿到块后立即可读：

```cpp
// 写者
w.set_block_meta(/*seq=*/i, /*user0=*/timestamp_ns, /*user1=*/drops, /*flags=*/0);
w.close_block(n);

// 读者（open_block 之后）
uint64_t seq, u0, u1; uint32_t flags;
if (r.get_block_meta(&seq, &u0, &u1, &flags)) {
    if (flags & 0x1) { /* JUESMBUF_META_BAD：写者标记的坏块/填充块 */ }
}
```

`seq` 建议填全局递增块号——下游用它对账、查漏洞。元数据与数据同时可见
（就绪票据的 SEQ_CST 原子操作保证顺序），无需额外同步。

### 4.5 落后策略：背压 vs 跳过

默认 `NEVER`：读者慢，写者就等。实时管线里若允许丢旧数据，改 `LAGGING`：

```cpp
// 写者侧（lock 之后任意时刻）
buf.set_drop_policy(IpcBuf::DropPolicy::LAGGING, /*max_lag_blocks=*/4);
// max_lag_blocks=0 表示自动 = nbufs（即环恰好套到读者头上时才丢）

// 读者侧：每次 open_block 后检查
void* b = r.open_block();
if (r.was_dropped()) {
    // 本块经历了"落后-跳跃重锚"：中间的块已被写者回收，丢了
    fprintf(stderr, "dropped blocks, re-anchored at seq=%lu\n", seq);
}
uint64_t lag = r.lag_blocks();     // 距写者的块数，>= nbufs 意味着被套圈
```

clients 层的写者角色当前不暴露策略切换；`LAGGING` 需在低层 `IpcBuf`（或
Python `jue.IpcBuf`，见 §5.3）上设置。监控端用 `lag_blocks(iread)` /
`dada_monitor` 的 LAG 列观察各读者健康度。

### 4.6 可中断阻塞

所有阻塞调用（`open_block`/`read_header`/`get_next_write`/`get_next_read`…）
都可被一个 async-signal-safe 的标志打断，~200 ms 内返回：

```cpp
static volatile int stop_flag = 0;
static void on_sigint(int) { stop_flag = 1; }

int main() {
    signal(SIGINT, on_sigint);
    ...
    DataBlockRead r("dada");
    r.set_interrupt(&stop_flag);
    r.lock();
    while (void* b = r.open_block()) {
        ...
    }
    if (r.was_interrupted())
        fprintf(stderr, "interrupted (not EOD)\n");   // 区分中断与 EOD/错误
    r.unlock();
}
```

这个契约正是命令行工具 `test_write dada`（无时长参数时）能用 Ctrl-C 干净退出的机制。

### 4.7 低层 IpcBuf 与流式 IpcIO

`IpcBuf` 是单个环（不区分头/数据），三角色方法直接暴露：

```cpp
IpcBuf ring;
ring.create(0xdada, /*nbufs=*/8, /*bufsz=*/64ull<<20, /*num_readers=*/2);
ring.lock_write();
while (running) {
    char* b = ring.get_next_write();   // 满环阻塞（背压）
    fill(b, ring.get_bufsz());
    ring.mark_filled(ring.get_bufsz());
}
ring.unlock_write();
```

读者侧 `connect` → `lock_read` → `get_next_read(&bytes)` → `mark_cleared`。
`IpcBuf` 的完整方法面见 [api.md](api.md)。

`IpcIO`（继承 `IpcBuf`）在其上提供 `open('r'/'w')` / `write` / `read` /
`seek` 流式接口和 `open_block_write`/`open_block_read` 块接口——clients 层内部用的就是它，一般不需要直接用。

---

## 5. Python 教程

模块位于 `build/src/python`，名为 `jue`（pybind11 绑定，所有阻塞调用释放 GIL）：

```python
import sys; sys.path.insert(0, "build/src/python")
import jue
```

### 5.1 三角色

```python
# —— 写者 ——
w = jue.DataBlockWrite("dada")
w.lock()
w.write_header("NBIT 8\nNPOL 2\n")
mv = w.open_block()               # 可写 memoryview（len == w.data_bufsz）
mv[:64] = b"\x01" * 64
w.close_block(64)                 # 提交实测字节数
w.close()                         # EOD
w.unlock()

# —— 读者 ——
r = jue.DataBlockRead("dada")
with r:                           # __enter__ = lock()，__exit__ = unlock()
    header = r.read_header()      # bytes
    while (mv := r.open_block()) is not None:    # EOD/中断返回 None
        if r.interrupted:
            break                 # 中断而非 EOD
        process(mv[:r.buf_bytes]) # 只读 memoryview，合法字节 r.buf_bytes
        r.close_block(r.buf_bytes)

# —— 观测者 ——
v = jue.DataBlockView("dada")
with v:
    mv = v.open_block()           # 只读，整槽（尾部可能有陈旧字节）
    v.close_block(0)
```

流式接口：`r.read(n)` 返回 `bytes`（EOD 时可能短于 n）；`w.write_data(buf)` 接受任意 bytes-like 对象。

### 5.2 低层 IpcBuf

```python
buf = jue.IpcBuf()
buf.create(0xdada, nbufs=8, bufsz=64 * 1024 * 1024, num_readers=2)
buf.lock_write()
mv = buf.get_next_write()         # 可写 memoryview，满环阻塞
mv[:4] = (1234).to_bytes(4, "little")
buf.mark_filled(buf.bufsz)
buf.unlock_write()
buf.destroy()                     # 创建者负责销毁
```

读者：`connect` → `lock_read` → `mv = buf.get_next_read()`（只读 view，长度=有效字节）→ `mark_cleared()` → `unlock_read` → `disconnect()`。

### 5.3 随块元数据与落后策略

```python
# 写者：close_block 之前
w.set_block_meta(seq=42, user0=ts_ns, flags=0)
w.close_block(n)
# 读者：open_block 之后
meta = r.get_block_meta()         # {'seq': 42, 'user0': ..., 'user1': 0, 'flags': 0} 或 None
r.was_dropped()                   # 本块是否经过落后-跳跃重锚
r.lag_blocks()                    # 距写者的落后块数

# 落后策略（低层 IpcBuf 写者上设置）
buf = jue.IpcBuf()
buf.connect(0xdada)
buf.lock_write()
buf.set_drop_policy(jue.DropPolicy.LAGGING, max_lag_blocks=4)
```

### 5.4 StopFlag：从信号/其他线程打断阻塞调用

```python
import signal, threading, jue

flag = jue.StopFlag()
r = jue.DataBlockRead("dada")
r.set_interrupt(flag)             # buffer 会持有 flag 引用

signal.signal(signal.SIGINT, lambda *_: flag.set())
# 也可以任何线程 flag.set() —— 例如 UI 的"停止"按钮

r.lock()                          # 等待 SOD 中……Ctrl-C 后 ~200 ms 内抛/返回
try:
    mv = r.open_block()           # None + r.interrupted == True
finally:
    r.unlock()
```

---

## 6. 生命周期与清理

### 6.1 客户端状态机

每个客户端进程本地维护一个 `State`（枚举见 [api.md](api.md)），每次转移都会镜像到共享内存的
`w_state` / `reader[i].r_state`，所以 `dada_monitor` 能看到每个进程的实时角色。
`connect()` 成功后所有客户端统一落在 **VIEWER**（旁观位），再锁定进具体角色。

**写客户端（单写者）**

```mermaid
stateDiagram-v2
    direction LR
    DISCONNECTED --> VIEWER: connect()
    VIEWER --> WCHANGE: lock_write() 且 w_state==DISCONNECTED（环空闲）
    VIEWER --> WRITING: lock_write() 接管在途流
    WCHANGE --> WRITING: get_next_write() 内部 enable_sod()
    WCHANGE --> WRITER: disable_sod() 或 mark_filled() EOD 收尾
    WRITING --> WRITING: mark_filled(满块) 发布并唤醒读者
    WRITING --> WCHANGE: enable_eod() 宣布流将结束
    WRITING --> WRITER: mark_filled(尾块) 等全部读者 EODACK
    WRITER --> WRITING: enable_sod() 下一条流
    WRITER --> WRITER: mark_filled() 流间挂起块
    WRITER --> VIEWER: unlock_write()
    WCHANGE --> VIEWER: unlock_write()
    WRITING --> VIEWER: unlock_write()
    VIEWER --> DISCONNECTED: disconnect()/destroy()
```

**读客户端（多读者，互不阻塞）**

```mermaid
stateDiagram-v2
    direction LR
    DISCONNECTED --> VIEWER: connect()
    VIEWER --> READER: lock_read() 占一个读者槽
    READER --> READING: get_next_read() 首张票（SOD 重锚 + SODACK）
    READING --> READING: get_next_read() / mark_cleared() 正常消费
    READING --> RSTOP: mark_cleared() 消费到 e_buf（发 EODACK）
    READING --> RSTOP: get_next_read() 发现 EOD 已消费完
    READER --> VIEWER: unlock_read()
    READING --> VIEWER: unlock_read()
    RSTOP --> VIEWER: unlock_read()
    VIEWER --> DISCONNECTED: disconnect()/destroy()
```

要点：

- **写锁唯一，读槽有限，viewer 自由**：`lock_write()` 抢唯一的写信号量（`SEM_UNDO`
  保证写者崩溃后自动释放）；读者抢 `n_readers` 个槽之一；viewer 不占槽、不消耗。
- **WRITER = 持锁但流间空闲**：写操作的合法性检查（`is_writer()`）同时覆盖
  `WRITER` / `WCHANGE` / `WRITING` 三态；下一条流从 `start()`（→`enable_sod()`）重新进入
  `WRITING`。
- **WCHANGE 是流边界**：`enable_eod()` 宣布本流将结束；随后 `mark_filled()` 的尾块走 EOD
  收尾，**阻塞等所有活动读者的 EODACK** 之后才落到 `WRITER`。
- **READER→READING 只发生在首张票**：SOD 分支把 join 点钳到环内最旧完整块并回 `SODACK`；
  此后 `get_next_read()` / `mark_cleared()` 在 `READING` 内自环。
- **RSTOP / VSTOP = 读到流末尾但还挂着**（`eod()` 为真），`unlock_read()` /
  `unlock_write()` 才真正释放槽位回到 `VIEWER`。
- **阻塞不改变状态**：背压（`wait_for_clear`）、等票、等 EODACK 都发生在状态内部；
  被中断只让本次调用返回空，`state` 原地不动。
- 常见路径——写：`DISCONNECTED → VIEWER → WCHANGE → WRITING`（自环 N 块）
  `→ WRITER → VIEWER`；读：`DISCONNECTED → VIEWER → READER → READING`（自环）
  `→ RSTOP → VIEWER`。

### 6.2 创建、销毁与恢复

- **谁创建谁销毁**：`dada_db` / `IpcBuf::create` / `IpcBuf::destroy`（Python `buf.destroy()`）。正常退出走 `unlock → disconnect`；`destroy` 会删掉全部 shm 段与信号量。
- **接入即校验**：`connect()` 先核对共享段的 `magic`/`layout_version`（布局 v3）。版本不匹配会得到明确报错——用 `dada_cleanup <key>` 清掉旧环再重建，不要硬连。
- **崩溃恢复**：写者崩溃后读者会经 EOD/超时路径感知；读者崩溃由 `SEM_UNDO` 检出，不阻塞写者。进程被 `kill -9` 留下的孤儿 IPC 对象：

```bash
./build/apps/dada_cleanup dada     # 扫 base key 起默认 64 个 key 增量
ipcs -m; ipcs -s                   # 确认无残留（nattch=0 的段可放心清理）
```

- **容量预算**：一个 `dada_db -n N -b B` 环对 ≈ (N+8) 个 buffer 段 + 若干辅助对象，总字节约 `N*B + 头环`。`shmmax`/`shmmni` 按 README 的容量公式预留。

## 7. 常见问题

| 症状 | 原因与处置 |
| --- | --- |
| 写者停住、`FUL` 满 | 读者没还槽（忘 `close_block`）或读得慢 → 补 `close_block`，或评估改 `LAGGING` |
| `create()` 报 EEXIST / `connect()` 一直失败 | 崩溃遗留孤儿 → `dada_cleanup <key>` |
| `connect(): not a compatible jue ring` | 旧布局库建的环 → `dada_cleanup` 后重建 |
| `shmget` ENOSPC/EINVAL | `kernel.shmmax`/`shmmni` 太小 → sysctl 调大 |
| 读者 `open_block()` 返回 None | EOD **或**被中断 → 查 `interrupted`/`was_interrupted()` |
| 多线程报错/数据错乱 | 单个对象不是线程安全的 → 每线程各建一个对象（同一环，各自读者槽） |

下一步：完整方法签名与错误语义见 [api.md](api.md)；内部设计（缓存行布局、
票据协议、布局 v3）见 [README](../README.md) 与
[design_overview.png](design_overview.png)。
