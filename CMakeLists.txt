# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Add this line to disable the specific warning
add_compile_options(-Wno-missing-field-initializers)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)

set(PROJECT_VER "2.6.0")
project(xiaozhi)

# LVGL and esp_emote_gfx each bring their own copy of the QR code library, under the same names.
idf_build_get_property(all_components BUILD_COMPONENTS)
if(CONFIG_LV_USE_QRCODE AND "espressif2022__esp_emote_gfx" IN_LIST all_components)
    idf_component_get_property(emote_gfx espressif2022__esp_emote_gfx COMPONENT_LIB)
    foreach(name calcSegmentBufferSize encodeBinary encodeSegments encodeSegmentsAdvanced encodeText
                 getModule getSize isAlphanumeric isNumeric makeAlphanumeric makeBytes makeEci
                 makeNumeric)
        target_compile_definitions(${emote_gfx} PRIVATE qrcodegen_${name}=gfx_qrcodegen_${name})
    endforeach()
endif()
