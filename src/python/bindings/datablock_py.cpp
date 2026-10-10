#include "pybind11/pybind11.h"
#include "clients/blockread.h"
#include "clients/blockwrite.h"
#include "clients/blockview.h"
#include "raw_buffer.h"

#include <cstdint>
#include <string>
#include <utility>

namespace py = pybind11;
using namespace jue;

void bind_datablock(py::module_& m)
{
    // ====================================================================
    // StopFlag — interrupt source for blocking calls
    // ====================================================================
    py::class_<StopFlag>(m, "StopFlag", R"pbdoc(
        Async-signal-safe stop flag for interrupting blocking calls.

        Pass to :meth:`IpcBuf.set_interrupt` or
        :meth:`DataBlock.set_interrupt`, then ``flag.set()`` from a Python
        signal handler or another thread: any blocking call parked in
        get_next_write / get_next_read / open_block / read_header aborts
        within ~200 ms and the ``interrupted`` property reports True.
    )pbdoc")
        .def(py::init<>(), "Create a cleared flag.")
        .def(
            "set",
            [](StopFlag& f) { f.flag = 1; },
            "Raise the flag — unblocks any registered blocking call.")
        .def(
            "clear",
            [](StopFlag& f) { f.flag = 0; },
            "Clear the flag.")
        .def_property_readonly(
            "is_set",
            [](const StopFlag& f) { return f.flag != 0; },
            "``True`` while the flag is raised.");

    // ====================================================================
    // DataBlock — abstract base (header + data ring buffer pair)
    // ====================================================================
    py::class_<DataBlock>(m, "DataBlock", R"pbdoc(
        Abstract base class binding a psrdada-style *header* + *data* shared
        memory block pair under one hex key.

        The data block lives at *key* and the header block at *key + 1*.
        The class cannot be instantiated directly — use :class:`DataBlockWrite`,
        :class:`DataBlockRead`, or :class:`DataBlockView`.

        .. rubric:: Shared life cycle

        >>> block = jue.DataBlockWrite("dada")   # ctor connects to key 0xdada
        >>> block.lock()                         # acquire the role lock
        >>> block.write_header("HDR ...")        # writer only
        >>> buf = block.open_block()             # writable memoryview
        >>> ...
        >>> block.close_block(buf.nbytes)
        >>> block.unlock()
        >>> del block                            # dtor unlocks + disconnects

        .. note::

            A ``key`` given as a short hex string (e.g. ``"dada"``) is parsed
            as hexadecimal, matching psrdada convention.
    )pbdoc")
        // no __init__: DataBlock is abstract

        // ---- connection ------------------------------------------------
        .def(
            "connect",
            [](DataBlock& db) {
                py::gil_scoped_release release;
                db.connect();
            },
            R"pbdoc(
                Connect to the header and data blocks (single attempt).

                The GIL is released while connecting.
            )pbdoc")
        .def(
            "connect",
            [](DataBlock& db, int timeout) {
                py::gil_scoped_release release;
                db.connect(timeout);
            },
            py::arg("timeout"),
            R"pbdoc(
                Connect to the header and data blocks, retrying for up to
                *timeout* seconds (one attempt per second).

                Args:
                    timeout: Number of seconds to keep retrying (0 = single
                             attempt).
                Raises:
                    RuntimeError: if the blocks do not exist within *timeout*.

                .. note::

                    The GIL is released while waiting, so other Python threads
                    can run.
            )pbdoc")
        .def(
            "disconnect",
            [](DataBlock& db) {
                py::gil_scoped_release release;
                db.disconnect();
            },
            R"pbdoc(Detach from the header and data blocks.)pbdoc")
        .def(
            "set_interrupt",
            [](DataBlock& db, StopFlag& flag) { db.set_interrupt(&flag.flag); },
            py::arg("flag"),
            py::keep_alive<2, 1>(), /* the block pins its StopFlag */
            R"pbdoc(
                Register an async-signal-safe stop flag: blocking waits
                (open_block, read_header) abort within ~200 ms once
                ``flag.set()`` is called from a signal handler or thread.

                The block keeps the StopFlag alive for its own lifetime.
            )pbdoc")

        // ---- accessors -------------------------------------------------
        .def_property_readonly("interrupted",
                               [](DataBlock& db) { return db.was_interrupted(); },
                               R"pbdoc(
                ``True`` when the most recent blocking call returned early
                because the interrupt flag was raised (as opposed to
                end-of-data or a hard error). Check after open_block() /
                read_header() return ``None``.
            )pbdoc")
        .def("register_cuda",
             [](DataBlock& db) {
                 py::gil_scoped_release release;
                 db.register_cuda();
             },
             R"pbdoc(
                 Page-lock (``cudaHostRegister``) every data buffer so device
                 transfers can use DMA.  No-op when built without CUDA.
             )pbdoc")
        .def("unregister_cuda",
             [](DataBlock& db) {
                 py::gil_scoped_release release;
                 db.unregister_cuda();
             },
             R"pbdoc(
                 Undo :meth:`register_cuda`.  No-op when built without CUDA.
             )pbdoc")

        // ---- accessors -------------------------------------------------
        .def_property_readonly("data_bufsz",
                               &DataBlock::get_data_bufsz,
                               "Size in bytes of each data buffer slot.")
        .def_property_readonly("data_nbufs",
                               &DataBlock::get_data_nbufs,
                               "Number of buffer slots in the data ring.")
        .def_property_readonly("header_bufsz",
                               &DataBlock::get_header_bufsz,
                               "Size in bytes of the header buffer.")
        .def_property_readonly("header_nbufs",
                               &DataBlock::get_header_nbufs,
                               "Number of buffer slots in the header ring.")
        .def_property_readonly("is_block_open",
                               &DataBlock::is_block_open,
                               "``True`` when a block is currently open.")
        .def_property_readonly("is_block_full",
                               &DataBlock::is_block_full,
                               "``True`` when the open block holds exactly ``data_bufsz`` bytes.")
        .def_property_readonly("buf_id",
                               &DataBlock::get_buf_id,
                               "Buffer id of the most recently opened block.")
        .def_property_readonly("device",
                               &DataBlock::get_device,
                               "CUDA device id the data block resides on, or -1 for host memory.")
        .def_property_readonly(
            "header",
            [](DataBlock& db) -> py::bytes {
                const char* hdr = db.get_header();
                if (!hdr)
                    return py::bytes("");
                return py::bytes(hdr);
            },
            R"pbdoc(
                The local copy of the ASCII header (as ``bytes``) last read via
                ``read_header``.  Use ``.decode()`` to obtain text.

                For writers this is empty; use :meth:`DataBlockWrite.write_header`
                to publish a header.
            )pbdoc");

    // ====================================================================
    // DataBlockWrite
    // ====================================================================
    py::class_<DataBlockWrite, DataBlock>(m, "DataBlockWrite", R"pbdoc(
        Writer interface to a DataBlock: locks the header block for writing,
        publishes headers, and streams data into the data ring.

        .. rubric:: Example

        >>> block = jue.DataBlockWrite("dada")
        >>> block.lock()
        >>> block.write_header("HDR_SIZE 4096\\n")
        >>> buf = block.open_block()      # writable memoryview, data_bufsz bytes
        >>> buf[:100] = b"x" * 100
        >>> block.close_block(100)        # publish the 100 filled bytes
        >>> block.unlock()
    )pbdoc")
        .def(
            py::init([](const std::string& key) {
                py::gil_scoped_release release;
                return new DataBlockWrite(key.c_str());
            }),
            py::arg("key"),
            R"pbdoc(
                Connect to the data block pair at *key* as a writer.

                Args:
                    key: Hex key string (e.g. ``"dada"``) or a key given in
                         another radix that ``sscanf("%x")`` accepts.
                Raises:
                    RuntimeError: on a bad key or if the blocks do not exist.
            )pbdoc")

        // ---- writer life cycle -----------------------------------------
        .def("lock",
             [](DataBlockWrite& db) {
                 py::gil_scoped_release release;
                 db.lock();
             },
             R"pbdoc(Lock the header block for writing (asserts writer role).)pbdoc")
        .def("unlock",
             [](DataBlockWrite& db) {
                 py::gil_scoped_release release;
                 db.unlock();
             },
             R"pbdoc(
                 Close the data stream (if open) and release the writer lock.
             )pbdoc")
        .def("open",
             [](DataBlockWrite& db) {
                 py::gil_scoped_release release;
                 db.open();
             },
             R"pbdoc(
                 Open the data block as an active writer (``open('W')``).

                 Call after :meth:`lock` and before the first
                 :meth:`open_block`/:meth:`write_data`.
             )pbdoc")
        .def("page",
             [](DataBlockWrite& db) {
                 py::gil_scoped_release release;
                 db.page();
             },
             R"pbdoc(Page the data buffers into RAM (disable swap backing).)pbdoc")
        .def("close",
             [](DataBlockWrite& db) {
                 py::gil_scoped_release release;
                 db.close();
             },
             R"pbdoc(
                 Close the data stream (signals end-of-data) but keep the
                 writer lock.
             )pbdoc")
        .def("set_device",
             &DataBlockWrite::set_device,
             py::arg("id"),
             R"pbdoc(
                 Pin this writer to CUDA device *id* and allocate a staging
                 buffer of ``data_bufsz`` bytes on it.

                 Raises:
                     RuntimeError: when built without CUDA support.
             )pbdoc")

        // ---- header / data transfer ------------------------------------
        .def(
            "write_header",
            [](DataBlockWrite& db, const std::string& header) {
                py::gil_scoped_release release;
                db.write_header(header.c_str());
            },
            py::arg("header"),
            R"pbdoc(
                Publish *header* to the header block, overwriting its previous
                content.  Requires the writer lock.

                Args:
                    header: ASCII header text (``str`` or ``bytes``).
            )pbdoc")
        .def(
            "write_data",
            [](DataBlockWrite& db, py::buffer b) -> int64_t {
                py::buffer_info info = b.request();
                char* ptr = static_cast<char*>(info.ptr);
                auto bytes = static_cast<size_t>(info.size * info.itemsize);
                int64_t n;
                {
                    py::gil_scoped_release release;
                    n = db.write_data(ptr, bytes);
                }
                return n;
            },
            py::arg("data"),
            R"pbdoc(
                Copy *data* (a bytes-like object) into the data ring via the
                streaming interface.  Requires :meth:`open` to have been
                called.

                Returns:
                    Number of bytes written.

                .. note::

                    The GIL is released while waiting for buffer space.
            )pbdoc")

        // ---- direct block access ---------------------------------------
        .def(
            "open_block",
            [](py::object self) -> py::object {
                auto& db = self.cast<DataBlockWrite&>();
                void* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = db.open_block();
                }
                return make_memoryview(
                    std::move(self), static_cast<char*>(ptr), db.get_data_bufsz(), true);
            },
            R"pbdoc(
                Open the next free buffer slot for direct writing.

                Returns:
                    A writable ``memoryview`` of ``data_bufsz`` bytes, or
                    ``None`` if interrupted while waiting for a free slot.
                    Fill it, then call :meth:`close_block`.

                .. note::

                    The GIL is released while waiting for a free slot.
            )pbdoc")
        .def(
            "close_block",
            [](DataBlockWrite& db, uint64_t bytes) -> int64_t {
                py::gil_scoped_release release;
                return db.close_block(bytes);
            },
            py::arg("nbytes"),
            R"pbdoc(
                Close the current write block, publishing *nbytes* bytes to
                readers.  Returns 0 on success, -1 on error.
            )pbdoc")
        .def(
            "set_block_meta",
            [](DataBlockWrite& db,
               uint64_t seq,
               uint64_t user0,
               uint64_t user1,
               uint32_t flags) {
                py::gil_scoped_release release;
                if (db.set_block_meta(seq, user0, user1, flags) < 0)
                    throw py::value_error(
                        "could not set block metadata (must be called with a "
                        "block open, before close_block)");
            },
            py::arg("seq"),
            py::arg("user0") = 0,
            py::arg("user1") = 0,
            py::arg("flags") = 0,
            R"pbdoc(
                Attach writer-defined metadata to the open block; published
                together with the data when :meth:`close_block` is called.
            )pbdoc")
        .def(
            "update_block",
            [](DataBlockWrite& db, uint64_t bytes) -> int64_t {
                py::gil_scoped_release release;
                return db.update_block(bytes);
            },
            py::arg("nbytes"),
            R"pbdoc(
                Update the current block's byte count **without** publishing it.
                Use for partial writes that continue later; finish with
                :meth:`close_block`.
            )pbdoc")
        .def("zero_next_block",
             [](DataBlockWrite& db) {
                 py::gil_scoped_release release;
                 db.zero_next_block();
             },
             R"pbdoc(Zero-fill the next buffer slot and publish it as filled.)pbdoc")

        // ---- context manager: lock() on enter, unlock() on exit --------
        .def(
            "__enter__",
            [](DataBlockWrite& db) -> DataBlockWrite& {
                py::gil_scoped_release release; /* lock acquisition blocks */
                db.lock();
                return db;
            },
            R"pbdoc(Acquire the writer lock (context-manager entry).)pbdoc")
        .def(
            "__exit__",
            [](DataBlockWrite& db,
               const py::object&,
               const py::object&,
               const py::object&) -> bool {
                py::gil_scoped_release release; /* unlock may finalise+signal EOD */
                db.unlock();
                return false; /* never suppress exceptions */
            },
            R"pbdoc(Release the writer lock (context-manager exit).)pbdoc");

    // ====================================================================
    // DataBlockRead
    // ====================================================================
    py::class_<DataBlockRead, DataBlock>(m, "DataBlockRead", R"pbdoc(
        Reading interface to a DataBlock: locks the header block for reading,
        consumes headers, and streams data out of the data ring (consuming
        buffer slots so the writer can reuse them).

        .. rubric:: Example

        >>> block = jue.DataBlockRead("dada")
        >>> block.lock()
        >>> header = block.read_header()      # bytes or None on interrupt
        >>> buf = block.open_block()          # read-only memoryview
        >>> process(buf[:block.buf_bytes])
        >>> block.close_block(block.buf_bytes)
        >>> block.unlock()
    )pbdoc")
        .def(
            py::init([](const std::string& key) {
                py::gil_scoped_release release;
                return new DataBlockRead(key.c_str());
            }),
            py::arg("key"),
            R"pbdoc(
                Connect to the data block pair at *key* as a reader.

                Args:
                    key: Hex key string (e.g. ``"dada"``).
                Raises:
                    RuntimeError: on a bad key or if the blocks do not exist.
            )pbdoc")

        // ---- reader life cycle -----------------------------------------
        .def("lock",
             [](DataBlockRead& db) {
                 py::gil_scoped_release release;
                 db.lock();
             },
             R"pbdoc(
                 Lock the header block for reading and begin reading the data
                 block (waits for start-of-data).
             )pbdoc")
        .def("unlock",
             [](DataBlockRead& db) {
                 py::gil_scoped_release release;
                 db.unlock();
             },
             R"pbdoc(Release the reader lock.)pbdoc")
        .def("close",
             [](DataBlockRead& db) {
                 py::gil_scoped_release release;
                 db.close();
             },
             R"pbdoc(
                 Reset the reader position and end reading (keep the lock).
             )pbdoc")

        // ---- header / data transfer ------------------------------------
        .def(
            "read_header",
            [](DataBlockRead& db) -> py::object {
                char* hdr;
                {
                    py::gil_scoped_release release;
                    hdr = db.read_header();
                }
                if (!hdr)
                    return py::none();
                return py::bytes(hdr);
            },
            R"pbdoc(
                Read the next header into the local ``header`` property.

                Returns:
                    The header as ``bytes`` (use ``.decode()`` for text), or
                    ``None`` if interrupted while waiting for it.

                .. note::

                    The GIL is released while waiting for the header.
            )pbdoc")
        .def(
            "read",
            [](DataBlockRead& db, uint64_t bytes) -> py::object {
                if (bytes == 0)
                    return py::bytes("");
                std::string buf(bytes, '\0');
                size_t n;
                {
                    py::gil_scoped_release release;
                    n = db.read(&buf[0], bytes);
                }
                return py::bytes(buf.data(), n);
            },
            py::arg("nbytes"),
            R"pbdoc(
                Read up to *nbytes* bytes via the streaming interface.

                Returns:
                    A ``bytes`` object with the data read (possibly shorter
                    than *nbytes* at end-of-data, empty at EoD).

                .. note::

                    The GIL is released while waiting for data.
            )pbdoc")
        .def("seek",
             &DataBlockRead::seek,
             py::arg("offset"),
             py::arg("whence"),
             R"pbdoc(
                 Seek within the current transfer.

                 Args:
                     offset: Byte offset, interpreted relative to *whence*.
                     whence: ``0`` = SEEK_SET, ``1`` = SEEK_CUR, ``2`` = SEEK_END.
                 Returns:
                     The new absolute byte position.  Out-of-range seeks are
                     clamped (or rejected with a message on stderr) rather
                     than raised — pair with :meth:`tell` if the position
                     matters.
             )pbdoc")

        // ---- direct block access ---------------------------------------
        .def(
            "open_block",
            [](py::object self) -> py::object {
                auto& db = self.cast<DataBlockRead&>();
                void* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = db.open_block();
                }
                return make_memoryview(
                    std::move(self), static_cast<char*>(ptr), db.get_buf_bytes(), false);
            },
            R"pbdoc(
                Open the next filled buffer slot for direct reading.

                Returns:
                    A read-only ``memoryview`` of ``buf_bytes`` valid bytes, or
                    ``None`` at end-of-data or when interrupted.

                .. note::

                    The GIL is released while waiting for data.
            )pbdoc")
        .def(
            "close_block",
            [](DataBlockRead& db, uint64_t nbytes) -> int64_t {
                py::gil_scoped_release release;
                return db.close_block(nbytes);
            },
            py::arg("nbytes"),
            R"pbdoc(
                Close the current read block after consuming *nbytes* bytes,
                releasing the slot back to the writer.  Returns 0 on success,
                -1 on error.
            )pbdoc")
        .def_property_readonly("buf_bytes",
                               &DataBlockRead::get_buf_bytes,
                               "Number of valid bytes in the most recently opened block.")

        // ---- per-buffer metadata / drop awareness ----------------------
        .def(
            "get_block_meta",
            [](DataBlockRead& db) -> py::object {
                uint64_t seq = 0, user0 = 0, user1 = 0;
                uint32_t flags = 0;
                if (!db.get_block_meta(&seq, &user0, &user1, &flags))
                    return py::none();
                py::dict d;
                d["seq"] = seq;
                d["user0"] = user0;
                d["user1"] = user1;
                d["flags"] = flags;
                return d;
            },
            R"pbdoc(
                Metadata of the current block (valid after open_block()).

                Returns:
                    dict with keys ``seq``, ``user0``, ``user1``, ``flags``, or
                    ``None`` when no block has been handed over yet.
            )pbdoc")
        .def_property_readonly(
            "was_dropped",
            &DataBlockRead::was_dropped,
            R"pbdoc(
                ``True`` when the most recent open_block() re-anchored this
                reader at the oldest intact block — the writer lapped it
                (drop policy) and the skipped blocks are gone.
            )pbdoc")
        .def(
            "lag_blocks",
            &DataBlockRead::lag_blocks,
            R"pbdoc(
                This reader's distance to the writer (``w_buf_next - r_buf``).
                A keeping-up reader sits in ``[1, nbufs)``.
            )pbdoc")

        // ---- context manager: lock() on enter, unlock() on exit --------
        .def(
            "__enter__",
            [](DataBlockRead& db) -> DataBlockRead& {
                py::gil_scoped_release release; /* blocks until a reader slot + SOD */
                db.lock();
                return db;
            },
            R"pbdoc(Lock for reading and wait for start-of-data (context-manager entry).)pbdoc")
        .def(
            "__exit__",
            [](DataBlockRead& db,
               const py::object&,
               const py::object&,
               const py::object&) -> bool {
                py::gil_scoped_release release;
                db.unlock();
                return false; /* never suppress exceptions */
            },
            R"pbdoc(Release the reader lock (context-manager exit).)pbdoc");

    // ====================================================================
    // DataBlockView
    // ====================================================================
    py::class_<DataBlockView, DataBlock>(m, "DataBlockView", R"pbdoc(
        Non-consuming viewer of a DataBlock: observes headers and data as an
        inactive reader without consuming buffer slots, so it never blocks the
        writer or the real readers.

        .. rubric:: Example

        >>> block = jue.DataBlockView("dada")
        >>> block.lock()
        >>> block.read_header()
        >>> buf = block.open_block()   # read-only memoryview of data_bufsz bytes
        ...
        >>> block.close_block(0)       # no-op for a viewer
        >>> block.unlock()
    )pbdoc")
        .def(
            py::init([](const std::string& key) {
                py::gil_scoped_release release;
                return new DataBlockView(key.c_str());
            }),
            py::arg("key"),
            R"pbdoc(
                Connect to the data block pair at *key* as a passive viewer.

                Args:
                    key: Hex key string (e.g. ``"dada"``).
                Raises:
                    RuntimeError: on a bad key or if the blocks do not exist.
            )pbdoc")

        // ---- viewer life cycle -----------------------------------------
        .def("lock",
             [](DataBlockView& db) {
                 py::gil_scoped_release release;
                 db.lock();
             },
             R"pbdoc(Open the data block as an inactive reader (viewer role).)pbdoc")
        .def("unlock",
             [](DataBlockView& db) {
                 py::gil_scoped_release release;
                 db.unlock();
             },
             R"pbdoc(Release the viewer role.)pbdoc")
        .def("close",
             [](DataBlockView& db) {
                 py::gil_scoped_release release;
                 db.close();
             },
             R"pbdoc(No-op for a viewer; provided for interface parity.)pbdoc")

        // ---- header / data transfer ------------------------------------
        .def(
            "read_header",
            [](DataBlockView& db) {
                py::gil_scoped_release release;
                db.read_header();
            },
            R"pbdoc(
                Read the next header into the local ``header`` property without
                marking the header buffer cleared.
            )pbdoc")
        .def(
            "read",
            [](DataBlockView& db, uint64_t bytes) -> py::object {
                if (bytes == 0)
                    return py::bytes("");
                std::string buf(bytes, '\0');
                int64_t n;
                {
                    py::gil_scoped_release release;
                    n = db.read(&buf[0], bytes);
                }
                if (n < 0)
                    return py::none();
                return py::bytes(buf.data(), static_cast<size_t>(n));
            },
            py::arg("nbytes"),
            R"pbdoc(
                Read up to *nbytes* bytes without consuming the stream.

                Returns:
                    A ``bytes`` object with the data read, or ``None`` on error.

                .. note::

                    The GIL is released while waiting for data.
            )pbdoc")
        .def("seek",
             &DataBlockView::seek,
             py::arg("offset"),
             py::arg("whence"),
             R"pbdoc(
                 Seek the viewer position.

                 Args:
                     offset: Byte offset, interpreted relative to *whence*.
                     whence: ``0`` = SEEK_SET, ``1`` = SEEK_CUR, ``2`` = SEEK_END.
                 Returns:
                     The new absolute byte position.  Out-of-range seeks are
                     clamped (or rejected with a message on stderr) rather
                     than raised — pair with :meth:`tell` if the position
                     matters.
             )pbdoc")
        .def("eod",
             [](DataBlockView& db) -> bool {
                 py::gil_scoped_release release;
                 return db.eod() != 0;
             },
             R"pbdoc(
                 ``True`` when this view itself has reached end-of-data
                 (the view state is VSTOP — the view consumed through the
                 end of the current transfer), not merely when the writer
                 has signalled EOD somewhere in the ring.
             )pbdoc")
        .def(
            "view_eod",
            [](DataBlockView& db, uint64_t byte_resolution) -> int64_t {
                py::gil_scoped_release release;
                return db.view_eod(byte_resolution);
            },
            py::arg("byte_resolution"),
            R"pbdoc(
                Advance the view position to the next multiple of
                *byte_resolution* so successive views are frame-aligned.

                Returns:
                    0 on success, -1 on error.
            )pbdoc")

        // ---- direct block access ---------------------------------------
        .def(
            "open_block",
            [](py::object self) -> py::object {
                auto& db = self.cast<DataBlockView&>();
                void* ptr;
                {
                    py::gil_scoped_release release;
                    ptr = db.open_block();
                }
                // A viewer does not consume blocks, so expose the whole slot.
                return make_memoryview(
                    std::move(self), static_cast<char*>(ptr), db.get_data_bufsz(), false);
            },
            R"pbdoc(
                Open the current buffer slot for direct (non-consuming) viewing.

                Returns:
                    A read-only ``memoryview`` of ``data_bufsz`` bytes (the
                    slot's full size — trailing bytes may be stale on a
                    partially filled slot), or ``None`` when no buffer is
                    available.

                .. note::

                    The GIL is released while waiting for data.
            )pbdoc")
        .def(
            "close_block",
            [](DataBlockView& db, uint64_t bytes) -> int64_t {
                py::gil_scoped_release release;
                return db.close_block(bytes);
            },
            py::arg("nbytes"),
            R"pbdoc(
                No-op for a viewer (buffer slots are not recycled); provided
                for interface parity.  Always returns 0.
            )pbdoc")
        .def(
            "get_block_meta",
            [](DataBlockView& db) -> py::object {
                uint64_t seq = 0, user0 = 0, user1 = 0;
                uint32_t flags = 0;
                if (!db.get_block_meta(&seq, &user0, &user1, &flags))
                    return py::none();
                py::dict d;
                d["seq"] = seq;
                d["user0"] = user0;
                d["user1"] = user1;
                d["flags"] = flags;
                return d;
            },
            R"pbdoc(
                Metadata of the block most recently handed over by
                :meth:`open_block` (valid until the next one).

                Returns:
                    dict with keys ``seq``, ``user0``, ``user1``, ``flags``, or
                    ``None`` when none yet.
            )pbdoc")
        .def(
            "lag_blocks",
            &DataBlockView::lag_blocks,
            R"pbdoc(
                Distance to the writer: max lag over all configured reader
                slots (the viewer follows the most-behind reader).
            )pbdoc")

        // ---- context manager: lock() on enter, unlock() on exit --------
        .def(
            "__enter__",
            [](DataBlockView& db) -> DataBlockView& {
                py::gil_scoped_release release;
                db.lock();
                return db;
            },
            R"pbdoc(Open the data block in viewer mode (context-manager entry).)pbdoc")
        .def(
            "__exit__",
            [](DataBlockView& db,
               const py::object&,
               const py::object&,
               const py::object&) -> bool {
                py::gil_scoped_release release;
                db.unlock();
                return false; /* never suppress exceptions */
            },
            R"pbdoc(Release the viewer role (context-manager exit).)pbdoc");
}
