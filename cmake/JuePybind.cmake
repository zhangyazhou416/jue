# JuePybind.cmake - Python pybind11 binding helper for the jue project
#
# Usage:
#   include(JuePybind)
#   JUE_PYBIND_MAKE(jue
#       SOURCES bindings/python_bindings.cpp bindings/ipcbuf_py.cpp
#       LINK_LIBS juebuffer
#       INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/3rdparty/pybind11/include
#   )

include(${CMAKE_CURRENT_LIST_DIR}/JuePython.cmake)

# #######################################################################
# Make pybind11 cmake tools available (pybind11_add_module, etc.)
# Bundled in 3rdparty/pybind11
# #######################################################################
# Set up pybind11 from the bundled 3rdparty copy.
# Python must already be found (by JuePython.cmake) before reaching here,
# so that pybind11Common.cmake detects Python_FOUND=TRUE and includes
# pybind11NewTools.cmake (modern FindPython) instead of the deprecated
# pybind11Tools.cmake (legacy FindPythonInterp).
if(NOT COMMAND pybind11_add_module)
    # Try system-installed pybind11 first, fall back to bundled copy
    find_package(pybind11 QUIET)
    if(NOT pybind11_FOUND)
        # Disable tests and examples to keep the build lean.
        # Do NOT set PYBIND11_NOPYTHON — it skips loading the tools that
        # define pybind11_add_module.
        set(PYBIND11_TEST OFF CACHE BOOL "" FORCE)
        set(PYBIND11_INSTALL OFF CACHE BOOL "" FORCE)
        add_subdirectory(
            ${CMAKE_SOURCE_DIR}/3rdparty/pybind11
            ${CMAKE_BINARY_DIR}/pybind11
            EXCLUDE_FROM_ALL
        )
    endif()
endif()

# #######################################################################
# JUE_PYBIND_MAKE - Create a pybind11 Python extension module
#
# Arguments (named):
#   SOURCES      - Source files for the pybind11 module
#   LINK_LIBS    - [optional] Libraries to link against
#   INCLUDE_DIRS - [optional] Additional include directories
#
# The target is automatically installed to JUE_PYTHON_DIR
# (computed by JuePython.cmake).
# #######################################################################
macro(JUE_PYBIND_MAKE name)
    set(options "")
    set(oneValueArgs "")
    set(multiValueArgs SOURCES LINK_LIBS INCLUDE_DIRS)
    cmake_parse_arguments(_jue_pb "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    pybind11_add_module(${name} ${_jue_pb_SOURCES})

    if(_jue_pb_INCLUDE_DIRS)
        target_include_directories(${name} PRIVATE ${_jue_pb_INCLUDE_DIRS})
    endif()

    if(_jue_pb_LINK_LIBS)
        target_link_libraries(${name} PRIVATE ${_jue_pb_LINK_LIBS})
    endif()

    # Suppress common warnings triggered by pybind11-generated code
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(${name} PRIVATE
            -Wno-unused-variable
            -Wno-error=deprecated-declarations
        )
    endif()

    # Ensure the runtime linker can find shared library dependencies
    set_target_properties(${name} PROPERTIES
        INSTALL_RPATH_USE_LINK_PATH TRUE
    )

    # Install the compiled .so into the computed Python site-packages path
    install(TARGETS ${name} LIBRARY DESTINATION ${JUE_PYTHON_DIR})
endmacro(JUE_PYBIND_MAKE)
