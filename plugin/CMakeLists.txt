cmake_minimum_required(VERSION 3.12)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# QuickJS is optional: without it only the scripting plugin is skipped,
# the other plugins and the daemon itself build unchanged.
find_package(PkgConfig REQUIRED)
pkg_check_modules(QJS qjs)

# libcurl is optional too: without it only the telegram plugin is skipped
find_package(CURL)

# OpenSSL is optional as well: without it the web plugin serves plain
# HTTP only and refuses to start when a cert is configured
find_package(OpenSSL)

file(GLOB PLUGIN_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")

if(NOT CURL_FOUND)
    message(STATUS "libcurl not found, skipping the telegram and influx plugins")
    list(REMOVE_ITEM PLUGIN_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/telegram.cpp")
    list(REMOVE_ITEM PLUGIN_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/influx.cpp")
endif()

# the alexa plugin needs both: HTTPS calls and SHA-256 for its login
if(NOT CURL_FOUND OR NOT OPENSSL_FOUND)
    message(STATUS "libcurl or OpenSSL not found, skipping the alexa plugin")
    list(REMOVE_ITEM PLUGIN_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/alexa.cpp")
endif()

# faulty.cpp exists only to drive the loader's error handling from the
# tests; it must never end up on a target
if(NOT TESTING)
    list(REMOVE_ITEM PLUGIN_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/faulty.cpp")
endif()

if(QJS_FOUND)
    message(STATUS "Using quickjs: ${QJS_VERSION}")
else()
    message(STATUS "quickjs not found, skipping the jsengine plugin")
    list(REMOVE_ITEM PLUGIN_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/jsengine.cpp")
endif()

# Loop through each discovered source file
foreach(SOURCE_FILE ${PLUGIN_SOURCES})
    add_compile_options(
        -Wall
        -Wextra
        -Wpedantic
        -std=c++20
    )
    # Suppress the ABI change warnings globally
    add_compile_options(-Wno-psabi)

    # Extract the filename without directory path or extension (e.g., "basic")
    get_filename_component(PLUGIN_NAME ${SOURCE_FILE} NAME_WE)

    # Create a unique MODULE target for this file (handles -shared and -fPIC)
    add_library(${PLUGIN_NAME} MODULE ${SOURCE_FILE})

    # Apply include directories
    target_include_directories(${PLUGIN_NAME} PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        /usr/include
    )

    # the scripting plugin is the only one with an external dependency.
    # This links the shared libqjs on purpose: the libqjs.a that also
    # ships in libqjs-dev is built without -fPIC and cannot go into a
    # shared module, so the target needs libqjs0 installed at runtime.
    if(PLUGIN_NAME STREQUAL "jsengine")
        target_include_directories(${PLUGIN_NAME} PRIVATE ${QJS_INCLUDE_DIRS})
        target_link_directories(${PLUGIN_NAME} PRIVATE ${QJS_LIBRARY_DIRS})
        target_link_libraries(${PLUGIN_NAME} PRIVATE ${QJS_LIBRARIES})
        # ow.http_get()
        if(CURL_FOUND)
            target_compile_definitions(${PLUGIN_NAME} PRIVATE JS_HTTP=1)
            target_link_libraries(${PLUGIN_NAME} PRIVATE CURL::libcurl)
        endif()
    endif()

    if(PLUGIN_NAME STREQUAL "web" AND OPENSSL_FOUND)
        target_compile_definitions(${PLUGIN_NAME} PRIVATE WEB_TLS=1)
        target_link_libraries(${PLUGIN_NAME} PRIVATE OpenSSL::SSL)
    endif()

    if(PLUGIN_NAME STREQUAL "telegram" OR PLUGIN_NAME STREQUAL "influx")
        target_link_libraries(${PLUGIN_NAME} PRIVATE CURL::libcurl)
    endif()

    if(PLUGIN_NAME STREQUAL "alexa")
        target_link_libraries(${PLUGIN_NAME} PRIVATE CURL::libcurl OpenSSL::Crypto)
    endif()

    #  Direct the compilation output to build-native/bin/
    # This names the file "lib[filename].so" inside the binary directory
    set_target_properties(${PLUGIN_NAME} PROPERTIES
        PREFIX "lib"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    # the fault injection fixture stays in the build tree
    if(NOT PLUGIN_NAME STREQUAL "faulty")
        install(TARGETS ${PLUGIN_NAME}
            LIBRARY DESTINATION /opt/lib/in10dfs/
        )
    endif()

endforeach()
