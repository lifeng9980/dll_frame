# Line-ending normalization for text that is packaged by the SDK install tree.
#
# The worktree may carry CRLF for tracked text while the tracked content is LF (see .gitattributes),
# so installing the raw worktree bytes makes a Windows install and a Linux install disagree. This
# helper writes the *same data* with LF endings into the build tree, from where the install rules
# copy it:
#   * the content is taken verbatim (`file(READ)` then `file(GENERATE ... CONTENT ...)`), with `$`
#     escaped as `$<1:$>` so generator expressions are never evaluated: `@NAME@`, `${NAME}`,
#     `$<CONFIG>`, `$ENV{...}` and UTF-8 text survive unchanged;
#   * only line endings are rewritten (CRLF -> LF) via NEWLINE_STYLE UNIX;
#   * a source without a final newline gets exactly one LF appended (the documented normalization:
#     an existing single or multiple trailing newline is never changed).
function(ir_install_text_lf input output)
    if(NOT EXISTS "${input}")
        message(FATAL_ERROR "install text source does not exist: ${input}")
    endif()
    file(READ "${input}" _ir_text)
    if(NOT _ir_text MATCHES "\n$")
        string(APPEND _ir_text "\n")
    endif()
    string(REPLACE "$" "$<1:$>" _ir_text "${_ir_text}")
    file(GENERATE OUTPUT "${output}" CONTENT "${_ir_text}" NEWLINE_STYLE UNIX)
endfunction()
