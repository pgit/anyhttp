#
# GTest is built from source, with the same compiler and standard library as the tree: a prebuilt
# one is tied to one of libc++ / libstdc++ (and is not instrumented for the sanitizers).
#
include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/releases/download/v1.18.0/googletest-1.18.0.tar.gz
  URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
anyhttp_skip_compile_commands("${googletest_SOURCE_DIR}")

link_libraries(Boost::atomic Boost::url Boost::filesystem Boost::process)

# use std::filesystem instead of boost::filesystem
add_compile_definitions(BOOST_PROCESS_USE_STD_FS)

# Boost.Process v2's posix launcher calls asio's execution_context::notify_fork() in the forked
# child, between fork() and execve(). That walks the io_context's services and locks their
# mutexes -- and with more than one thread running the context, another thread may well have
# been holding one of them at the moment of the fork, so the child inherits it locked and hangs
# there forever, before it ever gets to dup2() its stdio or exec. The child does nothing but
# exec, so it has no use for the notification in the first place.
add_compile_definitions(BOOST_PROCESS_V2_DISABLE_NOTIFY_FORK)

#
# Both I/O runtimes build every test file: one that belongs to a single runtime, or has parts that do,
# guards them with ANYHTTP_ASIO or ANYHTTP_COROSIO.
#
file(GLOB SRC_FILES test_*.cpp)

#
# Three test files drive an nghttp2 version 1 session by hand, to be a peer our own backend has no
# say over. They cannot be built against version 2 -- a rewritten API, and a process may hold only
# one of the two anyway -- so a tree with H2_LIBRARY=nghttp2v2 leaves them out. The h2c upgrade is
# gone from version 2 altogether, see h2c_upgrade() in src/h1/session.cpp.
#
if (ANYHTTP_H2_V2)
    list(FILTER SRC_FILES EXCLUDE REGEX "test_(alt_svc|connection_end|h2c_upgrade)\\.cpp$")
endif()

add_executable(test_all ${SRC_FILES})

# The fixtures' IoContext is Asio's io_context, and everything runs on the backend for Asio
# (include/anyhttp/ext/asio/io_backend.hpp) instead of corosio's.
option(ANYHTTP_TEST_ASIO_LOOP "Run the tests on an io_context of Asio's (COROSIO only)" OFF)
if (ANYHTTP_TEST_ASIO_LOOP)
    if (NOT ANYHTTP_COROSIO)
        message(FATAL_ERROR "ANYHTTP_TEST_ASIO_LOOP needs ANYHTTP_API=COROSIO")
    endif()
    target_compile_definitions(test_all PRIVATE ANYHTTP_TEST_ASIO_LOOP=1)
endif()
# not a test: lets TSAN see weak_ptr's synchronization, see there
target_sources(test_all PRIVATE tsan_libcxx.cpp)
# not a test either: what a test needs of <linux/tcp.h>, which clashes with Asio's includes
target_sources(test_all PRIVATE tcp_info.cpp)

#
# A test at compile time: on COROSIO, no public header brings Boost.Asio along, so that a program
# that names none of it compiles none of it either. Each header goes into a file of its own, as a
# program would include it. The public headers are what cmake/install.cmake installs, minus those of
# the runtimes, which come through anyhttp/runtime.hpp anyway.
#
if (ANYHTTP_COROSIO)
    file(GLOB_RECURSE public_headers CONFIGURE_DEPENDS RELATIVE ${PROJECT_SOURCE_DIR}/include
         ${PROJECT_SOURCE_DIR}/include/anyhttp/*.hpp)
    list(FILTER public_headers EXCLUDE
         REGEX "/(asio|corosio|detail|h1|h2|h2v2|h3|quic)/|_impl\\.hpp$|/net\\.hpp$")
    foreach (header IN LISTS public_headers)
        string(MAKE_C_IDENTIFIER ${header} name)
        file(CONFIGURE OUTPUT public_headers/${name}.cpp @ONLY CONTENT [[
#include <@header@>

#if defined(BOOST_ASIO_VERSION)
#error "<@header@> brings Boost.Asio along on COROSIO"
#endif
]])
        target_sources(test_all PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/public_headers/${name}.cpp)
    endforeach()
endif()
target_link_libraries(test_all PRIVATE GTest::gtest_main GTest::gmock)
target_link_libraries(test_all PRIVATE spdlog::spdlog_header_only)

target_link_libraries(test_all PRIVATE anyhttp)

# the h2c upgrade tests drive an HTTP/2 client session by hand
target_link_libraries(test_all PRIVATE PkgConfig::NGHTTP2)

# the tests connect over TLS and pass pki/out/root.pem to curl, so the PKI must exist first
add_dependencies(test_all pki)

# Register the tests with CTest
include(GoogleTest)
gtest_discover_tests(test_all
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
  DISCOVERY_MODE PRE_TEST 
)

# Add a custom target to run all tests
# add_custom_target(tests
#   COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
#   DEPENDS test_all
# )


# Register test_all with CTest, ensuring it runs from the project root (for External.* tests)
# add_test(NAME test_all COMMAND test_all)
# set_tests_properties(test_all PROPERTIES
#   WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
#   PASS_REGULAR_EXPRESSION "PASSED"
# )
