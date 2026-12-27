<div align="center">
  <img src="docs/jue_icon.png" width="120" alt="JUE — two jades joined, twin rings forming JUE"/>
</div>

## JUE (Joint Unified Efficient ringbuffer)
> 珏 (jue), two pieces of jade joined into one —— *Shuowen Jiezi*.
> The icon shows the twin rings joined together: the header ring and the data
> ring form a pair, and the notches on the rings are buffer slots.

[中文文档](README.zh-CN.md)

A PSRDADA-style shared-memory ring buffer for radio-astronomy pipelines: a high-throughput bridge between acquisition, processing, and archival processes. System V shared memory carries the data; atomic counters + futexes carry hot-path synchronization; System V semaphores handle lifecycle events (SOD/EOD, reader liveness, role locking).

> Documentation (in Chinese): [Tutorial](docs/tutorial.md) — from command-line tools to building pipelines in C++/Python; [API Reference](docs/api.md) — full method signatures, failure contracts, and tool options.

---

### Design Overview

![JUE design overview: DataBlock ring pair (key, key+1) with writer / reader / viewer roles](docs/design_overview.png)

> Vector source: [docs/design_overview.svg](docs/design_overview.svg) (after editing the layout, re-export with
> `rsvg-convert -z 2 -o docs/design_overview.png docs/design_overview.svg`)

- **Single writer, multiple readers, plus any number of observers (viewers)**: writers fill buffers, readers consume and return slots, viewers only watch without consuming. Note that a viewer's position is the minimum `r_buf` across all real readers and does not advance on its own — with no reader consuming, a viewer repeatedly sees the same block (`dada_header -a` therefore deduplicates automatically and exits when the writer closes).
- **No semaphores on the hot path**: writer→reader data-ready/recycle handshakes use atomic ticket counters in shared memory (one cache line per reader in `ipcreader_t`: `reader[i].full` for data-ready tickets and `reader[i].clear` for slot-recycle tickets, using GCC `__atomic_*` builtins) + futex waits with bounded slices (200 ms). Semaphores are used only for low-frequency lifecycle events (SOD/EOD acknowledgement, reader liveness checks, writer/reader slot locking).
- **Interruptible blocking**: `set_interrupt()` registers an async-signal-safe `volatile int*` flag; all blocking waits (`get_next_write` / `get_next_read` / `get_next_readable` / `zero_next_write`) exit within ~200 ms once the flag is set, and `was_interrupted()` distinguishes an interrupt from EOD/error.
- **Viewers no longer poll**: every time the writer advances `w_buf_curr` it atomically increments the shared-memory `w_notify` counter and wakes futex waiters; the viewer waits on this counter in 200 ms futex slices, waking immediately when data arrives instead of spinning every 100 ms when idle.
- **Crash safety**: a crashed reader is detected via the READER_CONN semaphore's `SEM_UNDO`, and its leftover clear tickets are invalidated so the writer never deadlocks; a crashed writer is detected by readers through the EOD/timeout path.
- **Validate on attach**: before touching any field, `connect()` checks the shared segment's `magic`/`layout_version` and rejects incompatible rings; `create()` fully validates `nbufs`/`bufsz`/`num_readers` (out-of-range parameters produce errors rather than out-of-bounds writes).
- **Per-block metadata**: the writer fills a metadata slot before publishing a block, and readers/viewers see it as soon as they get the block (C++ `set_block_meta`/`get_block_meta`, same-named Python API). The SEQ_CST RMW on the ready ticket guarantees the metadata becomes visible together with the data, with no extra synchronization.
- **Lag policy**: the default `NEVER` always applies backpressure (the writer does not advance unless readers consume); `set_drop_policy(DropPolicy::LAGGING, max_lag)` lets the writer advance past readers whose lag reaches the threshold, and such readers re-anchor to the oldest complete block on their next read and report it via `was_dropped()`. `lag_blocks()` queries each reader's lag in blocks at any time (the LAG column in `dada_monitor`).

### Modules

| Layer | Contents |
| --- | --- |
| `smbuf` | `IpcBuf` (ring buffer), `IpcIO` (streaming I/O), `ipcsync_t` (shared-memory control structure) |
| `clients` | `DataBlock` (header+data pair), the three roles `DataBlockWrite` / `DataBlockRead` / `DataBlockView` |
| `apps` | `dada_db` (create/destroy), `dada_monitor` (state monitor), `dada_header` (view ASCII header), `dada_cleanup` (orphan IPC cleanup) |
| `python` | `jue` module: `IpcBuf` / `IpcIO` / `DataBlock{Write,Read,View}` / `StopFlag` |

### Build

```bash
sudo sysctl -w kernel.shmmax=68719476736   # per-segment shared memory limit (adjust as needed)
sudo sysctl -w kernel.shmmni=4096          # maximum number of segments
pip install pybind11-stubgen               # only needed for Python stubs

cmake -S . -B build && cmake --build build -j
```

| Method | Command |
| ----- | ----- |
| Default | `cmake` (automatically finds system python3) |
| Modern style | `cmake .. -DPython_EXECUTABLE=/path/to/python` |
| Traditional style | `cmake .. -DPYTHON_EXECUTABLE=/path/to/python` |

Optional features: CUDA GPU buffers (CUDAToolkit auto-detected), hwloc NUMA binding (`-DHAVE_HWLOC=ON`), huge pages (`dada_db -u`; requires preconfigured `vm.nr_hugepages`).

**Note (layout v3 / ABI)**: `ipcsync_t` is reorganized per cache line (64B) — one cache line per reader, and the writer counters and notification each get their own line, eliminating false sharing with multiple readers. Line 0 is the format identity (`magic` + `layout_version`), written last by `create()` and checked first by `connect()`: segments from an older library or a different format produce a clear error (suggesting `dada_cleanup`) instead of undefined behavior. The sync segment is followed by a 32-byte metadata slot per buffer (`ipcbufmeta_t`: sequence number + two 64-bit user fields + flags), published together with the data block. This layout is **incompatible** with older rings: after upgrading the code you must run `dada_cleanup <key>` to clear the old ring and recreate it. On attach, the data buffers make a best-effort `madvise(MADV_HUGEPAGE)` (transparent huge pages; the kernel needs `transparent_hugepage=madvise` or `always`; explicit huge pages still use `dada_db -u`).

### Quick Start

```bash
# 0) System parameters (needed for very large buffers; the default /proc/sys/kernel/shmmax is often too small)
sudo sysctl -w kernel.shmmax=<round up bufsz*nbufs>
sudo sysctl -w kernel.shmmni=<number of segments needed>

# 1) Create the header+data ring pair
./build/apps/dada_db -k dada -n 8 -b 67108864 -r 2

# 2) Write (another terminal)
./build/test/test_write dada 10        # write for 10 seconds then EOD

# 3) Read and verify (third terminal, or afterwards)
./build/test/test_read dada

# 4) Monitor / view header
./build/apps/dada_monitor -k dada
./build/apps/dada_header -k dada

# 5) Clean up (or reclaim orphans after a crash)
./build/apps/dada_cleanup dada
```

### Capacity Formula (shmmax Budget)

Each `dada_db -n N -b B` ring pair occupies (sync segment + N data segments):

```
Sync segment:  align_up(sizeof(ipcsync_t) + N, alignof(key_t)) + N*sizeof(key_t)
               + N*32 (per-buffer metadata slots ipcbufmeta_t, aligned and placed at the end)
               (the CUDA path adds N*sizeof(cudaIpcMemHandle_t) between the key array and metadata)
Data segments: N segments, each B bytes
Header ring:   same sync-segment formula, but always 8 segments (JUESMBUF_XFERS, independent of -n), each = header buffer size
```

Segment budget: one DataBlock pair ≈ (N+8) buffer segments + 2×~10 auxiliary objects; `dada_db` restricts N to [1, 54] so all segments fall within `dada_cleanup`'s default scan range of 64 key increments (size `kernel.shmmni` accordingly for large deployments; with N > 54 you must also increase `dada_cleanup -n`).

### Benchmarks (dada_speed)

A parent process creates the ring pair and forks N readers; the writer fills blocks for a fixed duration, and each reader verifies the per-block sequence number (misalignment is reported as a seq error rather than silently producing wrong numbers):

```bash
# 1 writer + 4 readers, 3 rings x 64 MiB, run for 3 seconds
./build/apps/dada_speed -t 3 -n 3 -b 67108864 -r 4

# -s skinny mode: writer only stamps head/tail, no memcpy — isolates protocol/sync overhead
./build/apps/dada_speed -t 2 -r 1 -s

# small blocks, high frequency
./build/apps/dada_speed -t 3 -b 1048576 -r 4
```

Metric meanings: `fill` = writer memcpy throughput (production-side ceiling); `e2e` = bytes ÷ slowest reader time (bandwidth an actual pipeline gets). Reference values (i9-11900K, single socket, 64 MiB x 3 rings): fill ≈ e2e ≈ 16.7–16.8 GiB/s (almost no degradation for r=1..8; multiple readers share the same physical memory with no extra copies); 1 MiB small blocks ≈ 27.6 GiB/s; `-s` skinny mode ≈ 80,000 GiB/s, i.e. pure protocol/sync overhead is negligible.

### Threading Model (thread-safety contract)

- **One role per process**: a single `IpcBuf`/`IpcIO`/`DataBlock*` object is **not** thread-safe — do not share the same object across threads; for multithreading, create one per thread (each connected to the same ring with its own reader slot).
- **Cross-process safety**: the single-writer/multi-reader ring protocol is safe across processes; a crashed reader never deadlocks the writer.
- **Interrupt flag**: `StopFlag`/`volatile int*` is async-signal-safe and can be set from a signal handler or another thread; blocking calls exit within ~200 ms.
- **Python**: all blocking calls release the GIL while waiting, so other Python threads can run; memoryviews keep the underlying block alive through the buffer-protocol export chain (memoryview → `_RawBuffer` → block), so the block is not GC'd while the view is open.
- **Deadlock avoidance**: do not block waiting on the same ring while holding an IpcBuf object lock.

### IPC Key Layout

`IpcBuf::create(key, ...)` allocates incrementally from the base key by `JUE_KEY_INCREMENT` (0x00010000):

```
key + 0x00000   sync control segment (ipcsync_t + counters + key array, aligned)
key + 0x10000   connect semaphore
key + 0x20000.. key + (1+nr)*0x10000   semaphore group per reader
key + 0xa0000.. upward                   one shm segment per buffer
```

The header ring of a DataBlock pair occupies the same layout at `key+1` (plain +1, not a key increment). `dada_cleanup` scans both bases.

### Dynamic Monitor (dada_view)

Real-time browser animation showing ring read/write positions (a read-only viewer that does not disturb a running pipeline):

```bash
./build/test/test_write dada 60 &          # or any real pipeline
python3 apps/dada_view.py -k dada          # open http://127.0.0.1:8765/
```

Page contents: ring diagram (slots colored by unwritten / recycled / filled / writer-in-progress; red arrow = `w_buf_curr`, colored dots = each reader's `r_buf`, outer arcs = each reader's unread span), an 8-segment header-ring mini chart, a linear view, fill-rate history, and writer/reader/xfer counter tables. `--once` prints a single text snapshot; `?ms=100` adjusts the refresh interval.

### Troubleshooting

| Symptom | Cause & fix |
| --- | --- |
| `create() EEXIST` / `connect()` always fails | Orphaned IPC objects left by a crash → `./build/apps/dada_cleanup <key>` |
| `shmget` ENOSPC / EINVAL | `kernel.shmmax`/`shmmni` too small → raise via sysctl |
| Blocking call returns None/-1 after interrupt | Check `interrupted` (Python) / `was_interrupted()` (C++); it's an interrupt, not an error |
| `connect(): key 0x... is not a compatible jue ring` | Ring was created by an older-layout library (magic/layout mismatch) → `dada_cleanup <key>` then recreate |
| CUDA copy failure | Now fails fast with an error (older versions silently dropped it, causing data corruption) |

### Python at a Glance

```python
import sys; sys.path.insert(0, "build/src/python")
import jue

# Prerequisite: jue.IpcBuf().create(0xdada+1, 4, 4096, 1) and
#               jue.IpcBuf().create(0xdada,   4, 64*1024, 1) (or create via dada_db)

# --- Writer: lock+open first, then attach readers ---
w = jue.DataBlockWrite("dada")
w.lock()
w.open()
w.write_header("HDR_VERSION 1.0\nNBUFS 4\n")

mv = w.open_block()            # writable memoryview, nbytes == w.data_bufsz
mv[:64] = b"x" * 64
w.close_block(64)              # commit the actual byte count of this block
w.close()                      # EOD
w.unlock()

# --- Reader ---
r = jue.DataBlockRead("dada")
with r:                        # __enter__ = lock(), __exit__ = unlock()
    header = r.read_header()   # bytes; or use r.header
    while (buf := r.open_block()) is not None:   # returns None on EOD/interrupt
        if r.interrupted:
            break              # interrupted, not EOD
        process(bytes(buf[:r.buf_bytes]))
        r.close_block(r.buf_bytes)

# --- Viewer (does not consume) ---
v = jue.DataBlockView("dada")
with v:
    obs = v.open_block()       # readonly memoryview
    v.close_block(0)
```

Per-block metadata and lag policy (the same APIs exist on the low-level `IpcBuf`):

```python
# Writer: publish per-block metadata before closing the block
mv = w.open_block()
w.set_block_meta(seq=42, user0=timestamp_ns, flags=1)   # flags bit0 = bad-block marker
w.close_block(len)

# Reader: read metadata together with the block
meta = r.get_block_meta()      # {'seq': 42, 'user0': ..., 'user1': 0, 'flags': 1} or None
if r.was_dropped():            # this block came after a lag-skip re-anchor (LAGGING policy only)
    ...
r.lag_blocks()                 # lag in blocks behind the writer

# Enable the lag policy on the writer side (default NEVER = always backpressure)
buf = jue.IpcBuf()
buf.connect(0xdada)
buf.lock_write()
buf.set_drop_policy(jue.DropPolicy.LAGGING, max_lag_blocks=4)
```

The streaming interface `jue.IpcIO` also supports `with`: `__enter__` dispatches to `begin_writing`/`begin_reading` according to `read_write_mode`, and `__exit__` calls the matching `end_*`. `jue.StopFlag` + `block.set_interrupt(flag)` can interrupt a thread's blocking call from a signal handler or another thread.

Failure contract for blocking calls on `jue.IpcBuf`/`jue.IpcIO`/`jue.DataBlock*`:

- C++: blocking calls return `nullptr`/`-1` on failure, and `was_interrupted()` distinguishes interrupts; client-layer errors are thrown as `std::runtime_error` (`RuntimeError` in Python).
- Python: direct methods such as `lock_write/lock_read/zero_next_write` raise `ValueError` on failure; client-layer failures raise `RuntimeError`; EOD/interrupts do not throw — they return `None` and are distinguished via `.interrupted`.

### Installation (versioned delivery / find_package integration)

```bash
cmake --install build --prefix /usr/local
```

Installed contents: `lib/libjuebuffer.so.3`, `lib/libjueclients.so.3` (SONAME-versioned, with development `.so` symlinks), `include/smbuf/*.h` and `include/clients/*.h`, the `bin/dada_*` tools, and CMake package files under `lib/cmake/jue/`. Downstream projects can simply use:

```cmake
find_package(jue 3.0 REQUIRED CONFIG)
target_link_libraries(myapp PRIVATE jue::jueclients)   # include paths are set up automatically
```

### Regression Tests

```bash
ctest --test-dir build --output-on-failure # all registered tests
./build/test/test_ipcbuf_blocking          # C++ blocking semantics regression
./build/test/test_crash_safety             # crash/corrupted segment/metadata/lag-policy chaos test
python3 test/test_ipcbuf.py                # IpcBuf write/view/read roundtrip
python3 test/test_dadablock.py             # DataBlock three-role roundtrip
python3 test/test_stopflag.py              # interruptible blocking
python3 test/test_multixfer.py             # multiple transfers
```

### License

Academic Free License 2.1 (src/clients and portions derived from upstream PSRDADA).
