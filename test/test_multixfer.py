#!/usr/bin/env python3
"""Multi-transfer regression: two writer open/close cycles on one ring pair.

Regression guard for the between-streams defects: a reader joining a
finished stream must see exactly that stream's data (join the last
COMPLETED xfer, not a stale or ghost one), including the zero-byte EOD
block that ends each stream.
"""

import os
import sys
from pathlib import Path

_BUILD_DIR = Path(__file__).resolve().parent.parent / "build" / "src" / "python"
if _BUILD_DIR.is_dir():
    sys.path.insert(0, os.fspath(_BUILD_DIR))

import jue  # noqa: E402

KEY = 0x5F10
BUFSZ = 8192


def run_writer(keyhex, seqs, header):
    w = jue.DataBlockWrite(keyhex)
    w.lock()
    w.open()
    w.write_header(header)
    for seq in seqs:
        mv = w.open_block()
        assert mv is not None
        mv[0:8] = seq.to_bytes(8, "little")
        w.close_block(BUFSZ)
    w.close()
    w.unlock()


def run_reader(keyhex, tag):
    """Consume one stream; return the list of (seq, nbytes) data blocks."""
    r = jue.DataBlockRead(keyhex)
    blocks = []
    r.lock()
    r.read_header()
    while True:
        mv = r.open_block()
        if mv is None:
            break
        n = r.buf_bytes
        if n:
            blocks.append((int.from_bytes(mv[0:8], "little"), n))
        r.close_block(n)
    r.close()
    r.unlock()
    print(f"  {tag}: {len(blocks)} data block(s): {blocks}")
    return blocks


def cleanup():
    import ctypes

    libc = ctypes.CDLL(None, use_errno=True)
    for base in (KEY, KEY + 1):
        for i in range(16):
            k = base + i * 0x10000
            semid = libc.semget(k, 0, 0o666)
            if semid >= 0:
                libc.semctl(semid, 0, 0)
            shmid = libc.shmget(k, 0, 0o666)
            if shmid >= 0:
                libc.shmctl(shmid, 0, 0, None)


def main():
    cleanup()
    keyhex = f"{KEY:x}"

    hdr = jue.IpcBuf()
    data = jue.IpcBuf()
    assert hdr.create(KEY + 1, 4, 4096, 1) == 0, "create header ring"
    assert data.create(KEY, 4, BUFSZ, 1) == 0, "create data ring"

    ok = True
    try:
        # ---- stream 1: seqs 1, 2 ----------------------------------------
        run_writer(keyhex, [1, 2], "HDR one\n")
        b1 = run_reader(keyhex, "xfer1")
        if b1 != [(1, BUFSZ), (2, BUFSZ)]:
            print("FAIL: xfer1 wrong blocks")
            ok = False

        # ---- stream 2 on the same ring: seqs 3, 4 ------------------------
        run_writer(keyhex, [3, 4], "HDR two\n")
        b2 = run_reader(keyhex, "xfer2")
        if b2 != [(3, BUFSZ), (4, BUFSZ)]:
            print("FAIL: xfer2 wrong blocks")
            ok = False

        # ---- stream 3: concurrent mid-stream reader -----------------------
        # reader joins 300 ms into stream 3; it must still see all data
        import threading
        import time

        results = {}

        def mid_reader():
            time.sleep(0.3)
            results["blocks"] = run_reader(keyhex, "xfer3-mid")

        t = threading.Thread(target=mid_reader)
        t.start()
        run_writer(keyhex, [5, 6, 7], "HDR three\n")
        t.join(timeout=10)
        b3 = results.get("blocks")
        if b3 != [(5, BUFSZ), (6, BUFSZ), (7, BUFSZ)]:
            print(f"FAIL: xfer3 mid-stream reader got {b3}")
            ok = False
    finally:
        hdr.destroy()
        data.destroy()

    print("MULTI-XFER PASS" if ok else "MULTI-XFER FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
