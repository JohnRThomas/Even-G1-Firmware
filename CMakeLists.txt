# Even Realities G1 application core firmware.
#
#   west build -b nrf5340dk_nrf5340_cpuapp   MCUboot, this image and the network core
#                                            image (net_core/), packaged in
#                                            ./dfu_application_<version>.zip
#                                            (version from ./VERSION)

cmake_minimum_required(VERSION 3.20.0)

# Module glue that adds net_core/ as the network core child image
# (cmake/modules/mcuboot/CMakeLists.txt).
list(APPEND MODULE_EXT_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

set(REQIURED_NCS_VERSION 2.6.0)
set(_ncs_found "${NCS_VERSION_MAJOR}.${NCS_VERSION_MINOR}.${NCS_VERSION_PATCH}")
if(NOT _ncs_found VERSION_EQUAL REQIURED_NCS_VERSION)
  message(FATAL_ERROR "nRF Connect SDK ${REQIURED_NCS_VERSION} required, found ${_ncs_found} (${NRF_DIR})")
endif()

project(open_g1)

target_include_directories(app PRIVATE src)

# struct ncs_mem at 0x2007fc00 (shared with bootloader / net core)
zephyr_linker_sources(SECTIONS linker/ncs_mem.ld)

add_subdirectory(src)

# The NCS ANCS client accepts notification attributes of at most 32 bytes; this
# firmware registers a 256-byte message buffer.  src/comm/ble/ancs_attr_max.h raises the
# limit; it is force-included in front of the SDK source that checks it.
set(G1_ANCS_CLIENT_SRC ${ZEPHYR_NRF_MODULE_DIR}/subsys/bluetooth/services/ancs_client.c)
if(NOT EXISTS ${G1_ANCS_CLIENT_SRC})
  message(FATAL_ERROR "NCS ANCS client source not found: cannot raise its attribute limit")
endif()
set_property(SOURCE ${G1_ANCS_CLIENT_SRC} TARGET_DIRECTORY zephyr APPEND PROPERTY
             COMPILE_OPTIONS -include ${CMAKE_CURRENT_SOURCE_DIR}/src/comm/ble/ancs_attr_max.h)

# Set BLE connection security to L2 (src/comm/ble/bt_conn_security.c).
zephyr_ld_options(-Wl,--wrap=bt_conn_add_le -Wl,--wrap=bt_conn_set_security)

# Build identification in the boot log and the "#t" debug command: configure time and
# the git commit of this tree.
string(TIMESTAMP G1_BUILD_TIME "%Y-%m-%d %H:%M:%S")
execute_process(COMMAND git rev-parse --short=8 HEAD
                WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                OUTPUT_VARIABLE G1_GIT_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT G1_GIT_COMMIT)
  set(G1_GIT_COMMIT unknown)
endif()
set_property(SOURCE src/main.c src/comm/ble/debug_cmd.c TARGET_DIRECTORY app APPEND PROPERTY
             COMPILE_DEFINITIONS G1_BUILD_TIME="${G1_BUILD_TIME}" G1_GIT_COMMIT="${G1_GIT_COMMIT}")

# Once the DFU package is built, move it out of the build tree to
# ./dfu_application_<major>.<minor>.<patch>.zip, versioned from ./VERSION.
if(TARGET dfu_application_zip)
  set(G1_DFU_ZIP ${ZEPHYR_BINARY_DIR}/dfu_application.zip)
  set(G1_DFU_ZIP_OUT
      ${CMAKE_CURRENT_SOURCE_DIR}/dfu_application_${APP_VERSION_MAJOR}.${APP_VERSION_MINOR}.${APP_PATCHLEVEL}.zip)
  add_custom_target(dfu_application_versioned_zip ALL
    COMMAND ${CMAKE_COMMAND} -E copy ${G1_DFU_ZIP} ${G1_DFU_ZIP_OUT}
    COMMAND ${CMAKE_COMMAND} -E rm -f ${G1_DFU_ZIP}
    COMMENT "Moving dfu_application.zip to ${G1_DFU_ZIP_OUT}"
    VERBATIM)
  add_dependencies(dfu_application_versioned_zip dfu_application_zip)
endif()
