# Fail-closed assembly of Synapse MCP and transitive third-party license/copyright notices.
# Combines:
#   - Synapse MCP (MIT)
#   - nlohmann/json 3.11.3 (MIT)
#   - jsoncons v1.10.0 (BSL-1.0)
#   - SRELL 2026.07 (BSD-2-Clause) + generated Unicode data copyright/terms notices
cmake_minimum_required(VERSION 3.20)
include_guard(GLOBAL)

function(_synapse_read_required_notice path out_var label)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Missing required license/notice file (${label}): ${path}")
    endif()
    file(READ "${path}" _content)
    string(REPLACE "\r\n" "\n" _content "${_content}")
    string(STRIP "${_content}" _trimmed)
    if(_trimmed STREQUAL "")
        message(FATAL_ERROR "Empty required license/notice file (${label}): ${path}")
    endif()
    set(${out_var} "${_trimmed}" PARENT_SCOPE)
endfunction()

function(_synapse_extract_leading_comments path out_var label)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Missing required header for notice extraction (${label}): ${path}")
    endif()
    file(STRINGS "${path}" _lines LIMIT_INPUT 8192 ENCODING UTF-8)
    set(_extracted "")
    foreach(_line IN LISTS _lines)
        if(NOT _line MATCHES "^//")
            break()
        endif()
        if(_extracted STREQUAL "")
            set(_extracted "${_line}")
        else()
            string(APPEND _extracted "\n${_line}")
        endif()
    endforeach()
    string(STRIP "${_extracted}" _extracted)
    if(_extracted STREQUAL "")
        message(FATAL_ERROR "Failed to extract leading notice comments (${label}): ${path}")
    endif()
    set(${out_var} "${_extracted}" PARENT_SCOPE)
endfunction()

function(_synapse_write_notice_if_changed path content)
    if(EXISTS "${path}")
        file(READ "${path}" _existing)
        if(_existing STREQUAL content)
            return()
        endif()
    endif()
    file(WRITE "${path}" "${content}")
endfunction()

function(synapse_generate_third_party_notices)
    cmake_parse_arguments(PARSE_ARGV 0 ARG ""
        "SOURCE_DIR;JSONCONS_SOURCE_DIR;SRELL_SOURCE_DIR;OUTPUT_DIR;OUT_FILES_VAR" "")
    if(NOT ARG_SOURCE_DIR OR NOT ARG_JSONCONS_SOURCE_DIR OR NOT ARG_SRELL_SOURCE_DIR OR NOT ARG_OUTPUT_DIR)
        message(FATAL_ERROR
            "synapse_generate_third_party_notices requires SOURCE_DIR, JSONCONS_SOURCE_DIR, SRELL_SOURCE_DIR, and OUTPUT_DIR")
    endif()

    # 1. Synapse MCP LICENSE (MIT)
    set(_synapse_license_path "${ARG_SOURCE_DIR}/LICENSE")
    _synapse_read_required_notice("${_synapse_license_path}" _synapse_license "Synapse MCP LICENSE")
    if(NOT _synapse_license MATCHES "MIT License" OR NOT _synapse_license MATCHES "Copyright")
        message(FATAL_ERROR "Synapse MCP LICENSE is missing expected MIT copyright text: ${_synapse_license_path}")
    endif()

    # 2. nlohmann/json 3.11.3 (MIT) extracted from vendored include/nlohmann/json.hpp
    set(_nlohmann_header "${ARG_SOURCE_DIR}/include/nlohmann/json.hpp")
    _synapse_extract_leading_comments("${_nlohmann_header}" _nlohmann_banner "nlohmann/json header")
    if(NOT _nlohmann_banner MATCHES "version 3\\.11\\.3"
            OR NOT _nlohmann_banner MATCHES "SPDX-FileCopyrightText:.*Niels Lohmann"
            OR NOT _nlohmann_banner MATCHES "SPDX-License-Identifier: MIT")
        message(FATAL_ERROR
            "Vendored nlohmann/json header is missing expected 3.11.3 MIT/SPDX notice: ${_nlohmann_header}")
    endif()
    set(_nlohmann_notice
"Extracted from include/nlohmann/json.hpp:
${_nlohmann_banner}

MIT License

Copyright (c) 2013-2023 Niels Lohmann <https://nlohmann.me>

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the \"Software\"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.")

    # 3. jsoncons v1.10.0 (BSL-1.0)
    set(_jsoncons_license_path "${ARG_JSONCONS_SOURCE_DIR}/LICENSE")
    _synapse_read_required_notice("${_jsoncons_license_path}" _jsoncons_license "jsoncons LICENSE")
    if(NOT _jsoncons_license MATCHES "Boost Software License - Version 1\\.0"
            OR NOT _jsoncons_license MATCHES "Daniel Parker")
        message(FATAL_ERROR
            "jsoncons LICENSE is missing expected BSL-1.0 / Daniel Parker notice: ${_jsoncons_license_path}")
    endif()

    # 4. SRELL 2026.07 (BSD-2-Clause)
    set(_srell_license_path "${ARG_SRELL_SOURCE_DIR}/srell-src/license.txt")
    _synapse_read_required_notice("${_srell_license_path}" _srell_license "SRELL license.txt")
    if(NOT _srell_license MATCHES "SRELL"
            OR NOT _srell_license MATCHES "Nozomu Katoo"
            OR NOT _srell_license MATCHES "Redistribution and use in source and binary forms")
        message(FATAL_ERROR
            "SRELL license.txt is missing expected BSD-2-Clause / Nozomu Katoo notice: ${_srell_license_path}")
    endif()

    # 5. Generated Unicode data copyright and terms notices from qualified SRELL headers
    set(_srell_ucf_path "${ARG_SRELL_SOURCE_DIR}/srell-src/srell_ucfdata2.h")
    set(_srell_up_path "${ARG_SRELL_SOURCE_DIR}/srell-src/srell_updata3.h")
    _synapse_extract_leading_comments("${_srell_ucf_path}" _srell_ucf_notice "SRELL srell_ucfdata2.h")
    _synapse_extract_leading_comments("${_srell_up_path}" _srell_up_notice "SRELL srell_updata3.h")
    foreach(_unicode_block IN LISTS _srell_ucf_notice _srell_up_notice)
        if(NOT _unicode_block MATCHES "Unicode"
                OR NOT _unicode_block MATCHES "https://www\\.unicode\\.org/terms_of_use\\.html")
            message(FATAL_ERROR
                "Qualified SRELL Unicode header is missing required Unicode copyright/terms notice")
        endif()
    endforeach()
    set(_unicode_notices
"Extracted from srell-src/srell_ucfdata2.h:
${_srell_ucf_notice}

Extracted from srell-src/srell_updata3.h:
${_srell_up_notice}")

    set(_separator "================================================================================")
    set(_aggregated
"Synapse MCP — Third-Party Licenses and Notices
${_separator}

This file aggregates copyright, license, and data-table notices for Synapse MCP
and all transitive header-only dependencies installed with synapse::mcp.

${_separator}
1. Synapse MCP (MIT)
Source: LICENSE
${_separator}

${_synapse_license}

${_separator}
2. nlohmann/json 3.11.3 (MIT)
Source: include/nlohmann/json.hpp
Upstream: https://github.com/nlohmann/json
${_separator}

${_nlohmann_notice}

${_separator}
3. jsoncons v1.10.0 (BSL-1.0)
Commit: 9e57e421285422d7aeeb5aa7dc839f6a19121ee6 (with Synapse ADR-004 schema corrections)
Source: LICENSE
Upstream: https://github.com/danielaparker/jsoncons
${_separator}

${_jsoncons_license}

${_separator}
4. SRELL 2026.07 (BSD-2-Clause)
Commit: f57d6162c7c22844727a1fb42c1d15abe0dfb0d7
Source: srell-src/license.txt
Upstream: https://github.com/upa-url/srell
${_separator}

${_srell_license}

${_separator}
5. Unicode Character Database Notices (embedded in SRELL data headers)
Sources: srell-src/srell_ucfdata2.h, srell-src/srell_updata3.h
Terms of Use: https://www.unicode.org/terms_of_use.html
${_separator}

${_unicode_notices}
")

    file(MAKE_DIRECTORY "${ARG_OUTPUT_DIR}")
    set(_out_aggregated "${ARG_OUTPUT_DIR}/THIRD_PARTY_NOTICES.txt")
    set(_out_synapse "${ARG_OUTPUT_DIR}/LICENSE")
    set(_out_nlohmann "${ARG_OUTPUT_DIR}/nlohmann-json-NOTICE.txt")
    set(_out_jsoncons "${ARG_OUTPUT_DIR}/jsoncons-LICENSE.txt")
    set(_out_srell "${ARG_OUTPUT_DIR}/srell-license.txt")
    set(_out_unicode "${ARG_OUTPUT_DIR}/srell-unicode-notices.txt")

    _synapse_write_notice_if_changed("${_out_aggregated}" "${_aggregated}")
    _synapse_write_notice_if_changed("${_out_synapse}" "${_synapse_license}\n")
    _synapse_write_notice_if_changed("${_out_nlohmann}" "${_nlohmann_notice}\n")
    _synapse_write_notice_if_changed("${_out_jsoncons}" "${_jsoncons_license}\n")
    _synapse_write_notice_if_changed("${_out_srell}" "${_srell_license}\n")
    _synapse_write_notice_if_changed("${_out_unicode}" "${_unicode_notices}\n")

    if(ARG_OUT_FILES_VAR)
        set(${ARG_OUT_FILES_VAR}
            "${_out_aggregated}"
            "${_out_synapse}"
            "${_out_nlohmann}"
            "${_out_jsoncons}"
            "${_out_srell}"
            "${_out_unicode}"
            PARENT_SCOPE)
    endif()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE)
    synapse_generate_third_party_notices(
        SOURCE_DIR "${SYNAPSE_SOURCE_DIR}"
        JSONCONS_SOURCE_DIR "${SYNAPSE_JSONCONS_SOURCE_DIR}"
        SRELL_SOURCE_DIR "${SYNAPSE_SRELL_SOURCE_DIR}"
        OUTPUT_DIR "${SYNAPSE_NOTICES_OUTPUT_DIR}"
    )
    message(STATUS "Generated third-party notices in ${SYNAPSE_NOTICES_OUTPUT_DIR}")
endif()
