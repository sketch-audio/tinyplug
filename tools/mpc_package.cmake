# The MPC downloads in one command: both ARM trees, then a zip per plug-in (its folder and INSTALL.txt) into
# TINY_MPC_PACKAGE_DIR (default build-mpc-packages/). From the project's root, options before -P:
#   cmake [-DPLUGINS="GainDemo;SineSynth"] [-DPRESETS="mpc-arm64;mpc-arm32"] -P <tinyplug>/tools/mpc_package.cmake
if(NOT PRESETS)
    set(PRESETS mpc-arm64 mpc-arm32)
endif()

list(GET PRESETS -1 LAST)
foreach(PRESET IN LISTS PRESETS)
    execute_process(COMMAND ${CMAKE_COMMAND} --preset ${PRESET} COMMAND_ERROR_IS_FATAL ANY)
    set(TARGETS)
    foreach(PLUGIN IN LISTS PLUGINS) # Without PLUGINS, the whole tree, then every zip.
        list(APPEND TARGETS ${PLUGIN}_mpc)
        if(PRESET STREQUAL LAST)
            list(APPEND TARGETS ${PLUGIN}_mpc_package)
        endif()
    endforeach()
    if(NOT PLUGINS AND PRESET STREQUAL LAST)
        set(TARGETS all mpc_package)
    endif()
    if(TARGETS)
        execute_process(COMMAND ${CMAKE_COMMAND} --build --preset ${PRESET} --target ${TARGETS} COMMAND_ERROR_IS_FATAL ANY)
    else()
        execute_process(COMMAND ${CMAKE_COMMAND} --build --preset ${PRESET} COMMAND_ERROR_IS_FATAL ANY)
    endif()
endforeach()
