# Make an MPC plug-in from a user target (tiny_deps' ./setup.sh --include-mpc).
#   A native tree: <Base>_tool (its `mpc` command writes the folder's files) and, on macOS, <Base>_mpc, a .dylib for
#   inMusic's host simulator only, run as a CTest.
#   mpc-arm64 / mpc-arm32 trees: the .so, in the plug-in folder under TINY_MPC_OUTPUT_DIR, which both trees share, and
#   the folder's files from a native build of <Base>_tool (one sub-build per tree, `_tiny_mpc_native_tools`), and
#   <Base>_mpc_package (all of them: mpc_package), the zip a user downloads, into TINY_MPC_PACKAGE_DIR once both trees
#   have built. tools/mpc_package.cmake is the one command that does both.
#
#   make_mpc_plugin(<target> [SKINS <dir>] [UI <ui.json>] [NO_SKINS])
#   The screen (Plugin Skins/: TUI.json, Q-Links.json): SKINS copies an author's own folder as it is; UI lays out
#   inMusic's ui.json with their gen_ui.py; neither lays out the surface (models/surface.hpp, else the tree's groups)
#   the same way; NO_SKINS leaves the MPC's default screen. Relative paths are from the calling CMakeLists.
include(ExternalProject)

# The cross tree's tools, built for the build machine: the same project, configured natively and headless.
function(_tiny_mpc_native_tools OUT_DIR)
    set(NATIVE_DIR ${CMAKE_BINARY_DIR}/native-tools)
    set(${OUT_DIR} ${NATIVE_DIR}/tools PARENT_SCOPE)
    if(TARGET tiny_native_tools)
        return()
    endif()
    get_filename_component(DEPS ${TINY_DEPS_PATH} ABSOLUTE BASE_DIR ${CMAKE_SOURCE_DIR})
    set(COMPILERS)
    if(TINY_MPC_TOOLS_WITH_ZIG) # No compiler for the build machine: Zig, which --include-mpc fetched, targets it too.
        set(ZIG_DIR ${DEPS}/cmake/toolchains/zig)
        set(COMPILERS -DCMAKE_C_COMPILER=${ZIG_DIR}/zig-cc -DCMAKE_CXX_COMPILER=${ZIG_DIR}/zig-c++)
    endif()
    if(POLICY CMP0225)
        cmake_policy(SET CMP0225 NEW) # Nothing is installed from it.
    endif()
    ExternalProject_Add(tiny_native_tools
        SOURCE_DIR ${CMAKE_SOURCE_DIR}
        BINARY_DIR ${NATIVE_DIR}
        CMAKE_ARGS -DCMAKE_BUILD_TYPE=Release -DTINY_DEPS_PATH=${DEPS} -DTINY_HEADLESS=ON
            -DTINY_BUILD_PLUGINS=ON -DTINY_BUILD_TESTS=OFF -DTINY_INSTALL_PLUGINS=OFF ${COMPILERS}
        BUILD_COMMAND ${CMAKE_COMMAND} --build ${NATIVE_DIR} --target tiny_tools
        INSTALL_COMMAND ""
        BUILD_ALWAYS ON # Its own build decides what's stale.
        USES_TERMINAL_BUILD ON
    )
endfunction()

function(make_mpc_plugin USER_TARGET)
    cmake_parse_arguments(ARG "NO_SKINS" "SKINS;UI" "" ${ARGN})
    if(NOT TARGET tiny::mpc_abi OR EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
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

    if(NOT CMAKE_CROSSCOMPILING)
        make_plugin_tool(${USER_TARGET} TOOL)
        target_compile_definitions(${TOOL} PRIVATE TINY_MPC_UID_TEXT="${MPC_UID}" TINY_MPC_VERSION_TEXT="${V0}.${V1}.${V2}.${V3}")
        if(NOT APPLE) # The simulator's .dylib is macOS only.
            return()
        endif()
        add_library(${MPC_TARGET} MODULE ${MPC_SOURCES})
    else()
        add_library(${MPC_TARGET} SHARED ${MPC_SOURCES})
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
    set(TINY_MPC_PACKAGE_DIR "${CMAKE_SOURCE_DIR}/build-mpc-packages" CACHE PATH "Where mpc_package writes the zips.")
    set(MPC_FOLDER_NAME "${TINY_COMPANY_NAME} - VST - ${TINY_PLUGIN_NAME}")
    foreach(C "\"" "#" "@" "," ";" ":" "<" ">" "*" "^" "|" "?" "\\" "/") # What the MPC strips from the folder name.
        string(REPLACE "${C}" "" MPC_FOLDER_NAME "${MPC_FOLDER_NAME}")
    endforeach()
    set(MPC_FOLDER "${TINY_MPC_OUTPUT_DIR}/${MPC_FOLDER_NAME}")

    set_target_properties(${MPC_TARGET} PROPERTIES OUTPUT_NAME ${MPC_SLUG}-${MPC_ARCH} PREFIX "" SUFFIX ".so"
        LIBRARY_OUTPUT_DIRECTORY "${MPC_FOLDER}/VST")
    target_link_options(${MPC_TARGET} PRIVATE
        "-Wl,--version-script=${SOURCE_DIR}/cmake/exports.map" -Wl,--gc-sections -Wl,-s -Wl,--no-undefined)
    target_compile_options(${MPC_TARGET} PRIVATE -ffunction-sections -fdata-sections)

    # The folder's files, from the plug-in's models, by its tool built for this machine.
    _tiny_mpc_native_tools(TOOLS_DIR)
    add_dependencies(${MPC_TARGET} tiny_native_tools)
    set(TOOL ${TOOLS_DIR}/${TINY_BASE_FILENAME}_tool${CMAKE_HOST_EXECUTABLE_SUFFIX})
    set(SKINS_DIR "${MPC_FOLDER}/Plugin Skins")
    set(WORK ${CMAKE_CURRENT_BINARY_DIR}/mpc)

    # The screen: the author's skins, else gen_ui.py on their ui.json or on the surface's.
    set(SCREEN)
    if(ARG_SKINS)
        get_filename_component(SKINS_SRC ${ARG_SKINS} ABSOLUTE)
        file(GLOB_RECURSE SKIN_FILES CONFIGURE_DEPENDS ${SKINS_SRC}/*)
        set_property(TARGET ${MPC_TARGET} APPEND PROPERTY LINK_DEPENDS ${SKIN_FILES}) # An edit re-packages.
        set(SCREEN COMMAND ${CMAKE_COMMAND} -E copy_directory ${SKINS_SRC} ${SKINS_DIR})
    elseif(NOT ARG_NO_SKINS)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        get_filename_component(MPC_TOOLS_DIR "${TINY_MPC_VALIDATE}" DIRECTORY)
        if(NOT Python3_FOUND OR NOT EXISTS ${MPC_TOOLS_DIR}/gen_ui.py)
            message(WARNING "${TINY_BASE_FILENAME}: no Python 3 or gen_ui.py, so the MPC shows its default screen.")
        else()
            if(ARG_UI)
                get_filename_component(UI_FILE ${ARG_UI} ABSOLUTE)
                set_property(TARGET ${MPC_TARGET} APPEND PROPERTY LINK_DEPENDS ${UI_FILE})
                set(MAKE_UI)
            else()
                set(UI_FILE ${WORK}/ui.json)
                set(MAKE_UI COMMAND ${TOOL} mpc-ui ${UI_FILE})
            endif()
            set(SCREEN
                COMMAND ${TOOL} mpc-params ${WORK}/params.json
                ${MAKE_UI}
                COMMAND ${Python3_EXECUTABLE} ${MPC_TOOLS_DIR}/gen_ui.py --params ${WORK}/params.json --ui ${UI_FILE}
                    --out ${SKINS_DIR} --kit-cache ${CMAKE_BINARY_DIR}/mpc-kit --quiet
                COMMAND ${TOOL} mpc-program ${SKINS_DIR}/Q-Links.json) # Program Mode: the overview, not index order.
        endif()
    endif()
    set(SKINS_FLAG)
    if(SCREEN)
        set(SKINS_FLAG --skins)
    endif()
    add_custom_command(TARGET ${MPC_TARGET} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${SKINS_DIR}
        ${SCREEN}
        COMMAND ${TOOL} mpc ${MPC_FOLDER} ${SKINS_FLAG}
        COMMENT "MPC: the folder's files for ${TINY_PLUGIN_NAME}"
        VERBATIM)

    set(VALIDATE_ARGS)
    if(TINY_MPC_VALIDATE)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_FOUND)
            add_custom_target(${MPC_TARGET}_validate
                COMMAND ${Python3_EXECUTABLE} ${TINY_MPC_VALIDATE} "${MPC_FOLDER}"
                DEPENDS ${MPC_TARGET} VERBATIM)
            set(VALIDATE_ARGS -DPYTHON=${Python3_EXECUTABLE} -DVALIDATE=${TINY_MPC_VALIDATE})
        endif()
    endif()

    # The download: the folder, with the other tree's binary, and INSTALL.txt beside it.
    add_custom_target(${MPC_TARGET}_package
        COMMAND ${CMAKE_COMMAND} -DFOLDER=${MPC_FOLDER} -DSLUG=${MPC_SLUG} -DTOOL=${TOOL} -DSTAGE=${WORK}/package
            -DZIP=${TINY_MPC_PACKAGE_DIR}/${MPC_SLUG}-${TINY_VERSION_STRING}-mpc.zip ${VALIDATE_ARGS}
            -P ${SOURCE_DIR}/cmake/package.cmake
        DEPENDS ${MPC_TARGET} VERBATIM)
    if(NOT TARGET mpc_package)
        add_custom_target(mpc_package)
    endif()
    add_dependencies(mpc_package ${MPC_TARGET}_package)
endfunction()
