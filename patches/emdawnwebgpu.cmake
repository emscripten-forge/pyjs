# Link a Dawn port using the em_host_* suspension hooks. A prebuilt port
# bypasses the SDK patch step. Install the port for downstream main modules.
function(target_emdawnwebgpu target port destination)
    if(NOT port)
        find_program(EMBUILDER embuilder REQUIRED)
        find_program(EM_CONFIG em-config REQUIRED)
        find_program(PATCH_EXECUTABLE patch REQUIRED)
        execute_process(COMMAND ${EMBUILDER} build emdawnwebgpu COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND ${EM_CONFIG} CACHE
                        OUTPUT_VARIABLE cache OUTPUT_STRIP_TRAILING_WHITESPACE
                        COMMAND_ERROR_IS_FATAL ANY)
        set(sdk "${cache}/ports/emdawnwebgpu/emdawnwebgpu_pkg")
        set(dir "${CMAKE_CURRENT_BINARY_DIR}/emdawnwebgpu")
        set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/emdawnwebgpu-jspi.patch")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
        set_property(TARGET ${target} APPEND PROPERTY INTERFACE_LINK_DEPENDS
                     "$<BUILD_INTERFACE:${patch}>")
        file(COPY "${sdk}/" DESTINATION "${dir}")
        # Always patch clean originals, including on reconfigure.
        foreach(file webgpu/src/webgpu.cpp webgpu/src/library_webgpu.js)
            file(COPY_FILE "${sdk}/${file}" "${dir}/${file}")
        endforeach()
        execute_process(COMMAND ${PATCH_EXECUTABLE} -p1 -i "${patch}"
                        WORKING_DIRECTORY "${dir}" COMMAND_ERROR_IS_FATAL ANY)
        set(port "${dir}/emdawnwebgpu.port.py")
    else()
        get_filename_component(dir "${port}" DIRECTORY)
    endif()
    set_property(TARGET ${target} PROPERTY EMDAWN_INCLUDE_DIR "${dir}/webgpu/include")
    target_link_options(${target} INTERFACE
        "$<BUILD_INTERFACE:--use-port=${port}>"
        "$<INSTALL_INTERFACE:--use-port=\${_IMPORT_PREFIX}/${destination}/emdawnwebgpu.port.py>")
    install(FILES "${port}" DESTINATION "${destination}" RENAME emdawnwebgpu.port.py)
    install(DIRECTORY "${dir}/webgpu" "${dir}/webgpu_cpp" DESTINATION "${destination}")
endfunction()
