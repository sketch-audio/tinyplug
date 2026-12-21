# One plug-in's zip, run by <Base>_mpc_package: its folder (both binaries, validated) and INSTALL.txt beside it.
#   cmake -DFOLDER= -DSLUG= -DZIP= -DSTAGE= -DTOOL= [-DPYTHON= -DVALIDATE=] -P package.cmake
get_filename_component(NAME "${FOLDER}" NAME)
foreach(ARCH arm64 arm32)
    if(NOT EXISTS "${FOLDER}/VST/${SLUG}-${ARCH}.so")
        message(FATAL_ERROR "${NAME}: no ${ARCH} build. Build both MPC trees first (tools/mpc_package.cmake does).")
    endif()
endforeach()
if(PYTHON AND VALIDATE) # params.json lets it check the Knob FX indices.
    execute_process(COMMAND ${TOOL} mpc-params "${STAGE}.params.json" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND ${PYTHON} ${VALIDATE} "${FOLDER}" --params "${STAGE}.params.json"
        OUTPUT_VARIABLE LOG ERROR_VARIABLE LOG RESULT_VARIABLE FAILED)
    if(FAILED)
        message(FATAL_ERROR "${NAME}: validate.py refused it:\n${LOG}")
    endif()
endif()
file(REMOVE_RECURSE "${STAGE}")
file(COPY "${FOLDER}" DESTINATION "${STAGE}" PATTERN ".DS_Store" EXCLUDE)
execute_process(COMMAND ${TOOL} mpc-install "${STAGE}/INSTALL.txt" COMMAND_ERROR_IS_FATAL ANY)
get_filename_component(ZIP_DIR "${ZIP}" DIRECTORY)
file(MAKE_DIRECTORY "${ZIP_DIR}")
file(REMOVE "${ZIP}")
execute_process(COMMAND ${CMAKE_COMMAND} -E tar cf "${ZIP}" --format=zip -- "${NAME}" INSTALL.txt
    WORKING_DIRECTORY "${STAGE}" COMMAND_ERROR_IS_FATAL ANY)
message(STATUS "MPC: ${ZIP}")
