# SPDX-License-Identifier: MPL-2.0
string(REPLACE "${PROJECT_NAME}" "bcmpcie.library" COMPATIBILITY_VERSTRING "${VERSTRING}")

add_executable(pcie.library.kmod resident.c ../main.c)
target_link_libraries(pcie.library.kmod PRIVATE pcie_catalog pcie devicetree interrupt gcc)
target_include_directories(pcie.library.kmod PRIVATE ${PROJECT_SOURCE_DIR}/include/private)
target_compile_definitions(pcie.library.kmod PRIVATE
    VERSION_STRING="${VERSTRING}" COMPATIBILITY_VERSTRING="${COMPATIBILITY_VERSTRING}"
    LIBRARY_VERSION=${PROJECT_VERSION_MAJOR} LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
    LIBRARY_NAME="${PROJECT_NAME}")
target_compile_options(pcie.library.kmod PRIVATE -O2 -ffreestanding -fno-common -fno-pic -msdata=none
    -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror)
target_link_options(pcie.library.kmod PRIVATE -nostdlib -nostartfiles -Wl,--emit-relocs,-e,0
    -Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/module.lds)
set_target_properties(pcie.library.kmod PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/module.lds)

install(TARGETS pcie.library.kmod RUNTIME DESTINATION Kickstart)
