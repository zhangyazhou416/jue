#include "pybind11/pybind11.h"

namespace py = pybind11;

// Forward declarations — each binding lives in its own .cpp file.
void bind_ipcbuf(py::module_& m);
void bind_ipcio(py::module_& m);
void bind_datablock(py::module_& m);

PYBIND11_MODULE(jue, m)
{
    m.doc() = "jue — Python bindings for the Jue shared-memory ring buffer library.";

    bind_ipcbuf(m);
    bind_ipcio(m);
    bind_datablock(m);
}
