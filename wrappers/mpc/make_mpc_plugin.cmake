# Make an MPC plug-in from a user target (tiny_deps' ./setup.sh --include-mpc).
#   macOS (native): <Base>_mpc, a .dylib for inMusic's host simulator only, run as a CTest.
#   mpc-arm64 / mpc-arm32 trees: the .so, in the plug-in folder under TINY_MPC_OUTPUT_DIR, which both trees share.
function(make_mpc_plugin USER_TARGET)
    if(NOT TARGET tiny::mpc_abi OR EMSCRIPTEN OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
        return()
    endif()
    if(NOT CMAKE_CROSSCOMPILING AND NOT APPLE)
        return()
    endif()

    read_property(${USER_TARGET} TINY_BASE_FILENAME)
    read_property(${USER_TARGET} TINY_COMPANY_NAME)
    read_property(${USER_TARGET} TINY_PLUGIN_NAME)
    read_property(${USER_TARGET} TINY_PLUGIN_CODE)
    read_property(${USER_TARGET} TINY_VERSION_STRING)
    get_target_property(MPC_UID ${USER_TARGET} TINY_MPC_UID) # Optional: four characters, unique among every maker's MPC plug-ins.
    if(NOT MPC_UID)
        set(MPC_UID ${TINY_PLUGIN_CODE})
    endif()

    tiny_resolve_capabilities(${USER_TARGET})
    if(TINY_KIND_NOTE_EFFECT)
        message(STATUS "${TINY_BASE_FILENAME}: the MPC has no note effects; skipped.")
        return()
    endif()

    set(MPC_TARGET ${TINY_BASE_FILENAME}_mpc)
    set(SOURCE_DIR ${CMAKE_CURRENT_FUNCTION_LIST_DIR})
    set(MPC_SOURCES ${SOURCE_DIR}/source/effect.cpp ${SOURCE_DIR}/source/effect.hpp ${SOURCE_DIR}/source/entry.cpp)

    # The uid is a four-character code, first character most significant; the version is VST2's 1000 = 1.0.0.0.
    string(HEX "${MPC_UID}" MPC_UID_HEX)
    string(REPLACE "." ";" VERSION_PARTS "${TINY_VERSION_STRING}.0.0.0")
    list(GET VERSION_PARTS 0 V0)
    list(GET VERSION_PARTS 1 V1)
    list(GET VERSION_PARTS 2 V2)
    list(GET VERSION_PARTS 3 V3)
    math(EXPR MPC_VERSION "${V0} * 1000 + ${V1} * 100 + ${V2} * 10 + ${V3}")

    if(CMAKE_CROSSCOMPILING)
        add_library(${MPC_TARGET} SHARED ${MPC_SOURCES})
    else()
        add_library(${MPC_TARGET} MODULE ${MPC_SOURCES})
    endif()
    target_link_libraries(${MPC_TARGET} PRIVATE ${USER_TARGET} ${TINY_DSP_LIB} tiny::mpc_abi)
    target_compile_definitions(${MPC_TARGET} PRIVATE TINY_MPC_UID=0x${MPC_UID_HEX} TINY_MPC_VERSION=${MPC_VERSION})
    set_target_properties(${MPC_TARGET} PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

    if(NOT CMAKE_CROSSCOMPILING)
        target_compile_options(${MPC_TARGET} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wswitch-default -Wshadow)
        target_link_options(${MPC_TARGET} PRIVATE "-Wl,-exported_symbols_list,${SOURCE_DIR}/cmake/exports.txt")
        set_target_properties(${MPC_TARGET} PROPERTIES OUTPUT_NAME ${TINY_BASE_FILENAME} PREFIX "" SUFFIX ".dylib"
            LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/mpc)

        if(TARGET mpc_host_sim AND TINY_BUILD_TESTS)
            add_test(NAME ${MPC_TARGET}_host_sim COMMAND mpc_host_sim $<TARGET_FILE:${MPC_TARGET}> test)
            add_dependencies(${MPC_TARGET} mpc_host_sim) # The test's host, built with the plug-in.
        endif()
        return()
    endif()

    # The device build: one folder per plug-in, one binary per architecture.
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(MPC_ARCH arm64)
    else()
        set(MPC_ARCH arm32)
    endif()
    string(TOLOWER "${TINY_BASE_FILENAME}" MPC_SLUG)
    set(TINY_MPC_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/build-mpc" CACHE PATH "Where the MPC trees assemble plug-in folders.")
    set(MPC_FOLDER "${TINY_MPC_OUTPUT_DIR}/${TINY_COMPANY_NAME} - VST - ${TINY_PLUGIN_NAME}")

    set_target_properties(${MPC_TARGET} PROPERTIES OUTPUT_NAME ${MPC_SLUG}-${MPC_ARCH} PREFIX "" SUFFIX ".so"
        LIBRARY_OUTPUT_DIRECTORY "${MPC_FOLDER}/VST")
    target_link_options(${MPC_TARGET} PRIVATE
        "-Wl,--version-script=${SOURCE_DIR}/cmake/exports.map" -Wl,--gc-sections -Wl,-s -Wl,--no-undefined)
    target_compile_options(${MPC_TARGET} PRIVATE -ffunction-sections -fdata-sections)

    if(TINY_KIND_INSTRUMENT)
        set(MPC_KIND instrument)
        set(MPC_CATEGORY Synth)
        set(MPC_INPUTS 0)
    else()
        set(MPC_KIND effect)
        set(MPC_CATEGORY Effect)
        set(MPC_INPUTS 2)
    endif()
    configure_file(${SOURCE_DIR}/cmake/plugin.json.in "${MPC_FOLDER}/plugin.json" @ONLY)
    configure_file(${SOURCE_DIR}/cmake/version.xml.in "${MPC_FOLDER}/version.xml" @ONLY)

    if(TINY_MPC_VALIDATE)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_FOUND)
            add_custom_target(${MPC_TARGET}_validate
                COMMAND ${Python3_EXECUTABLE} ${TINY_MPC_VALIDATE} "${MPC_FOLDER}"
                DEPENDS ${MPC_TARGET} VERBATIM)
        endif()
    endif()
endfunction()
