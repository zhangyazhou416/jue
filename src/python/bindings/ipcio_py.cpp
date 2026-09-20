#include "pybind11/pybind11.h"
#include "raw_buffer.h"
#include "smbuf/ipcio.hpp"

namespace py = pybind11;
using namespace jue;

void bind_ipcio(py::module_& m)
{
    // ====================================================================
    // IpcIO — streaming I/O on top of IpcBuf
    // ====================================================================
    py::class_<IpcIO, IpcBuf>(m, "IpcIO", R"pbdoc(
        Streaming I/O layer on top of an :class:`IpcBuf` ring buffer.

        Inherits all methods and properties of :class:`IpcBuf`.  Adds
        file-like :meth:`write`, :meth:`read`, :meth:`seek`, and :meth:`tell`,
        plus high-level context helpers (:meth:`begin_writing` /
        :meth:`end_writing`, :meth:`begin_reading` / :meth:`end_reading`).

        .. rubric:: Writer example

        >>> io = jue.IpcIO()
        >>> io.create(key, nbufs=64, bufsz=4096, num_readers=2)
        >>> io.begin_writing()
        >>> io.write(b"Hello, shared memory!")
        >>> io.end_writing()
        >>> io.destroy()

        .. rubric:: Reader example

        >>> io = jue.IpcIO()
        >>> io.connect(key)
        >>> io.begin_reading()
        >>> data = io.read(4096)
        >>> io.end_reading()
        >>> io.disconnect()

        .. note::

            Like :class:`IpcBuf`, this class is **move-only** — it cannot be
            copied because System V shared memory and semaphore resources are
            unique.

            Blocking calls raise ``RuntimeError`` on failure instead of
            returning -1.  The class supports :keyword:`with` as a context
            manager: open with ``io.open('w')`` (or ``'r'``) first, then
            ``with io:`` — entering activates the stream (begin_writing /
            begin_reading) and leaving finalises and closes it.
    )pbdoc")
        // ---- construction --------------------------------------------
        .def(py::init<>(),
             R"pbdoc(Create an unconnected IpcIO. Call :meth:`create` or :meth:`connect` next.)pbdoc")

        // ---- lifetime: create / connect / disconnect / destroy --------
        // Override bindings for IpcIO's own implementations.
        .def("create",
             &IpcIO::create,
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
             &IpcIO::connect,
             py::arg("key"),
             R"pbdoc(
                 Connect to an existing ring buffer.

                 Args:
                     key: System V IPC key that was used to create the buffer.
                 Returns:
                     0 on success, -1 on error.
             )pbdoc")
        .def("disconnect",
             &IpcIO::disconnect,
             R"pbdoc(
                 Detach from shared memory **without** destroying IPC resources.
                 Returns the IpcIO to DISCONNECTED state.
             )pbdoc")
        .def("destroy",
             &IpcIO::destroy,
             R"pbdoc(
                 Destroy the ring buffer: remove semaphores, detach and mark
                 shared memory segments for removal.
             )pbdoc")

        // ---- Open / Close ----------------------------------------------
        .def(
            "open",
            [](IpcIO& io, char rdwrt) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.open(rdwrt);
                }
                return rc;
            },
            py::arg("rdwrt"),
            R"pbdoc(
                 Open the I/O stream for reading or writing.

                 Active modes (``'W'``/``'R'``) acquire the writer/reader
                 lock, so the GIL is released while waiting.

                 Args:
                     rdwrt: Mode character — ``'r'`` (inactive reader), ``'R'``
                            (active reader), ``'w'`` (inactive writer), or
                            ``'W'`` (active writer).
                 Returns:
                     0 on success, -1 on error.
             )pbdoc")
        .def(
            "close",
            [](IpcIO& io) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.close();
                }
                return rc;
            },
            R"pbdoc(
                 Close the I/O stream and release the lock.

                 Finalising a writer stream waits for reader EOD
                 acknowledgements, so the GIL is released while waiting.
             )pbdoc")
        .def(
            "stop",
            [](IpcIO& io) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.stop();
                }
                return rc;
            },
            R"pbdoc(
                 Stop writing (signal EOD) without releasing the writer lock.

                 Waits for reader EOD acknowledgements, so the GIL is
                 released while waiting.
             )pbdoc")
        .def_property_readonly("is_open",
                               &IpcIO::is_open,
                               "``True`` when the I/O stream is currently open.")

        // ---- Simplified single-writer / multi-reader API ----------------
        .def(
            "begin_writing",
            [](IpcIO& io) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.begin_writing();
                }
                return rc;
            },
            R"pbdoc(
                 Lock as writer, register SOD, and prepare for streaming writes.

                 Convenience wrapper around ``open('W')`` + ``start(0)``.
                 Waits for the writer lock and reader SOD acknowledgements,
                 so the GIL is released while waiting.
                 Returns 0 on success, -1 on error.
             )pbdoc")
        .def(
            "end_writing",
            [](IpcIO& io) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.end_writing();
                }
                return rc;
            },
            R"pbdoc(
                 Signal EOD (if writing), finalise the current buffer, and unlock.

                 Convenience wrapper around ``stop()`` + ``close()``.
                 Waits for reader EOD acknowledgements, so the GIL is
                 released while waiting.
                 Returns 0 on success, -1 on error.
             )pbdoc")
        .def(
            "begin_reading",
            [](IpcIO& io) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.begin_reading();
                }
                return rc;
            },
            R"pbdoc(
                 Lock as reader, wait for SOD, and prepare for streaming reads.

                 Convenience wrapper around ``open('R')``.
                 Waits for a reader slot and start-of-data, so the GIL is
                 released while waiting.
                 Returns 0 on success, -1 on error.
             )pbdoc")
        .def(
            "end_reading",
            [](IpcIO& io) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.end_reading();
                }
                return rc;
            },
            R"pbdoc(
                 Unlock the reader.

                 Convenience wrapper around ``close()``.
                 Returns 0 on success, -1 on error.
             )pbdoc")

        // ---- Start of data ----------------------------------------------
        .def(
            "start",
            [](IpcIO& io, uint64_t byte) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.start(byte);
                }
                return rc;
            },
            py::arg("byte"),
            R"pbdoc(
                 Mark the start of a data transfer at the given byte offset.

                 Waits for reader SOD acknowledgements, so the GIL is
                 released while waiting.

                 Args:
                     byte: Byte offset (usually 0).
             )pbdoc")
        .def("sod_minimum",
             &IpcIO::sod_minimum,
             R"pbdoc(
                 Return the minimum buffer position allowed for a new start-of-data,
                 or 0 if no prior SOD was registered.
             )pbdoc")

        // ---- Space queries ----------------------------------------------
        .def("space_left",
             &IpcIO::space_left,
             R"pbdoc(
                 Return the number of bytes available for writing before the ring
                 buffer is full, or -1 on error.
             )pbdoc")
        .def("percent_full",
             &IpcIO::percent_full,
             R"pbdoc(
                 Return the ring buffer fullness as a percentage (0.0 – 100.0),
                 or -1.0 on error.
             )pbdoc")

        // ---- Streaming I/O ----------------------------------------------
        .def(
            "write",
            [](IpcIO& io, py::buffer b) -> int64_t {
                py::buffer_info info = b.request();
                char* ptr = static_cast<char*>(info.ptr);
                auto bytes = static_cast<uint64_t>(info.size * info.itemsize);
                int64_t n;
                {
                    py::gil_scoped_release release;
                    n = io.write(ptr, bytes);
                }
                return n;
            },
            py::arg("data"),
            R"pbdoc(
                 Write data into the ring buffer.

                 Args:
                     data: A bytes-like object (``bytes``, ``bytearray``,
                           ``memoryview``, or any object supporting the buffer
                           protocol).
                 Returns:
                     Number of bytes written, or -1 on error.

                 .. note::

                     The GIL is released while waiting for buffer space, so
                     other Python threads can run during the wait.
             )pbdoc")
        .def(
            "read",
            [](IpcIO& io, uint64_t bytes) -> py::object {
                if (bytes == 0)
                    return py::bytes("");
                std::string buf(bytes, '\0');
                int64_t n;
                {
                    py::gil_scoped_release release;
                    n = io.read(&buf[0], bytes);
                }
                if (n < 0)
                    return py::none();
                return py::bytes(buf.data(), static_cast<size_t>(n));
            },
            py::arg("nbytes"),
            R"pbdoc(
                 Read up to *nbytes* bytes from the ring buffer.

                 Args:
                     nbytes: Maximum number of bytes to read.
                 Returns:
                     A ``bytes`` object with the data read, or ``None`` on error.
                     The returned object may be shorter than *nbytes* (or empty)
                     when the transfer is complete.

                 .. note::

                     The GIL is released while waiting for data, so other Python
                     threads can run during the wait.
             )pbdoc")
        .def("seek",
             &IpcIO::seek,
             py::arg("offset"),
             py::arg("whence"),
             R"pbdoc(
                 Seek to a byte position within the current transfer.

                 Args:
                     offset: Byte offset, interpreted relative to *whence*.
                     whence: ``0`` = SEEK_SET (from beginning of transfer),
                             ``1`` = SEEK_CUR (from current position),
                             ``2`` = SEEK_END (from end of transfer).
                 Returns:
                     New absolute byte position, or -1 on error.
             )pbdoc")
        .def("tell",
             &IpcIO::tell,
             R"pbdoc(
                 Return the current byte position within the transfer.

                 Returns the number of bytes written (for writers) or read
                 (for readers) since the start of the current transfer.
             )pbdoc")

        // ---- Block I/O (direct buffer access) ----------------------------
        .def(
            "open_block_read",
            [](py::object self) -> py::object {
                auto& io = self.cast<IpcIO&>();
                uint64_t curbufsz = 0, block_id = 0;
                char* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = io.open_block_read(&curbufsz, &block_id);
                }
                py::object mv = make_memoryview(std::move(self), ptr, curbufsz, false);
                py::tuple result(3);
                result[0] = mv;
                result[1] = curbufsz;
                result[2] = block_id;
                return std::move(result);
            },
            R"pbdoc(
                 Open the next filled block for direct reading.

                 Returns:
                     A tuple ``(memoryview, curbufsz, block_id)`` giving direct
                     access to the underlying buffer, its usable size, and a
                     block identifier.  Returns ``None`` on error.

                 Call :meth:`close_block_read` after consuming the data.
             )pbdoc")
        .def("close_block_read",
             &IpcIO::close_block_read,
             py::arg("bytes"),
             R"pbdoc(
                 Close the current read block after consuming *bytes* bytes.

                 Marks the buffer as cleared so the writer can reuse it.
                 Returns 0 on success, -1 on error.
             )pbdoc")
        .def(
            "open_block_write",
            [](py::object self) -> py::object {
                auto& io = self.cast<IpcIO&>();
                uint64_t block_id = 0;
                char* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = io.open_block_write(&block_id);
                }
                py::object mv = make_memoryview(std::move(self), ptr, io.get_bufsz(), true);
                py::tuple result(2);
                result[0] = mv;
                result[1] = block_id;
                return std::move(result);
            },
            R"pbdoc(
                 Open the next empty block for direct writing.

                 Returns:
                     A tuple ``(memoryview, block_id)`` giving direct access to
                     a full buffer slot and its block identifier.  Returns
                     ``None`` on error.

                 Write data into the returned memoryview, then call
                 :meth:`close_block_write` (or :meth:`update_block_write` for
                 partial updates).
             )pbdoc")
        .def("update_block_write",
             &IpcIO::update_block_write,
             py::arg("bytes"),
             R"pbdoc(
                 Update the current write block's byte count **without** marking
                 it filled.

                 Use this for partial writes when you want to add more data
                 later.  Returns 0 on success, -1 on error.
             )pbdoc")
        .def(
            "close_block_write",
            [](IpcIO& io, uint64_t bytes) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.close_block_write(bytes);
                }
                return rc;
            },
            py::arg("bytes"),
            R"pbdoc(
                 Close the current write block and mark *bytes* bytes as filled.

                 This publishes the data to readers. A short block ends the
                 transfer and waits for reader EOD acknowledgements, so the
                 GIL is released while waiting.
                 Returns 0 on success, -1 on error.
             )pbdoc")
        .def(
            "zero_next_block",
            [](IpcIO& io) {
                int rc;
                {
                    py::gil_scoped_release release;
                    rc = io.zero_next_block();
                }
                return rc;
            },
            R"pbdoc(
                 Zero-fill the next block.  Convenience for opening a block,
                 zeroing it, and closing it in one call.
                 Waits for buffer space, so the GIL is released while waiting.
             )pbdoc")

        // ---- Clocking ----------------------------------------------------
        .def("soclock_byte",
             &IpcIO::soclock_byte,
             R"pbdoc(
                 Return the SOD clock byte position, or 0 if no SOD clock is
                 currently set.
             )pbdoc")

        // ---- Accessors ---------------------------------------------------
        // Context manager: dispatches on the current open mode, so both
        //     io.open('w')
        //     with io:
        //         io.write(...)
        // and the mirrored reader form work. Entering with mode '\0' is an
        // error — the caller must say which role it wants first.
        .def(
            "__enter__",
            [](IpcIO& io) -> IpcIO& {
                int rc = 0;
                bool reading = io.read_write_mode() == 'r';
                switch (io.read_write_mode()) {
                case 'r':
                case 'w': {
                    /* begin_* blocks (lock acquisition, SOD wait, EOD
                       acknowledgements): release the GIL for the wait and
                       only build the Python exception once it is held
                       again. */
                    py::gil_scoped_release release;
                    rc = reading ? io.begin_reading() : io.begin_writing();
                    break;
                }
                case 'R':
                case 'W':
                    break; /* already active */
                default:
                    throw py::value_error(
                        "call open('w')/open('r') (or create/connect) before "
                        "entering an IpcIO context");
                }
                if (rc < 0)
                    throw py::value_error(reading ? "could not begin reading"
                                                  : "could not begin writing");
                return io;
            })
        .def(
            "__exit__",
            [](IpcIO& io, const py::object&, const py::object&, const py::object&)
                -> bool {
                switch (io.read_write_mode()) {
                case 'W': {
                    py::gil_scoped_release release;
                    io.end_writing();
                    break;
                }
                case 'R': {
                    py::gil_scoped_release release;
                    io.end_reading();
                    break;
                }
                default:
                    break;
                }
                return false; /* never suppress exceptions */
            })
        .def_property_readonly("read_write_mode",
                               &IpcIO::read_write_mode,
                               R"pbdoc(
                 Current I/O mode character: ``'r'`` (inactive reader),
                 ``'R'`` (active reader), ``'w'`` (inactive writer),
                 ``'W'`` (active writer), or ``'\\0'`` (not open).
             )pbdoc");
}
