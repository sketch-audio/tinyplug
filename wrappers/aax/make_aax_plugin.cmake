# Make an AAX plug-in from a user target.
function(make_aax_plugin USER_TARGET)
    # Requires AAX SDK path.
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR EMSCRIPTEN OR TINY_HEADLESS) # Headless: not in this format yet.
        return()
    endif()

    tiny_resolve_capabilities(${USER_TARGET})

    # The kind's category, unless the author named one: instruments are software generators, and
    # note effects the MIDI plug-ins Pro Tools chains on Instrument tracks.
    read_property(${USER_TARGET} TINY_AAX_CATEGORIES)
    if(NOT TINY_AAX_CATEGORIES OR TINY_AAX_CATEGORIES STREQUAL "AAX_ePlugInCategory_None")
        if(TINY_KIND STREQUAL "instrument")
            set(TINY_AAX_CATEGORIES "AAX_ePlugInCategory_SWGenerators")
        elseif(TINY_KIND STREQUAL "note_effect")
            set(TINY_AAX_CATEGORIES "AAX_ePlugInCategory_MIDIEffect")
        endif()
    endif()
    read_property(${USER_TARGET} TINY_AAX_PAGE_TABLE_PATH)

    # A page table binds to the effect by its Type ID, so it can never resolve against the
    # legacy 0. Shipping both silently yields a plug-in whose parameters are absent from
    # Pro Tools' automation menu -- fail the build instead of hiding it.
    read_property(${USER_TARGET} TINY_AAX_LEGACY_PLUGIN_ID)
    if(TINY_AAX_PAGE_TABLE_PATH AND TINY_AAX_LEGACY_PLUGIN_ID STREQUAL "true")
        message(FATAL_ERROR
            "${USER_TARGET}: TINY_AAX_PAGE_TABLE_PATH cannot be combined with "
            "TINY_AAX_LEGACY_PLUGIN_ID -- a page table cannot name the legacy 0 Type ID, "
            "so Pro Tools would show no automation parameters. Drop the page table, or "
            "drop the legacy flag and accept that saved sessions lose the plug-in.")
    endif()
    # Configure header categories.hpp.in
    configure_file(
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/cmake/categories.hpp.in
        ${CMAKE_CURRENT_BINARY_DIR}/categories.hpp
    )

    read_property(${USER_TARGET} TINY_BASE_FILENAME)
    read_property(${USER_TARGET} TINY_BASE_IDENTIFIER)
    read_property(${USER_TARGET} TINY_PRODUCT_NAME)
    read_property(${USER_TARGET} TINY_PLUGIN_SHORT_NAME)
    read_property(${USER_TARGET} TINY_VERSION_STRING)
    read_property(${USER_TARGET} TINY_BUILD_NUMBER)

    set(AAX_TARGET ${TINY_BASE_FILENAME}_aax)
    set(SOURCE_DIR ${CMAKE_CURRENT_FUNCTION_LIST_DIR})

    add_library(${AAX_TARGET} MODULE
        ${SOURCE_DIR}/source/adapters.hpp
        ${SOURCE_DIR}/source/alg_context.hpp
        ${SOURCE_DIR}/source/alg_proc.cpp
        ${SOURCE_DIR}/source/alg_proc.hpp
        ${SOURCE_DIR}/source/byte_ring.hpp
        ${SOURCE_DIR}/source/describe.cpp
        ${SOURCE_DIR}/source/display_delegate.hpp
        ${SOURCE_DIR}/source/direct_data.cpp
        ${SOURCE_DIR}/source/direct_data.hpp
        ${SOURCE_DIR}/source/gui.cpp
        ${SOURCE_DIR}/source/gui.hpp
        ${SOURCE_DIR}/source/parameters.cpp
        ${SOURCE_DIR}/source/parameters.hpp
        ${SOURCE_DIR}/source/taper_delegate.hpp
    )
    tiny_add_aax_main(${AAX_TARGET})

    target_link_libraries(${AAX_TARGET} PRIVATE tiny::aaxsdk)
    target_link_libraries(${AAX_TARGET} PRIVATE ${USER_TARGET})
    target_link_libraries(${AAX_TARGET} PRIVATE ${TINY_PLATFORM_LIB})
    target_link_libraries(${AAX_TARGET} PRIVATE ${TINY_DSP_LIB})

    if(TINY_AAX_PAGE_TABLE_PATH)
        target_compile_definitions(${AAX_TARGET} PRIVATE TINY_AAX_PAGE_TABLE=1) # Make sure to copy to bundle resources below.
    endif()

    if(APPLE)
        target_compile_options(${AAX_TARGET} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wswitch-enum -Wswitch-default -Wshadow)
        target_link_options(${AAX_TARGET} PRIVATE "-Wl,-exported_symbols_list,${SOURCE_DIR}/cmake/exports.txt")
        target_link_options(${AAX_TARGET} PRIVATE "-Wl,-headerpad,578")

        configure_mac_view(${AAX_TARGET} ${TINY_BASE_FILENAME} ${TINY_VERSION_STRING} ${TINY_BUILD_NUMBER} aax)
    elseif(WIN32)
        target_compile_options(${AAX_TARGET} PRIVATE /W4)
    endif()

    # Packaging.
    if(APPLE)
        # Set up the bundle.
        set(AAX_BUNDLE_OUTPUT_DIR $<TARGET_BUNDLE_DIR:${AAX_TARGET}>)
        set_target_properties(${AAX_TARGET} PROPERTIES
            BUNDLE True
            OUTPUT_NAME ${TINY_BASE_FILENAME}
            BUNDLE_EXTENSION aaxplugin 
            MACOSX_BUNDLE_GUI_IDENTIFIER ${TINY_BASE_IDENTIFIER}.aaxplugin
            MACOSX_BUNDLE_BUNDLE_NAME ${TINY_PRODUCT_NAME}
            MACOSX_BUNDLE_BUNDLE_VERSION ${TINY_BUILD_NUMBER}
            MACOSX_BUNDLE_SHORT_VERSION_STRING ${TINY_VERSION_STRING}
            MACOSX_BUNDLE_INFO_PLIST ${SOURCE_DIR}/cmake/Info.plist.in
            XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER ${TINY_BASE_IDENTIFIER}.aaxplugin
        )
        
        # Add the PkgInfo file. (Makes it so we appear as a bundle and not a folder in Finder.)
        add_custom_command(
            TARGET ${AAX_TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SOURCE_DIR}/cmake/PkgInfo ${AAX_BUNDLE_OUTPUT_DIR}/Contents
            VERBATIM
        )

        # Copy the native presets into the bundle resources folder.
        read_property(${USER_TARGET} TINY_PRESET_EXTENSION)
        read_property(${USER_TARGET} TINY_NATIVE_PRESETS_DIR)
        copy_presets(
            ${AAX_TARGET}
            ".${TINY_PRESET_EXTENSION}"
            ${TINY_NATIVE_PRESETS_DIR}
            "${AAX_BUNDLE_OUTPUT_DIR}/Contents/Resources"
        )
        
        # Copy the format presets to the bundle Factory Presets folder.
        read_property(${USER_TARGET} TINY_FORMAT_PRESETS_DIR)
        copy_presets(
            ${AAX_TARGET}
            ".tfx"
            ${TINY_FORMAT_PRESETS_DIR}
            "${AAX_BUNDLE_OUTPUT_DIR}/Contents/Factory Presets/${TINY_PLUGIN_SHORT_NAME}"
        )

        read_property(${USER_TARGET} TINY_RESOURCE_LIST)
        if (TINY_RESOURCE_LIST)
            copy_file_list(
                ${AAX_TARGET}
                "${TINY_RESOURCE_LIST}"
                "${AAX_BUNDLE_OUTPUT_DIR}/Contents/Resources"
            )
        endif()

        read_property(${USER_TARGET} TINY_AAX_PAGE_TABLE_PATH)
        if (TINY_AAX_PAGE_TABLE_PATH)
            # Copy page table to bundle resources folder.
            add_custom_command(
                TARGET ${AAX_TARGET} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${TINY_AAX_PAGE_TABLE_PATH} ${AAX_BUNDLE_OUTPUT_DIR}/Contents/Resources
                COMMENT "Copying AAX page table to bundle resources folder"
                VERBATIM
            )
        endif()

        if(TINY_INSTALL_PLUGINS)
            set(AAX_INSTALL_DIR "/Library/Application Support/Avid/Audio/Plug-Ins")
            add_custom_command(
                TARGET ${AAX_TARGET} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory "${AAX_BUNDLE_OUTPUT_DIR}" "${AAX_INSTALL_DIR}/${TINY_BASE_FILENAME}.aaxplugin"
                COMMENT "Copying AAX plugin ${TINY_BASE_FILENAME}.aaxplugin to ${AAX_INSTALL_DIR}"
                VERBATIM
            )
        endif()
    elseif(WIN32)
        # Set up the bundle.
        set(AAX_BUNDLE_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/${TINY_BASE_FILENAME}.aaxplugin)
        set_target_properties(${AAX_TARGET} PROPERTIES
            OUTPUT_NAME ${TINY_BASE_FILENAME}
            SUFFIX .aaxplugin
            LIBRARY_OUTPUT_DIRECTORY ${AAX_BUNDLE_OUTPUT_DIR}/Contents/x64
            LIBRARY_OUTPUT_DIRECTORY_DEBUG ${AAX_BUNDLE_OUTPUT_DIR}/Contents/x64
            LIBRARY_OUTPUT_DIRECTORY_RELEASE ${AAX_BUNDLE_OUTPUT_DIR}/Contents/x64
            ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/aax_implib # Formats share OUTPUT_NAME; keep their .lib/.exp apart.
        )

        # Get icon file from the SDK.
        get_target_property(SDK_ICON_PATH tiny::aaxsdk AAX_SDK_ICON_PATH)
        add_custom_command(
            TARGET ${AAX_TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SDK_ICON_PATH} ${AAX_BUNDLE_OUTPUT_DIR}
        )
        add_custom_command(
            TARGET ${AAX_TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SOURCE_DIR}/cmake/desktop.ini ${AAX_BUNDLE_OUTPUT_DIR}
        )

        # Add system attribute. (Causes File Explorer to use the custom icon.)
        add_custom_command(
            TARGET ${AAX_TARGET} POST_BUILD 
            COMMAND attrib +s ${AAX_BUNDLE_OUTPUT_DIR}
        )

        # Copy the native presets into the bundle resources folder.
        read_property(${USER_TARGET} TINY_PRESET_EXTENSION)
        read_property(${USER_TARGET} TINY_NATIVE_PRESETS_DIR)
        copy_presets(
            ${AAX_TARGET}
            ".${TINY_PRESET_EXTENSION}"
            ${TINY_NATIVE_PRESETS_DIR}
            "${AAX_BUNDLE_OUTPUT_DIR}/Contents/Resources"
        )
        
        # Copy the format presets to the bundle Factory Presets folder.
        read_property(${USER_TARGET} TINY_FORMAT_PRESETS_DIR)
        copy_presets(
            ${AAX_TARGET}
            ".tfx"
            ${TINY_FORMAT_PRESETS_DIR}
            "${AAX_BUNDLE_OUTPUT_DIR}/Contents/Factory Presets/${TINY_PLUGIN_SHORT_NAME}"
        )

        read_property(${USER_TARGET} TINY_RESOURCE_LIST)
        if (TINY_RESOURCE_LIST)
            copy_file_list(
                ${AAX_TARGET}
                "${TINY_RESOURCE_LIST}"
                "${AAX_BUNDLE_OUTPUT_DIR}/Contents/Resources"
            )
        endif()

        read_property(${USER_TARGET} TINY_AAX_PAGE_TABLE_PATH)
        if (TINY_AAX_PAGE_TABLE_PATH)
            # Copy page table to bundle resources folder.
            add_custom_command(
                TARGET ${AAX_TARGET} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${TINY_AAX_PAGE_TABLE_PATH} ${AAX_BUNDLE_OUTPUT_DIR}/Contents/Resources
                COMMENT "Copying AAX page table to bundle resources folder"
                VERBATIM
            )
        endif()

        if(TINY_INSTALL_PLUGINS)
            # Copy plugin to Avid's system folder (will ask for admin rights)
            add_custom_command(
                TARGET ${AAX_TARGET} POST_BUILD
                COMMAND "${SOURCE_DIR}/cmake/postbuild_copy.bat" "${AAX_BUNDLE_OUTPUT_DIR}"
                COMMENT "Copying AAX plugin to system folder (will prompt for administrator)"
                VERBATIM
            )
        endif()
    endif()
endfunction()

