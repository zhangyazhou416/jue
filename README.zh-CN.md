<div align="center">
  <img src="docs/jue_icon.png" width="120" alt="珏 — 二玉相合,双环成珏"/>
</div>

## JUE (Joint Unified Efficient ringbuffer)
> 珏（jue），二玉相合为一珏。——《说文》。图标即双环相合:header 环与 data 环成对,
> 环上刻痕即缓冲槽位。

A PSRDADA-style shared-memory ring buffer for radio-astronomy pipelines: a high-throughput bridge between acquisition, processing, and archival processes. System V shared memory carries the data; atomic counters + futexes carry the hot-path synchronization; System V semaphores handle lifecycle events (SOD/EOD, reader liveness, role locking).

> [English](README.md) | 文档：[入门教程](docs/tutorial.md) — 从命令行工具到 C++/Python 搭建管线；[API 参考](docs/api.md) — 全量方法签名、失败契约与工具选项。

---

### 设计总览

![jue 设计总览:DataBlock 环对(key, key+1)与 writer / reader / viewer 三角色](docs/design_overview.png)

> 矢量原图:[docs/design_overview.svg](docs/design_overview.svg)(修改布局后用
> `rsvg-convert -z 2 -o docs/design_overview.png docs/design_overview.svg` 重新导出)

- **单写多读，外加任意观测者（viewer）**：写者写入、读者消耗并归还buffer 槽位，viewer 只看不消耗。注意 viewer 的位置取"所有真实
  reader 的最小 r_buf"，自己不推进——没有 reader 消费时 viewer 反复
  看到同一块（`dada_header -a` 因此自带去重与 writer 关闭即退出）。
- **热路径无信号量**：writer→reader 的数据就绪/回收握手走共享内存里的原子票据计数（每 reader 一条 cache line 的 `ipcreader_t`：`reader[i].full` 数据就绪票据、`reader[i].clear` 槽位回收票据，GCC `__atomic_*` 内建）+ futex 有限时长等待（200 ms 切片）。信号量只用于低频生命周期事件
  （SOD/EOD 确认、reader 存活检测、writer/reader 槽位锁定）。
- **可中断阻塞**：`set_interrupt()` 注册一个 async-signal-safe 的`volatile int*` 标志；所有阻塞等待（get_next_write / get_next_read /get_next_readable / zero_next_write）在标志置位后 ~200 ms 内退出，并可通过 `was_interrupted()` 区分 "中断" 与 "EOD/错误"。
- **viewer 不再轮询**：写者每推进 `w_buf_curr` 都会原子递增共享内存中的`w_notify` 计数器并 futex 唤醒；viewer 在该计数器上做 200 ms 切片的futex 等待，数据到达即刻醒来，无数据时不再每 100 ms 轮询空转。
- **崩溃安全**：reader 崩溃由 READER_CONN 信号量的 `SEM_UNDO` 检出，其遗留的 clear 票据被作废，写者不会被死锁；写者崩溃由读者侧EOD/超时路径感知。
- **接入即校验**：`connect()` 在触碰任何字段前先核对共享段的 `magic`/`layout_version`，不兼容直接拒绝；`create()` 对 `nbufs`/`bufsz`/`num_readers` 做完整校验（越界参数报错而不是越界写）。
- **随块元数据**：写者在发布块之前写入元数据槽，读者/观测者拿到块的同时读到它（C++ `set_block_meta`/`get_block_meta`，Python 同名 API）。就绪票据的 SEQ_CST RMW 保证元数据与数据同时可见，无需新增同步。
- **落后策略**：默认 `NEVER` 永远背压（读者不消化写者就不推进）；`set_drop_policy(DropPolicy::LAGGING, max_lag)` 允许写者越过落后达到阈值的读者继续推进，被越过的读者下次读取时重锚到最旧完整块并以 `was_dropped()` 报告。`lag_blocks()` 随时查询各读者距写者的落后块数（`dada_monitor` 的 LAG 列即此值）。

### 模块

| 层 | 内容 |
| --- | --- |
| `smbuf` | `IpcBuf`（环缓冲）、`IpcIO`（流式读写）、`ipcsync_t`（共享内存控制结构） |
| `clients` | `DataBlock`（header+data 对）、`DataBlockWrite` / `DataBlockRead` / DataBlockView 三角色 |
| `apps` | `dada_db`（创建/销毁）、`dada_monitor`（状态监视）、`dada_header`（查看 ASCII 头）、`dada_cleanup`（孤儿 IPC 清理） |
| `python` | `jue` 模块：`IpcBuf` / `IpcIO` / `DataBlock{Write,Read,View}` / `StopFlag` |

### 构建

```bash
sudo sysctl -w kernel.shmmax=68719476736   # 单段共享内存上限（按需）
sudo sysctl -w kernel.shmmni=4096          # 段数上限
pip install pybind11-stubgen               # 仅 Python 桩需要

cmake -S . -B build && cmake --build build -j
```

| Method | Command |
| ----- | ----- |
| Default | `cmake` (automatically finds system python3) |
| Modern style | `cmake .. -DPython_EXECUTABLE=/path/to/python` |
| Traditional style | `cmake .. -DPYTHON_EXECUTABLE=/path/to/python` |

可选特性：CUDA GPU 缓冲（自动探测 CUDAToolkit）、hwloc NUMA 绑定
（`-DHAVE_HWLOC=ON`）、huge pages（`dada_db -u`，需预配 `vm.nr_hugepages`）。

**注意（布局 v3 / ABI）**：`ipcsync_t` 按缓存行（64B）重排——每个 reader 一条
缓存行，写者计数与通知各自独立成行，消除多 reader 下的假共享。行 0 是格式身份
（`magic` + `layout_version`），由 `create()` 最后写入、`connect()` 最先校验：
旧库或异格式段会得到明确报错（提示 `dada_cleanup`）而不是未定义行为。同步段尾部
还跟有每 buffer 32 字节的元数据槽（`ipcbufmeta_t`：序号 + 两个 64 位自定义字段
+ flags），随数据块一同发布。该布局与旧版本环**不兼容**：升级代码后必须
`dada_cleanup <key>` 清掉旧环再重建。数据缓冲在 attach 后会尽力 `madvise(MADV_HUGEPAGE)`（透明大页，
需内核 `transparent_hugepage=madvise` 或 `always`；显式大页仍用 `dada_db -u`）。

### 快速上手

```bash
# 0) 系统参数（海量大缓冲时需要；/proc/sys/kernel/shmmax 默认常不够）
sudo sysctl -w kernel.shmmax=<bufsz*nbufs 上取整>
sudo sysctl -w kernel.shmmni=<需要的段数>

# 1) 创建 header+data 环对
./build/apps/dada_db -k dada -n 8 -b 67108864 -r 2

# 2) 写入（另一终端）
./build/test/test_write dada 10        # 写 10 秒后 EOD

# 3) 读取并校验（第三终端，或随后）
./build/test/test_read dada

# 4) 观测 / 查看头
./build/apps/dada_monitor -k dada
./build/apps/dada_header -k dada

# 5) 清理（或进程崩溃后的孤儿回收）
./build/apps/dada_cleanup dada
```

### 容量公式（shmmax 预算）

每个 `dada_db -n N -b B` 环对占用（同步段 + N 个数据段）：

```
同步段:  align_up(sizeof(ipcsync_t) + N, alignof(key_t)) + N*sizeof(key_t)
         + N*32（每 buffer 元数据槽 ipcbufmeta_t，对齐后接在最尾）
         （CUDA 路径在 key 数组与元数据之间再加 N*sizeof(cudaIpcMemHandle_t)）
数据段:  N 个，每段 B 字节
头环:    同步段公式同上，但段数固定 8（JUESMBUF_XFERS，与 -n 无关），每段 = 头缓冲大小
```

段数预算：一个 DataBlock 对 ≈ (N+8) 个 buffer 段 + 2×~10 个辅助对象；
`dada_db` 将 N 限制在 [1, 54]，保证所有段都落在 `dada_cleanup` 默认
64 个 key 增量的扫描范围内（大规模部署时据此估算 `kernel.shmmni`，
超出 54 需同步加大 `dada_cleanup -n`）。

### 基准（dada_speed）

父进程创建环对并 fork N 个 reader，写者填块固定时长，每个 reader 校验
逐块序号（错位会报告 seq error 而不是静默给错数字）：

```bash
# 1 writer + 4 readers, 3 环 x 64 MiB, 跑 3 秒
./build/apps/dada_speed -t 3 -n 3 -b 67108864 -r 4

# -s 瘦模式（skinny）：写者只打头尾戳、不 memcpy —— 隔离协议/同步开销
./build/apps/dada_speed -t 2 -r 1 -s

# 小块高频场景
./build/apps/dada_speed -t 3 -b 1048576 -r 4
```

指标含义：`fill` = 写者 memcpy 吞吐（生产端上限）；`e2e` = 字节数 ÷
最慢 reader 耗时（一条流水线实际拿到的带宽）。参考值（i9-11900K，
单 socket，64 MiB x 3 环）：fill ≈ e2e ≈ 16.7–16.8 GiB/s（r=1..8 几乎
不衰减，多 reader 共享同一段物理内存，无额外拷贝）；1 MiB 小块 ≈
27.6 GiB/s；`-s` 瘦模式 ≈ 80,000 GiB/s，即纯协议同步开销可忽略。

### 线程模型（thread-safety contract）

- **一个进程一个角色**：单个 `IpcBuf`/`IpcIO`/`DataBlock*` 对象**不是**线程安全的 —— 不要多线程共享同一个对象；多线程请每线程各建一个（连接到同一个环，各自 reader 槽位）。
- **跨进程安全**：单写多读的环协议跨进程安全；reader 崩溃不会死锁写者。
- **中断标志**：`StopFlag`/`volatile int*` 是 async-signal-safe 的，可从信号处理器或其他线程置位；阻塞调用在 ~200 ms 内退出。
- **Python**：所有阻塞调用在等待期间释放 GIL，其他 Python 线程可运行；memoryview 通过 buffer-protocol 导出链保持底层块存活（memoryview →`_RawBuffer` → block），view 未关闭期间块不会被 GC 断开。
- **死锁规避**：不要在持有 IpcBuf 对象锁的情况下阻塞等待同一个环。

### IPC key 布局

`IpcBuf::create(key, ...)` 从 base key 开始按 `JUE_KEY_INCREMENT`
(0x00010000) 递增分配：

```
key + 0x00000   sync 控制段（ipcsync_t + 计数器 + key 数组，对齐）
key + 0x10000   connect 信号量
key + 0x20000.. key + (1+nr)*0x10000   每个 reader 的信号量组
key + 0xa0000.. 向上                    每个 buffer 一个 shm 段
```

DataBlock 对的 header 环整体占据 `key+1` 的同样布局（plain +1，
不是 key increment）。`dada_cleanup` 对两个 base 都做扫描。

### 动态监视（dada_view）

浏览器实时动画展示环的读写位置（只读 viewer，不影响运行中的管线）：

```bash
./build/test/test_write dada 60 &          # 或任意真实管线
python3 apps/dada_view.py -k dada          # 打开 http://127.0.0.1:8765/
```

页面内容：环形图（槽位按 未写入/已回收/已填充/写者正在写 着色，红箭头 =
`w_buf_curr`，彩点 = 各 reader 的 `r_buf`，外圈弧 = 各 reader 未读跨度）、
头环 8 段迷你图、线性视图、填充率历史曲线，以及 writer/reader/xfer
计数器表格。`--once` 打印一次文本快照；`?ms=100` 调整刷新周期。

### 故障排查

| 现象 | 原因与处置 |
| --- | --- |
| `create() EEXIST` / `connect() 永远失败` | 崩溃遗留的孤儿 IPC 对象 → `./build/apps/dada_cleanup <key>` |
| `shmget` ENOSPC / EINVAL | `kernel.shmmax`/`shmmni` 太小 → sysctl 调大 |
| 中断后阻塞调用返回 None/-1 | 查 `interrupted`（Python）/`was_interrupted()`（C++），是中断不是错误 |
| `connect(): key 0x... is not a compatible jue ring` | 环由旧布局库创建（magic/layout 不符）→ `dada_cleanup <key>` 后重建 |
| CUDA 拷贝失败 | 现在会 fail-fast 报错（旧版静默丢弃，会导致数据损坏） |

### Python 快览

```python
import sys; sys.path.insert(0, "build/src/python")
import jue

# 前置：jue.IpcBuf().create(0xdada+1, 4, 4096, 1) 与
#       jue.IpcBuf().create(0xdada,   4, 64*1024, 1)（或用 dada_db 创建）

# --- 写者：先 lock+open，读者再接入 ---
w = jue.DataBlockWrite("dada")
w.lock()
w.open()
w.write_header("HDR_VERSION 1.0\nNBUFS 4\n")

mv = w.open_block()            # 可写 memoryview，nbytes == w.data_bufsz
mv[:64] = b"x" * 64
w.close_block(64)              # 提交本块的实测字节数
w.close()                      # EOD
w.unlock()

# --- 读者 ---
r = jue.DataBlockRead("dada")
with r:                        # __enter__ = lock(), __exit__ = unlock()
    header = r.read_header()   # bytes；也可用 r.header
    while (buf := r.open_block()) is not None:   # EOD/中断返回 None
        if r.interrupted:
            break              # 中断而非 EOD
        process(bytes(buf[:r.buf_bytes]))
        r.close_block(r.buf_bytes)

# --- 观测者（不消耗） ---
v = jue.DataBlockView("dada")
with v:
    obs = v.open_block()       # readonly memoryview
    v.close_block(0)
```

随块元数据与落后策略（低层 `IpcBuf` 上也有同名 API）：

```python
# 写者：发布块前随块写入元数据（在 close_block 之前）
mv = w.open_block()
w.set_block_meta(seq=42, user0=timestamp_ns, flags=1)   # flags bit0 = 坏块标记
w.close_block(len)

# 读者：拿到块的同时读到元数据
meta = r.get_block_meta()      # {'seq': 42, 'user0': ..., 'user1': 0, 'flags': 1} 或 None
if r.was_dropped():            # 本块经过了落后-跳跃重锚（仅 LAGGING 策略下发生）
    ...
r.lag_blocks()                 # 距写者的落后块数

# 写者侧开启落后策略（默认 NEVER = 永远背压）
buf = jue.IpcBuf()
buf.connect(0xdada)
buf.lock_write()
buf.set_drop_policy(jue.DropPolicy.LAGGING, max_lag_blocks=4)
```

流式接口 `jue.IpcIO` 同样支持 `with`：`__enter__` 按 `read_write_mode`分发到 `begin_writing`/`begin_reading`，`__exit__` 对应 `end_*`。`jue.StopFlag` + `block.set_interrupt(flag)` 可从信号处理器或别的线程打断本线程的阻塞调用。

`jue.IpcBuf`/`jue.IpcIO`/`jue.DataBlock*` 上阻塞调用的失败契约：

- C++：阻塞调用失败返回 `nullptr`/`-1`，`was_interrupted()` 区分中断；clients 层错误以 `std::runtime_error` 抛出（Python 侧表现为`RuntimeError`）。
- Python：`lock_write/lock_read/zero_next_write` 等直接方法失败抛`ValueError`；clients 层失败抛 `RuntimeError`；EOD/中断不抛——返回`None` 并用 `.interrupted` 区分。

### 安装（版本化交付 / find_package 集成）

```bash
cmake --install build --prefix /usr/local
```

安装内容：`lib/libjuebuffer.so.3`、`lib/libjueclients.so.3`（SONAME 版本化，
开发符号链接 `.so` 同附）、`include/smbuf/*.h` 与 `include/clients/*.h`、
`bin/dada_*` 工具，以及 CMake 包 `lib/cmake/jue/`。下游项目直接：

```cmake
find_package(jue 3.0 REQUIRED CONFIG)
target_link_libraries(myapp PRIVATE jue::jueclients)   # 头文件包含路径自动就位
```

### 回归测试

```bash
ctest --test-dir build --output-on-failure # 全部注册测试
./build/test/test_ipcbuf_blocking          # C++ 阻塞语义回归
./build/test/test_crash_safety             # 崩溃/损坏段/元数据/落后策略混沌测试
python3 test/test_ipcbuf.py                # IpcBuf 写/观/读 roundtrip
python3 test/test_dadablock.py             # DataBlock 三角色 roundtrip
python3 test/test_stopflag.py              # 可中断阻塞
python3 test/test_multixfer.py             # 多 transfer
```

### License

Academic Free License 2.1 (src/clients 与上游 PSRDADA 派生部分)。
