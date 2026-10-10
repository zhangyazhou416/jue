#include "pybind11/pybind11.h"
#include "raw_buffer.h"
#include "smbuf/ipcbuf.hpp"

namespace py = pybind11;
using namespace jue;

void bind_ipcbuf(py::module_& m)
{
    // ====================================================================
    // State enum
    // ====================================================================
    py::enum_<State>(m, "State", R"pbdoc(
        Connection / transfer state of an :class:`IpcBuf` instance.

        .. list-table::
           :header-rows: 1

           * - Value
             - Description
           * - DISCONNECTED
             - Not attached to any shared memory
           * - VIEWER
             - Connected, passive observer
           * - WRITER
             - Holds the writer lock, not currently transferring
           * - WRITING
             - Writer is actively pushing data
           * - WCHANGE
             - Writer transitioning between transfers
           * - READER
             - Holds a reader lock, waiting for SOD
           * - READING
             - Reader is actively consuming data
           * - RSTOP
             - Reader reached EOD
           * - VIEWING
             - Viewer is observing data
           * - VSTOP
             - Viewer reached EOD
    )pbdoc")
        .value("DISCONNECTED", State::DISCONNECTED)
        .value("VIEWER", State::VIEWER)
        .value("WRITER", State::WRITER)
        .value("WRITING", State::WRITING)
        .value("WCHANGE", State::WCHANGE)
        .value("READER", State::READER)
        .value("READING", State::READING)
        .value("RSTOP", State::RSTOP)
        .value("VIEWING", State::VIEWING)
        .value("VSTOP", State::VSTOP)
        .export_values();

    m.def("state_name",
          &state_name,
          py::arg("s"),
          R"pbdoc(Return a human-readable name for a :class:`State` value.)pbdoc");

    // ====================================================================
    // DropPolicy enum
    // ====================================================================
    py::enum_<IpcBuf::DropPolicy>(m, "DropPolicy", R"pbdoc(
        Writer behaviour when a READING reader falls behind.

        .. list-table::
           :header-rows: 1

           * - Value
             - Description
           * - NEVER
             - Backpressure: the writer blocks until the reader clears
               (default; the historic contract)
           * - LAGGING
             - Reclaim slots from readers lagging past the threshold; they
               skip data and detect it via was_dropped()
    )pbdoc")
        .value("NEVER", IpcBuf::DropPolicy::NEVER)
        .value("LAGGING", IpcBuf::DropPolicy::LAGGING)
        .export_values();

    // ====================================================================
    // IpcBuf
    // ====================================================================
    py::class_<IpcBuf>(m, "IpcBuf", R"pbdoc(
        Ring buffer in System V shared memory with semaphore synchronisation.

        .. rubric:: Writer example

        >>> buf = jue.IpcBuf()
        >>> buf.create(key, nbufs=64, bufsz=4096, num_readers=2)
        >>> buf.lock_write()
        >>> mv = buf.get_next_write()    # writable memoryview of bufsz bytes
        >>> mv[:100] = b"x" * 100
        >>> buf.mark_filled(100)
        >>> buf.unlock_write()
        >>> buf.destroy()

        .. rubric:: Reader example

        >>> buf = jue.IpcBuf()
        >>> buf.connect(key)
        >>> buf.lock_read()
        >>> mv = buf.get_next_read()     # read-only memoryview of valid bytes
        >>> data = bytes(mv)
        >>> buf.mark_cleared()
        >>> buf.unlock_read()
        >>> buf.disconnect()

        .. note::

            This class is **move-only** — it cannot be copied because System V
            shared memory and semaphore resources are unique.  It supports
            Python's ``with`` statement via lock_write/lock_read context
            managers (see examples).

            Memoryviews returned by :meth:`get_next_write` /
            :meth:`get_next_read` / :meth:`get_next_readable` hold a
            reference to this object, so the Python object (not the shm
            segment) stays alive while a view exists.  Call :meth:`destroy`
            only once no views remain — it releases the IPC resources
            themselves.
    )pbdoc")
        // ---- construction --------------------------------------------
        .def(
            py::init<>(),
            R"pbdoc(Create an unconnected IpcBuf. Call :meth:`create` or :meth:`connect` next.)pbdoc")

        // ---- lifetime: create / connect / disconnect / destroy --------
        .def("create",
             &IpcBuf::create,
             py::arg("key"),
             py::arg("nbufs"),
             py::arg("bufsz"),
             py::arg("num_readers"),
             py::arg("device_id") = -1,
             py::arg("shm_flags") = 0,
             R"pbdoc(
                 Create a new ring buffer in shared memory.

                 Args:
                     key: System V IPC key (integer).
                     nbufs: Number of buffer slots in the ring.
                     bufsz: Size of each buffer slot in bytes.
                     num_readers: Number of concurrent reader processes.
                     device_id: CUDA device id, or -1 (default) for host memory.
                     shm_flags: Extra ``shmget`` flags (e.g. ``SHM_HUGETLB``).
                 Returns:
                     0 on success, -1 on error.
             )pbdoc")
        .def("connect",
             &IpcBuf::connect,
             py::arg("key"),
             R"pbdoc(
                 Connect to an existing ring buffer in shared memory.

                 Args:
                     key: System V IPC key that was used to create the buffer.
                 Returns:
                     0 on success, -1 on error.
             )pbdoc")
        .def("disconnect",
             &IpcBuf::disconnect,
             R"pbdoc(
                 Detach from shared memory **without** destroying the IPC resources.

                 Other processes can still use the ring buffer.  The IpcBuf
                 returns to ``DISCONNECTED`` state and can be re-connected.
             )pbdoc")
        .def("destroy",
             &IpcBuf::destroy,
             R"pbdoc(
                 Destroy the ring buffer: remove semaphores, detach and mark
                 shared memory segments for removal.  Call from the creating process.
             )pbdoc")

        // ---- writer operations ----------------------------------------
        .def(
            "lock_write",
            [](IpcBuf& b) {
                py::gil_scoped_release release;
                if (b.lock_write() < 0)
                    throw py::value_error("could not lock as writer");
            },
            R"pbdoc(
                 Lock this process as the exclusive data writer.

                 Blocks until the writer semaphore is available. Raises
                 ``ValueError`` on error. The GIL is released while waiting.
             )pbdoc")
        .def("unlock_write",
             &IpcBuf::unlock_write,
             R"pbdoc(Release the writer lock, returning to VIEWER state.)pbdoc")
        .def(
            "disable_sod",
            &IpcBuf::disable_sod,
            R"pbdoc(Cancel a pending start-of-data — return to WRITER from WCHANGE.)pbdoc")
        .def(
            "enable_sod",
            [](IpcBuf& b, uint64_t start_buf, uint64_t start_byte) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = b.enable_sod(start_buf, start_byte);
                }
                if (rc < 0)
                    throw py::value_error("could not enable sod");
            },
            py::arg("start_buf"),
            py::arg("start_byte"),
            R"pbdoc(
                 Raise the start-of-data flag to begin a new transfer.

                 Waits for each attached reader's SOD acknowledgement
                 (semaphore), so the GIL is released while waiting.

                 Args:
                     start_buf: First buffer number of this transfer.
                     start_byte: Byte offset within the first buffer (usually 0).
             )pbdoc")
        .def("enable_eod",
             &IpcBuf::enable_eod,
             R"pbdoc(Raise the end-of-data flag on the current transfer.)pbdoc")

        // get_next_write — writable memoryview that keeps the block alive;
        // GIL released during the blocking wait.
        .def(
            "get_next_write",
            [](py::object self) -> py::object {
                auto& buf = self.cast<IpcBuf&>();
                char* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = buf.get_next_write();
                }
                return make_memoryview(std::move(self), ptr, buf.get_bufsz(), true);
            },
            R"pbdoc(
                 Get the next empty buffer for writing.

                 Blocks (with GIL released) until a buffer slot is available
                 and all readers have cleared it.

                 Returns:
                     A writable ``memoryview`` of :attr:`bufsz` bytes, or
                     ``None`` on error.

                 Call :meth:`mark_filled` after writing to publish the data.
             )pbdoc")
        .def(
            "zero_next_write",
            [](IpcBuf& b) {
                py::gil_scoped_release release;
                if (b.zero_next_write() < 0)
                    throw py::value_error("could not zero next write buffer");
            },
            R"pbdoc(
                 Zero-fill the next write buffer in place. Blocks until
                 readers clear it. Raises ``ValueError`` on error or after an
                 interrupt (check the :attr:`interrupted` property).
            )pbdoc")
        .def(
            "mark_filled",
            [](IpcBuf& b, uint64_t nbytes) -> int64_t {
                int64_t rc;
                {
                    py::gil_scoped_release release;
                    rc = b.mark_filled(nbytes);
                }
                return rc;
            },
            py::arg("nbytes"),
            R"pbdoc(
                 Mark the last buffer as filled with *nbytes* bytes of data.

                 Increments the writer position and notifies all readers. An
                 end-of-transfer call waits for each attached reader's EOD
                 acknowledgement (semaphore), so the GIL is released while
                 waiting.
             )pbdoc")
        .def("tell_write",
             &IpcBuf::tell_write,
             R"pbdoc(
                 Return the write byte offset from the start of the current
                 transfer, or -1 if at EOD or not the writer.
             )pbdoc")

        // ---- reader operations ----------------------------------------
        .def(
            "lock_read",
            [](IpcBuf& b) {
                py::gil_scoped_release release;
                if (b.lock_read() < 0)
                    throw py::value_error("could not lock as reader");
            },
            R"pbdoc(
                 Lock this process as a data reader.

                 Blocks until a reader slot is available.  Automatically
                 assigns the oldest available reader index (see :attr:`iread`).
                 Raises ``ValueError`` on error. The GIL is released while
                 waiting.
             )pbdoc")
        .def("unlock_read",
             &IpcBuf::unlock_read,
             R"pbdoc(Release the reader lock, returning to VIEWER state.)pbdoc")

        // get_next_read — read-only memoryview that keeps the block alive;
        // GIL released during the blocking wait.
        .def(
            "get_next_read",
            [](py::object self) -> py::object {
                auto& buf = self.cast<IpcBuf&>();
                uint64_t bytes = 0;
                char* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = buf.get_next_read(&bytes);
                }
                return make_memoryview(std::move(self), ptr, bytes, false);
            },
            R"pbdoc(
                 Get the next full buffer to read.

                 Blocks (with GIL released) until data is available.

                 Returns:
                     A read-only ``memoryview`` whose length is the number of
                     valid bytes, or ``None`` if EOD was reached.

                 Call :meth:`mark_cleared` after consuming the data.
             )pbdoc")

        // get_next_readable — viewer (non-destructive) peek
        .def(
            "get_next_readable",
            [](py::object self) -> py::object {
                auto& buf = self.cast<IpcBuf&>();
                uint64_t bytes = 0;
                char* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = buf.get_next_readable(&bytes, nullptr);
                }
                return make_memoryview(std::move(self), ptr, bytes, false);
            },
            R"pbdoc(
                 Peek at the next readable buffer **without** consuming it.

                 This is a viewer operation — it does not modify the ring buffer
                 state and does not require a reader lock.  Blocks until data is
                 available or EOD is reached.

                 Returns:
                     A read-only ``memoryview`` of the data, or ``None``.
             )pbdoc")
        .def(
            "mark_cleared",
            &IpcBuf::mark_cleared,
            R"pbdoc(Mark the current read buffer as cleared so the writer can reuse the slot.)pbdoc")
        .def("tell_read",
             &IpcBuf::tell_read,
             R"pbdoc(
                 Return the read byte offset from the start of the current
                 transfer, or -1 if at EOD.
             )pbdoc")

        // ---- state queries (read-only properties) ----------------------
        .def_property_readonly("state",
                               &IpcBuf::get_state,
                               "Current connection/transfer state (:class:`State`).")
        .def_property_readonly(
            "iread",
            &IpcBuf::get_iread,
            "Reader index assigned by :meth:`lock_read`, or -1 if not a reader.")
        .def_property_readonly("is_writer",
                               &IpcBuf::is_writer,
                               "``True`` when this process holds the writer lock.")
        .def_property_readonly("is_writing",
                               &IpcBuf::is_writing,
                               "``True`` when actively writing (WRITING state).")
        .def_property_readonly(
            "is_wchange", &IpcBuf::is_wchange, "``True`` during the WCHANGE transition.")
        .def_property_readonly("is_reader",
                               &IpcBuf::is_reader,
                               "``True`` when this process holds a reader lock.")
        .def_property_readonly(
            "sod", &IpcBuf::sod, "``True`` after start-of-data has been acknowledged.")
        .def_property_readonly(
            "eod", &IpcBuf::eod, "``True`` when end-of-data has been reached.")
        .def_property_readonly(
            "interrupted",
            &IpcBuf::was_interrupted,
            R"pbdoc(
                ``True`` when the most recent blocking call (get_next_write,
                get_next_read, get_next_readable, zero_next_write) returned
                early because the interrupt flag registered via
                :meth:`set_interrupt` was raised — as opposed to reaching
                end-of-data or a hard error.
            )pbdoc")
        .def(
            "set_interrupt",
            [](IpcBuf& b, StopFlag& f) { b.set_interrupt(&f.flag); },
            py::arg("flag"),
            py::keep_alive<2, 1>(), /* the buffer pins its StopFlag */
            R"pbdoc(
                Register an async-signal-safe stop flag: blocking waits
                (get_next_write, get_next_read, get_next_readable,
                zero_next_write) abort within ~200 ms once ``flag.set()`` is
                called from a signal handler or another thread.

                Args:
                    flag: A :class:`jue.StopFlag` instance. The buffer keeps
                          it alive for its own lifetime.
            )pbdoc")

        // ---- ring buffer properties (read-only) ------------------------
        .def_property_readonly(
            "nbufs", &IpcBuf::get_nbufs, "Total number of buffer slots in the ring.")
        .def_property_readonly(
            "bufsz", &IpcBuf::get_bufsz, "Size of each buffer slot in bytes.")
        .def_property_readonly(
            "device_id", &IpcBuf::get_device_id, "CUDA device id (-1 = host memory).")
        .def_property_readonly(
            "nreaders", &IpcBuf::get_nreaders, "Number of configured reader slots.")
        .def_property_readonly("write_count",
                               &IpcBuf::get_write_count,
                               "Total buffers written (``w_buf_curr``).")
        .def_property_readonly(
            "write_index",
            &IpcBuf::get_write_index,
            "Current write position in the ring (``w_buf_curr % nbufs``).")
        .def_property_readonly(
            "read_count", &IpcBuf::get_read_count, "Total buffers read by reader 0.")
        .def_property_readonly(
            "read_index",
            &IpcBuf::get_read_index,
            "Current read position of reader 0 in the ring (``reader[0].r_buf % nbufs``).")
        .def_property_readonly(
            "nclear",
            &IpcBuf::get_nclear,
            "Number of buffers cleared by this reader (available for writer reuse).")
        .def_property_readonly(
            "nfull",
            &IpcBuf::get_nfull,
            "Number of buffers filled by writer (available for this reader).")
        .def_property_readonly(
            "sodack", &IpcBuf::get_sodack, "Start-of-data acknowledgement semaphore count.")
        .def_property_readonly(
            "eodack", &IpcBuf::get_eodack, "End-of-data acknowledgement semaphore count.")
        .def_property_readonly(
            "reader_conn", &IpcBuf::get_reader_conn, "Reader connection semaphore count.")
        .def_property_readonly("sod_minbuf",
                               &IpcBuf::get_sod_minbuf,
                               "Minimum buffer number allowed for :meth:`enable_sod`.")

        // ---- xfer / viewbuf (read/write properties) --------------------
        .def_property("xfer",
                      &IpcBuf::get_xfer,
                      &IpcBuf::set_xfer,
                      "Current transfer index within ``JUESMBUF_XFERS`` ring.")
        .def_property("viewbuf",
                      &IpcBuf::get_viewbuf,
                      &IpcBuf::set_viewbuf,
                      "Current viewer buffer number.")

        // ---- memory management -----------------------------------------
        .def(
            "lock_buffers",
            &IpcBuf::lock_buffers,
            R"pbdoc(mlock shared memory into RAM. Requires root or ``CAP_IPC_LOCK``.)pbdoc")
        .def("unlock_buffers",
             &IpcBuf::unlock_buffers,
             R"pbdoc(munlock shared memory — allow kernel to swap it out.)pbdoc")
        .def("page_buffers",
             &IpcBuf::page_buffers,
             R"pbdoc(Zero-fill all buffers and page them into physical RAM.)pbdoc")

        // ---- reset -----------------------------------------------------
        .def("reset",
             &IpcBuf::reset,
             R"pbdoc(
                 Soft reset.

                 Writers/admin callers: stamp a stream-wide end-of-data at
                 the writer's position and rewind every reader's position
                 there.  Readers: **no-op** -- a closing reader must never
                 touch ring-global state (with multiple readers, the first
                 one to close would otherwise rewind all the others).
                 Use :meth:`hard_reset` for a full zeroing.
             )pbdoc")
        .def(
            "hard_reset",
            &IpcBuf::hard_reset,
            R"pbdoc(Hard reset: zero all counters and transfer metadata, then soft reset.)pbdoc")

        // ---- SOD clocking ----------------------------------------------
        .def("set_soclock_buf",
             &IpcBuf::set_soclock_buf,
             R"pbdoc(Record the current write buffer as the SOD clock anchor.)pbdoc")

        // ---- raw pointer access (for ctypes / numpy advanced use) ------
        .def(
            "buffer_ptr",
            [](IpcBuf& b, uint64_t idx) -> uintptr_t {
                return reinterpret_cast<uintptr_t>(b.get_buffer_ptr(idx));
            },
            py::arg("idx"),
            R"pbdoc(
                 Return the raw memory address of ring-buffer slot *idx*.

                 Useful with :mod:`ctypes` or :func:`numpy.ctypeslib.as_array`
                 when you need explicit control.

                 .. warning::
                    The pointer is valid only while the IpcBuf is connected.
             )pbdoc")
        .def(
            "sync_ptr",
            [](const IpcBuf& b) -> uintptr_t {
                return reinterpret_cast<uintptr_t>(b.get_sync_ptr());
            },
            R"pbdoc(Raw address of the ``ipcsync_t`` control struct in shared memory (debugging).)pbdoc")

        // ---- semaphore IDs (for debugging) -----------------------------
        .def_property_readonly(
            "syncid", &IpcBuf::get_syncid, "System V shared memory ID of the sync segment.")
        .def_property_readonly("semid_connect",
                               &IpcBuf::get_semid_connect,
                               "System V semaphore ID of the connection semaphore set.")
        .def("semid_data_at",
             &IpcBuf::get_semid_data_at,
             py::arg("i"),
             "System V semaphore ID for reader *i* data semaphore set.")

        // ---- per-reader counters ---------------------------------------
        .def("read_count_iread", &IpcBuf::get_read_count_iread, py::arg("iread"))
        .def("nclear_iread", &IpcBuf::get_nclear_iread, py::arg("iread"))
        .def("nfull_iread", &IpcBuf::get_nfull_iread, py::arg("iread"))
        .def("sodack_iread", &IpcBuf::get_sodack_iread, py::arg("iread"))
        .def("eodack_iread", &IpcBuf::get_eodack_iread, py::arg("iread"))
        .def("reader_conn_iread", &IpcBuf::get_reader_conn_iread, py::arg("iread"))

        // ---- misc counters ---------------------------------------------
        .def_property_readonly("write_byte_xfer", &IpcBuf::get_write_byte_xfer)
        .def_property_readonly("write_count_xfer", &IpcBuf::get_write_count_xfer)
        .def_property_readonly("read_sem_count", &IpcBuf::get_read_sem_count)
        .def_property_readonly("write_sem_count", &IpcBuf::get_write_sem_count)

        // ---- per-buffer metadata (layout v3) ----------------------------
        .def(
            "set_block_meta",
            [](IpcBuf& b,
               uint64_t seq,
               uint64_t user0,
               uint64_t user1,
               uint32_t flags) {
                if (b.set_block_meta(seq, user0, user1, flags) < 0)
                    throw py::value_error("could not set block metadata "
                                          "(must be called as the writer, between "
                                          "get_next_write and mark_filled)");
            },
            py::arg("seq"),
            py::arg("user0") = 0,
            py::arg("user1") = 0,
            py::arg("flags") = 0,
            R"pbdoc(
                Attach writer-defined metadata to the buffer currently being
                written (the one the next :meth:`mark_filled` will publish).
                Call between get_next_write and mark_filled.

                Args:
                    seq: writer-assigned block sequence number.
                    user0, user1: writer-defined payload (e.g. timestamp,
                        drop count).
                    flags: JUESMBUF_META_* flags (1 = bad/filler block).
            )pbdoc")
        .def(
            "get_block_meta",
            [](IpcBuf& b) -> py::object {
                const ipcbufmeta_t* m = b.get_block_meta();
                if (!m)
                    return py::none();
                py::dict d;
                d["seq"] = m->seq;
                d["user0"] = m->user[0];
                d["user1"] = m->user[1];
                d["flags"] = m->flags;
                return d;
            },
            R"pbdoc(
                Metadata of the block most recently returned by
                :meth:`get_next_read` / :meth:`get_next_readable`.

                Returns:
                    dict with keys ``seq``, ``user0``, ``user1``, ``flags``, or
                    ``None`` when no block has been handed over yet.
            )pbdoc")
        .def(
            "lag_blocks",
            &IpcBuf::lag_blocks,
            py::arg("iread"),
            R"pbdoc(
                Distance between reader *iread* and the writer's next slot
                (``w_buf_next - r_buf``). A keeping-up reader sits in
                ``[1, nbufs)``; lag >= nbufs means the ring has wrapped onto
                this reader.
            )pbdoc")
        .def(
            "set_drop_policy",
            [](IpcBuf& b, IpcBuf::DropPolicy policy, uint64_t max_lag_blocks) {
                b.set_drop_policy(policy, max_lag_blocks);
            },
            py::arg("policy"),
            py::arg("max_lag_blocks") = 0,
            R"pbdoc(
                Choose the writer's behaviour when a READING reader falls behind.

                Args:
                    policy: :class:`jue.DropPolicy` (``NEVER`` or ``LAGGING``).
                    max_lag_blocks: Drop readers whose lag reaches this many
                        blocks. 0 (default) = one full ring (the wrap point).
            )pbdoc")
        .def_property_readonly(
            "was_dropped",
            &IpcBuf::was_dropped,
            R"pbdoc(
                ``True`` when the most recent get_next_read re-anchored this
                reader at the oldest intact block because the writer lapped
                it (drop policy reclaimed its slots): the skipped blocks are
                gone. Reset at the start of every blocking call.
            )pbdoc");
}
