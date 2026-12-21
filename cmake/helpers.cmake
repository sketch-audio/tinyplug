# Add a custom property to a target. Accepts one or more values.
macro(add_property target property value)
    set_property(TARGET ${target} PROPERTY ${property} ${value} ${ARGN})
endmacro()

# Read a custom property on a target into a variable of the same name.
macro(read_property target property)
    get_target_property(${property} ${target} ${property})
endmacro()

# Prepare a the feature list for a CLAP plug-in.
function(prepare_clap_feature_list list_var_name can_process_mono has_audio out_count_var out_array_var)
    if(has_audio)
        list(APPEND ${list_var_name} "stereo") # Always have stereo.

        # If can process mono, append "mono" to the list.
        if(can_process_mono STREQUAL "true")
            list(APPEND ${list_var_name} "mono")
        endif()
    endif()
     
    # Get the list content by indirect reference, replacing semicolons with spaces.
    string(REPLACE ";" " " input_list "${${list_var_name}}")
    
    # Get length of the list
    list(LENGTH "${list_var_name}" list_length)
    math(EXPR list_length_plus_one "${list_length} + 1")

    # Quote each item
    set(quoted_list "")
    foreach(item IN LISTS "${list_var_name}")
        list(APPEND quoted_list "\"${item}\"")
    endforeach()

    # Join with commas
    string(JOIN ", " joined_list ${quoted_list})

    # Return values
    set(${out_count_var} ${list_length_plus_one} PARENT_SCOPE)
    set(${out_array_var} "${joined_list}, nullptr" PARENT_SCOPE)
endfunction()

# Prepare UID array for a VST3 plug-in.
function(prepare_vst3_uid_array item1 item2 item3 item4 out_array_var)
    # Validate length for each item
    foreach(item IN ITEMS item1 item2 item3 item4)
        string(LENGTH "${${item}}" len)
        if(NOT len EQUAL 4)
            message(FATAL_ERROR "Item '${${item}}' must be exactly 4 characters long.")
        endif()
    endforeach()

    # Wrap in single quotes and join
    set(joined "'${item1}', '${item2}', '${item3}', '${item4}'")
    set(${out_array_var} "${joined}" PARENT_SCOPE)
endfunction()

# What the plug-in carries, and the format identity derived from it. Sets, in the caller's scope:
# TINY_AUDIO_IN / _OUT, TINY_SIDECHAIN, TINY_NOTES_IN / _OUT, TINY_NOTE_EXPRESSION (0/1), TINY_KIND and TINY_KIND_ENUM,
# and the derived TINY_AUV2_TYPE. Validates the combination, and an AUv2 type that contradicts it.
#
#   TINY_PLUGIN_WANTS_AUDIO   in, out, sidechain, or none   default "in;out"
#   TINY_PLUGIN_WANTS_NOTES   in, out, expression, or none  default none; expression (MPE) needs in
#   TINY_PLUGIN_WANTS_SIDECHAIN "true"             deprecated; same as adding `sidechain`
macro(tiny_resolve_capabilities target)
    get_target_property(_audio ${target} TINY_PLUGIN_WANTS_AUDIO)
    get_target_property(_notes ${target} TINY_PLUGIN_WANTS_NOTES)
    get_target_property(_legacy_sc ${target} TINY_PLUGIN_WANTS_SIDECHAIN)
    get_target_property(_auv2_type ${target} TINY_AUV2_TYPE)
    if(NOT _audio)
        set(_audio "in;out")
    elseif(_audio STREQUAL "none")
        set(_audio "")
    endif()
    if(NOT _notes OR _notes STREQUAL "none")
        set(_notes "")
    endif()
    if(_legacy_sc STREQUAL "true")
        list(APPEND _audio "sidechain")
    endif()

    foreach(_item IN LISTS _audio)
        if(NOT _item MATCHES "^(in|out|sidechain)$")
            message(FATAL_ERROR "[tiny] ${target}: TINY_PLUGIN_WANTS_AUDIO takes in, out and sidechain, not '${_item}'.")
        endif()
    endforeach()
    foreach(_item IN LISTS _notes)
        if(NOT _item MATCHES "^(in|out|expression)$")
            message(FATAL_ERROR "[tiny] ${target}: TINY_PLUGIN_WANTS_NOTES takes in, out and expression, not '${_item}'.")
        endif()
    endforeach()

    macro(_tiny_flag list item out)
        if("${item}" IN_LIST ${list})
            set(${out} 1)
        else()
            set(${out} 0)
        endif()
    endmacro()
    _tiny_flag(_audio in TINY_AUDIO_IN)
    _tiny_flag(_audio out TINY_AUDIO_OUT)
    _tiny_flag(_audio sidechain TINY_SIDECHAIN)
    _tiny_flag(_notes in TINY_NOTES_IN)
    _tiny_flag(_notes out TINY_NOTES_OUT)
    _tiny_flag(_notes expression TINY_NOTE_EXPRESSION)
    if(TINY_NOTE_EXPRESSION AND NOT TINY_NOTES_IN)
        message(FATAL_ERROR "[tiny] ${target}: TINY_PLUGIN_WANTS_NOTES `expression` describes notes coming in; add `in`.")
    endif()

    # The table in plans/midi-support.md, "Declaration" (git history).
    if(TINY_AUDIO_IN AND TINY_AUDIO_OUT)
        set(TINY_KIND effect)
        set(TINY_KIND_ENUM Effect)
        if(TINY_NOTES_IN)
            set(_derived_type aumf)
        else()
            set(_derived_type aufx)
        endif()
    elseif(TINY_AUDIO_OUT AND NOT TINY_AUDIO_IN AND TINY_NOTES_IN)
        set(TINY_KIND instrument)
        set(TINY_KIND_ENUM Instrument)
        set(_derived_type aumu)
    elseif(NOT TINY_AUDIO_IN AND NOT TINY_AUDIO_OUT AND NOT TINY_SIDECHAIN AND TINY_NOTES_IN AND TINY_NOTES_OUT)
        set(TINY_KIND note_effect)
        set(TINY_KIND_ENUM Note_effect)
        set(_derived_type aumi)
    else()
        message(FATAL_ERROR "[tiny] ${target}: audio '${_audio}' with notes '${_notes}' is not a plug-in any format has. "
            "Effect: audio in;out (notes optional). Instrument: audio out (sidechain optional), notes in. "
            "Note effect: no audio, notes in;out.")
    endif()

    if(_auv2_type AND NOT _auv2_type STREQUAL _derived_type)
        message(FATAL_ERROR "[tiny] ${target}: TINY_AUV2_TYPE '${_auv2_type}' contradicts what the plug-in carries, "
            "which makes it '${_derived_type}'. Remove TINY_AUV2_TYPE; it is derived.")
    endif()
    set(TINY_AUV2_TYPE ${_derived_type})
    set(TINY_KIND_INSTRUMENT 0)
    set(TINY_KIND_NOTE_EFFECT 0)
    if(TINY_KIND STREQUAL "instrument")
        set(TINY_KIND_INSTRUMENT 1)
    elseif(TINY_KIND STREQUAL "note_effect")
        set(TINY_KIND_NOTE_EFFECT 1)
    endif()
endmacro()

# Configure a plug-in's `plug_info.h` header.
function(configure_plug_info plugin_target output)
    # Extract target properties.
    read_property(${plugin_target} TINY_COMPANY_NAME)
    read_property(${plugin_target} TINY_COMPANY_WEBSITE)
    read_property(${plugin_target} TINY_COMPANY_EMAIL)

    read_property(${plugin_target} TINY_FRAMEWORK_CODE)
    read_property(${plugin_target} TINY_MANUFACTURER_CODE)
    read_property(${plugin_target} TINY_PLUGIN_CODE)

    read_property(${plugin_target} TINY_PRODUCT_NAME)
    read_property(${plugin_target} TINY_PLUGIN_NAME)
    read_property(${plugin_target} TINY_PLUGIN_SHORT_NAME)

    read_property(${plugin_target} TINY_BASE_FILENAME)
    read_property(${plugin_target} TINY_BASE_IDENTIFIER)
    read_property(${plugin_target} TINY_VERSION_STRING)
    read_property(${plugin_target} TINY_BUILD_NUMBER)

    read_property(${plugin_target} TINY_PLUGIN_WANTS_SIDECHAIN)
    read_property(${plugin_target} TINY_PLUGIN_CAN_PROCESS_MONO)

    read_property(${plugin_target} TINY_APP_GROUP_ID)
    if(NOT TINY_APP_GROUP_ID)
        set(TINY_APP_GROUP_ID "")
    endif()

    read_property(${plugin_target} TINY_CLAP_DESCRIPTION)
    read_property(${plugin_target} TINY_CLAP_FEATURES)

    read_property(${plugin_target} TINY_AUV2_VIEW_CLASS)
    read_property(${plugin_target} TINY_AUV2_TYPE)
    read_property(${plugin_target} TINY_AUV2_BUNDLE_VERSION)
    read_property(${plugin_target} TINY_AUV2_BUNDLE_TAG)

    read_property(${plugin_target} TINY_VST3_SUBCATEGORIES)

    # Preset stuff, set sensible defaults.
    read_property(${plugin_target} TINY_COMPANY_DIRECTORY_NAME)
    if (NOT TINY_COMPANY_DIRECTORY_NAME)
        set(TINY_COMPANY_DIRECTORY_NAME ${TINY_COMPANY_NAME})
    endif()
    read_property(${plugin_target} TINY_PRODUCT_DIRECTORY_NAME)
    if (NOT TINY_PRODUCT_DIRECTORY_NAME)
        set(TINY_PRODUCT_DIRECTORY_NAME ${TINY_PRODUCT_NAME})
    endif()

    read_property(${plugin_target} TINY_PRESET_VERSION)
    if (NOT TINY_PRESET_VERSION)
        set(TINY_PRESET_VERSION "0")
    endif()
    read_property(${plugin_target} TINY_PRESET_EXTENSION)
    if (NOT TINY_PRESET_EXTENSION)
        set(TINY_PRESET_EXTENSION "json")
        add_property(${plugin_target} TINY_PRESET_EXTENSION ${TINY_PRESET_EXTENSION}) # The wrappers read it to copy and list presets.
    endif()

    tiny_resolve_capabilities(${plugin_target})

    # So use a define for AUv3
    set(TINY_WANTS_SIDECHAIN ${TINY_SIDECHAIN})
    if(TINY_SIDECHAIN)
        set(TINY_PLUGIN_WANTS_SIDECHAIN true)
    else()
        set(TINY_PLUGIN_WANTS_SIDECHAIN false)
    endif()

    # Each format's main category comes from the kind; the author's own entries describe it.
    if(TINY_KIND STREQUAL "instrument")
        set(_clap_main "instrument")
        set(_vst3_main "Instrument")
    elseif(TINY_KIND STREQUAL "note_effect")
        set(_clap_main "note-effect")
        set(_vst3_main "Fx")
    else()
        set(_clap_main "audio-effect")
        set(_vst3_main "Fx")
    endif()
    list(REMOVE_ITEM TINY_CLAP_FEATURES "audio-effect" "instrument" "note-effect")
    list(PREPEND TINY_CLAP_FEATURES ${_clap_main})
    if(NOT TINY_VST3_SUBCATEGORIES MATCHES "^${_vst3_main}")
        string(REGEX REPLACE "^(Fx|Instrument)\\|?" "" _vst3_rest "${TINY_VST3_SUBCATEGORIES}")
        if(_vst3_rest)
            set(TINY_VST3_SUBCATEGORIES "${_vst3_main}|${_vst3_rest}")
        else()
            set(TINY_VST3_SUBCATEGORIES "${_vst3_main}")
        endif()
    endif()

    # Generate the CLAP feature list.
    prepare_clap_feature_list(
        TINY_CLAP_FEATURES ${TINY_PLUGIN_CAN_PROCESS_MONO} ${TINY_AUDIO_OUT}
        TINY_CLAP_FEATURE_COUNT TINY_CLAP_FEATURE_VALUES
    )

    # AAX plug-in Type ID: the four-character code a page table's `plugID` must match.
    # Defaults to the plug-in code so a new product gets a working page table for free.
    # A Type ID is frozen once a product ships -- changing it orphans the plug-in in saved
    # Pro Tools sessions -- so products that shipped with the old hardcoded 0 opt out via
    # TINY_AAX_LEGACY_PLUGIN_ID and keep it. Nothing else can name a 0 Type ID, which is
    # why legacy products cannot carry a page table (see make_aax_plugin.cmake).
    read_property(${plugin_target} TINY_AAX_LEGACY_PLUGIN_ID)
    if (TINY_AAX_LEGACY_PLUGIN_ID STREQUAL "true")
        set(TINY_AAX_PLUGIN_ID_EXPR "")
    else()
        set(TINY_AAX_PLUGIN_ID_EXPR "'${TINY_PLUGIN_CODE}'")
    endif()

    # Generate the VST3 UID arrays.
    prepare_vst3_uid_array(
        ${TINY_FRAMEWORK_CODE} ${TINY_MANUFACTURER_CODE} ${TINY_PLUGIN_CODE} "ctrl"
        TINY_VST3_CONTROLLER_UID_LITERALS
    )
    prepare_vst3_uid_array(
        ${TINY_FRAMEWORK_CODE} ${TINY_MANUFACTURER_CODE} ${TINY_PLUGIN_CODE} "proc"
        TINY_VST3_PROCESSOR_UID_LITERALS
    )

    # Configure the plug_info.hpp file.
    configure_file(
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/plug_info.hpp.in
        ${output}
    )
endfunction()

# MARK: - model discovery
#
# Presence of a file is the declaration: the functions below look for the plug-in's
# optional headers and generate the headers the framework includes, resolving each
# absent one to a zero-entry fallback. The globs are CONFIGURE_DEPENDS so adding or
# removing a model re-runs configure on the next build.

macro(_tiny_optional NAME REL FALLBACK TYPE)
    if(EXISTS ${_tiny_src}/${REL})
        set(TINY_${NAME}_INCLUDE "#include \"${REL}\"")
        set(TINY_${NAME}_TYPE "${TYPE}")
        set(TINY_HAS_${NAME} 1)
    else()
        set(TINY_${NAME}_INCLUDE "// #include \"${REL}\" (absent)")
        set(TINY_${NAME}_TYPE "${FALLBACK}")
        set(TINY_HAS_${NAME} 0)
    endif()
endmacro()

macro(_tiny_source_dir)
    cmake_parse_arguments(_tiny_arg "" "SOURCE_DIR" "" ${ARGN})
    if(_tiny_arg_SOURCE_DIR)
        set(_tiny_src ${_tiny_arg_SOURCE_DIR})
    else()
        set(_tiny_src ${CMAKE_CURRENT_SOURCE_DIR}/source)
    endif()
endmacro()

# Apple Release debug info per target, for dSYMs kept beside stripped products; pass any other static lib a plug-in links.
function(tiny_release_debug_info)
    if(NOT TINY_RELEASE_DEBUG_INFO OR NOT APPLE)
        return()
    endif()
    foreach(_t IN LISTS ARGN)
        if(CMAKE_GENERATOR STREQUAL "Xcode")
            set_property(TARGET ${_t} PROPERTY XCODE_ATTRIBUTE_GCC_GENERATE_DEBUGGING_SYMBOLS[variant=Release] "YES")
        else()
            target_compile_options(${_t} PRIVATE $<$<CONFIG:Release>:-g>)
        endif()
    endforeach()
endfunction()

# Generate <tiny_models.hpp> from `<source>/models/{params,meters,blocks,state,work,view}.hpp`.
# `SOURCE_DIR` defaults to `${CMAKE_CURRENT_SOURCE_DIR}/source`.
function(configure_models target)
    _tiny_source_dir(${ARGN})
    file(GLOB _tiny_models CONFIGURE_DEPENDS ${_tiny_src}/models/*.hpp)

    _tiny_optional(PARAMS models/params.hpp params::None models::Params)
    _tiny_optional(METERS models/meters.hpp meters::None models::Meters)
    _tiny_optional(BLOCKS models/blocks.hpp blocks::None models::Blocks)
    _tiny_optional(STATE  models/state.hpp  state::None  models::State)
    _tiny_optional(WORK   models/work.hpp   work::None   models::Work)
    _tiny_optional(VIEW   models/view.hpp   view::None   models::View)
    _tiny_optional(SURFACE models/surface.hpp surface::None models::Surface)
    tiny_resolve_capabilities(${target})
    set(TINY_HAS_NOTES_IN ${TINY_NOTES_IN})
    set(TINY_HAS_NOTES_OUT ${TINY_NOTES_OUT})
    set(TINY_HAS_NOTE_EXPRESSION ${TINY_NOTE_EXPRESSION})

    if(NOT TINY_HAS_PARAMS)
        message(FATAL_ERROR "[tiny] ${target}: models/params.hpp is required (zero-parameter plug-ins are not supported yet).")
    endif()

    set(TINY_MODELS_DIR ${_tiny_src}/models)
    set(dest ${CMAKE_CURRENT_BINARY_DIR}/generated)
    configure_file(${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tiny_models.hpp.in ${dest}/tiny_models.hpp @ONLY)
    target_include_directories(${target} PUBLIC ${dest})
endfunction()

# Generate <tiny_plugin.hpp> from `<source>/{processor,editor,worker}.hpp`.
# `SOURCE_DIR` defaults to `${CMAKE_CURRENT_SOURCE_DIR}/source`.
function(configure_plugin target)
    _tiny_source_dir(${ARGN})
    file(GLOB _tiny_headers CONFIGURE_DEPENDS ${_tiny_src}/*.hpp)

    _tiny_optional(EDITOR editor.hpp edit::None edit::Editor)
    _tiny_optional(WORKER worker.hpp work::None work::Worker)
    if(TINY_HEADLESS) # The tree builds no editor, whatever the plug-in has.
        set(TINY_EDITOR_INCLUDE "// #include \"editor.hpp\" (headless build)")
        set(TINY_EDITOR_TYPE edit::None)
        set(TINY_HAS_EDITOR 0)
    endif()

    if(NOT EXISTS ${_tiny_src}/processor.hpp)
        message(FATAL_ERROR "[tiny] ${target}: processor.hpp is required.")
    endif()
    if(NOT TINY_HAS_EDITOR AND NOT TINY_HEADLESS)
        message(FATAL_ERROR "[tiny] ${target}: editor.hpp is required (headless plug-ins build only in a headless tree, TINY_HEADLESS, yet).")
    endif()
    if(TINY_HAS_WORKER AND NOT EXISTS ${_tiny_src}/models/work.hpp)
        message(FATAL_ERROR "[tiny] ${target}: worker.hpp needs models/work.hpp to declare its channels.")
    endif()
    if(NOT TINY_HAS_WORKER AND EXISTS ${_tiny_src}/models/work.hpp)
        message(FATAL_ERROR "[tiny] ${target}: models/work.hpp needs a worker.hpp to handle its channels.")
    endif()

    set_property(TARGET ${target} PROPERTY TINY_HAS_WORKER ${TINY_HAS_WORKER}) # For make_web_plugin's variant check.
    tiny_release_debug_info(${target})

    set(TINY_PLUGIN_DIR ${_tiny_src})
    set(dest ${CMAKE_CURRENT_BINARY_DIR}/generated)
    configure_file(${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tiny_plugin.hpp.in ${dest}/tiny_plugin.hpp @ONLY)
    target_include_directories(${target} PUBLIC ${dest})
endfunction()

# The editor's sources and what only the editor links: tiny_platform and Skia always, plus LINK (tiny_ui,
# tiny_text, ...). A headless tree (TINY_HEADLESS) skips all of it, so a plug-in's CMakeLists builds both ways.
#   tiny_add_editor(<target> SOURCES source/editor.cpp source/editor.hpp LINK ${TINY_UI_LIB})
function(tiny_add_editor target)
    cmake_parse_arguments(_arg "" "" "SOURCES;LINK" ${ARGN})
    if(TINY_HEADLESS)
        return()
    endif()
    target_sources(${target} PRIVATE ${_arg_SOURCES})
    target_link_libraries(${target} PRIVATE ${TINY_PLATFORM_LIB} tiny::skia)
    target_link_libraries(${target} PUBLIC ${_arg_LINK}) # PUBLIC: editor.hpp includes them, and the wrappers include it.
endfunction()

# Generate build number for AUv2 and AUv3 target plists.
function(derive_build_number version_string out_var)
    # Split version string into major, minor, patch
    string(REPLACE "." ";" _version_list "${version_string}")
    list(GET _version_list 0 _major)
    list(GET _version_list 1 _minor)
    list(GET _version_list 2 _patch)

    # Calculate integer value
    math(EXPR _int "(${_major} << 16) | (${_minor} << 8) | ${_patch}")

    # Set output variable
    set(${out_var} "${_int}" PARENT_SCOPE)
endfunction()

# A plug-in's factory presets, once: the JSON files in DIR, in FILES order (stems; default: every *.<extension>
# there, sorted). FORMAT_DIR holds the exporters' .tfx / .vstpreset. Bundles get the files as before
# (TINY_NATIVE_PRESETS_DIR, TINY_FORMAT_PRESETS_DIR), and the target gets them compiled in: <tiny_presets.hpp>,
# `tiny::presets::factory`, a name and the JSON per preset, for a format without files (the MPC) or an editor.
#   tiny_add_presets(<target> DIR presets [FILES Pulse Offbeat] [FORMAT_DIR presets/out])
function(tiny_add_presets target)
    cmake_parse_arguments(_arg "" "DIR;FORMAT_DIR" "FILES" ${ARGN})
    get_filename_component(_dir ${_arg_DIR} ABSOLUTE)
    read_property(${target} TINY_PRESET_EXTENSION)
    if(NOT TINY_PRESET_EXTENSION)
        set(TINY_PRESET_EXTENSION json)
    endif()

    set(_files "")
    if(_arg_FILES)
        foreach(_stem IN LISTS _arg_FILES)
            set(_file ${_dir}/${_stem}.${TINY_PRESET_EXTENSION})
            if(NOT EXISTS ${_file})
                message(FATAL_ERROR "[tiny] ${target}: preset ${_file} not found.")
            endif()
            list(APPEND _files ${_file})
        endforeach()
    else()
        file(GLOB _files CONFIGURE_DEPENDS ${_dir}/*.${TINY_PRESET_EXTENSION})
        list(SORT _files)
    endif()

    add_property(${target} TINY_NATIVE_PRESETS_DIR ${_dir})
    add_property(${target} TINY_PRESET_FILES "${_files}")
    if(_arg_FORMAT_DIR)
        get_filename_component(_format_dir ${_arg_FORMAT_DIR} ABSOLUTE)
        add_property(${target} TINY_FORMAT_PRESETS_DIR ${_format_dir})
    endif()

    set(_decls "")
    set(_entries "")
    if(_files)
        tiny_embed(${target} NAME tiny_presets FILES ${_files})
        foreach(_file IN LISTS _files)
            get_filename_component(_stem ${_file} NAME_WE)
            get_filename_component(_base ${_file} NAME)
            string(TOLOWER ${_base} _symbol)
            string(MAKE_C_IDENTIFIER ${_symbol} _symbol)
            string(APPEND _decls "auto ${_symbol}() -> std::span<const std::byte>;\n")
            string(APPEND _entries "    Factory{\"${_stem}\", &embedded::tiny_presets::${_symbol}},\n")
        endforeach()
    endif()
    list(LENGTH _files _count)

    set(_include ${CMAKE_CURRENT_BINARY_DIR}/tiny_presets)
    file(CONFIGURE OUTPUT ${_include}/tiny_presets.hpp @ONLY CONTENT [=[
#pragma once

// Generated by tiny_add_presets.

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

namespace embedded::tiny_presets {
@_decls@
} // namespace embedded::tiny_presets

namespace tiny::presets {

struct Factory {
    std::string_view name{};
    auto (*bytes)() -> std::span<const std::byte>{};

    auto json() const -> std::string_view
    {
        const auto b = bytes();
        return {reinterpret_cast<const char*>(b.data()), b.size()};
    }
};

inline constexpr auto factory = std::array<Factory, @_count@>{
@_entries@};

} // namespace tiny::presets
]=])
    target_include_directories(${target} PUBLIC ${_include})
endfunction()

function(configure_preset_list AU_TARGET OUTPUT_FILE)
    read_property(${AU_TARGET} TINY_PRESET_EXTENSION)
    read_property(${AU_TARGET} TINY_NATIVE_PRESETS_DIR)
    read_property(${AU_TARGET} TINY_FIRST_PRESET_NAME)
    read_property(${AU_TARGET} TINY_PRESET_FILES)

    set(PRESET_COUNT 0)
    set(PRESET_NAMES "")

    if(TINY_PRESET_FILES) # tiny_add_presets: its order.
        list(LENGTH TINY_PRESET_FILES PRESET_COUNT)
        set(_names "")
        foreach(FILE_NAME ${TINY_PRESET_FILES})
            get_filename_component(BASE_NAME "${FILE_NAME}" NAME_WE)
            list(APPEND _names "\"${BASE_NAME}\"")
        endforeach()
        list(JOIN _names ", " PRESET_NAMES)
    elseif (TINY_NATIVE_PRESETS_DIR AND EXISTS ${TINY_NATIVE_PRESETS_DIR})
        file(GLOB PRESET_FILES "${TINY_NATIVE_PRESETS_DIR}/*.${TINY_PRESET_EXTENSION}")
        list(SORT PRESET_FILES)

        # If a first preset name is specified, move it to the front of the list.
        if (TINY_FIRST_PRESET_NAME)
            set(FIRST_PRESET_PATH "${TINY_NATIVE_PRESETS_DIR}/${TINY_FIRST_PRESET_NAME}.${TINY_PRESET_EXTENSION}")
            if (EXISTS "${FIRST_PRESET_PATH}")
                list(REMOVE_ITEM PRESET_FILES "${FIRST_PRESET_PATH}")
                list(INSERT PRESET_FILES 0 "${FIRST_PRESET_PATH}")
            endif()
        endif()

        list(LENGTH PRESET_FILES PRESET_COUNT)

        if (PRESET_COUNT GREATER 0)
            foreach(FILE_NAME ${PRESET_FILES})
                get_filename_component(BASE_NAME "${FILE_NAME}" NAME_WE)
                string(APPEND PRESET_NAMES "\"${BASE_NAME}\"")
                list(GET PRESET_FILES -1 LAST_FILE)
                if(NOT FILE_NAME STREQUAL LAST_FILE)
                    string(APPEND PRESET_NAMES ", ")
                endif()
            endforeach()
        endif()
    endif()

    configure_file(
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/preset_list.hpp.in
        ${OUTPUT_FILE}
        @ONLY
    )
endfunction()

function(copy_presets TARGET EXTENSION SOURCE_DIR DEST_DIR)
    if(EXISTS "${SOURCE_DIR}")
        file(GLOB PRESET_FILES CONFIGURE_DEPENDS "${SOURCE_DIR}/*${EXTENSION}")
        copy_after_build(${TARGET} "${PRESET_FILES}" "${DEST_DIR}")
    else()
        message(STATUS "Note: Preset source directory not found: ${SOURCE_DIR}")
    endif()
endfunction()

# Copies FILES into DEST_DIR after TARGET links; editing one touches a generated source, which relinks TARGET.
function(copy_after_build TARGET FILES DEST_DIR)
    if(NOT FILES)
        return()
    endif()
    string(MD5 _key "${DEST_DIR};${FILES}")
    string(SUBSTRING "${_key}" 0 12 _key)
    set(_trigger ${CMAKE_CURRENT_BINARY_DIR}/copied_files/${TARGET}_${_key}.cpp)
    file(CONFIGURE OUTPUT ${_trigger} CONTENT "// Touched when a file ${TARGET} copies changes, so it relinks and copies.\n")
    add_custom_command(
        OUTPUT ${_trigger}
        COMMAND ${CMAKE_COMMAND} -E touch ${_trigger}
        DEPENDS ${FILES}
        VERBATIM
    )
    target_sources(${TARGET} PRIVATE ${_trigger})
    foreach(FILE_PATH IN LISTS FILES)
        get_filename_component(FILE_NAME "${FILE_PATH}" NAME)
        add_custom_command(
            TARGET ${TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${DEST_DIR}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FILE_PATH}" "${DEST_DIR}/${FILE_NAME}"
            COMMENT "Copying ${FILE_NAME} to ${DEST_DIR}"
            VERBATIM
        )
    endforeach()
endfunction()

# Compile mac_view.mm into a format plugin target with a unique ObjC class name,
# preventing collisions when multiple plugins are loaded in the same process.
#
# The name must include the FORMAT, not just the plug-in. Objective-C has one flat,
# process-wide class namespace, so when a host loads two bundles that both define
# `MacView_DoctorVibe_1_0_0_438` — say the VST3 and the AU of the same product, which
# any user may have installed and any host may load together — the runtime keeps one
# and silently discards the other. Every view created from the losing bundle then runs
# the winner's implementation over the wrong ivar layout, which the runtime itself
# warns "may cause spurious casting failures and mysterious crashes". It does: they
# land during NSWindow teardown, far from the cause, with no plug-in frames on the stack.
function(configure_mac_view FORMAT_TARGET BASE_FILENAME VERSION_STRING BUILD_NUMBER FORMAT)
    string(REPLACE "." "_" _version_safe "${VERSION_STRING}")
    set(TINY_MAC_VIEW "MacView_${BASE_FILENAME}_${FORMAT}_${_version_safe}_${BUILD_NUMBER}")
    set(TINY_MAC_METAL_VIEW "MacMetalView_${BASE_FILENAME}_${FORMAT}_${_version_safe}_${BUILD_NUMBER}")
    set(TINY_MAC_TEXT_FIELD "MacTextField_${BASE_FILENAME}_${FORMAT}_${_version_safe}_${BUILD_NUMBER}")
    set(TINY_MAC_TEXT_CELL "MacTextCell_${BASE_FILENAME}_${FORMAT}_${_version_safe}_${BUILD_NUMBER}")
    # Generate into a per-FORMAT directory. `CMAKE_CURRENT_BINARY_DIR` is per *plug-in*,
    # so every format target was writing the same mac_config.hpp and the last one to
    # configure won — which is why all five bundles ended up carrying whichever format's
    # class name happened to be generated last, regardless of the name computed above.
    set(_mac_view_dir ${CMAKE_CURRENT_BINARY_DIR}/mac_view_${FORMAT})
    configure_file(
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../libs/tiny_platform/cmake/mac_config.hpp.in
        ${_mac_view_dir}/mac_config.hpp
    )
    target_sources(${FORMAT_TARGET} PRIVATE
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../libs/tiny_platform/source/mac_view.mm
    )
    # ensure no ARC for this file
    set_source_files_properties(
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../libs/tiny_platform/source/mac_view.mm
        PROPERTIES
        COMPILE_FLAGS "-fno-objc-arc"
    )
    # Ahead of ${CMAKE_CURRENT_BINARY_DIR}, so this format's header wins over any stale
    # one left in the plug-in's binary dir by an earlier build.
    target_include_directories(${FORMAT_TARGET} BEFORE PRIVATE ${_mac_view_dir})
endfunction()

function(copy_file_list TARGET FILE_LIST DEST_DIR)
    copy_after_build(${TARGET} "${FILE_LIST}" "${DEST_DIR}")
endfunction()