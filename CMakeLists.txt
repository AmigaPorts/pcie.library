# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.14.0)
project(pcie.library LANGUAGES C VERSION 2.0)

set(CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

include(CPM-init)

get_verstring(VERSTRING)

if(NOT TARGET devicetree)
    CPMGetPackage(devicetree.resource)
endif()

if(NOT TARGET interrupt)
    CPMGetPackage(interrupt.library)
    set(INTERRUPT_SDK_ONLY ON)
    add_subdirectory("${interrupt.library_SOURCE_DIR}" interrupt-sdk EXCLUDE_FROM_ALL)
    unset(INTERRUPT_SDK_ONLY)
endif()

if(AMIGAOS4)
    add_library(pcie INTERFACE)
    target_include_directories(pcie INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/include/os4"
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
    install(DIRECTORY include/os4/ include/libraries DESTINATION Developer/include)
    install(FILES include/interfaces/pcie.h DESTINATION Developer/include/interfaces)
    install(FILES sfd/pcie.sfd DESTINATION Developer/sfd)

    add_library(pcie_catalog STATIC
        src/os4/config_mapping.c
        src/os4/dma_mapping.c
        src/os4/memory.c
        src/state.c
        src/allocation.c
        src/allocation_ranges.c
        src/host.c
        src/host_dma.c
        src/shared_dma.c
        src/window.c
        src/resource.c
        src/probe.c
        src/firmware_bars.c
        src/prepare.c
        src/board.c
        src/mapping.c
        src/region.c
        src/attributes.c
        src/attribute_get.c
        src/command.c
        src/ownership.c
        src/reset.c
        src/io.c
        src/dma.c
        src/board_dma.c
        src/dma_address.c
        src/dma_discovery.c
        src/dma_acpi.c
        src/dma_cache.c
        src/devicetree_address.c
        src/devicetree_interrupt.c
        src/config.c
        src/address.c
        src/interrupt.c
        src/interrupt_prepare.c
        src/interrupt_server.c
        src/intx.c
        src/msi.c
        src/msi_mask.c
        src/msi_program.c
        src/msix_program.c
        src/message_allocation.c
        src/interrupt_allocation.c
        src/interrupt_program.c
        src/message_server.c
        src/interrupt_callback.c
        src/interrupt_vectors.c
        src/routing.c
        src/enumeration.c
        src/capability.c
        src/device.c
        src/catalog.c
        src/find.c
    )
    target_include_directories(pcie_catalog PRIVATE include include/private)
    target_link_libraries(pcie_catalog PRIVATE devicetree interrupt)
    target_compile_options(pcie_catalog PRIVATE -O2 -ffreestanding -fno-common -msdata=none -Wall -Wextra -Werror)
    add_subdirectory(src/os4)
    return()
endif()

# Set default install prefix to ./install subdirectory
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_SOURCE_DIR}/install" CACHE PATH "Install path" FORCE)
endif()

sfdc(sfd/pcie.sfd)
target_include_directories(pcie INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(pcie.library
    src/devicetree_address.c
    src/devicetree_interrupt.c
    src/main.c
    src/dma.c
    src/dma_address.c
    src/dma_acpi.c
    src/dma_discovery.c
    src/dma_cache.c
    src/io.c
    src/ownership.c
    src/resource.c
    src/region.c
    src/config.c
    src/address.c
    src/allocation.c
    src/allocation_ranges.c
    src/interrupt.c
    src/interrupt_prepare.c
    src/interrupt_server.c
    src/intx.c
    src/msi.c
    src/msi_mask.c
    src/msi_program.c
    src/msix_program.c
    src/message_allocation.c
    src/interrupt_allocation.c
    src/interrupt_program.c
    src/message_server.c
    src/interrupt_callback.c
    src/interrupt_vectors.c
    src/routing.c
    src/enumeration.c
    src/probe.c
    src/firmware_bars.c
    src/capability.c
    src/mapping.c
    src/attributes.c
    src/attribute_get.c
    src/window.c
    src/device.c
    src/catalog.c
    src/find.c
    src/board.c
    src/prepare.c
    src/command.c
    src/host.c
    src/host_dma.c
    src/shared_dma.c
    src/board_dma.c
    src/state.c
    src/reset.c
    src/end.c
)

target_include_directories(pcie.library PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include/private)
target_compile_definitions(pcie.library PRIVATE VERSION_STRING="${VERSTRING}" LIBRARY_VERSION=${PROJECT_VERSION_MAJOR} LIBRARY_REVISION=${PROJECT_VERSION_MINOR} LIBRARY_NAME="${PROJECT_NAME}")
set_property(TARGET pcie.library APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ldscript.lds")
add_dependencies(pcie.library devicetree pcie interrupt)
target_link_libraries(pcie.library pcie devicetree interrupt)
target_link_options(pcie.library PRIVATE -nostdlib -nostartfiles -Wall -Wextra -s -Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/ldscript.lds -Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/pcie.library.map)
target_compile_options(pcie.library PUBLIC $<$<COMPILE_LANGUAGE:C>:-O2 -m68040 -fomit-frame-pointer -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror>)
bin_to_header(pcie.library)

add_executable(dmar_routes EXCLUDE_FROM_ALL tests/dmar.c src/dmar.c)
target_include_directories(dmar_routes PRIVATE include/private)
target_compile_options(dmar_routes PRIVATE -O2 -m68040 -fomit-frame-pointer -Wall -Wextra -Werror)
target_link_options(dmar_routes PRIVATE -m68040)

add_executable(dmar_plan EXCLUDE_FROM_ALL
    tests/ivrs.c
    src/ivrs.c
    src/ivrs_discovery.c
    tests/host_handoff.c
    src/host_handoff.c
    src/find.c
    src/ownership.c
    src/enumeration.c
    src/probe.c
    src/resource.c
    tests/dmar_plan.c
    tests/dmar_state.c
    tests/dmar_tables.c
    tests/dmar_drain.c
    src/dmar_drain.c
    src/dma_acpi.c
    src/dmar_discovery.c
    src/dmar_memory.c
    src/dmar_tables.c
    src/dmar_state.c
    src/device.c
    src/io.c
    src/dmar_plan.c
    src/dmar.c
    src/config.c
    src/capability.c
    src/routing.c
    src/interrupt.c
    src/devicetree_interrupt.c
    src/devicetree_address.c
)
target_include_directories(dmar_plan PRIVATE include/private)
target_link_libraries(dmar_plan PRIVATE pcie devicetree interrupt)
target_compile_options(dmar_plan PRIVATE -O2 -m68040 -fomit-frame-pointer -Wall -Wextra -Werror)
target_link_options(dmar_plan PRIVATE -m68040
    -Wl,--wrap=allocateDmarPages,--wrap=freeDmarPages,--wrap=writePciLong)

add_executable(classic_dma EXCLUDE_FROM_ALL tests/classic_dma.c)
add_dependencies(classic_dma pcie)
target_link_libraries(classic_dma PRIVATE pcie)
target_compile_options(classic_dma PRIVATE -O2 -m68040 -fomit-frame-pointer -Wall -Wextra -Werror)
target_link_options(classic_dma PRIVATE -m68040)

# Set up information for Aminet
add_project_info(
    "pcie.library for AmigaOS 3.x"
    "marlon@amigadev.com (Marlon Beijer)"
    "driver/other"
    "m68k-amigaos"
)

add_aminet_readme_generator(pcie.library "pcie.library.readme")

install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/sfd/pcie.sfd DESTINATION Developer/sfd)
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/libraries DESTINATION Developer/include)
install(DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/include/ DESTINATION Developer/include)
install(FILES LICENSE DESTINATION Developer)
install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/pcie.library DESTINATION Libs)
