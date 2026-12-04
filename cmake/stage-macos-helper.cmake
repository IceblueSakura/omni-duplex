# cmake -DHELPER=build/native/omni-duplex-helper -DSTAGE=build/helper-stage \
#       -P cmake/stage-macos-helper.cmake
# Optional -DAPP_HELPER_IDENTIFIER=<app bundle ID>.omni-duplex-helper applies
# the ad-hoc App Sandbox signature template for Xcode Code Sign On Copy.
cmake_minimum_required(VERSION 3.21)
if(NOT CMAKE_HOST_APPLE OR NOT DEFINED HELPER OR NOT DEFINED STAGE OR STAGE STREQUAL "")
    message(FATAL_ERROR "macOS only: pass -DHELPER=<built executable> and -DSTAGE=<new directory>")
endif()
if(DEFINED APP_HELPER_IDENTIFIER AND NOT APP_HELPER_IDENTIFIER MATCHES "^[A-Za-z0-9.-]+$")
    message(FATAL_ERROR "APP_HELPER_IDENTIFIER must be a code signing identifier")
endif()
file(REAL_PATH "${HELPER}" executable)
if(NOT EXISTS "${executable}" OR IS_DIRECTORY "${executable}")
    message(FATAL_ERROR "Build omni-duplex-helper first: ${executable}")
endif()
get_filename_component(stage "${STAGE}" ABSOLUTE)
get_filename_component(build_root "${executable}" DIRECTORY)

file(GET_RUNTIME_DEPENDENCIES
    EXECUTABLES "${executable}"
    RESOLVED_DEPENDENCIES_VAR dependencies
    UNRESOLVED_DEPENDENCIES_VAR missing
    CONFLICTING_DEPENDENCIES_PREFIX duplicate
    PRE_EXCLUDE_REGEXES "^/System/Library/" "^/usr/lib/")
if(missing OR duplicate_FILENAMES)
    message(FATAL_ERROR "Unresolved dependencies: ${missing}; conflicting names: ${duplicate_FILENAMES}")
endif()
foreach(dependency IN LISTS dependencies)
    file(REAL_PATH "${dependency}" resolved)
    cmake_path(IS_PREFIX build_root "${resolved}" NORMALIZE in_build)
    if(NOT in_build)
        message(FATAL_ERROR "Cannot stage dependency outside the Helper build tree: ${resolved}")
    endif()
endforeach()

# Reserve a new directory atomically; CMake's exclusive file rename does not
# support directories on macOS. On failure leave this output for diagnosis.
execute_process(COMMAND /bin/mkdir "${stage}" COMMAND_ERROR_IS_FATAL ANY)
file(MAKE_DIRECTORY "${stage}/Helpers" "${stage}/Frameworks")
set(worker "${stage}/Helpers/omni-duplex-helper")
file(COPY_FILE "${executable}" "${worker}")
foreach(dependency IN LISTS dependencies)
    file(COPY "${dependency}" DESTINATION "${stage}/Frameworks" FOLLOW_SYMLINK_CHAIN)
endforeach()

function(fix_and_sign file)
    execute_process(COMMAND otool -L "${file}" COMMAND_ERROR_IS_FATAL ANY OUTPUT_VARIABLE imports)
    string(REGEX MATCHALL "\n\t[^\n]+ \\(compatibility version [^\n]+\\)" entries "${imports}")
    foreach(entry IN LISTS entries)
        string(REGEX REPLACE "^\n\t(.+) \\(compatibility version .+\\)$" "\\1" name "${entry}")
        if(name MATCHES "^@rpath/([^/]+)$")
            if(NOT EXISTS "${stage}/Frameworks/${CMAKE_MATCH_1}")
                message(FATAL_ERROR "Missing staged install name ${name} for ${file}")
            endif()
        elseif(NOT name MATCHES "^(/System/Library/|/usr/lib/)")
            message(FATAL_ERROR "Non-relocatable install name ${name} in ${file}")
        endif()
    endforeach()

    execute_process(COMMAND otool -l "${file}" COMMAND_ERROR_IS_FATAL ANY OUTPUT_VARIABLE load_commands)
    string(REGEX MATCHALL "path [^\n]+ \\(offset [0-9]+\\)" paths "${load_commands}")
    foreach(entry IN LISTS paths)
        string(REGEX REPLACE "^path (.+) \\(offset [0-9]+\\)$" "\\1" old_rpath "${entry}")
        execute_process(COMMAND install_name_tool -delete_rpath "${old_rpath}" "${file}" COMMAND_ERROR_IS_FATAL ANY)
    endforeach()
    if(file STREQUAL worker)
        execute_process(COMMAND install_name_tool -add_rpath "@executable_path/../Frameworks" "${file}" COMMAND_ERROR_IS_FATAL ANY)
    endif()
    set(signing_flags)
    if(file STREQUAL worker AND DEFINED APP_HELPER_IDENTIFIER)
        set(signing_flags --options runtime --identifier "${APP_HELPER_IDENTIFIER}" --entitlements
            "${CMAKE_CURRENT_LIST_DIR}/../macos/Helper/Helper.entitlements")
    endif()
    execute_process(COMMAND codesign --force --sign - --timestamp=none ${signing_flags} "${file}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND codesign --verify --strict "${file}" COMMAND_ERROR_IS_FATAL ANY)
endfunction()

file(GLOB dylibs "${stage}/Frameworks/*.dylib")
foreach(file IN LISTS dylibs)
    if(NOT IS_SYMLINK "${file}")
        fix_and_sign("${file}")
    endif()
endforeach()
fix_and_sign("${worker}")
message(STATUS "Staged and verified ad-hoc signatures: ${stage}/Helpers and ${stage}/Frameworks")
