cmake_minimum_required(VERSION 3.30)
project(anyhttp VERSION 0.0.1)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED On)

#
# compile_commands.json, for clangd, with this tree's own sources only: clangd indexes every entry,
# and those of capy, Boost.HTTP, corosio and GTest were half of them. As a subproject, that is for
# the parent to decide, about anyhttp's sources as well.
#
if (PROJECT_IS_TOP_LEVEL)
    set(CMAKE_EXPORT_COMPILE_COMMANDS On)
endif()

function(anyhttp_skip_compile_commands directory)
    if (NOT PROJECT_IS_TOP_LEVEL)
        return()
    endif()
    get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    if (targets)
        set_target_properties(${targets} PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
    endif()
    get_property(subdirectories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach (subdirectory IN LISTS subdirectories)
        anyhttp_skip_compile_commands("${subdirectory}")
    endforeach()
endfunction()

option(ENABLE_COVERAGE "Enable coverage flags and llvm-cov target" OFF)

#
# As a subproject, by add_subdirectory() or FetchContent, this is the library and nothing else:
# no tests, which need cfssl for their PKI, no programs, whose targets have names as generic as
# 'server', and no install rules, which are the parent's to decide on. See cmake/install.cmake.
#
option(ANYHTTP_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(ANYHTTP_BUILD_APPS "Build the programs" ${PROJECT_IS_TOP_LEVEL})
option(ANYHTTP_INSTALL "Generate install rules" ${PROJECT_IS_TOP_LEVEL})
option(ANYHTTP_BUILD_DOCS
       "Build the code of the guide, and add the 'docs' target where Doxygen and Sphinx are there"
       ${PROJECT_IS_TOP_LEVEL})

if (DEFINED ENV{GITHUB_ACTIONS})
    add_compile_definitions(GITHUB_ACTIONS)
endif()

# --------------------------------------------------------------------------------------------------

if (CMAKE_BUILD_TYPE MATCHES Debug)
    # https://www.boost.org/doc/libs/1_89_0/doc/html/boost_asio/overview/core/buffers.html#boost_asio.overview.core.buffers.buffer_debugging
    # add_compile_definitions(BOOST_ASIO_ENABLE_BUFFER_DEBUGGING)

    # ASIO handler tracking output (very noisy)
    # add_compile_definitions(BOOST_ASIO_ENABLE_HANDLER_TRACKING)

    # thread sanitizer
    # add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    # add_link_options(-fsanitize=thread)

    # address sanitizer
    # add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    # add_link_options(-fsanitize=address)
endif()

if (ENABLE_COVERAGE)
    # source-based coverage (-fprofile-instr-generate, llvm-cov) exists in clang only
    if (NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "ENABLE_COVERAGE is supported only with Clang")
    endif()
    set(COVERAGE_RAW_DIR "${PROJECT_BINARY_DIR}/coverage_raw")
    add_compile_options(-O0 -g -fprofile-instr-generate=${COVERAGE_RAW_DIR}/%p.profraw -fcoverage-mapping)
    add_link_options(-fprofile-instr-generate=${COVERAGE_RAW_DIR}/%p.profraw)
endif()

#
# Standard library: libc++ with clang, libstdc++ with GCC. The C++ libraries we link (Boost, fmt,
# spdlog) have to be built against the same one: the devcontainer has them for libstdc++ in
# /usr/local and for libc++ in /opt/libc++. GTest is built from source (see test/CMakeLists.txt).
#
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(USE_LIBCXX_DEFAULT ON)
else()
    set(USE_LIBCXX_DEFAULT OFF)
endif()
option(USE_LIBCXX "Build against libc++ instead of libstdc++" ${USE_LIBCXX_DEFAULT})

if (USE_LIBCXX)
    add_compile_options(-stdlib=libc++)
    add_link_options(-stdlib=libc++)
    set(LIBCXX_ROOT /opt/libc++ CACHE PATH "Installation prefix of C++ libraries built against libc++")
    list(PREPEND CMAKE_PREFIX_PATH ${LIBCXX_ROOT})
    # Statically: the shared libraries share their names with the libstdc++ ones in /usr/local/lib,
    # so an LD_LIBRARY_PATH pointing there would take precedence over our RUNPATH. The anyhttp target
# carries -stdlib=libc++ on to whatever links it, this directory's flags reach only what is below.
    set(Boost_USE_STATIC_LIBS ON)
    message(STATUS "Using C++ standard library: libc++ (libraries from ${LIBCXX_ROOT})")
else()
    message(STATUS "Using C++ standard library: libstdc++")
endif()

# --------------------------------------------------------------------------------------------------

#
# find boost
# https://github.com/madmongo1/blog-december-2020/blob/master/CMakeLists.txt
#
# The ANYHTTP_BOOST variables are what the library needs, and all that anyhttp-config.cmake asks for.
#
set(ANYHTTP_BOOST_VERSION 1.88)
set(ANYHTTP_BOOST_COMPONENTS thread atomic url filesystem)
set(anyhttp_boost_components ${ANYHTTP_BOOST_COMPONENTS})
if (ANYHTTP_BUILD_TESTS)
    list(APPEND anyhttp_boost_components process)
endif()
if (ANYHTTP_BUILD_APPS)
    list(APPEND anyhttp_boost_components program_options)
endif()
find_package(Boost ${ANYHTTP_BOOST_VERSION} COMPONENTS ${anyhttp_boost_components} REQUIRED)
find_package(Threads REQUIRED)

# --------------------------------------------------------------------------------------------------

#
# TLS: AWS-LC (default) or OpenSSL, selected with TLS_LIBRARY.
#
# AWS-LC is API compatible with BoringSSL, which is what ngtcp2 calls it; the devcontainer builds it
# into /opt/boringssl, deliberately away from the system OpenSSL. It only comes as static libraries.
# OpenSSL needs to be 3.5 or later, for the QUIC TLS API that ngtcp2_crypto_ossl builds on.
#
# Everything in the process has to use the very same TLS library: Boost.Asio's SSL streams,
# ngtcp2's crypto backend and our own code. Linking the other one on top would silently mix up two
# libraries exporting the same symbols. The code selects its variant from the headers it sees.
#
set(TLS_LIBRARY AWS-LC CACHE STRING "TLS library: AWS-LC or OpenSSL")
set_property(CACHE TLS_LIBRARY PROPERTY STRINGS AWS-LC OpenSSL)
if (TLS_LIBRARY STREQUAL "AWS-LC")
    set(BORINGSSL_ROOT /opt/boringssl CACHE PATH "Installation prefix of BoringSSL / AWS-LC")
    list(PREPEND CMAKE_PREFIX_PATH ${BORINGSSL_ROOT}) # ssl-config.cmake finds 'crypto' through it
    find_package(ssl CONFIG REQUIRED)
    set(TLS_TARGET AWS::ssl)
    set(NGTCP2_CRYPTO_MODULE libngtcp2_crypto_boringssl)
    message(STATUS "Using TLS library: AWS-LC (${ssl_DIR})")
elseif (TLS_LIBRARY STREQUAL "OpenSSL")
    find_package(OpenSSL 3.5 REQUIRED)
    set(TLS_TARGET OpenSSL::SSL)
    set(NGTCP2_CRYPTO_MODULE libngtcp2_crypto_ossl)
    message(STATUS "Using TLS library: OpenSSL ${OPENSSL_VERSION} (${OPENSSL_SSL_LIBRARY})")
else()
    message(FATAL_ERROR "TLS_LIBRARY must be AWS-LC or OpenSSL, not '${TLS_LIBRARY}'")
endif()

# --------------------------------------------------------------------------------------------------

#
# The I/O runtime, one per build tree: ASIO (completion tokens, on Boost.Asio) or COROSIO
# (coroutines only, on capy/corosio). The code tests ANYHTTP_ASIO or ANYHTTP_COROSIO, exactly one of
# which is 1, from the generated anyhttp/config.hpp. See docs/corosio-port-plan.md.
#
set(ANYHTTP_API ASIO CACHE STRING "I/O runtime: ASIO or COROSIO")
set_property(CACHE ANYHTTP_API PROPERTY STRINGS ASIO COROSIO)
if (ANYHTTP_API STREQUAL "ASIO")
    set(ANYHTTP_ASIO 1)
    set(ANYHTTP_COROSIO 0)
elseif (ANYHTTP_API STREQUAL "COROSIO")
    set(ANYHTTP_ASIO 0)
    set(ANYHTTP_COROSIO 1)

    # corosio's openssl_stream uses the zero-copy BIO pair API (BIO_nwrite0), which AWS-LC lacks
    if (NOT TLS_LIBRARY STREQUAL "OpenSSL")
        message(FATAL_ERROR "ANYHTTP_API=COROSIO needs TLS_LIBRARY=OpenSSL: "
                            "corosio's openssl_stream does not build against AWS-LC")
    endif()
else()
    message(FATAL_ERROR "ANYHTTP_API must be ASIO or COROSIO, not '${ANYHTTP_API}'")
endif()

#
# capy, Boost.HTTP (cppalliance/http) and, for COROSIO, corosio. Every tree needs the first two:
# HTTP/1.1 is Boost.HTTP's parser and serializer, and those are written in terms of capy's buffers
# and errors, whatever the runtime. See cmake/http.cmake.
#
# Pinned: all three are pre-release and change their API on 'develop' without notice. Moving a pin
# is a commit of its own, and Boost.HTTP's has to build against capy's.
#
include(FetchContent)
foreach (option TESTS EXAMPLES BENCH)
    set(BOOST_CAPY_BUILD_${option} OFF CACHE BOOL "" FORCE)
    set(BOOST_COROSIO_BUILD_${option} OFF CACHE BOOL "" FORCE)
endforeach()
# TEMPORARY: capy develop at f6de8e0 plus the fix of cppalliance/capy#557, from the fork, until that
# is merged: b5d9786 made ConstBufferSequence recurse on corosio's buffer_param, and corosio does
# not build against develop without it. Back to cppalliance/capy.git at develop then.
FetchContent_Declare(capy
    GIT_REPOSITORY https://github.com/pgit/capy.git
    GIT_TAG 788475575c05a72e8aa623761d03f9fed3a575b7
    EXCLUDE_FROM_ALL)
include(cmake/http.cmake)
if (ANYHTTP_COROSIO)
    FetchContent_Declare(corosio
        GIT_REPOSITORY https://github.com/cppalliance/corosio.git
        GIT_TAG 835606d8e41809b3f5797d41b92eb5beb9e6ea3c
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(capy http corosio)
    message(STATUS "Using I/O runtime: COROSIO (capy/corosio)")
else()
    FetchContent_MakeAvailable(capy http)
    message(STATUS "Using I/O runtime: ASIO")
endif()
anyhttp_add_http()
anyhttp_skip_compile_commands("${capy_SOURCE_DIR}")
if (ANYHTTP_COROSIO)
    anyhttp_skip_compile_commands("${corosio_SOURCE_DIR}")
endif()
if (PROJECT_IS_TOP_LEVEL)
    set_target_properties(anyhttp_http PROPERTIES EXPORT_COMPILE_COMMANDS OFF) # Boost.HTTP's sources
endif()

# --------------------------------------------------------------------------------------------------

#
# HTTP/2: nghttp2 version 1 (default) or version 2, selected with H2_LIBRARY.
#
# Version 2 is a complete rewrite with an API much closer to nghttp3's. It is a separate package
# -- <nghttp2v2/nghttp2.h>, -lnghttp2v2 -- but it still exports nine of version 1's symbol names,
# among them the four nghttp2_rcbuf_* whose struct layouts differ, so the two cannot be linked into
# one binary. Hence a build-time choice and a tree of its own, build-h2v2/, rather than two
# backends side by side. Both implement Protocol::http2; which one a tree uses is invisible above
# h2/backend.hpp. The code tests ANYHTTP_H2_V1 or ANYHTTP_H2_V2, exactly one of which is 1, from
# the generated anyhttp/config.hpp -- hence the choice being made here, before it is written.
#
find_package(PkgConfig REQUIRED)
set(H2_LIBRARY nghttp2 CACHE STRING "HTTP/2 library: nghttp2 or nghttp2v2")
set_property(CACHE H2_LIBRARY PROPERTY STRINGS nghttp2 nghttp2v2)
if (H2_LIBRARY STREQUAL "nghttp2")
    set(ANYHTTP_H2_V1 1)
    set(ANYHTTP_H2_V2 0)
    set(ANYHTTP_H2_MODULE libnghttp2)
elseif (H2_LIBRARY STREQUAL "nghttp2v2")
    set(ANYHTTP_H2_V1 0)
    set(ANYHTTP_H2_V2 1)
    set(ANYHTTP_H2_MODULE libnghttp2v2)
else()
    message(FATAL_ERROR "H2_LIBRARY must be nghttp2 or nghttp2v2, not '${H2_LIBRARY}'")
endif()
pkg_check_modules(NGHTTP2 REQUIRED IMPORTED_TARGET ${ANYHTTP_H2_MODULE})
message(STATUS "Using HTTP/2 library: ${ANYHTTP_H2_MODULE} ${NGHTTP2_VERSION}")

# --------------------------------------------------------------------------------------------------

configure_file(cmake/config.hpp.in ${PROJECT_BINARY_DIR}/include/anyhttp/config.hpp @ONLY)

# --------------------------------------------------------------------------------------------------

# FIXME: nghttp2 reader/writer needs this ATM
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(-Wno-inconsistent-missing-override)
endif()

#
# nghttp2
# https://github.com/curl/curl/blob/master/CMake/FindNGHTTP2.cmake
#
# include_directories(${PROJECT_SOURCE_DIR}/../nghttp2/install/include)
# link_directories(${PROJECT_SOURCE_DIR}/../nghttp2/install/lib)
#
# The version is selected further up, together with the other per-tree options, because the
# generated anyhttp/config.hpp carries it -- see H2_LIBRARY.
#

# --------------------------------------------------------------------------------------------------

#
# spdlog
#
find_package(spdlog REQUIRED)

# --------------------------------------------------------------------------------------------------

add_subdirectory(src)

if (ANYHTTP_BUILD_TESTS)
    enable_testing(false)
    include(cmake/pki.cmake)
    add_subdirectory(test)
endif()

if (ANYHTTP_BUILD_DOCS)
    add_subdirectory(docs)
endif()

if (ANYHTTP_INSTALL)
    include(cmake/install.cmake)
endif()

# --------------------------------------------------------------------------------------------------

if (ENABLE_COVERAGE)
    find_program(LLVM_COV_EXECUTABLE llvm-cov)
    find_program(LLVM_PROFDATA_EXECUTABLE llvm-profdata)
    if (NOT LLVM_COV_EXECUTABLE OR NOT LLVM_PROFDATA_EXECUTABLE)
        message(FATAL_ERROR "llvm-cov and llvm-profdata are required for coverage reporting")
    endif()

    set(COVERAGE_RAW_DIR "${PROJECT_BINARY_DIR}/coverage_raw")
    set(COVERAGE_PROFDATA_FILE "${PROJECT_BINARY_DIR}/coverage.profdata")
    set(COVERAGE_HTML_DIR "${PROJECT_BINARY_DIR}/coverage_report")
    set(COVERAGE_MERGE_SCRIPT "${PROJECT_SOURCE_DIR}/cmake/merge_profraw.cmake")
    set(COVERAGE_TEST_BIN "${PROJECT_BINARY_DIR}/test/test_all")
    # The code the guide shows (docs/snippets.cpp) is linked into test_all, but it is there to be
    # read, not tested, much like test/: a snippet may be compiled and never run.
    set(LLVM_COV_IGNORE_REGEX
        "/usr/|${PROJECT_BINARY_DIR}/|${PROJECT_SOURCE_DIR}/test/|${PROJECT_SOURCE_DIR}/docs/")

    add_custom_target(coverage
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${COVERAGE_RAW_DIR} ${COVERAGE_HTML_DIR}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${COVERAGE_RAW_DIR}
        COMMAND ${CMAKE_COMMAND} -E env
            LLVM_PROFILE_FILE=${COVERAGE_RAW_DIR}/%p.profraw
            ${CMAKE_CTEST_COMMAND} --output-on-failure
        COMMAND ${CMAKE_COMMAND}
            -DPROFRAW_DIR=${COVERAGE_RAW_DIR}
            -DPROFDATA_FILE=${COVERAGE_PROFDATA_FILE}
            -DLLVM_PROFDATA_EXECUTABLE=${LLVM_PROFDATA_EXECUTABLE}
            -P ${COVERAGE_MERGE_SCRIPT}
        COMMAND ${LLVM_COV_EXECUTABLE} show
            ${COVERAGE_TEST_BIN}
            -instr-profile=${COVERAGE_PROFDATA_FILE}
            -format=html
            -output-dir=${COVERAGE_HTML_DIR}
            -ignore-filename-regex=${LLVM_COV_IGNORE_REGEX}
        WORKING_DIRECTORY ${PROJECT_BINARY_DIR}
        COMMENT "Running tests and generating llvm-cov HTML report"
        VERBATIM
    )
    add_dependencies(coverage test_all)
endif()

# --------------------------------------------------------------------------------------------------
