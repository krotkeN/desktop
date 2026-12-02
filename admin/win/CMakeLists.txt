# MSI package scripts, helper DLL and migration tools
# SPDX-FileCopyrightText: 2020 Nextcloud GmbH and Nextcloud contributors
# SPDX-License-Identifier: GPL-2.0-or-later
if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
    string(TOLOWER "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}" _win_target_arch_raw)
elseif(CMAKE_VS_PLATFORM_NAME)
    string(TOLOWER "${CMAKE_VS_PLATFORM_NAME}" _win_target_arch_raw)
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _win_target_arch_raw)
endif()

if(_win_target_arch_raw MATCHES "^(arm64|aarch64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(WIN_TARGET_ARCH arm64)
elseif(_win_target_arch_raw MATCHES "^(x64|amd64|x86_64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(WIN_TARGET_ARCH x64)
elseif(_win_target_arch_raw MATCHES "^(x86|win32|i[3-6]86)$" AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(WIN_TARGET_ARCH x86)
else()
    message(FATAL_ERROR "Unsupported Windows target architecture '${_win_target_arch_raw}' (CMAKE_SIZEOF_VOID_P=${CMAKE_SIZEOF_VOID_P}). Supported targets: x86, x64, arm64.")
endif()

if(BUILD_WIN_MSI)
    add_subdirectory(msi)
endif()

if(BUILD_WIN_MSI OR BUILD_WIN_TOOLS)
    add_subdirectory(tools)
endif()
