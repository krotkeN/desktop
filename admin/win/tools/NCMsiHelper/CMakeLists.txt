# Find WiX Toolset
# SPDX-FileCopyrightText: 2020 Nextcloud GmbH and Nextcloud contributors
# SPDX-License-Identifier: GPL-2.0-or-later
if(NOT DEFINED WIX_SDK_PATH OR WIX_SDK_PATH STREQUAL "")
    if(NOT DEFINED ENV{WIX})
        # Example: WIX=C:\Program Files (x86)\WiX Toolset v3.11\
        message(FATAL_ERROR "WiX Toolset path not set (pass -DWIX_SDK_PATH=... or set environment variable 'WIX').")
    else()
        set(WIX_SDK_PATH "$ENV{WIX}/SDK/VS2017")
    endif()
endif()
message(STATUS "WiX Toolset SDK path: ${WIX_SDK_PATH}")
if(NOT EXISTS "${WIX_SDK_PATH}/inc/wcautil.h")
    message(FATAL_ERROR "WiX Toolset SDK headers not found at '${WIX_SDK_PATH}/inc/wcautil.h'.")
endif()
if(NOT EXISTS "${WIX_SDK_PATH}/lib/${WIN_TARGET_ARCH}/wcautil.lib")
    message(FATAL_ERROR "WiX Toolset SDK ${WIN_TARGET_ARCH} libraries not found at '${WIX_SDK_PATH}/lib/${WIN_TARGET_ARCH}/wcautil.lib'.")
endif()

add_definitions(-D_NCMSIHELPER_EXPORTS)
add_definitions(-D_USRDLL)
add_definitions(-D_WINDLL)

set(TARGET_NAME NCMsiHelper${BITNESS})

add_library(${TARGET_NAME} MODULE
    CustomAction.cpp
    CustomAction.def
    LogResult.cpp
    NCMsiHelper.cpp
)

target_include_directories(${TARGET_NAME} PRIVATE "${WIX_SDK_PATH}/inc")
target_link_directories(${TARGET_NAME} PRIVATE "${WIX_SDK_PATH}/lib/${WIN_TARGET_ARCH}")

target_link_libraries(${TARGET_NAME}
    NCToolsShared
)

install(TARGETS ${TARGET_NAME}
    DESTINATION msi/
)
install(FILES
    NCMsiHelper.wxs
    DESTINATION msi/
)
