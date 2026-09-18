#ifndef __JUE_BINDINGS_RAW_BUFFER_H
#define __JUE_BINDINGS_RAW_BUFFER_H

#include <cstdint>
#include <utility>

#include "pybind11/pybind11.h"

namespace py = pybind11;

/* ======================================================================
   RawBuffer — buffer-protocol exporter that anchors a memoryview to the
   shared-memory block it views.

   A memoryview created with PyMemoryView_FromMemory(raw_ptr, ...) holds no
   reference to the block the pointer lives in: if Python garbage-collects
   the IpcBuf / DataBlock, the block disconnects and the memoryview becomes
   a dangling view over unmapped shared memory. RawBuffer closes that gap:

       memoryview ──refs──> RawBuffer ──owns──> IpcBuf / DataBlock

   The memoryview returned by make_memoryview() holds a reference to the
   RawBuffer exporter (guaranteed by the buffer protocol), and the RawBuffer
   holds a py::object reference to the block. Python therefore cannot
   destroy the block while any memoryview over it exists.
   ====================================================================== */

struct RawBuffer
{
    py::object owner; /* keeps the exporting block connected */
    char* ptr = nullptr;
    uint64_t size = 0;
    bool writable = false;

    py::buffer_info info() const
    {
        return py::buffer_info(ptr,
                               1, /* itemsize */
                               py::format_descriptor<unsigned char>::format(),
                               /*ndim=*/1,
                               /*shape=*/{static_cast<size_t>(size)},
                               /*strides=*/{1},
                               /*readonly=*/!writable);
    }
};

/* Async-signal-safe stop flag exposed to Python (jue.StopFlag). Pass to
   set_interrupt(), then raise it from a signal handler or another thread:
   any blocking wait registered on it aborts within ~200 ms. */
struct StopFlag
{
    volatile int flag = 0;
};

namespace jue {

/* Create a genuine memoryview over [ptr, ptr+size) that keeps `owner`
   alive for as long as the view exists. Returns None for a null pointer
   (the callers' "nothing available" case); a zero-size view over a valid
   pointer is allowed, matching the previous binding behaviour. */
inline py::object make_memoryview(py::object owner, char* ptr, uint64_t size, bool writable)
{
    if (!ptr)
        return py::none();

    auto holder = py::cast(RawBuffer{std::move(owner), ptr, size, writable});
    int flags = writable ? PyBUF_WRITE : PyBUF_READ;
    PyObject* mv = PyMemoryView_GetContiguous(holder.ptr(), flags, 'C');
    if (!mv)
        throw py::error_already_set();
    return py::reinterpret_steal<py::object>(mv);
}

} // namespace jue

#endif
