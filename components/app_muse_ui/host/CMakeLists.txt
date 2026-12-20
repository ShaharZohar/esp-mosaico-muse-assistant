cmake_minimum_required(VERSION 3.20)
project(muse_backend LANGUAGES C)

if(NOT ESP_GSP_COMPONENT_DIR AND DEFINED ENV{ESP_GSP_COMPONENT_DIR})
    set(ESP_GSP_COMPONENT_DIR "$ENV{ESP_GSP_COMPONENT_DIR}")
endif()
if(NOT ESP_GSP_COMPONENT_DIR)
    foreach(candidate IN ITEMS
            "${CMAKE_CURRENT_LIST_DIR}/../../../managed_components/espressif__esp-gsp")
        get_filename_component(candidate "${candidate}" ABSOLUTE)
        if(EXISTS "${candidate}/tools/sim_bridge/CMakeLists.txt")
            set(ESP_GSP_COMPONENT_DIR "${candidate}")
            break()
        endif()
    endforeach()
endif()
if(NOT EXISTS "${ESP_GSP_COMPONENT_DIR}/tools/sim_bridge/CMakeLists.txt")
    message(FATAL_ERROR
        "Install espressif/esp-gsp first, or set ESP_GSP_COMPONENT_DIR")
endif()

add_subdirectory("${ESP_GSP_COMPONENT_DIR}/tools/sim_bridge" sim_bridge)
gsp_add_backend(muse_backend
    SOURCES ../app_muse_ui.c platform_pc.c
    INCLUDE_DIRECTORIES ../include
    SCENES ../ui/main.json)

set(MUSE_HOST_BRIDGE_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/muse_host_bridge.py")
foreach(tgt IN ITEMS muse_backend muse_backend_module)
    if(TARGET ${tgt})
        target_compile_definitions(${tgt} PRIVATE
            MUSE_HOST_BRIDGE_PATH="${MUSE_HOST_BRIDGE_SCRIPT}")
    endif()
endforeach()
