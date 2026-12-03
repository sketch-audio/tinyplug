# A plug-in's build-time tool, `<Base>_tool`, for the build machine (see plugin_tool.cpp). Built on demand, and by
# `tiny_tools`, which a cross-compiled tree's native sub-build asks for. Returns the target name in OUT_VAR.
function(make_plugin_tool USER_TARGET OUT_VAR)
    read_property(${USER_TARGET} TINY_BASE_FILENAME)
    set(TOOL ${TINY_BASE_FILENAME}_tool)
    if(NOT TARGET ${TOOL})
        add_executable(${TOOL} EXCLUDE_FROM_ALL ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/plugin_tool.cpp)
        target_link_libraries(${TOOL} PRIVATE ${USER_TARGET})
        set_target_properties(${TOOL} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tools) # Where a cross tree finds it.
        if(NOT TARGET tiny_tools)
            add_custom_target(tiny_tools)
        endif()
        add_dependencies(tiny_tools ${TOOL})
    endif()
    set(${OUT_VAR} ${TOOL} PARENT_SCOPE)
endfunction()
