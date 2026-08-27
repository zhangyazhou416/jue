# Python bindings for the jue library (shared memory ring buffer)

# Record whether the user explicitly requested a specific Python interpreter.
# Supports both legacy PYTHON_EXECUTABLE and modern Python_EXECUTABLE.
if(DEFINED Python_EXECUTABLE OR DEFINED PYTHON_EXECUTABLE)
    set(_jue_python_user_specified TRUE)
endif()

# Map legacy PYTHON_EXECUTABLE → modern Python_EXECUTABLE
# (CMake's FindPython only respects Python_EXECUTABLE as a hint variable)
if(NOT DEFINED Python_EXECUTABLE AND DEFINED PYTHON_EXECUTABLE)
    set(Python_EXECUTABLE "${PYTHON_EXECUTABLE}"
        CACHE FILEPATH "Path to the Python interpreter" FORCE)
endif()

# Guard: check Python availability before including the helper (which requires it)
find_package(Python COMPONENTS Interpreter Development QUIET)

if(NOT Python_FOUND)
    message(STATUS "Python not found — skipping Python bindings")
    return()
endif()

# Include the pybind11 helper module (provides JUE_PYBIND_MAKE macro)
include(${CMAKE_SOURCE_DIR}/cmake/JuePybind.cmake)

set(PYTHON_BINDINGS_SRC
    bindings/python_bindings.cpp
    bindings/ipcbuf_py.cpp
    bindings/ipcio_py.cpp
    bindings/datablock_py.cpp
)

JUE_PYBIND_MAKE(jue
    SOURCES ${PYTHON_BINDINGS_SRC}
    LINK_LIBS juebuffer jueclients
    INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/3rdparty/pybind11/include
)
