#!/usr/bin/env python3
"""dada_db.py - create or destroy the jue DataBlock ring pair (data + header).

Python twin of apps/dada_db.cpp, built on the `jue` module instead of libjue:
creates the data ring at `key` and the header ring at `key+1` as one DataBlock
pair (mirroring dada_view.py / dada_clients.py, which expect exactly that
layout).  Useful for scripting and quick tests without a compiled binary.

Usage:
    dada_db.py [-k key] [-n nbufs] [-b bufsz] [-a hdrsz] [-r nread]
               [-d] [-l] [-p] [-w]

    -a hdrsz   size of each header buffer in bytes      [default: 4096]
    -b bufsz   size of each data buffer in bytes        [default: 524288]
    -d         destroy the ring pair instead of creating it
    -k key     hexadecimal shared memory key            [default: dada]
    -l         lock the buffers in RAM (mlock)
    -n nbufs   number of data buffers in the ring       [default: 4] (max 54)
    -p         advise all buffers for paging into RAM
    -r nread   number of readers                        [default: 1] (max 8)
    -w         persistence mode: after creating, wait for SIGINT/SIGTERM,
               then destroy the pair (keeps the ring alive without a writer)
"""

import argparse
import signal
import sys
from pathlib import Path

_BUILD_DIR = Path(__file__).resolve().parent.parent / "build" / "src" / "python"
if _BUILD_DIR.is_dir():
    sys.path.insert(0, str(_BUILD_DIR))

import jue  # noqa: E402

JUESMBUF_XFERS = 8   # header ring always has this many buffers
JUESMBUF_READERS = 8  # hard maximum on reader slots
MAX_NBUFS = 54        # keeps every segment inside dada_cleanup's scan depth

DADA_DEFAULT_KEY = 0x0000DADA
DADA_DEFAULT_BLOCK_NUM = 4
DADA_DEFAULT_BLOCK_SIZE = 4096 * 128  # page size * 128, as dada_def.h
DADA_DEFAULT_HEADER_SIZE = 4096       # page size


def parse_args():
    ap = argparse.ArgumentParser(
        description="创建或销毁 jue 的 data+header 环对(纯 Python 版 dada_db)")
    ap.add_argument("-a", "--hdrsz", type=int, default=DADA_DEFAULT_HEADER_SIZE,
                    metavar="HDRSZ", help=f"每个头缓冲的字节数 (默认 {DADA_DEFAULT_HEADER_SIZE})")
    ap.add_argument("-b", "--bufsz", type=int, default=DADA_DEFAULT_BLOCK_SIZE,
                    metavar="BUFSZ", help=f"每个数据缓冲的字节数 (默认 {DADA_DEFAULT_BLOCK_SIZE})")
    ap.add_argument("-d", "--destroy", action="store_true",
                    help="销毁环对而不是创建")
    ap.add_argument("-k", "--key", default=f"{DADA_DEFAULT_KEY:x}",
                    metavar="KEY", help="十六进制共享内存 key (默认 dada)")
    ap.add_argument("-l", "--lock", action="store_true",
                    help="把缓冲锁进 RAM (mlock)")
    ap.add_argument("-n", "--nbufs", type=int, default=DADA_DEFAULT_BLOCK_NUM,
                    metavar="NBUFS", help=f"数据环缓冲数 (默认 {DADA_DEFAULT_BLOCK_NUM},上限 {MAX_NBUFS})")
    ap.add_argument("-p", "--page", action="store_true",
                    help="对所有缓冲做 MADV_WILLNEED 预分页")
    ap.add_argument("-r", "--nread", type=int, default=1, metavar="NREAD",
                    help=f"reader 数量 (默认 1,上限 {JUESMBUF_READERS})")
    ap.add_argument("-w", "--persist", action="store_true",
                    help="创建后驻留,收到 SIGINT/SIGTERM 再销毁环对")
    return ap.parse_args()


def validate(args, hdrsz, nbufs, bufsz, nread):
    if nbufs < 1 or nbufs > MAX_NBUFS:
        sys.exit(f"dada_db: nbufs [{nbufs}] 必须在 [1, {MAX_NBUFS}]"
                 f" -- 上限保证所有段都落在 dada_cleanup 默认扫描深度内")
    if bufsz < 1:
        sys.exit("dada_db: bufsz 至少 1 字节")
    if hdrsz < DADA_DEFAULT_HEADER_SIZE:
        sys.exit(f"dada_db: 头缓冲不得小于默认头大小 [{DADA_DEFAULT_HEADER_SIZE}]")
    if nread < 1 or nread > JUESMBUF_READERS:
        sys.exit(f"dada_db: reader 数量不合理: {nread} (上限 {JUESMBUF_READERS})")
    if args.key.lower().startswith("0x"):
        sys.exit("dada_db: key 请写十六进制数字本身(如 dada),不要 0x 前缀")


def create_pair(key, nbufs, bufsz, hdrsz, nread, do_lock, do_page):
    data = jue.IpcBuf()
    header = jue.IpcBuf()
    if data.create(key, nbufs, bufsz, nread) < 0:
        sys.exit("dada_db: 无法创建数据环 -- key 已被占用?"
                 f" 可先 ./build/apps/dada_cleanup {key:x} 清理")
    print(f"Created DADA data block with nbufs={nbufs} bufsz={bufsz}"
          f" nread={nread}", file=sys.stderr)

    if header.create(key + 1, JUESMBUF_XFERS, hdrsz, nread) < 0:
        data.destroy()  # do not orphan the data ring
        sys.exit(f"dada_db: 无法创建头环 key={key + 1:x}")
    print(f"Created DADA header block with nhdrs = {JUESMBUF_XFERS},"
          f" hdrsz = {hdrsz} bytes, nread={nread}", file=sys.stderr)

    try:
        if do_lock:
            if data.lock_buffers() < 0 or header.lock_buffers() < 0:
                raise RuntimeError("Could not lock DADA blocks into RAM")
        if do_page:
            if data.page_buffers() < 0 or header.page_buffers() < 0:
                raise RuntimeError("Could not page DADA blocks into RAM")
    except RuntimeError as exc:
        data.destroy()
        header.destroy()
        sys.exit(f"dada_db: {exc}")

    return data, header


def destroy_pair(key):
    data = jue.IpcBuf()
    if data.connect(key) < 0:
        sys.exit(f"dada_db: 找不到 key={key:x} 的数据环")
    data.destroy()

    header = jue.IpcBuf()
    if header.connect(key + 1) < 0:
        sys.exit(f"dada_db: 找不到 key={key + 1:x} 的头环(数据环已销毁)")
    header.destroy()

    print("Destroyed DADA data and header blocks", file=sys.stderr)


def main():
    args = parse_args()
    try:
        key = int(args.key, 16)
    except ValueError:
        sys.exit(f"dada_db: 无法解析十六进制 key '{args.key}'")
    if key == 0:
        sys.exit("dada_db: key 不能为 0")

    validate(args, args.hdrsz, args.nbufs, args.bufsz, args.nread)

    if args.destroy:
        destroy_pair(key)
        return

    create_pair(key, args.nbufs, args.bufsz, args.hdrsz,
                args.nread, args.lock, args.page)

    if not args.persist:
        return

    # persistence mode: hold the ring pair alive until signalled, then destroy
    done = {}

    def on_signal(sig, _frame):
        done["sig"] = sig
        print(f"\ndada_db: 收到信号 {sig},销毁环对...", file=sys.stderr)

    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, on_signal)
    print(f"dada_db: 持久模式 -- 环对 key={key:x}(+头环 {key + 1:x})保持存活,"
          "Ctrl-C 或 kill 结束并销毁", file=sys.stderr)
    signal.pause()

    destroy_pair(key)


if __name__ == "__main__":
    main()
