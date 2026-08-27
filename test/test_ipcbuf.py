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

KEY = 0xdada
NBUFS = 8
BUFSZ = 2**20
NREADERS = 2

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
    """Tear the ring down via the library API; fall back to a forced
    removal of orphaned IPC objects when that is not possible."""
    b = jue.IpcBuf()
    try:
        if b.connect(KEY) == 0:
            b.destroy()
            return
    except Exception:
        pass
    _rm_stale(KEY)


def main():
    cleanup()
    ring = jue.IpcBuf()
    assert ring.create(KEY, NBUFS, BUFSZ, NREADERS) == 0, "create failed"

    try:
        # ---- creator connection ----------------------------------------
        assert ring.nbufs == NBUFS and ring.bufsz == BUFSZ and ring.nreaders == NREADERS
        assert ring.state == jue.State.VIEWER

        # ---- writer: one full block + one short (EOD) block -------------
        w = jue.IpcBuf()
        assert w.connect(KEY) == 0
        w.lock_write()
        assert w.is_writer

        full = bytes(range(256)) * (BUFSZ // 256)     # exactly one buffer
        mv = w.get_next_write()
        assert isinstance(mv, memoryview) and mv.nbytes == BUFSZ and not mv.readonly
        mv[:] = full
        w.mark_filled(BUFSZ)                          # full block: transfer continues

        short_len = 4096
        short = b"S" * short_len
        mv = w.get_next_write()
        assert isinstance(mv, memoryview) and mv.nbytes == BUFSZ
        mv[:short_len] = short
        w.mark_filled(short_len)                      # short block: raises EOD

        w.unlock_write()
        assert not w.is_writer

        # ---- viewer: non-consuming peek before the reader drains -------
        v = jue.IpcBuf()
        assert v.connect(KEY) == 0
        assert v.state == jue.State.VIEWER
        peek = v.get_next_readable()
        assert isinstance(peek, memoryview) and peek.readonly
        assert peek.nbytes == BUFSZ and bytes(peek) == full   # first block, untouched
        v.disconnect()

        # ---- reader: full block, short block, then EOD -> None ---------
        r = jue.IpcBuf()
        assert r.connect(KEY) == 0
        r.lock_read()
        assert r.is_reader and r.iread >= 0

        b1 = r.get_next_read()
        assert isinstance(b1, memoryview) and b1.readonly
        assert b1.nbytes == BUFSZ and bytes(b1) == full
        r.mark_cleared()

        b2 = r.get_next_read()
        assert isinstance(b2, memoryview)
        assert b2.nbytes == short_len and bytes(b2) == short   # valid bytes only
        r.mark_cleared()

        assert r.get_next_read() is None               # EOD
        assert r.eod
        assert r.write_count == 2
        # read_count lags one buffer behind: the last cleared buffer is only
        # accounted once the reader position advances past it.
        assert r.read_count == 1
        r.unlock_read()
        r.disconnect()
        w.disconnect()

        print("PASS: ipcbuf writer/viewer/reader roundtrip")
    finally:
        cleanup()


if __name__ == "__main__":
    main()
