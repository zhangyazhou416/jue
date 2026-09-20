#!/usr/bin/env python3
"""dada_view - live web visualization of a jue/DADA shared-memory ring.

Attaches to a ring pair (data ring at `key`, header ring at `key+1`) as a
passive viewer, samples the shared `ipcsync_t` control block directly, and
serves a browser page that animates:

  - the data ring: slot state (virgin / free / filled / being written),
    writer position arrow, per-reader position markers and unread arcs
  - the header ring (8 fixed segments, same coloring)
  - a linear "tape" view of the same positions
  - a fill-level history sparkline
  - live counters: writer state/xfer, per-reader state/r_buf/full/clear,
    per-xfer SOD/EOD descriptors

Read-only by construction: the viewer never touches reader or writer state.

Usage:
    dada_view.py [-k key] [-p port] [--host HOST] [--once]

    key      hexadecimal ring key (default dada)
    port     HTTP port (default 8765); open http://127.0.0.1:PORT/
    --once   print one text snapshot and exit (no web server)

Requires the built jue Python module (build/src/python).  The ctypes
mirror of ipcsync_t below is pinned by the static_asserts in
include/smbuf/ipcsync.h (sizeof(ipcreader_t) == 64, cache-line section
layout); sizeof is verified against the known 968-byte layout at startup.
"""

import argparse
import ctypes
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# ----------------------------------------------------------------------
# locate the built jue module (repo build tree next to this script)
# ----------------------------------------------------------------------

_BUILD_PY = Path(__file__).resolve().parent.parent / "build" / "src" / "python"
if _BUILD_PY.is_dir():
    sys.path.insert(0, str(_BUILD_PY))

try:
    import jue
except ImportError:
    sys.exit("dada_view: cannot import jue -- build first (cmake --build build), "
             f"or set PYTHONPATH (looked in {_BUILD_PY})")

# ----------------------------------------------------------------------
# ctypes mirror of ipcsync_t (include/smbuf/ipcsync.h)
# ----------------------------------------------------------------------

JUESMBUF_READERS = 8
JUESMBUF_XFERS = 8
JUESMBUF_CACHELINE = 64
IPCSYNC_SIZE = 968  # sizeof(ipcsync_t) on lp64, verified by static_asserts


class IpcreaderT(ctypes.Structure):
    _fields_ = [
        ("full", ctypes.c_int),
        ("clear", ctypes.c_int),
        ("r_buf", ctypes.c_uint64),
        ("r_xfer", ctypes.c_uint64),
        ("r_state", ctypes.c_int),
        ("pad", ctypes.c_char * (JUESMBUF_CACHELINE - 2 * 4 - 2 * 8 - 4)),
    ]


class IpcsyncT(ctypes.Structure):
    _fields_ = [
        ("reader", IpcreaderT * JUESMBUF_READERS),
        ("w_notify", ctypes.c_int),
        ("pad_notify", ctypes.c_char * (JUESMBUF_CACHELINE - 4)),
        ("w_buf_next", ctypes.c_uint64),
        ("w_buf_curr", ctypes.c_uint64),
        ("w_xfer", ctypes.c_uint64),
        ("w_state", ctypes.c_int),
        ("pad_writer", ctypes.c_char * (JUESMBUF_CACHELINE - 3 * 8 - 4)),
        ("semkey_connect", ctypes.c_int32),
        ("semkey_data", ctypes.c_int32 * JUESMBUF_READERS),
        ("nbufs", ctypes.c_uint64),
        ("bufsz", ctypes.c_uint64),
        ("n_readers", ctypes.c_uint32),
        ("on_device_id", ctypes.c_int32),
        ("s_buf", ctypes.c_uint64 * JUESMBUF_XFERS),
        ("s_byte", ctypes.c_uint64 * JUESMBUF_XFERS),
        # uint8 (not c_char): ctypes truncates c_char array fields at the
        # first NUL, which would break indexing — eod[0] is 0 on a fresh ring
        ("eod", ctypes.c_uint8 * JUESMBUF_XFERS),
        ("e_buf", ctypes.c_uint64 * JUESMBUF_XFERS),
        ("e_byte", ctypes.c_uint64 * JUESMBUF_XFERS),
    ]


if ctypes.sizeof(IpcsyncT) != IPCSYNC_SIZE:
    sys.exit(f"dada_view: ctypes ipcsync_t is {ctypes.sizeof(IpcsyncT)} bytes, "
             f"expected {IPCSYNC_SIZE} -- header layout changed, update the mirror")

STATE_NAMES = {
    0: "DISCONNECTED", 1: "VIEWER", 2: "WRITER", 3: "WRITING", 4: "WCHANGE",
    5: "READER", 6: "READING", 7: "RSTOP", 8: "VIEWING", 9: "VSTOP",
}


def sample_ring(buf):
    """Snapshot one attached IpcBuf's sync block as a plain dict."""
    sync = IpcsyncT.from_address(buf.sync_ptr())
    readers = []
    for i in range(min(sync.n_readers, JUESMBUF_READERS)):
        r = sync.reader[i]
        try:
            connected = (buf.reader_conn_iread(i) == 0)
        except Exception:
            connected = False
        readers.append({
            "iread": i,
            "r_buf": r.r_buf,
            "r_xfer": r.r_xfer,
            "r_state": r.r_state,
            "r_state_name": STATE_NAMES.get(r.r_state, str(r.r_state)),
            "full": r.full,
            "clear": r.clear,
            "connected": connected,
        })
    xfers = [{
        "s_buf": sync.s_buf[i],
        "s_byte": sync.s_byte[i],
        "eod": bool(sync.eod[i]),
        "e_buf": sync.e_buf[i],
        "e_byte": sync.e_byte[i],
    } for i in range(JUESMBUF_XFERS)]
    return {
        "nbufs": sync.nbufs,
        "bufsz": sync.bufsz,
        "n_readers": sync.n_readers,
        "w_buf_next": sync.w_buf_next,
        "w_buf_curr": sync.w_buf_curr,
        "w_xfer": sync.w_xfer,
        "w_state": sync.w_state,
        "w_state_name": STATE_NAMES.get(sync.w_state, str(sync.w_state)),
        "readers": readers,
        "xfers": xfers,
    }


class RingWatcher:
    """Owns the viewer connections and produces state snapshots."""

    def __init__(self, key: int):
        self.key = key
        self.data = None
        self.header = None
        err = []
        b = jue.IpcBuf()
        if b.connect(key) == 0:
            self.data = b
        else:
            err.append(f"数据环 key={key:x} 不存在或不可连接")
        h = jue.IpcBuf()
        if h.connect(key + 1) == 0:
            self.header = h
        else:
            err.append(f"头环 key={key + 1:x} 不存在(纯 IpcBuf 环属正常)")
        self.warnings = err

    def snapshot(self):
        st = {"key": f"{self.key:x}", "warnings": self.warnings,
              "data": None, "header": None}
        if self.data is not None:
            st["data"] = sample_ring(self.data)
        if self.header is not None:
            st["header"] = sample_ring(self.header)
        return st

    def close(self):
        for b in (self.data, self.header):
            if b is not None:
                try:
                    b.disconnect()
                except Exception:
                    pass


# ----------------------------------------------------------------------
# text snapshot (--once)
# ----------------------------------------------------------------------

def print_once(st):
    def show(tag, r):
        if r is None:
            print(f"{tag}: <不可连接>")
            return
        min_r = min((rd["r_buf"] for rd in r["readers"] if rd["connected"]),
                    default=r["w_buf_curr"])
        pending = max(r["w_buf_curr"] - min_r, 0)
        print(f"{tag}: {r['nbufs']} x {r['bufsz']} B | writer {r['w_state_name']}"
              f" w_xfer={r['w_xfer']} w_buf_curr={r['w_buf_curr']}"
              f" w_buf_next={r['w_buf_next']} | 待读 {pending}/{r['nbufs']}")
        for rd in r["readers"]:
            print(f"  reader[{rd['iread']}]: {rd['r_state_name']:<12}"
                  f" r_buf={rd['r_buf']:<8} r_xfer={rd['r_xfer']}"
                  f" full={rd['full']:<4} clear={rd['clear']:<4}"
                  f" {'已连接' if rd['connected'] else '离线'}")
    print(f"ring key = {st['key']} (header at +1)")
    for w in st["warnings"]:
        print(f"  注意: {w}")
    show("数据环", st["data"])
    show("头环  ", st["header"])


# ----------------------------------------------------------------------
# web page (all rendering client-side; server only serves JSON)
# ----------------------------------------------------------------------

PAGE = r"""<!DOCTYPE html>
<html lang="zh">
<head>
<meta charset="utf-8">
<title>dada_view — 共享环形缓冲区</title>
<style>
  :root {
    --bg: #0d1117; --panel: #161b22; --edge: #30363d;
    --fg: #e6edf3; --dim: #8b949e;
    --free: #14304d; --filled: #2f81f7; --wip: #ff8c42;
    --virgin: #21262d;
  }
  body { background: var(--bg); color: var(--fg);
         font: 14px/1.45 system-ui, "Noto Sans SC", sans-serif;
         margin: 18px; }
  h1 { font-size: 20px; margin: 0 0 4px; }
  .sub { color: var(--dim); margin-bottom: 14px; }
  .warn { color: #f0b429; margin-bottom: 10px; }
  .grid { display: flex; flex-wrap: wrap; gap: 18px; }
  .panel { background: var(--panel); border: 1px solid var(--edge);
           border-radius: 10px; padding: 14px; }
  table { border-collapse: collapse; font-variant-numeric: tabular-nums; }
  th, td { padding: 3px 10px; text-align: left; border-bottom: 1px solid var(--edge); }
  th { color: var(--dim); font-weight: 500; }
  .num { text-align: right; }
  h2 { font-size: 14px; margin: 0 0 10px; color: var(--dim); font-weight: 600; }
  .legend { display: flex; gap: 16px; flex-wrap: wrap; margin: 10px 2px; color: var(--dim); }
  .sw { display: inline-block; width: 12px; height: 12px; border-radius: 3px;
        margin-right: 5px; vertical-align: -1px; }
  canvas { display: block; }
  .badge { display: inline-block; padding: 1px 9px; border-radius: 20px;
           border: 1px solid var(--edge); font-size: 12px; }
  .st-writing { color: #3fb950; border-color: #3fb950; }
  .st-change  { color: #f0b429; border-color: #f0b429; }
  .st-idle    { color: var(--dim); }
  #stale { color: #f85149; display: none; margin: 6px 0; }
</style>
</head>
<body>
<h1>共享环形缓冲区 <span id="keyname"></span></h1>
<div class="sub" id="subtitle"></div>
<div class="warn" id="warnings"></div>
<div id="stale">采样中断 — 无法连接 ring,请确认进程仍在运行</div>

<div class="grid">
  <div class="panel">
    <h2>数据环</h2>
    <canvas id="ring" width="480" height="480"></canvas>
  </div>
  <div class="panel">
    <h2>头环 (固定 8 段)</h2>
    <canvas id="hdr" width="220" height="220"></canvas>
    <h2 style="margin-top:16px">Writer</h2>
    <table><tbody>
      <tr><th>状态</th><td><span id="wstate" class="badge st-idle">—</span></td></tr>
      <tr><th>w_xfer</th><td class="num" id="wxfer">—</td></tr>
      <tr><th>w_buf_curr</th><td class="num" id="wcurr">—</td></tr>
      <tr><th>w_buf_next</th><td class="num" id="wnext">—</td></tr>
      <tr><th>写入速率</th><td class="num" id="wrblock">—</td></tr>
      <tr><th>待读块</th><td class="num" id="pending">—</td></tr>
      <tr><th>填充率</th><td class="num" id="fillpct">—</td></tr>
    </tbody></table>
    <h2 style="margin-top:16px">传输描述符 (s_buf / EOD / e_buf)</h2>
    <table id="xftab"><thead><tr>
      <th>xfer</th><th class="num">s_buf</th><th>EOD</th><th class="num">e_buf</th>
    </tr></thead><tbody></tbody></table>
  </div>
  <div class="panel">
    <h2>Readers</h2>
    <table id="rdtab"><thead><tr>
      <th>#</th><th>状态</th><th class="num">r_buf</th><th class="num">r_xfer</th>
      <th class="num">full</th><th class="num">clear</th><th>连接</th>
    </tr></thead><tbody></tbody></table>
  </div>
</div>

<div class="legend" id="legend">
  <span><span class="sw" style="background:var(--virgin)"></span>未写入</span>
  <span><span class="sw" style="background:var(--free)"></span>已回收 (写者可复用)</span>
  <span><span class="sw" style="background:#1f7a5c"></span>最近刚写完 (尾迹)</span>
  <span><span class="sw" style="background:var(--filled)"></span>已填充待读</span>
  <span><span class="sw" style="background:var(--wip)"></span>写者正在写</span>
  <span><span class="sw" style="background:#f85149; border-radius:50%"></span>写者位置 (w_buf_curr)</span>
  <span><span class="sw" style="background:#3fb950; border-radius:50%"></span>reader 位置 (r_buf)</span>
</div>

<div class="panel" style="margin-top:6px">
  <h2>线性视图 (一格 = 一个 buffer)</h2>
  <canvas id="tape" width="1200" height="86"></canvas>
</div>
<div class="panel" style="margin-top:14px">
  <h2>填充率历史</h2>
  <canvas id="spark" width="1200" height="90"></canvas>
</div>

<script>
"use strict";
const READER_COLORS = ["#3fb950", "#d29922", "#bc8cff", "#39c5cf",
                       "#f778ba", "#ffa657", "#7ee787", "#79c0ff"];
const HIST_MAX = 600;              // sparkline 样本数
const hist = [];                   // {t, fill, wcurr}
let lastGood = 0;
let interval = 200;

const qs = new URLSearchParams(location.search);
if (qs.has("ms")) interval = Math.max(50, parseInt(qs.get("ms")) || 200);

function css(v) { return getComputedStyle(document.documentElement).getPropertyValue(v).trim(); }

// 由全局累计计数推出第 j 号槽的最新一代全局编号; 从未写过返回 -1
function latestGen(j, n, wnext) {
  if (wnext <= 0 || j >= wnext) return -1;
  return j + Math.floor((wnext - 1 - j) / n) * n;
}

function minReaderBuf(st) {
  const conn = st.readers.filter(r => r.connected);
  if (!conn.length) return st.w_buf_curr;      // 无人读: 无待读数据
  return Math.min(...conn.map(r => r.r_buf));
}

function trailLen(n) { return Math.max(2, Math.floor(n / 8)); }

function slotStatus(j, st) {
  const n = st.nbufs;
  const g = latestGen(j, n, st.w_buf_next);
  if (g < 0) return "virgin";
  const minR = minReaderBuf(st);
  if (g < minR) {
    // 已写且已被全部 reader 取走。稳态下 (reader 跟住 writer, 待读恒 0)
    // 整环都是这个状态, 和"没写入"无法区分 —— 给最近写过的几块留一条
    // 尾迹色, 环上有色块在转 = 有数据在流。
    if (g >= st.w_buf_next - trailLen(n)) return "recent";
    return "free";
  }
  if (g < st.w_buf_curr) return "filled";
  if (g < st.w_buf_next) return "wip";
  return "free";
}
const STATUS_COLOR = { virgin: "var(--virgin)", free: "var(--free)",
                       filled: "var(--filled)", wip: "var(--wip)" };
function statusColor(s) {
  const map = { virgin: css("--virgin"), free: css("--free"), recent: "#1f7a5c",
                filled: css("--filled"), wip: css("--wip") };
  return map[s];
}
function angle(g, n) { return -Math.PI / 2 + (g % n) / n * 2 * Math.PI; }

function drawRing(canvas, st, withReaders) {
  const ctx = canvas.getContext("2d");
  const W = canvas.width, H = canvas.height, cx = W / 2, cy = H / 2;
  ctx.clearRect(0, 0, W, H);
  if (!st) { ctx.fillStyle = css("--dim"); ctx.fillText("无头环", cx - 24, cy); return; }
  const n = st.nbufs;
  const roomOut = withReaders ? 34 : 12;
  const R = Math.min(cx, cy) - roomOut, rIn = R * 0.60;
  const gap = (n > 64 ? 0.2 : 1.2) * Math.PI / 180;
  for (let j = 0; j < n; j++) {
    const a0 = angle(j, n) + gap, a1 = angle(j + 1, n) - gap;
    ctx.beginPath();
    ctx.arc(cx, cy, R, a0, a1);
    ctx.arc(cx, cy, rIn, a1, a0, true);
    ctx.closePath();
    ctx.fillStyle = statusColor(slotStatus(j, st));
    ctx.fill();
  }
  // reader 未读弧 (外圈, reader 颜色)
  const minR = minReaderBuf(st);
  if (withReaders) {
    st.readers.forEach((rd, i) => {
      if (!rd.connected) return;
      const span = Math.min(st.w_buf_curr - rd.r_buf, n);
      if (span <= 0) return;
      const a0 = angle(rd.r_buf, n);
      const a1 = a0 + span / n * 2 * Math.PI;
      ctx.beginPath();
      ctx.arc(cx, cy, R + 12, a0, a1);
      ctx.strokeStyle = READER_COLORS[i % READER_COLORS.length];
      ctx.lineWidth = 5;
      ctx.stroke();
    });
    // reader 位置点
    st.readers.forEach((rd, i) => {
      if (!rd.connected) return;
      const a = angle(rd.r_buf, n);
      const x = cx + Math.cos(a) * (R + 24), y = cy + Math.sin(a) * (R + 24);
      ctx.beginPath();
      ctx.arc(x, y, 7, 0, 2 * Math.PI);
      ctx.fillStyle = READER_COLORS[i % READER_COLORS.length];
      ctx.fill();
      ctx.fillStyle = "#0d1117";
      ctx.font = "bold 9px sans-serif";
      ctx.fillText(String(rd.iread), x - 3, y + 3);
    });
  }
  // 写者位置箭头 (指向环心)
  if (st.w_buf_next > 0) {
    const a = angle(st.w_buf_curr, n);
    const x0 = cx + Math.cos(a) * (R + (withReaders ? 4 : 2));
    const y0 = cy + Math.sin(a) * (R + (withReaders ? 4 : 2));
    const x1 = cx + Math.cos(a) * (R - 14), y1 = cy + Math.sin(a) * (R - 14);
    ctx.beginPath();
    ctx.moveTo(x0, y0);
    ctx.lineTo(x1, y1);
    ctx.strokeStyle = "#f85149";
    ctx.lineWidth = 3;
    ctx.stroke();
    ctx.beginPath();
    ctx.arc(x1, y1, 4, 0, 2 * Math.PI);
    ctx.fillStyle = "#f85149";
    ctx.fill();
  }
  // 中心文字: 写者绝对位置优先 —— 待读为 0 时它是唯一在动的数字
  ctx.textAlign = "center";
  const fill = st.nbufs ? Math.max(0, st.w_buf_curr - minR) : 0;
  if (withReaders) {
    ctx.fillStyle = css("--fg");
    ctx.font = "bold 22px sans-serif";
    ctx.fillText("W " + st.w_buf_curr, cx, cy - 12);
    ctx.fillStyle = css("--dim");
    ctx.font = "12px sans-serif";
    ctx.fillText("待读 " + fill + " / " + n, cx, cy + 8);
    ctx.fillText(st.w_state_name + " · xfer " + st.w_xfer, cx, cy + 26);
  } else {
    ctx.fillStyle = css("--fg");
    ctx.font = "bold 15px sans-serif";
    ctx.fillText("W " + st.w_buf_curr, cx, cy - 6);
    ctx.fillStyle = css("--dim");
    ctx.font = "11px sans-serif";
    ctx.fillText(st.w_state_name, cx, cy + 12);
  }
  ctx.textAlign = "left";
}

function drawTape(canvas, st) {
  const ctx = canvas.getContext("2d");
  const W = canvas.width, H = canvas.height;
  ctx.clearRect(0, 0, W, H);
  if (!st) return;
  const n = st.nbufs;
  const x0 = 10, w = W - 20, h = 34, y = 26;
  const sw = w / n;
  for (let j = 0; j < n; j++) {
    ctx.fillStyle = statusColor(slotStatus(j, st));
    ctx.fillRect(x0 + j * sw, y, Math.max(sw - (sw > 6 ? 1 : 0), 1), h);
  }
  ctx.font = "11px sans-serif";
  // reader 位置刻度 (上方)
  st.readers.forEach((rd, i) => {
    if (!rd.connected) return;
    const x = x0 + (rd.r_buf % n) * sw + sw / 2;
    ctx.strokeStyle = READER_COLORS[i % READER_COLORS.length];
    ctx.beginPath(); ctx.moveTo(x, y - 3); ctx.lineTo(x, y + 6); ctx.stroke();
    ctx.fillStyle = READER_COLORS[i % READER_COLORS.length];
    ctx.fillText("R" + rd.iread, x - 6, y - 7);
  });
  // 写者位置箭头 (下方)
  if (st.w_buf_next > 0) {
    const x = x0 + (st.w_buf_curr % n) * sw + sw / 2;
    ctx.strokeStyle = "#f85149";
    ctx.beginPath(); ctx.moveTo(x, y + h); ctx.lineTo(x, y + h + 8); ctx.stroke();
    ctx.fillStyle = "#f85149";
    ctx.fillText("W", x - 4, y + h + 19);
  }
}

function drawSpark(canvas) {
  const ctx = canvas.getContext("2d");
  const W = canvas.width, H = canvas.height;
  ctx.clearRect(0, 0, W, H);
  ctx.strokeStyle = css("--edge");
  ctx.strokeRect(0.5, 0.5, W - 1, H - 1);
  if (hist.length < 2) return;
  const x0 = 1, y0 = H - 1, w = W - 2, h = H - 2;
  // 系列 1: 待读块数占比 (蓝色填充)
  ctx.beginPath();
  hist.forEach((p, i) => {
    const x = x0 + i / (HIST_MAX - 1) * w;
    const y = y0 - p.fill * h;
    i ? ctx.lineTo(x, y) : ctx.moveTo(x, y);
  });
  ctx.strokeStyle = css("--filled");
  ctx.lineWidth = 1.5;
  ctx.stroke();
  ctx.lineTo(x0 + (hist.length - 1) / (HIST_MAX - 1) * w, y0);
  ctx.lineTo(x0, y0);
  ctx.closePath();
  ctx.fillStyle = css("--filled") + "22";
  ctx.fill();
  // 系列 2: 写入速率 (绿色线, 自动量程) —— reader 跟住时它是唯一有形状的线
  let maxRate = 1;
  const rates = hist.map((p, i) => {
    if (i === 0) return 0;
    const q = hist[i - 1];
    const dt = (p.t - q.t) / 1000;
    return dt > 0 ? Math.max(0, (p.wcurr - q.wcurr) / dt) : 0;
  });
  rates.forEach(r => { if (r > maxRate) maxRate = r; });
  ctx.beginPath();
  rates.forEach((r, i) => {
    const x = x0 + i / (HIST_MAX - 1) * w;
    const y = y0 - (r / maxRate) * h * 0.92;
    i ? ctx.lineTo(x, y) : ctx.moveTo(x, y);
  });
  ctx.strokeStyle = "#3fb950";
  ctx.lineWidth = 1.5;
  ctx.stroke();
  // 量程标注
  ctx.fillStyle = "#3fb950";
  ctx.font = "10px sans-serif";
  ctx.fillText(Math.round(maxRate) + " 块/s", 6, 12);
  ctx.fillStyle = css("--dim");
  ctx.fillText("蓝: 待读占比  绿: 写入速率", 6, H - 6);
}

function fmt(x) { return x === null || x === undefined ? "—" : String(x); }

function render(st) {
  document.getElementById("keyname").textContent = "key " + st.key;
  document.getElementById("warnings").textContent = (st.warnings || []).join("  ");
  const d = st.data;
  if (!d) {
    document.getElementById("subtitle").textContent = "数据环不可连接";
    return;
  }
  const minR = minReaderBuf(d);
  const pending = Math.max(d.w_buf_curr - minR, 0);
  document.getElementById("subtitle").textContent =
      d.nbufs + " buffers × " + d.bufsz + " B (" + (d.nbufs * d.bufsz / 1048576).toFixed(1) +
      " MiB) · " + d.n_readers + " reader 槽位";
  drawRing(document.getElementById("ring"), d, true);
  drawRing(document.getElementById("hdr"), st.header, false);
  drawTape(document.getElementById("tape"), d);
  hist.push({ t: Date.now(), fill: d.nbufs ? pending / d.nbufs : 0,
              wcurr: d.w_buf_curr });
  if (hist.length > HIST_MAX) hist.shift();
  drawSpark(document.getElementById("spark"));

  // 写入速率: 最近 2s 的 w_buf_curr 增量
  let rateText = "—";
  for (let i = hist.length - 1; i >= 0; i--) {
    const dt = (hist[hist.length - 1].t - hist[i].t) / 1000;
    if (dt >= 2.0 || i === 0) {
      const dw = hist[hist.length - 1].wcurr - hist[i].wcurr;
      if (dt > 0) {
        const r = Math.max(0, dw / dt);
        rateText = r.toFixed(0) + " 块/s · " +
            (r * d.bufsz / 1048576).toFixed(1) + " MiB/s";
      }
      break;
    }
  }
  document.getElementById("wrblock").textContent = rateText;

  const ws = document.getElementById("wstate");
  ws.textContent = d.w_state_name;
  ws.className = "badge " +
      (d.w_state === 3 ? "st-writing" : d.w_state === 4 ? "st-change" : "st-idle");
  document.getElementById("wxfer").textContent = fmt(d.w_xfer);
  document.getElementById("wcurr").textContent = fmt(d.w_buf_curr);
  document.getElementById("wnext").textContent = fmt(d.w_buf_next);
  document.getElementById("pending").textContent = pending + " / " + d.nbufs;
  document.getElementById("fillpct").textContent =
      (100 * pending / Math.max(d.nbufs, 1)).toFixed(1) + " %";

  const tb = document.querySelector("#rdtab tbody");
  tb.innerHTML = "";
  d.readers.forEach((rd, i) => {
    const tr = document.createElement("tr");
    tr.innerHTML =
        "<td style='color:" + READER_COLORS[i % READER_COLORS.length] + "'>R" +
        rd.iread + "</td><td>" + rd.r_state_name + "</td>" +
        "<td class='num'>" + rd.r_buf + "</td><td class='num'>" + rd.r_xfer + "</td>" +
        "<td class='num'>" + rd.full + "</td><td class='num'>" + rd.clear + "</td>" +
        "<td>" + (rd.connected ? "●" : "○ 离线") + "</td>";
    tb.appendChild(tr);
  });

  const xb = document.querySelector("#xftab tbody");
  xb.innerHTML = "";
  d.xfers.forEach((x, i) => {
    const tr = document.createElement("tr");
    if (i === d.w_xfer % 8) tr.style.color = "#e6edf3";
    else tr.style.color = "#8b949e";
    tr.innerHTML = "<td>" + i + "</td><td class='num'>" + x.s_buf + "</td>" +
        "<td>" + (x.eod ? "●" : "—") + "</td><td class='num'>" + x.e_buf + "</td>";
    xb.appendChild(tr);
  });
}

async function tick() {
  try {
    const r = await fetch("/api/state");
    const st = await r.json();
    document.getElementById("stale").style.display = "none";
    lastGood = Date.now();
    render(st);
  } catch (e) {
    if (Date.now() - lastGood > 1500)
      document.getElementById("stale").style.display = "block";
  }
}
tick();
setInterval(tick, interval);
</script>
</body>
</html>
"""


# ----------------------------------------------------------------------
# HTTP server
# ----------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    watcher: RingWatcher = None  # set in main()

    def do_GET(self):
        if self.path == "/api/state":
            body = json.dumps(Handler.watcher.snapshot()).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/" or self.path.startswith("/?"):
            body = PAGE.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_error(404)

    def log_message(self, fmt, *args):  # quiet
        pass


def main():
    ap = argparse.ArgumentParser(description="jue 共享环形缓冲区动态可视化")
    ap.add_argument("-k", "--key", default="dada", help="十六进制环 key (默认 dada)")
    ap.add_argument("-p", "--port", type=int, default=8765, help="HTTP 端口 (默认 8765)")
    ap.add_argument("--host", default="127.0.0.1", help="监听地址 (默认 127.0.0.1)")
    ap.add_argument("--once", action="store_true", help="打印一次状态后退出(无网页)")
    args = ap.parse_args()

    try:
        key = int(args.key, 16)
    except ValueError:
        sys.exit(f"dada_view: 无法解析十六进制 key '{args.key}'")
    if key == 0:
        sys.exit("dada_view: key 不能为 0")

    watcher = RingWatcher(key)
    Handler.watcher = watcher
    try:
        if args.once:
            print_once(watcher.snapshot())
            return
        if watcher.data is None:
            print_once(watcher.snapshot())
            sys.exit("dada_view: 数据环不可连接,无法启动监视")
        url = f"http://{args.host}:{args.port}/"
        print(f"dada_view: 监视 key {key:x} (数据环),头环 {key + 1:x}")
        print(f"dada_view: 用浏览器打开 {url}  (刷新周期可用 ?ms=100 调整, Ctrl-C 退出)")
        srv = ThreadingHTTPServer((args.host, args.port), Handler)
        try:
            srv.serve_forever()
        except KeyboardInterrupt:
            print("\ndada_view: 退出")
        finally:
            srv.server_close()
    finally:
        watcher.close()


if __name__ == "__main__":
    main()
