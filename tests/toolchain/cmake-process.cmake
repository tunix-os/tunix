# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "child"
                COMMAND grep -x child OUTPUT_VARIABLE output
                OUTPUT_STRIP_TRAILING_WHITESPACE RESULTS_VARIABLE statuses TIMEOUT 10)
if(NOT output STREQUAL "child" OR NOT statuses STREQUAL "0;0")
  message(FATAL_ERROR "subprocess pipeline failed: ${statuses} / ${output}")
endif()
execute_process(COMMAND sleep 10 TIMEOUT 0.2 RESULT_VARIABLE timeout)
if(NOT timeout MATCHES "[Tt]imeout")
  message(FATAL_ERROR "subprocess timeout failed: ${timeout}")
endif()
