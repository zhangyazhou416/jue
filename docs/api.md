# jue API 参考

分层结构：`smbuf`（`IpcBuf` 单环 + `IpcIO` 流式）→ `clients`（`DataBlock{Write,Read,View}` 头环+数据环角色封装）→ `apps`（命令行工具）→ Python 模块 `jue`（pybind11）。入门示例见 [tutorial.md](tutorial.md)。

## 约定

**失败契约**

- `IpcBuf`（C++）：阻塞调用（`get_next_write` / `get_next_read` / `get_next_readable` / `zero_next_write`）失败返回 `nullptr`，其余返回 `-1`；用 `was_interrupted()` 区分"被中断"与 EOD/硬错误。
- `clients` 层（C++）：错误抛 `std::runtime_error`；析构函数不抛（尽力 unlock/disconnect 并吞掉失败）。`disconnect()` 幂等。
- Python：`lock_write` / `lock_read` / `zero_next_write` / `enable_sod` 等直接方法失败抛 `ValueError`；clients 层失败抛 `RuntimeError`；**EOD 与中断不抛**——返回 `None`，用 `interrupted` 属性区分。

**线程契约**：单个对象（任何层）不是线程安全的——每线程各建一个（可连同一个环，各自读者槽位）。跨进程安全由环协议保证：单写多读 + viewer，读者崩溃不死锁写者。

**中断**：`set_interrupt()` 注册 async-signal-safe 的 `volatile int*`（C++）或 `StopFlag`（Python）；所有阻塞等待在标志置位后 ~200 ms 内退出。

## 枚举

### `jue::State`（Python `jue.State`）

| 值 | 含义 |
| --- | --- |
| `DISCONNECTED` | 未连接 |
| `VIEWER` | 已连接，观测者 |
| `WRITER` / `WRITING` / `WCHANGE` | 持写者锁 / 正在写 / transfer 切换中 |
| `READER` / `READING` / `RSTOP` | 持读者锁（等 SOD）/ 正在读 / 到 EOD |
| `VIEWING` / `VSTOP` | 观测中 / 观测到 EOD |

`state_name(State)` 返回可读名称。完整状态转移图见 [tutorial.md](tutorial.md) §6.1。

### `jue::IpcBuf::DropPolicy`（Python `jue.DropPolicy`）

| 值 | 含义 |
| --- | --- |
| `NEVER` | 默认。永远背压：读者不归还槽位写者就阻塞，数据不丢 |
| `LAGGING` | 读者落后达到 `max_lag_blocks`（0 = 自动 = nbufs）时回收其槽位，写者继续；被越过的读者下次读取重锚到最旧完整块，`was_dropped()` 报告 `true` |

---

## smbuf 层

### `IpcBuf`（C++，`#include "smbuf/ipcbuf.hpp"`）

不可拷贝、可移动。一个对象一个角色：单写者 XOR 最多 `n_readers` 个读者 + 任意 viewer。

#### 生命周期

| 方法 | 说明 |
| --- | --- |
| `create(key, nbufs, bufsz, num_readers, device_id=-1, shm_flags=0)` | 创建环。`device_id ≥ 0` 时缓冲分配在 GPU；`shm_flags` 可 OR `SHM_HUGETLB` 等。参数全量校验 |
| `connect(key)` | 连接已有环。先校验 `magic`/`layout_version`，不兼容报错（提示 `dada_cleanup`） |
| `disconnect()` | 脱离共享内存，IPC 资源保留 |
| `destroy()` | 删除全部 shm 段与信号量（创建者调用） |

#### 写者操作

| 方法 | 说明 |
| --- | --- |
| `lock_write()` / `unlock_write()` | 获取/释放写者锁（互斥） |
| `enable_sod(start_buf, start_byte)` | 开流（等各读者 SOD ack）；`disable_sod()` 撤销 |
| `enable_eod()` | 关流（读者随后 `get_next_read` 返回空） |
| `get_next_write()` → `char*` | 下一空块（`bufsz` 字节）；满环阻塞（背压） |
| `mark_filled(nbytes)` | 发布本块 `nbytes` 字节；transfer 末块等 EOD ack |
| `zero_next_write()` | 清零并发布下一块（占位） |
| `tell_write()` → `int64_t` | 本 transfer 内写字节偏移 |

#### 读者操作

| 方法 | 说明 |
| --- | --- |
| `lock_read()` / `unlock_read()` | 获取/释放读者槽（自动分配最旧可用槽 `iread`） |
| `get_next_read(uint64_t* bytes)` → `char*` | 下一满块；无数据阻塞，EOD/中断返回 `nullptr` |
| `mark_cleared()` | 归还槽位（必须调用，否则写者最终停住） |
| `get_next_readable(uint64_t* bytes, char* interrupt)` → `char*` | viewer 路径：只看不消耗、不要求读者锁；futex 等写者推进 |
| `tell_read()` → `int64_t` | 本 transfer 内读字节偏移 |

#### 随块元数据（布局 v3）

| 方法 | 说明 |
| --- | --- |
| `set_block_meta(seq, user0=0, user1=0, flags=0)` | 写者：给当前正填的块附元数据。仅在 `get_next_write` 之后、`mark_filled` 之前合法；否则返回 -1 |
| `get_block_meta()` → `const ipcbufmeta_t*` | 读者/viewer：最近一次 `get_next_read`/`get_next_readable` 块的元数据；未拿到过块返回 `nullptr`。指针在下次阻塞读调用前有效，要保留请拷贝 |

```c
typedef struct {           /* 共 32 字节 */
    uint64_t seq;          /* 写者赋的块序号 */
    uint64_t user[2];      /* 自定义载荷（时间戳、丢块数…） */
    uint32_t flags;        /* JUESMBUF_META_BAD = 0x1：坏块/填充块 */
    uint32_t _pad;
} ipcbufmeta_t;
```

元数据随数据一起发布：写者在就绪票据发布**前**写槽，读者消费票据**后**读槽，SEQ_CST 票据 RMW 保证两侧顺序——无额外同步。

#### 落后策略

| 方法 | 说明 |
| --- | --- |
| `set_drop_policy(policy, max_lag_blocks=0)` | 写者行为。`max_lag_blocks=0` 自动 = `nbufs`（套圈点） |
| `get_drop_policy()` / `get_drop_max_lag()` | 查询当前配置 |
| `lag_blocks(iread)` → `uint64_t` | 读者 `iread` 距写者 `w_buf_next - r_buf`。跟得上 ∈ [1, nbufs)；≥ nbufs 即被套圈。`iread` 传 -1 表示本对象自己的槽 |
| `was_dropped()` → `bool` | 读者：最近一次 `get_next_read` 是否发生落后-跳跃重锚（中间块已丢）。每次阻塞调用开始时清零 |

#### 可中断与诊断

| 方法 | 说明 |
| --- | --- |
| `set_interrupt(volatile int* flag)` | 注册停止标志（信号处理器置 1）；阻塞等待 ~200 ms 内退出 |
| `was_interrupted()` | 最近阻塞调用是否因中断早退（vs EOD/错误）；每次阻塞调用开始时清零 |

#### 状态与属性查询

`get_state()` / `set_state()`、`is_writer()`、`is_writing()`、`is_wchange()`、`is_reader()`、`sod()`、`eod()`、`get_iread()`；几何：`get_nbufs()`、`get_bufsz()`、`get_device_id()`、`get_nreaders()`；计数：`get_write_count()`（= `w_buf_curr`）、`get_write_index()`、`get_read_count()`、`get_read_index()`、`get_nfull()`（本读者可读块数）、`get_nclear()`（已归还块数）、`get_sodack()` / `get_eodack()` / `get_reader_conn()`，以及 `*_iread(i)` 逐读者版本；transfer：`get_write_byte_xfer()`、`get_write_count_xfer()`；`get_sod_minbuf()`、`set_soclock_buf()`。

#### 内存管理与重置

`lock_buffers()`（mlock，需 root）、`unlock_buffers()`、`page_buffers()`（清零并预调页）；`reset()`（软复位：写者重绕读者位置，读者侧 no-op）、`hard_reset()`（全部计数与 transfer 元数据清零）。

#### 原始访问（CUDA 互操作 / 调试）

`get_sync_ptr()`（`ipcsync_t*`）、`get_buffer_ptrs()` / `get_buffer_ptr(idx)`、`get_syncid()`、`get_semid_connect()`、`get_semid_data_at(i)`、`get_xfer()`/`set_xfer()`、`get_viewbuf()`/`set_viewbuf()`。

### `IpcIO`（C++，继承 `IpcBuf`，`smbuf/ipcio.hpp`）

在 `IpcBuf` 上加流式/块式 I/O——clients 层的引擎。

- 流：`open(char rdwrt)`（`'r'`/`'W'` 风格）、`close()`、`stop()`（关流不解锁）、`is_open()`、`write(ptr, bytes)`、`read(ptr, bytes)`、`seek(offset, whence)`、`start(byte)`。
- 生命周期细分：`begin_writing()`/`end_writing()`、`begin_reading()`/`end_reading()`。
- 块接口：`open_block_write(&block_id)`、`update_block_write(bytes)`、`close_block_write(bytes)`、`open_block_read(&curbufsz, &block_id)`、`close_block_read(bytes)`、`zero_next_block()`。
- 查询：`sod_minimum()`、`space_left()`、`percent_full()`、`soclock_byte()`。

---

## clients 层

`#include "clients/blockwrite.h"` / `blockread.h` / `blockview.h`。一个对象 = 头环（`key+1`）+ 数据环（`key`）+ 一个角色。key 用十六进制字符串（`"dada"`）。

### `DataBlock`（基类）

| 成员 | 说明 |
| --- | --- |
| `connect()` / `connect(timeout)` | 连接两个环；带秒数超时版每秒重试，超时抛 `RuntimeError` |
| `disconnect()` | 脱离（幂等） |
| `lock()` / `unlock()` | 纯虚：进入/退出角色（见各子类） |
| `open_block()` / `close_block(bytes)` | 纯虚：拿块 / 交还块 |
| `close()` | 纯虚：角色相关的"结束读/写" |
| `get_data_bufsz()` / `get_data_nbufs()` / `get_header_bufsz()` / `get_header_nbufs()` | 几何 |
| `is_block_open()` / `is_block_full()` / `get_buf_id()` | 当前块状态 |
| `get_header()` → `const char*` | 本地 ASCII 头副本（读者 `read_header()` 之后有效） |
| `get_device()` | 数据所在 CUDA 设备（-1 = 主机） |
| `register_cuda()` / `unregister_cuda()` | 页锁/解锁数据缓冲（`cudaHostRegister`），无 CUDA 构建时 no-op |
| `set_interrupt(volatile int*)` / `was_interrupted()` | 同时作用于头环与数据环 |

### `DataBlockWrite`

| 方法 | 说明 |
| --- | --- |
| `lock()` | 获取写者锁（头环 + 数据环） |
| `write_header(const char* hdr)` | 发布 ASCII 头（覆盖旧内容） |
| `open()` | 打开数据流（`open('W')`），首块前必须调用 |
| `open_block()` → `void*` | 下一空块（`data_bufsz` 字节），满环阻塞 |
| `set_block_meta(seq, user0=0, user1=0, flags=0)` | 给**已打开**的块附元数据（`close_block` 前调用） |
| `close_block(uint64_t bytes)` | 发布本块 `bytes` 字节 → 0 成功 / -1 失败 |
| `update_block(uint64_t bytes)` | 记录部分写进度（不发布） |
| `write_data(void* ptr, size_t bytes)` | 流式写（任意长度，需先 `open()`）→ 已写字节 |
| `zero_next_block()` | 清零并发布下一块 |
| `page()` | 把数据缓冲预调入 RAM |
| `set_device(int id)` | 绑定 CUDA 设备并分配 staging 缓冲 |
| `close()` | 关流（发 EOD），保留写者锁 |
| `unlock()` | `close`（若未关）+ 释放写者锁 |

### `DataBlockRead`

| 方法 | 说明 |
| --- | --- |
| `lock()` | 拿读者槽 + 等待 SOD（阻塞） |
| `read_header()` → `char*` | 读下一头（阻塞；被中断返回 `nullptr`） |
| `open_block()` → `void*` | 下一满块（合法字节 `get_buf_bytes()`）；EOD/中断返回 `nullptr` |
| `get_block_meta(&seq, &user0, &user1, &flags)` → `bool` | 当前块元数据（`open_block()` 后有效；无块返回 `false`） |
| `was_dropped()` | 最近一次 `open_block()` 是否落后-跳跃重锚 |
| `lag_blocks()` | 本读者距写者的块数 |
| `close_block(uint64_t nbytes)` | 消费 `nbytes` 字节并归还槽位 |
| `read(void* ptr, size_t bytes)` / `seek(int64_t offset, int whence)` / `get_buf_bytes()` | 流式接口（whence 0/1/2 = SET/CUR/END） |
| `close()` | 重置读位置并结束读（保留锁） |
| `unlock()` | 释放读者槽 |

### `DataBlockView`

非消耗观测：不还槽、不推进，跟随最慢真实读者。

| 方法 | 说明 |
| --- | --- |
| `lock()` / `unlock()` | 进入/退出 viewer 角色 |
| `read_header()` | 读头（不标记头环清空） |
| `open_block()` → `void*` | 当前块整槽只读（部分填充槽的尾部可能是陈旧数据） |
| `close_block(bytes)` | no-op（接口齐性） |
| `get_block_meta(...)` | 同读者；`open_block()` 后有效 |
| `lag_blocks()` | 所有已配置读者槽的最大落后距离（无读者为 0） |
| `eod()` → `int` | 本 view 是否已看到 transfer 末尾 |
| `view_eod(byte_resolution)` | 把 view 位置对齐到 `byte_resolution` 的下一倍数（帧对齐） |
| `read(ptr, bytes)` / `seek(offset, whence)` | 非消耗流式读 |

---

## Python 模块 `jue`

`build/src/python` 下的 pybind11 模块。所有阻塞调用在等待期间释放 GIL；
memoryview 经 buffer-protocol 导出链持有底层块引用——view 存活期间块不会被 GC 断开。

### 对象总览

| Python 对象 | C++ 对应 | 用途 |
| --- | --- | --- |
| `jue.IpcBuf` | `IpcBuf` | 单环低层接口（创建/连接/写/读/观） |
| `jue.IpcIO` | `IpcIO` | 流式 + 块式 I/O |
| `jue.DataBlockWrite` / `Read` / `View` | 同名 | 头环+数据环三角色 |
| `jue.StopFlag` | `volatile int*` | 可中断阻塞的停止标志 |
| `jue.State` / `jue.DropPolicy` | 同名枚举 | 状态 / 落后策略 |
| `jue.state_name(s)` | `state_name()` | 状态可读名 |

### `jue.IpcBuf`

- **构造与生命周期**：`IpcBuf()`；`create(key, nbufs, bufsz, num_readers, device_id=-1, shm_flags=0)`、`connect(key)`、`disconnect()`、`destroy()`。
- **写者**：`lock_write()`、`unlock_write()`、`enable_sod(start_buf, start_byte)`、`disable_sod()`、`enable_eod()`、`get_next_write()` → 可写 `memoryview`（`bufsz` 字节）或 `None`、`mark_filled(nbytes)`、`zero_next_write()`、`tell_write()`。
- **读者**：`lock_read()`、`unlock_read()`、`get_next_read()` → 只读 `memoryview`（长度=有效字节）或 `None`、`mark_cleared()`、`tell_read()`。
- **viewer**：`get_next_readable()` → 只读 `memoryview` 或 `None`。
- **元数据与落后策略**：`set_block_meta(seq, user0=0, user1=0, flags=0)`（失败抛 `ValueError`）、`get_block_meta()` → `dict{seq, user0, user1, flags}` 或 `None`、`set_drop_policy(policy, max_lag_blocks=0)`、`lag_blocks(iread)`、`was_dropped`（只读属性）。
- **中断**：`set_interrupt(flag: StopFlag)`（buffer 持有 flag 引用）、`interrupted`（只读属性）。
- **内存/重置**：`lock_buffers()`、`unlock_buffers()`、`page_buffers()`、`reset()`、`hard_reset()`、`set_soclock_buf()`。
- **逐读者计数**：`read_count_iread(i)`、`nclear_iread(i)`、`nfull_iread(i)`、`sodack_iread(i)`、`eodack_iread(i)`、`reader_conn_iread(i)`。
- **只读属性**：`state`、`iread`、`is_writer`、`is_writing`、`is_wchange`、`is_reader`、`sod`、`eod`、`nbufs`、`bufsz`、`device_id`、`nreaders`、`write_count`、`write_index`、`read_count`、`read_index`、`nclear`、`nfull`、`sodack`、`eodack`、`reader_conn`、`sod_minbuf`、`write_byte_xfer`、`write_count_xfer`、`read_sem_count`、`write_sem_count`、`syncid`、`semid_connect`。
- **可写属性**：`xfer`、`viewbuf`。
- **调试/原始访问**：`buffer_ptr(idx)` → 整数地址、`sync_ptr()` → 整数地址、`semid_data_at(i)`。

> `IpcIO` 继承以上全部；自身新增：`open(rdwrt)`、`close()`、`stop()`、`is_open`、`begin_writing()`/`end_writing()`、`begin_reading()`/`end_reading()`、`start(byte)`、`write(data)`/`read(nbytes)`/`seek(offset, whence)`/`tell()`、`open_block_write()`/`update_block_write(n)`/`close_block_write(n)`、`open_block_read()`/`close_block_read(n)`、`zero_next_block()`、`sod_minimum()`、`space_left()`、`percent_full()`、`soclock_byte()`、`read_write_mode`。支持 `with`（`__enter__` 按模式分发 `begin_writing`/`begin_reading`）。

### `jue.DataBlockWrite` / `DataBlockRead` / `DataBlockView`

三角色均支持 `with`（`__enter__` = `lock()`，`__exit__` = `unlock()`）。

**共同基类属性/方法**：`connect()`、`connect(timeout)`、`disconnect()`、`set_interrupt(flag)`、`interrupted`、`register_cuda()`、`unregister_cuda()`、`data_bufsz`、`data_nbufs`、`header_bufsz`、`header_nbufs`、`is_block_open`、`is_block_full`、`buf_id`、`device`、`header`（本地头副本 `bytes`）。

**Write**：`lock()`、`open()`、`write_header(header)`、`open_block()` → 可写 view、`set_block_meta(seq, user0=0, user1=0, flags=0)`、`close_block(nbytes)`、`update_block(nbytes)`、`write_data(data)` → 字节数、`zero_next_block()`、`page()`、`set_device(id)`、`close()`、`unlock()`。

**Read**：`lock()`、`read_header()` → `bytes` 或 `None`、`open_block()` → 只读 view 或 `None`、`buf_bytes`（当前块合法字节）、`get_block_meta()` → dict 或 `None`、`was_dropped`、`lag_blocks()`、`close_block(nbytes)`、`read(nbytes)` → `bytes`、`seek(offset, whence)`、`close()`、`unlock()`。

**View**：`lock()`、`read_header()`、`open_block()` → 只读 view（整槽）、`close_block(n)`（no-op）、`get_block_meta()`、`lag_blocks()`、`eod()` → `bool`、`view_eod(byte_resolution)`、`read(nbytes)` → `bytes` 或 `None`、`seek(offset, whence)`、`unlock()`。

### `jue.StopFlag`

`set()`（置位，唤醒注册的阻塞调用）、`clear()`、`is_set`。配合 `<对象>.set_interrupt(flag)` 使用；async-signal-safe，可从信号处理器或其他线程置位。

---

## 命令行工具（apps）

| 工具 | 用途 | 常用选项 |
| --- | --- | --- |
| `dada_db` | 创建/销毁环对 | `-k key` `-n nbufs` `-b bufsz` `-a hdrsz` `-r nread` `-d`（销毁）`-l`（mlock）`-p`（预调页）`-c node`（NUMA，hwloc）`-g id`（GPU，CUDA）`-u`/`-z`（大页）`-w`（持久模式） |
| `dada_monitor` | 每秒打印环状态表（FRE/FUL/CLR/LAG/W/R，头环与数据环各一块） | `-k key` |
| `dada_header` | 打印 ASCII 头 | `-k key`；`-a` 持续跟踪（去重，写者关闭即退） |
| `dada_speed` | 端到端吞吐基准（fill = 写者 memcpy，e2e = 最慢读者；逐块序号校验） | `-t secs` `-n nbufs` `-b bufsz` `-r nread` `-s`（瘦模式，不打 memcpy）`-k key` |
| `dada_cleanup` | 清理孤儿 IPC 对象 | `<key>`；`-n ninc` 扫描的 key 增量数（默认 64） |
| `dada_view.py` | 浏览器实时环动画（只读 viewer） | `-k key`；`--once` 文本快照；URL `?ms=100` 调刷新周期 |

## key 与共享段布局

`IpcBuf::create(key, ...)` 自 base key 按 `JUE_KEY_INCREMENT`（0x00010000）分配：

```
key + 0x00000    sync 控制段（ipcsync_t + 占用计数 + key 数组 + 元数据槽，对齐）
key + 0x10000    connect 信号量
key + 0x20000..  每 reader 信号量组
key + 0xa0000..  每 buffer 一个 shm 段
```

DataBlock 的头环整体占据 `key+1` 的同样布局。`ipcsync_t` 为布局 v3：行 0 = 格式身份（`magic` 0x4A554531 "JUE1" + `layout_version`=3），每读者一条 64B 缓存行（`full`/`clear` 原子票据），`w_notify` 与写者计数各自成行；段尾跟随每 buffer 32B 元数据槽。改任何布局都会 `JUESMBUF_LAYOUT_VERSION` 递增，旧环由 `connect()` 拒绝。详见 `include/smbuf/ipcsync.h` 与 [README](../README.md)。

## 安装（find_package 集成）

```bash
cmake --install build --prefix /usr/local
```

交付内容：`lib/libjuebuffer.so.3`、`lib/libjueclients.so.3`（SONAME 版本化）、头文件、`bin/dada_*`、CMake 包 `lib/cmake/jue/`。下游：

```cmake
find_package(jue 3.0 REQUIRED CONFIG)
target_link_libraries(myapp PRIVATE jue::jueclients)   # 或 jue::juebuffer（仅 smbuf 层）
```

Python 模块不随 `cmake --install` 安装，直接引用 `build/src/python` 或自行拷贝 `jue*.so`。
