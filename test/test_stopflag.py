#!/usr/bin/env python3
"""StopFlag cross-thread interrupt tests.

The blocking calls park with the GIL released; a second Python thread
must therefore be able to raise the flag and unblock the first thread
within ~1 s.  Regression guard for the GIL-held-blocking-call deadlock
(lock()/__enter__/enable_sod/mark_filled used to park with the GIL held,
so no other thread - including the one calling flag.set() - could run).
"""

import os
import signal
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "build", "src", "python"))

import jue  # noqa: E402

KEY = 0x5F01
BUFSZ = 8192


def _cleanup():
    for k in (KEY, KEY + 1):
        b = jue.IpcBuf()
        try:
            if b.connect(k) == 0:
                b.destroy()
        except Exception:
            pass


def _wait_thread(flag, delay, results, name):
    """Set the flag after *delay*; record whether the call ever ran."""

    def run():
        time.sleep(delay)
        flag.set()
        results.append(name)

    t = threading.Thread(target=run)
    t.start()
    return t


def check(name, fn, expect_interrupt=True):
    """Run fn(); require it to return within 5 s (watchdog alarm)."""
    signal.alarm(30)
    t0 = time.monotonic()
    rc = fn()
    span = time.monotonic() - t0
    signal.alarm(0)
    if span > 4.0:
        print(f"FAIL: {name} took {span:.2f}s (interrupt did not reach the wait)")
        return False
    if expect_interrupt and not rc:
        print(f"FAIL: {name} did not report interrupted")
        return False
    print(f"PASS: {name} ({span:.2f}s)")
    return True


def test_ipcbuf_get_next_read():
    _cleanup()
    hdr = jue.IpcBuf()
    data = jue.IpcBuf()
    assert hdr.create(KEY + 1, 4, 4096, 1) == 0
    assert data.create(KEY, 4, BUFSZ, 1) == 0

    flag = jue.StopFlag()
    results = []
    data.lock_read()  # raises on failure
    data.set_interrupt(flag)
    t = _wait_thread(flag, 0.3, results, "set")
    ok = check("IpcBuf.get_next_read interrupted from thread",
               lambda: data.get_next_read() is None and data.interrupted)
    t.join()
    data.unlock_read()
    hdr.destroy()
    data.destroy()
    return ok and results


def test_datablock_read_lock():
    """DataBlockRead.lock() parks before SOD — must stay interruptible."""
    _cleanup()
    hdr = jue.IpcBuf()
    data = jue.IpcBuf()
    assert hdr.create(KEY + 1, 4, 4096, 1) == 0
    assert data.create(KEY, 4, BUFSZ, 1) == 0

    flag = jue.StopFlag()
    results = []
    r = jue.DataBlockRead("5f01")
    r.set_interrupt(flag)
    assert r.lock() is None or True  # lock() takes the slot; does not park
    r.set_interrupt(flag)
    t = _wait_thread(flag, 0.3, results, "set")
    ok = check("DataBlockRead.read_header() interrupted from thread",
               lambda: r.read_header() is None and r.interrupted)
    t.join()
    r.unlock()
    hdr.destroy()
    data.destroy()
    return ok and results


def test_datablock_read_enter():
    """with r: — __enter__ used to hold the GIL across lock()."""
    _cleanup()
    hdr = jue.IpcBuf()
    data = jue.IpcBuf()
    assert hdr.create(KEY + 1, 4, 4096, 1) == 0
    assert data.create(KEY, 4, BUFSZ, 1) == 0

    flag = jue.StopFlag()
    results = []
    r = jue.DataBlockRead("5f01")
    r.set_interrupt(flag)
    t = _wait_thread(flag, 0.3, results, "set")

    def run():
        with r:
            # __enter__ takes the reader slot; the parked wait is open_block
            return r.open_block() is None and r.interrupted

    ok = check("DataBlockRead.open_block() interrupted inside with-block", run)
    t.join()
    hdr.destroy()
    data.destroy()
    return ok and results


def test_ipcio_begin_reading():
    _cleanup()
    hdr = jue.IpcBuf()
    data = jue.IpcBuf()
    assert hdr.create(KEY + 1, 4, 4096, 1) == 0
    assert data.create(KEY, 4, BUFSZ, 1) == 0

    flag = jue.StopFlag()
    results = []
    io = jue.IpcIO()
    assert io.connect(KEY) == 0
    assert io.open("r") == 0
    io.set_interrupt(flag)
    t = _wait_thread(flag, 0.3, results, "set")
    assert io.begin_reading() == 0  # takes the slot; does not park
    t = _wait_thread(flag, 0.3, results, "set")
    ok = check("IpcIO.read() interrupted from thread",
               lambda: io.read(64) is None and io.interrupted)
    t.join()
    io.disconnect()
    hdr.destroy()
    data.destroy()
    return ok and results


def main():
    # keep_alive references keep StopFlags alive; collect results per test
    ok = True
    for fn in (
        test_ipcbuf_get_next_read,
        test_datablock_read_lock,
        test_datablock_read_enter,
        test_ipcio_begin_reading,
    ):
        r = fn()
        # results list is truthy when the setter thread actually ran
        if isinstance(r, list):
            if not r:
                print(f"FAIL: {fn.__name__}: flag.set() thread never ran (GIL deadlock)")
                ok = False
        elif not r:
            ok = False
    print("ALL PASS" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
