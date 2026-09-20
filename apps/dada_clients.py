#!/usr/bin/env python3
"""dada_clients - live view of the CLIENT STATE MACHINES on a jue ring pair.

Sister tool of dada_view.py.  Where dada_view focuses on the ring geometry
(slot occupancy, positions), this one focuses on who is attached and which
state of the protocol state machine every client is in, on BOTH rings of the
DataBlock pair:

  - writer machine:  DISCONNECTED -> WRITER -> WRITING <-> WCHANGE
                     (lock -> open/SOD -> blocks -> EOD -> next xfer)
  - reader machine:  DISCONNECTED -> READER -> READING -> RSTOP
                     (lock -> waiting SOD -> consuming -> saw EOD)
  - the xfer descriptor table (s_buf/s_byte, eod, e_buf/e_byte)

Attaches as a passive viewer exactly like dada_view (never touches reader or
writer state); the heavy lifting (ctypes mirror, sampling) is imported from
dada_view so the two tools cannot drift apart.

Usage:
    dada_clients.py [-k key] [-p port] [--host HOST] [--once]

    key      hexadecimal ring key (default dada); header ring is key+1
    port     HTTP port (default 8766); open http://127.0.0.1:PORT/
    --once   print one text snapshot of every client state and exit
"""

import argparse
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# reuse the sampling layer from dada_view (same directory): IpcsyncT mirror,
# STATE_NAMES, RingWatcher (viewer connections + snapshot) all come along.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dada_view as dv  # noqa: E402

STATE_ORDER_WRITER = ["DISCONNECTED", "WRITER", "WRITING", "WCHANGE"]
STATE_ORDER_READER = ["DISCONNECTED", "READER", "READING", "RSTOP"]

# chip colours per protocol state
STATE_COLOR = {
    "DISCONNECTED": "#57606a",
    "WRITER": "#9e6a03", "READER": "#9e6a03",      # locked, idle
    "WRITING": "#1a7f37", "READING": "#1a7f37",    # actively moving data
    "WCHANGE": "#bc4c00",                          # ending a transfer
    "RSTOP": "#0969da", "VSTOP": "#0969da",        # finished cleanly
    "VIEWING": "#8250df",
}

PAGE = r"""<!DOCTYPE html>
<html lang="zh">
<head>
<meta charset="utf-8">
<title>dada_clients — jue 客户端状态</title>
<style>
  :root {
    --bg: #0d1117; --panel: #161b22; --edge: #30363d; --fg: #e6edf3;
    --dim: #8b949e; --mono: ui-monospace, "JetBrains Mono", Consolas, monospace;
  }
  * { box-sizing: border-box; }
  body { margin: 0; background: var(--bg); color: var(--fg);
         font: 14px/1.45 system-ui, "Source Han Sans SC", sans-serif; }
  header { display: flex; flex-wrap: wrap; gap: 10px 22px; align-items: baseline;
           padding: 12px 18px; border-bottom: 1px solid var(--edge); }
  header h1 { font-size: 17px; margin: 0; }
  header .sub { color: var(--dim); font-size: 12.5px; }
  header .warn { color: #f0883e; font-size: 12.5px; }
  main { display: grid; grid-template-columns: 1fr 1fr; gap: 14px; padding: 14px; }
  @media (max-width: 980px) { main { grid-template-columns: 1fr; } }
  section { background: var(--panel); border: 1px solid var(--edge);
            border-radius: 10px; padding: 12px 14px; }
  section h2 { margin: 0 0 8px; font-size: 15px; }
  section h2 small { color: var(--dim); font-weight: normal; }
  canvas.ringmini { width: 190px; height: 190px; display: block; margin: 0 auto 6px; }
  .card { background: #0d1117; border: 1px solid var(--edge); border-radius: 8px;
          padding: 8px 10px; margin-top: 8px; }
  .card h3 { margin: 0 0 6px; font-size: 12.5px; color: var(--dim);
             font-weight: 600; letter-spacing: .04em; }
  .machine { display: flex; flex-wrap: wrap; align-items: center; gap: 4px;
             font-family: var(--mono); font-size: 11.5px; }
  .st { border: 1px solid var(--edge); border-radius: 999px; padding: 2px 9px;
        color: var(--dim); background: #161b22; white-space: nowrap; }
  .st.on { color: #fff; font-weight: 700; border-width: 1.5px;
           box-shadow: 0 0 8px -1px currentcolor; }
  .arrow { color: var(--dim); }
  .meta { display: flex; flex-wrap: wrap; gap: 4px 14px; margin-top: 7px;
          font-family: var(--mono); font-size: 12px; color: var(--dim); }
  .meta b { color: var(--fg); font-weight: 600; }
  .conn { font-size: 11px; margin-left: 6px; }
  .readers { display: grid; grid-template-columns: repeat(auto-fill, minmax(215px, 1fr));
             gap: 8px; margin-top: 8px; }
  table.xfer { width: 100%; border-collapse: collapse; margin-top: 8px;
               font-family: var(--mono); font-size: 11.5px; }
  table.xfer th, table.xfer td { border: 1px solid var(--edge); padding: 2px 7px;
                                 text-align: right; color: var(--dim); }
  table.xfer th { color: var(--fg); font-weight: 600; background: #10161d; }
  table.xfer td.eod-yes { color: #f0883e; font-weight: 700; }
  .dot { display: inline-block; width: 9px; height: 9px; border-radius: 50%;
         margin-right: 5px; background: #57606a; }
  .dot.on { background: #3fb950; box-shadow: 0 0 6px #3fb950; }
</style>
</head>
<body>
<header>
  <h1>dada_clients <span class="sub" id="keyinfo"></span></h1>
  <span class="sub">本工具以 viewer 接入(只读) · 刷新 <span id="msinfo">—</span></span>
  <span class="sub" id="rate"></span>
  <span class="warn" id="warn"></span>
</header>
<main>
  <section id="sec-data">
    <h2>数据环 <small id="data-geom"></small></h2>
    <canvas class="ringmini" id="ring-data" width="380" height="380"></canvas>
    <div class="card">
      <h3>WRITER 状态机</h3>
      <div class="machine" id="wm-data"></div>
      <div class="meta">
        <span>w_xfer <b id="data-wxfer">—</b></span>
        <span>w_buf_curr/next <b id="data-wbuf">—</b></span>
      </div>
    </div>
    <h3 style="margin:10px 0 0;font-size:12.5px;color:var(--dim)">READER 状态机(按槽位)</h3>
    <div class="readers" id="readers-data"></div>
    <table class="xfer" id="xfer-data"></table>
  </section>
  <section id="sec-header">
    <h2>头环 (key+1) <small id="header-geom"></small></h2>
    <canvas class="ringmini" id="ring-header" width="380" height="380"></canvas>
    <div class="card">
      <h3>WRITER 状态机</h3>
      <div class="machine" id="wm-header"></div>
      <div class="meta">
        <span>w_xfer <b id="header-wxfer">—</b></span>
        <span>w_buf_curr/next <b id="header-wbuf">—</b></span>
      </div>
    </div>
    <h3 style="margin:10px 0 0;font-size:12.5px;color:var(--dim)">READER 状态机(按槽位)</h3>
    <div class="readers" id="readers-header"></div>
    <table class="xfer" id="xfer-header"></table>
  </section>
</main>
<script>
"use strict";
const STATE_COLOR = __STATE_COLOR__;
const WRITER_CHAIN = ["DISCONNECTED", "WRITER", "WRITING", "WCHANGE"];
const READER_CHAIN = ["DISCONNECTED", "READER", "READING", "RSTOP"];
const qs = new URLSearchParams(location.search);
const MS = Math.max(100, parseInt(qs.get("ms") || "300", 10));
document.getElementById("msinfo").textContent = MS + " ms";

const hist = [];                       // {t, wcurr} of the data ring
const HIST_SPAN = 2000;

function machine(el, chain) {
  el.innerHTML = chain.map((s, i) =>
      `<span class="st" data-st="${s}">${s}</span>` +
      (i < chain.length - 1 ? '<span class="arrow">→</span>' : '')).join("") +
    (chain === WRITER_CHAIN ? '<span class="arrow">↺ 下一 xfer</span>' : '');
}
machine(document.getElementById("wm-data"), WRITER_CHAIN);
machine(document.getElementById("wm-header"), WRITER_CHAIN);

function lightMachine(el, state) {
  el.querySelectorAll(".st").forEach(c => {
    const on = c.dataset.st === state;
    c.classList.toggle("on", on);
    c.style.borderColor = on ? STATE_COLOR[state] : "";
    c.style.background = on ? STATE_COLOR[state] : "";
    c.style.color = on ? "#fff" : "";
  });
}

function fmtGeom(st) {
  return st ? `· ${st.nbufs} 段 × ${st.bufsz} B · ${st.n_readers} reader 槽` : "";
}

/* ---------- mini ring (same semantics as dada_view) ---------- */
function latestGen(j, n, wnext) {
  if (wnext === 0) return -1;
  return j + Math.floor((wnext - 1 - j) / n) * n;
}
function minReaderBuf(st) {
  const cs = st.readers.filter(r => r.connected);
  return cs.length ? Math.min(...cs.map(r => r.r_buf)) : st.w_buf_curr;
}
function slotColor(j, st) {
  const n = st.nbufs;
  const g = latestGen(j, n, st.w_buf_next);
  if (g < 0) return "#21262d";
  const minR = minReaderBuf(st);
  if (g < minR) return (g >= st.w_buf_next - Math.max(2, n >> 3)) ? "#1f7a5c" : "#2d333b";
  if (g < st.w_buf_curr) return "#1f6feb";
  if (g < st.w_buf_next) return "#f0883e";
  return "#2d333b";
}
function drawMini(canvas, st) {
  const ctx = canvas.getContext("2d"), W = canvas.width, H = canvas.height;
  ctx.clearRect(0, 0, W, H);
  if (!st) return;
  const cx = W / 2, cy = H / 2, rO = W * 0.40, rI = rO * 0.66, n = st.nbufs;
  const gap = 0.035;
  for (let j = 0; j < n; j++) {
    const a0 = -Math.PI / 2 + j / n * 2 * Math.PI + gap;
    const a1 = -Math.PI / 2 + (j + 1) / n * 2 * Math.PI - gap;
    ctx.beginPath();
    ctx.arc(cx, cy, rO, a0, a1);
    ctx.arc(cx, cy, rI, a1, a0, true);
    ctx.closePath();
    ctx.fillStyle = slotColor(j, st);
    ctx.fill();
  }
  // writer arrow
  const prog = st.nbufs ? (st.w_buf_next % st.nbufs) / st.nbufs : 0;
  const wa = -Math.PI / 2 + prog * 2 * Math.PI;
  ctx.beginPath();
  ctx.moveTo(cx + Math.cos(wa) * (rO + 16), cy + Math.sin(wa) * (rO + 16));
  ctx.lineTo(cx + Math.cos(wa) * (rO + 3), cy + Math.sin(wa) * (rO + 3));
  ctx.strokeStyle = "#f85149"; ctx.lineWidth = 4; ctx.stroke();
  // reader dots
  st.readers.forEach((r, i) => {
    if (!r.connected) return;
    const ra = -Math.PI / 2 + (r.r_buf % (st.nbufs || 1)) / st.nbufs * 2 * Math.PI;
    ctx.beginPath();
    ctx.arc(cx + Math.cos(ra) * (rO + 10), cy + Math.sin(ra) * (rO + 10), 5, 0, 7);
    ctx.fillStyle = ["#58a6ff", "#bc8cff", "#7ee787", "#ffa657",
                     "#79c0ff", "#d2a8ff", "#aff5b4", "#ffa198"][i % 8];
    ctx.fill();
  });
  // center
  ctx.textAlign = "center"; ctx.fillStyle = "#e6edf3";
  ctx.font = "bold 22px system-ui";
  ctx.fillText("W " + st.w_buf_curr, cx, cy - 4);
  ctx.fillStyle = "#8b949e"; ctx.font = "12px system-ui";
  const minR = minReaderBuf(st);
  ctx.fillText("待读 " + Math.max(0, st.w_buf_curr - minR) + " / " + n, cx, cy + 16);
}

/* ---------- reader cards ---------- */
function readerCard(r) {
  const card = document.createElement("div");
  card.className = "card";
  card.innerHTML =
    `<h3>reader[${r.iread}] <span class="conn"></span></h3>` +
    `<div class="machine">${READER_CHAIN.map((s, i) =>
        `<span class="st" data-st="${s}">${s}</span>` +
        (i < READER_CHAIN.length - 1 ? '<span class="arrow">→</span>' : '')).join("")}</div>` +
    `<div class="meta">r_buf <b class="m-rbuf">—</b> r_xfer <b class="m-rxfer">—</b>` +
    ` full <b class="m-full">—</b> clear <b class="m-clear">—</b></div>`;
  return card;
}
function renderReaders(container, readers) {
  const want = readers.length;
  while (container.children.length > want)
    container.removeChild(container.lastChild);
  while (container.children.length < want)
    container.appendChild(readerCard({ iread: container.children.length }));
  readers.forEach((r, i) => {
    const card = container.children[i];
    card.querySelector(".conn").textContent = r.connected ? "● 已连接" : "○ 离线";
    card.querySelector(".conn").style.color = r.connected ? "#3fb950" : "#57606a";
    lightMachine(card.querySelector(".machine"), r.r_state_name);
    card.querySelector(".m-rbuf").textContent = r.r_buf;
    card.querySelector(".m-rxfer").textContent = r.r_xfer;
    card.querySelector(".m-full").textContent = r.full;
    card.querySelector(".m-clear").textContent = r.clear;
  });
}

/* ---------- xfer descriptor table ---------- */
function renderXfer(table, st) {
  if (!st) { table.innerHTML = ""; return; }
  let html = "<tr><th>xfer</th><th>s_buf</th><th>s_byte</th><th>eod</th>" +
             "<th>e_buf</th><th>e_byte</th></tr>";
  st.xfers.forEach((x, i) => {
    html += `<tr><th>${i}</th><td>${x.s_buf}</td><td>${x.s_byte}</td>` +
            `<td class="${x.eod ? "eod-yes" : ""}">${x.eod ? "EOD" : "·"}</td>` +
            `<td>${x.e_buf}</td><td>${x.e_byte}</td></tr>`;
  });
  table.innerHTML = html;
}

function updateRing(ringKey, st) {
  const sec = document.getElementById("sec-" + ringKey);
  sec.style.display = st ? "" : "none";
  if (!st) return;
  document.getElementById(ringKey + "-geom").textContent = fmtGeom(st);
  drawMini(document.getElementById("ring-" + ringKey), st);
  lightMachine(document.getElementById("wm-" + ringKey), st.w_state_name);
  document.getElementById(ringKey + "-wxfer").textContent = st.w_xfer;
  document.getElementById(ringKey + "-wbuf").textContent =
    st.w_buf_curr + " / " + st.w_buf_next;
  renderReaders(document.getElementById("readers-" + ringKey), st.readers);
  renderXfer(document.getElementById("xfer-" + ringKey), st);
}

async function tick() {
  let d;
  try { d = await (await fetch("/api/state")).json(); }
  catch { return; }
  document.getElementById("keyinfo").textContent = "key " + d.key;
  document.getElementById("warn").textContent = (d.warnings || []).join(" · ");
  updateRing("data", d.data);
  updateRing("header", d.header);

  if (d.data) {
    hist.push({ t: Date.now(), wcurr: d.data.w_buf_curr });
    while (hist.length && hist[0].t < Date.now() - HIST_SPAN - 1000) hist.shift();
    let txt = "";
    for (let i = 0; i < hist.length; i++) {
      const dt = (hist[hist.length - 1].t - hist[i].t) / 1000;
      if (dt >= 2.0 || i === 0) {
        if (dt > 0) {
          const r = Math.max(0, (hist[hist.length - 1].wcurr - hist[i].wcurr) / dt);
          txt = `写入速率 ${r.toFixed(0)} 块/s · ${(r * d.data.bufsz / 1048576).toFixed(1)} MiB/s`;
        }
        break;
      }
    }
    document.getElementById("rate").textContent = txt;
  }
}
tick();
setInterval(tick, MS);
</script>
</body>
</html>
"""

# inject the palette so JS and Python share one source of truth
PAGE = PAGE.replace("__STATE_COLOR__", json.dumps(STATE_COLOR))


def print_once(st):
    """Text snapshot: every client's protocol state on both rings."""

    def show(tag, r):
        if r is None:
            print(f"{tag}: <不可连接>")
            return
        print(f"{tag}: {r['nbufs']} x {r['bufsz']} B, {r['n_readers']} reader 槽")
        print(f"  writer : {r['w_state_name']:<12} w_xfer={r['w_xfer']}"
              f" w_buf_curr={r['w_buf_curr']} w_buf_next={r['w_buf_next']}")
        if not r["readers"]:
            print("  readers: (无已连接客户端)")
        for rd in r["readers"]:
            conn = "已连接" if rd["connected"] else "离线"
            print(f"  reader[{rd['iread']}]: {rd['r_state_name']:<12}"
                  f" r_buf={rd['r_buf']:<8} r_xfer={rd['r_xfer']}"
                  f" full={rd['full']:<5} clear={rd['clear']:<5} {conn}")
        eods = [i for i, x in enumerate(r["xfers"]) if x["eod"]]
        print(f"  xfer   : EOD 已置 {eods or '[]'}"
              f" (最近: s_buf={r['xfers'][r['w_xfer'] % len(r['xfers'])]['s_buf']})")

    show("数据环", st["data"])
    print()
    show("头环  ", st["header"])


class Handler(BaseHTTPRequestHandler):
    watcher: dv.RingWatcher = None  # set in main()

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
    ap = argparse.ArgumentParser(
        description="jue 客户端状态机可视化(writer/reader 状态链 + 双环图)")
    ap.add_argument("-k", "--key", default="dada",
                    help="十六进制环 key (默认 dada),头环为 key+1")
    ap.add_argument("-p", "--port", type=int, default=8766,
                    help="HTTP 端口 (默认 8766,与 dada_view 的 8765 错开)")
    ap.add_argument("--host", default="127.0.0.1", help="监听地址")
    ap.add_argument("--once", action="store_true",
                    help="打印一次全部客户端状态后退出(无网页)")
    args = ap.parse_args()

    try:
        key = int(args.key, 16)
    except ValueError:
        sys.exit(f"dada_clients: 无法解析十六进制 key '{args.key}'")
    if key == 0:
        sys.exit("dada_clients: key 不能为 0")

    watcher = dv.RingWatcher(key)
    Handler.watcher = watcher
    try:
        if args.once:
            print_once(watcher.snapshot())
            return
        if watcher.data is None:
            print_once(watcher.snapshot())
            sys.exit("dada_clients: 数据环不可连接,无法启动监视")
        url = f"http://{args.host}:{args.port}/"
        print(f"dada_clients: 监视 key {key:x}(客户端状态),头环 {key + 1:x}")
        print(f"dada_clients: 用浏览器打开 {url}  (?ms=100 调整刷新,Ctrl-C 退出)")
        srv = ThreadingHTTPServer((args.host, args.port), Handler)
        try:
            srv.serve_forever()
        except KeyboardInterrupt:
            print("\ndada_clients: 退出")
        finally:
            srv.server_close()
    finally:
        watcher.close()


if __name__ == "__main__":
    main()
