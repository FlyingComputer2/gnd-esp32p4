# Ground P4: C6 SDIO radio proxy, local winject-l3, and USB application channels.
# Video FEC is winject-l3's (upstream 1); the P4's vstreamer receiver shares the
# RTP l3 delivers by Ethernet and USB.
cmake_minimum_required(VERSION 3.22)
if(NOT DEFINED PROJECT_VER)
    set(PROJECT_VER "0.1.0")
endif()

include(FetchContent)
# One bfc for the whole firmware: the dependencies share its queue and reactor
# registries. BFC_PIN is checked against each dependency's own pin
# (BfcFetch.cmake), and BFC_CONFIG_DIR holds this firmware's bfc_config.hpp
# (function type, allocator, poll reactor), which every bfc user compiles with.
set(BFC_PIN 804b986b10d142c2f6ed0cd93bfbfcad8c73c8a6)
set(BFC_CONFIG_DIR ${CMAKE_CURRENT_LIST_DIR}/bfc_config)
FetchContent_Declare(bfc
    GIT_REPOSITORY https://github.com/therooftopprinz/BFC.git
    GIT_TAG ${BFC_PIN}
)
FetchContent_Declare(winject_l3
    GIT_REPOSITORY https://github.com/winject-wireless/winject-l3.git
    GIT_TAG 85076198edeb1dbcf0153e612b0d448deeb746e4
)
FetchContent_GetProperties(winject_l3)
if(NOT winject_l3_POPULATED)
    FetchContent_Populate(winject_l3)
endif()
include(${winject_l3_SOURCE_DIR}/src/BfcFetch.cmake)
# winject-fec, the FEC behind winject-l3's upstreams, at l3's pin (checked there).
set(WINJECT_FEC_PIN c4c9b4c7685a9a7d88ea26d9c0b31ab52b57da55)
include(${winject_l3_SOURCE_DIR}/cmake/WinjectFecFetch.cmake)

FetchContent_Declare(winject_sdio_proxy
    GIT_REPOSITORY https://github.com/winject-wireless/winject-radio-esp32-sdio-proxy.git
    GIT_TAG f1bf600d6069b118462b0416f594633df3bb6813
)
FetchContent_GetProperties(winject_sdio_proxy)
if(NOT winject_sdio_proxy_POPULATED)
    FetchContent_Populate(winject_sdio_proxy)
endif()
include(${winject_sdio_proxy_SOURCE_DIR}/cmake/winject_sdio_proxy.cmake)

FetchContent_Declare(vstreamer
    GIT_REPOSITORY https://github.com/FlyingComputer2/vstreamer.git
    GIT_TAG d1e45232ef0c834472c843cc6a8b16e00fc47b71)
FetchContent_GetProperties(vstreamer)
if(NOT vstreamer_POPULATED)
    FetchContent_Populate(vstreamer)
endif()
# Receive-only integration: no camera, hardware encoder, SDL or TX pipeline.

# Clock sync (ground = SynchServer, the reference).
FetchContent_Declare(krono
    GIT_REPOSITORY https://github.com/FlyingComputer2/krono.git
    GIT_TAG c7dc5caaca89d93467ddb2dfb349a8f7ef30f005)
FetchContent_GetProperties(krono)
if(NOT krono_POPULATED)
    FetchContent_Populate(krono)
endif()

# The system applet (get sys cpu / heap / stack / ...; console 5130). It uses
# this firmware's bfc and pins none.
FetchContent_Declare(sys_applet
    GIT_REPOSITORY https://github.com/FlyingComputer2/sys-applet-esp32p4.git
    GIT_TAG 0273c8de45ff37668631f12dcccf2a24aaa19ec6)
FetchContent_GetProperties(sys_applet)
if(NOT sys_applet_POPULATED)
    FetchContent_Populate(sys_applet)
endif()

# csv-logger (therooftopprinz/csv-logger): generic header-only CSV logger for the
# stats streams. Not yet on its main branch: the pin is on feature/header-only-core.
FetchContent_Declare(csv_logger
    GIT_REPOSITORY https://github.com/therooftopprinz/csv-logger.git
    GIT_TAG 78db6576c6a93157205b772e9adce045aa2ce94b)
FetchContent_GetProperties(csv_logger)
if(NOT csv_logger_POPULATED)
    FetchContent_Populate(csv_logger)
endif()

# The stats service (link + system statistics as csv-logger streams), shared with
# rov-esp32p4. It uses this firmware's bfc and csv_logger and pins none.
FetchContent_Declare(stats_service
    GIT_REPOSITORY https://github.com/FlyingComputer2/stats-service-esp32p4.git
    GIT_TAG 452a7544f9f1e1a89961621f3efd34c3662edb7c)
FetchContent_GetProperties(stats_service)
if(NOT stats_service_POPULATED)
    FetchContent_Populate(stats_service)
endif()

set(EXTRA_COMPONENT_DIRS ${WINJECT_SDIO_PROXY_COMPONENT_DIRS}
                         ${winject_l3_SOURCE_DIR}/idf/winject_l3
                         ${WINJECT_FEC_SOURCE_DIR}/idf/winject_fec
                         ${winject_l3_SOURCE_DIR}/idf/app_bwtest
                         ${krono_SOURCE_DIR}/idf/krono
                         ${sys_applet_SOURCE_DIR}/idf/sys_applet
                         ${stats_service_SOURCE_DIR}/idf/stats_service)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Embedded scheduling can hold a queued parity shard past the desktop 5 ms
# floor of the FEC receiver's give-up margin.
idf_build_set_property(COMPILE_DEFINITIONS "WINJECT_FEC_RX_DEADLINE_MARGIN_MIN_MS=40" APPEND)
project(gnd-esp32p4)
