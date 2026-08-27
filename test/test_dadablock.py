import ctypes
import os
import sys
from pathlib import Path

# Allow running from any working directory: prefer the freshly built module
# in the in-tree build dir (<repo>/build/src/python); when it does not exist
# (e.g. out-of-source builds), fall back to an installed jue / PYTHONPATH.
_BUILD_DIR = Path(__file__).resolve().parent.parent / "build" / "src" / "python"
if _BUILD_DIR.is_dir():
    sys.path.insert(0, os.fspath(_BUILD_DIR))
import jue

KEY = 0xbeef
HDR_KEY = KEY + 1

# Key layout produced by IpcBuf::create (key_increment = 0x10000):
#   sync shm    : key
#   connect sem : key + 0x10000
#   reader sems : key + 0x20000 .. key + 0x90000   (JUESMBUF_READERS = 8)
#   buffer shms : key + 0xa0000 upward             (nbufs segments)
KEY_INC = 0x10000

libc = ctypes.CDLL(None, use_errno=True)


def _rm_stale(key):
    """Remove any System V objects left over at *key* (no-op if absent).

    Needed because a crashed run can leave semaphore sets behind without the
    sync shm segment — IpcBuf.connect() then fails forever and create()
    returns EEXIST.  There is no library API to remove orphaned semaphores,
    so call semctl(IPC_RMID)/shmctl(IPC_RMID) directly.
    """
    for i in range(0, 16):
        k = key + i * KEY_INC
        semid = libc.semget(k, 0, 0o666)          # lookup only (no IPC_CREAT)
        if semid >= 0:
            libc.semctl(semid, 0, 0)              # 0 = IPC_RMID
        shmid = libc.shmget(k, 0, 0o666)
        if shmid >= 0:
            libc.shmctl(shmid, 0, 0, None)        # 0 = IPC_RMID


def cleanup():
    """Tear the blocks down via the library API; fall back to a forced
    removal of orphaned IPC objects when that is not possible."""
    for k in (HDR_KEY, KEY):
        b = jue.IpcBuf()
        try:
            if b.connect(k) == 0:
                b.destroy()
                continue
        except Exception:
            pass
        _rm_stale(k)


def make_blocks():
    hdr = jue.IpcBuf()
    assert hdr.create(HDR_KEY, 4, 4096, 1) == 0, "header block create failed"
    data = jue.IpcBuf()
    assert data.create(KEY, 4, 64 * 1024, 1) == 0, "data block create failed"
    return hdr, data


cleanup()
hdr, data = make_blocks()

w = r = v = None
try:
    # --- writer locks and opens FIRST (per documented attach ordering) ---
    w = jue.DataBlockWrite("beef")
    assert w.data_bufsz == 64 * 1024 and w.data_nbufs == 4
    assert w.header_bufsz == 4096 and not w.is_block_open
    w.lock()
    w.open()
    w.write_header("HDR_VERSION 1.0\nNBUFS 4\n")

    # --- reader attaches after the writer has opened ---
    r = jue.DataBlockRead("beef")
    r.lock()

    # --- writer fills exactly one full block, then signals EOD ---
    payload = bytes(range(256)) * 256          # 64 KiB
    mv = w.open_block()
    assert isinstance(mv, memoryview) and mv.nbytes == w.data_bufsz
    mv[:len(payload)] = payload
    assert w.is_block_open and w.is_block_full
    assert w.close_block(len(payload)) == 0
    assert not w.is_block_open
    w.close()                                  # EOD
    w.unlock()
    del w
    w = None

    # --- reader consumes header + data, then observes EOD ---
    header = r.read_header()
    assert header == b"HDR_VERSION 1.0\nNBUFS 4\n", header
    assert r.header == header

    chunks = []
    while True:
        buf = r.open_block()                   # None at end-of-data
        if buf is None:
            break
        assert isinstance(buf, memoryview)
        assert bytes(buf) == payload[:r.buf_bytes]
        chunks.append(r.buf_bytes)
        assert r.close_block(r.buf_bytes) == 0
    assert chunks == [len(payload), 0], chunks  # one full block + zero-length EOD tail

    r.close()
    r.unlock()
    del r
    r = None

    # --- viewer: non-consuming observer (fresh xfer after writer unlock,
    # so only structural behaviour is asserted, not buffer content) ---
    v = jue.DataBlockView("beef")
    assert not v.eod()
    v.lock()
    buf = v.open_block()
    assert isinstance(buf, memoryview) and buf.nbytes == v.data_bufsz
    assert buf.readonly
    assert v.close_block(0) == 0               # no-op for a viewer
    v.unlock()
    del v
    v = None

    print("PASS: dadablock write/read/view roundtrip")
finally:
    # Release the clients (dtor unlocks + disconnects) before destroying the
    # shared memory they are attached to.
    for obj in (v, r, w):
        if obj is not None:
            try:
                obj.disconnect()
            except Exception:
                pass
            del obj
    v = r = w = None
    cleanup()
