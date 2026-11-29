if(NOT DEFINED SOURCE_DIR OR NOT DEFINED BINARY_DIR)
    message(FATAL_ERROR "SOURCE_DIR and BINARY_DIR are required")
endif()

foreach(_var IN ITEMS ABI_VERSION BUILD_CONFIG COMPILER_ID COMPILER_VERSION TARGET_ARCH BUILD_NONCE
        BUILD_FLAGS)
    if(NOT DEFINED ${_var} OR "${${_var}}" STREQUAL "")
        set(${_var} "unknown")
    endif()
    # Every token of the build identity is restricted to [A-Za-z0-9._-], which keeps the value
    # free of host paths, separators and control characters by construction.
    string(REGEX REPLACE "[^A-Za-z0-9._-]" "_" ${_var} "${${_var}}")
endforeach()

set(_gen_dir "${BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${_gen_dir}")

if(DEFINED OVERRIDE_COMMIT AND NOT OVERRIDE_COMMIT STREQUAL "")
    set(IR_SDK_SOURCE_COMMIT "${OVERRIDE_COMMIT}")
else()
    find_package(Git QUIET)
    set(IR_SDK_SOURCE_COMMIT "unknown")
    if(Git_FOUND)
        # Only this checkout is marked trusted for the invocation: the build must not lift Git's
        # ownership check for every repository on the machine. The path is deduplicated so one
        # canonical value is used for all calls.
        get_filename_component(_safe_source_dir "${SOURCE_DIR}" ABSOLUTE)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -c "safe.directory=${_safe_source_dir}" -C "${SOURCE_DIR}"
                    rev-parse HEAD
            OUTPUT_VARIABLE _git_commit
            RESULT_VARIABLE _git_commit_status
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(_git_commit_status EQUAL 0 AND NOT _git_commit STREQUAL "")
            set(IR_SDK_SOURCE_COMMIT "${_git_commit}")
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" -c "safe.directory=${_safe_source_dir}" -C "${SOURCE_DIR}"
                        status --porcelain
                OUTPUT_VARIABLE _git_status
                RESULT_VARIABLE _git_status_status
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
            )
            if(_git_status_status EQUAL 0 AND NOT _git_status STREQUAL "")
                string(APPEND IR_SDK_SOURCE_COMMIT "-dirty")
            endif()
        endif()
    endif()
endif()

string(REPLACE "\\" "\\\\" _escaped_commit "${IR_SDK_SOURCE_COMMIT}")
string(REPLACE "\"" "\\\"" _escaped_commit "${_escaped_commit}")

# Build identity: one generated value shared by both libraries of this configure/build. It keeps
# the ABI layout version, the source commit (traceability only), the build configuration, the
# compiler, the target architecture and a per-build token. The token covers the configure-time
# build nonce, the effective compile options and the *content* of the working tree, so two real
# builds never claim one identity - not even at the same commit, config, compiler and architecture.
# Only the SHA-256 digest of that content reaches the artifact; no path or diff text is shipped.
string(LENGTH "${IR_SDK_SOURCE_COMMIT}" _commit_length)
if(_commit_length GREATER 12)
    string(SUBSTRING "${IR_SDK_SOURCE_COMMIT}" 0 12 _commit_token)
    if(IR_SDK_SOURCE_COMMIT MATCHES "-dirty$")
        string(APPEND _commit_token "-dirty")
    endif()
else()
    set(_commit_token "${IR_SDK_SOURCE_COMMIT}")
endif()
string(REGEX REPLACE "[^A-Za-z0-9._-]" "_" _commit_token "${_commit_token}")

# Working-tree content fingerprint: porcelain status plus the diff body of tracked files.
#   * tracked file content and the set of changed/untracked paths both feed the identity, so two
#     different dirty states cannot share it;
#   * the *content* of an untracked file is NOT hashed (``git diff HEAD`` does not include it); the
#     untracked path only contributes its name, and untracked files are not build inputs of the SDK
#     libraries. This is the deliberate boundary of a bounded rule, not a whole-worktree scanner.
# A Git worktree that cannot be fingerprinted is a hard error: silently hashing only the commit
# would let two different dirty states share one identity.
set(_worktree_state "${IR_SDK_SOURCE_COMMIT}")
if(EXISTS "${SOURCE_DIR}/.git")
    find_package(Git REQUIRED)
    get_filename_component(_safe_source_dir "${SOURCE_DIR}" ABSOLUTE)
    set(_git "${GIT_EXECUTABLE}" -c "safe.directory=${_safe_source_dir}" -C "${SOURCE_DIR}")
    execute_process(
        COMMAND ${_git} status --porcelain
        OUTPUT_VARIABLE _status_text
        RESULT_VARIABLE _status_status
        ERROR_VARIABLE _status_error
    )
    set(_diff_file "${_gen_dir}/worktree-diff.tmp")
    execute_process(
        COMMAND ${_git} diff HEAD --binary
        OUTPUT_FILE "${_diff_file}"
        RESULT_VARIABLE _diff_status
        ERROR_VARIABLE _diff_error
    )
    if(NOT _status_status EQUAL 0 OR NOT _diff_status EQUAL 0)
        message(FATAL_ERROR
            "Cannot fingerprint the working tree for the build identity: "
            "${_status_error}${_diff_error}")
    endif()
    string(SHA256 _status_hash "${_status_text}")
    file(SHA256 "${_diff_file}" _diff_hash)
    file(REMOVE "${_diff_file}")
    set(_worktree_state "${IR_SDK_SOURCE_COMMIT}|${_status_hash}|${_diff_hash}")
endif()
string(SHA256 _identity_digest
    "${ABI_VERSION}|${BUILD_NONCE}|${BUILD_FLAGS}|${_worktree_state}")
string(SUBSTRING "${_identity_digest}" 0 16 _build_token)

set(IR_SDK_BUILD_ID
    "abi${ABI_VERSION}|${_commit_token}|${BUILD_CONFIG}|${COMPILER_ID}-${COMPILER_VERSION}|${TARGET_ARCH}|${_build_token}")

set(_header_tmp "${_gen_dir}/ir_build_info.h.tmp")
set(_header_out "${_gen_dir}/ir_build_info.h")
file(WRITE "${_header_tmp}"
    "#pragma once\n"
    "#define IR_SDK_ABI_VERSION ${ABI_VERSION}u\n"
    "#define IR_SDK_BUILD_ID_RECORD_PREFIX \"IRSDK-ID/\"\n"
    "#define IR_SDK_BUILD_ID \"${IR_SDK_BUILD_ID}\"\n"
    "#define IR_SDK_BUILD_ID_RECORD IR_SDK_BUILD_ID_RECORD_PREFIX IR_SDK_BUILD_ID\n"
    "#define IR_SDK_SOURCE_COMMIT \"${_escaped_commit}\"\n")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_header_tmp}" "${_header_out}"
    RESULT_VARIABLE _copy_header_status
)
file(REMOVE "${_header_tmp}")
if(NOT _copy_header_status EQUAL 0)
    message(FATAL_ERROR "Failed to update ${_header_out}")
endif()

if(WIN32_RC)
    set(IR_SDK_SOURCE_COMMIT "${_escaped_commit}")
    foreach(_rc_pair IN ITEMS
        "station/version.rc.in|station_version.rc"
        "analysis/version.rc.in|analysis_version.rc"
    )
        string(REPLACE "|" ";" _pair_list "${_rc_pair}")
        list(GET _pair_list 0 _rc_in)
        list(GET _pair_list 1 _rc_name)
        set(_rc_tmp "${_gen_dir}/${_rc_name}.tmp")
        set(_rc_out "${_gen_dir}/${_rc_name}")
        configure_file("${SOURCE_DIR}/${_rc_in}" "${_rc_tmp}" @ONLY)
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_rc_tmp}" "${_rc_out}"
            RESULT_VARIABLE _copy_rc_status
        )
        file(REMOVE "${_rc_tmp}")
        if(NOT _copy_rc_status EQUAL 0)
            message(FATAL_ERROR "Failed to update ${_rc_out}")
        endif()
    endforeach()
endif()
