#include "pybind11/pybind11.h"
#include "smbuf/ipcbuf.hpp"

namespace py = pybind11;
using namespace jue;

namespace {

/// Helper: create a memoryview from a raw pointer + size using the Python C API.
/// Returns a 1-D contiguous memoryview with format "B" (unsigned byte).
///
/// The memoryview does NOT keep the IpcBuf alive — the caller must ensure
/// the IpcBuf outlives the memoryview.  This is always true in the natural
/// write→mark_filled→write loop.
inline py::object make_memoryview(char* ptr, uint64_t size, bool writable) {
    if (!ptr) return py::none();
    int flags = writable ? PyBUF_WRITE : PyBUF_READ;
    PyObject* mv = PyMemoryView_FromMemory(ptr, static_cast<Py_ssize_t>(size), flags);
    if (!mv) throw py::error_already_set();
    return py::reinterpret_steal<py::object>(mv);
}

}  // anonymous namespace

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
        .value("VIEWER",       State::VIEWER)
        .value("WRITER",       State::WRITER)
        .value("WRITING",      State::WRITING)
        .value("WCHANGE",      State::WCHANGE)
        .value("READER",       State::READER)
        .value("READING",      State::READING)
        .value("RSTOP",        State::RSTOP)
        .value("VIEWING",      State::VIEWING)
        .value("VSTOP",        State::VSTOP)
        .export_values();

    m.def("state_name", &state_name, py::arg("s"),
          R"pbdoc(Return a human-readable name for a :class:`State` value.)pbdoc");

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
    )pbdoc")
        // ---- construction --------------------------------------------
        .def(py::init<>(),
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
        .def("lock_write",
             &IpcBuf::lock_write,
             R"pbdoc(
                 Lock this process as the exclusive data writer.

                 Blocks until the writer semaphore is available.
             )pbdoc")
        .def("unlock_write",
             &IpcBuf::unlock_write,
             R"pbdoc(Release the writer lock, returning to VIEWER state.)pbdoc")
        .def("disable_sod",
             &IpcBuf::disable_sod,
             R"pbdoc(Cancel a pending start-of-data — return to WRITER from WCHANGE.)pbdoc")
        .def("enable_sod",
             &IpcBuf::enable_sod,
             py::arg("start_buf"),
             py::arg("start_byte"),
             R"pbdoc(
                 Raise the start-of-data flag to begin a new transfer.

                 Args:
                     start_buf: First buffer number of this transfer.
                     start_byte: Byte offset within the first buffer (usually 0).
             )pbdoc")
        .def("enable_eod",
             &IpcBuf::enable_eod,
             R"pbdoc(Raise the end-of-data flag on the current transfer.)pbdoc")

        // get_next_write — returns writable memoryview, GIL released during wait
        .def("get_next_write",
             [](py::object self) -> py::object {
                 auto& buf = self.cast<IpcBuf&>();
                 char* ptr;
                 {
                     py::gil_scoped_release release;
                     ptr = buf.get_next_write();
                 }
                 return make_memoryview(ptr, buf.bufsz(), true);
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
        .def("zero_next_write",
             &IpcBuf::zero_next_write,
             R"pbdoc(Zero-fill the next write buffer in place. Blocks until readers clear it.)pbdoc")
        .def("mark_filled",
             &IpcBuf::mark_filled,
             py::arg("nbytes"),
             R"pbdoc(
                 Mark the last buffer as filled with *nbytes* bytes of data.

                 Increments the writer position and notifies all readers.
             )pbdoc")
        .def("tell_write",
             &IpcBuf::tell_write,
             R"pbdoc(
                 Return the write byte offset from the start of the current
                 transfer, or -1 if at EOD or not the writer.
             )pbdoc")

        // ---- reader operations ----------------------------------------
        .def("lock_read",
             &IpcBuf::lock_read,
             R"pbdoc(
                 Lock this process as a data reader.

                 Blocks until a reader slot is available.  Automatically
                 assigns the oldest available reader index (see :attr:`iread`).
             )pbdoc")
        .def("unlock_read",
             &IpcBuf::unlock_read,
             R"pbdoc(Release the reader lock, returning to VIEWER state.)pbdoc")

        // get_next_read — returns read-only memoryview, GIL released during wait
        .def("get_next_read",
             [](py::object self) -> py::object {
                 auto& buf = self.cast<IpcBuf&>();
                 uint64_t bytes = 0;
                 char* ptr;
                 {
                     py::gil_scoped_release release;
                     ptr = buf.get_next_read(&bytes);
                 }
                 return make_memoryview(ptr, bytes, false);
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
        .def("get_next_readable",
             [](py::object self) -> py::object {
                 auto& buf = self.cast<IpcBuf&>();
                 uint64_t bytes = 0;
                 char* ptr;
                 {
                     py::gil_scoped_release release;
                     ptr = buf.get_next_readable(&bytes, nullptr);
                 }
                 return make_memoryview(ptr, bytes, false);
             },
             R"pbdoc(
                 Peek at the next readable buffer **without** consuming it.

                 This is a viewer operation — it does not modify the ring buffer
                 state and does not require a reader lock.  Blocks until data is
                 available or EOD is reached.

                 Returns:
                     A read-only ``memoryview`` of the data, or ``None``.
             )pbdoc")
        .def("mark_cleared",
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
                               &IpcBuf::state,
                               "Current connection/transfer state (:class:`State`).")
        .def_property_readonly("iread",
                               &IpcBuf::iread,
                               "Reader index assigned by :meth:`lock_read`, or -1 if not a reader.")
        .def_property_readonly("is_writer",
                               &IpcBuf::is_writer,
                               "``True`` when this process holds the writer lock.")
        .def_property_readonly("is_writing",
                               &IpcBuf::is_writing,
                               "``True`` when actively writing (WRITING state).")
        .def_property_readonly("is_wchange",
                               &IpcBuf::is_wchange,
                               "``True`` during the WCHANGE transition.")
        .def_property_readonly("is_reader",
                               &IpcBuf::is_reader,
                               "``True`` when this process holds a reader lock.")
        .def_property_readonly("sod",
                               &IpcBuf::sod,
                               "``True`` after start-of-data has been acknowledged.")
        .def_property_readonly("eod",
                               &IpcBuf::eod,
                               "``True`` when end-of-data has been reached.")

        // ---- ring buffer properties (read-only) ------------------------
        .def_property_readonly("nbufs",
                               &IpcBuf::nbufs,
                               "Total number of buffer slots in the ring.")
        .def_property_readonly("bufsz",
                               &IpcBuf::bufsz,
                               "Size of each buffer slot in bytes.")
        .def_property_readonly("device_id",
                               &IpcBuf::device_id,
                               "CUDA device id (-1 = host memory).")
        .def_property_readonly("nreaders",
                               &IpcBuf::nreaders,
                               "Number of configured reader slots.")
        .def_property_readonly("write_count",
                               &IpcBuf::write_count,
                               "Total buffers written (``w_buf_curr``).")
        .def_property_readonly("write_index",
                               &IpcBuf::write_index,
                               "Current write position in the ring (``w_buf_curr % nbufs``).")
        .def_property_readonly("read_count",
                               &IpcBuf::read_count,
                               "Total buffers read by reader 0.")
        .def_property_readonly("read_index",
                               &IpcBuf::read_index,
                               "Current read position in the ring (``r_bufs[0] % nbufs``).")
        .def_property_readonly("nclear",
                               &IpcBuf::nclear,
                               "Number of buffers cleared by this reader (available for writer reuse).")
        .def_property_readonly("nfull",
                               &IpcBuf::nfull,
                               "Number of buffers filled by writer (available for this reader).")
        .def_property_readonly("sodack",
                               &IpcBuf::sodack,
                               "Start-of-data acknowledgement semaphore count.")
        .def_property_readonly("eodack",
                               &IpcBuf::eodack,
                               "End-of-data acknowledgement semaphore count.")
        .def_property_readonly("reader_conn",
                               &IpcBuf::reader_conn,
                               "Reader connection semaphore count.")
        .def_property_readonly("sod_minbuf",
                               &IpcBuf::sod_minbuf,
                               "Minimum buffer number allowed for :meth:`enable_sod`.")

        // ---- xfer / viewbuf (read/write properties) --------------------
        .def_property("xfer",
                      &IpcBuf::xfer,
                      &IpcBuf::set_xfer,
                      "Current transfer index within ``JUESMBUF_XFERS`` ring.")
        .def_property("viewbuf",
                      &IpcBuf::viewbuf,
                      &IpcBuf::set_viewbuf,
                      "Current viewer buffer number.")

        // ---- memory management -----------------------------------------
        .def("lock_buffers",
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
             R"pbdoc(Soft reset: rewind all readers to the current write position.)pbdoc")
        .def("hard_reset",
             &IpcBuf::hard_reset,
             R"pbdoc(Hard reset: zero all counters and transfer metadata, then soft reset.)pbdoc")

        // ---- SOD clocking ----------------------------------------------
        .def("set_soclock_buf",
             &IpcBuf::set_soclock_buf,
             R"pbdoc(Record the current write buffer as the SOD clock anchor.)pbdoc")

        // ---- raw pointer access (for ctypes / numpy advanced use) ------
        .def("buffer_ptr",
             [](IpcBuf& b, uint64_t idx) -> uintptr_t {
                 return reinterpret_cast<uintptr_t>(b.buffer_ptr(idx));
             },
             py::arg("idx"),
             R"pbdoc(
                 Return the raw memory address of ring-buffer slot *idx*.

                 Useful with :mod:`ctypes` or :func:`numpy.ctypeslib.as_array`
                 when you need explicit control.

                 .. warning::
                    The pointer is valid only while the IpcBuf is connected.
             )pbdoc")
        .def("sync_ptr",
             [](const IpcBuf& b) -> uintptr_t {
                 return reinterpret_cast<uintptr_t>(b.sync_ptr());
             },
             R"pbdoc(Raw address of the ``ipcsync_t`` control struct in shared memory (debugging).)pbdoc")

        // ---- semaphore IDs (for debugging) -----------------------------
        .def_property_readonly("syncid",
                               &IpcBuf::syncid,
                               "System V shared memory ID of the sync segment.")
        .def_property_readonly("semid_connect",
                               &IpcBuf::semid_connect,
                               "System V semaphore ID of the connection semaphore set.")
        .def("semid_data_at",
             &IpcBuf::semid_data_at,
             py::arg("i"),
             "System V semaphore ID for reader *i* data semaphore set.")

        // ---- per-reader counters ---------------------------------------
        .def("read_count_iread",  &IpcBuf::read_count_iread,  py::arg("iread"))
        .def("nclear_iread",      &IpcBuf::nclear_iread,      py::arg("iread"))
        .def("nfull_iread",       &IpcBuf::nfull_iread,       py::arg("iread"))
        .def("sodack_iread",      &IpcBuf::sodack_iread,      py::arg("iread"))
        .def("eodack_iread",      &IpcBuf::eodack_iread,      py::arg("iread"))
        .def("reader_conn_iread", &IpcBuf::reader_conn_iread, py::arg("iread"))

        // ---- misc counters ---------------------------------------------
        .def_property_readonly("write_byte_xfer",  &IpcBuf::write_byte_xfer)
        .def_property_readonly("write_count_xfer", &IpcBuf::write_count_xfer)
        .def_property_readonly("read_sem_count",   &IpcBuf::read_sem_count)
        .def_property_readonly("write_sem_count",  &IpcBuf::write_sem_count)
        ;
}
