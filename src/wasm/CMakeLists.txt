cmake_minimum_required(VERSION 3.15)
project(mod-connector-wasm)

set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 17)

set(MOD_CONNECTOR_LIB_ONLY TRUE)
set(MOD_CONNECTOR_SERIALIZED_LV2_DATA TRUE)
include(${CMAKE_CURRENT_SOURCE_DIR}/../../CMakeLists.txt)

add_executable(mod-connector-wasm)

# set_target_properties(mod-connector-wasm
#     PROPERTIES
#         SUFFIX ".js"
# )

target_compile_definitions(mod-connector-wasm
    PUBLIC
        _DARKGLASS_DEVICE_PABLITO
        BINDING_ACTUATOR_IDS="pot1","pot2","pot3","pot4","pot5","pot6","foot1","foot2","foot3","exp.pedal"
        BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED=0,0,0,0,0,0,0,0,0,1
        JACK_CAPTURE_PORT_1="anagram-input:out"
        JACK_CAPTURE_PORT_2="anagram-input:out"
        JACK_PLAYBACK_MONITOR_PORT_1="__unused__"
        JACK_PLAYBACK_MONITOR_PORT_2="__unused__"
        JACK_PLAYBACK_PORT_1="anagram-output:in1"
        JACK_PLAYBACK_PORT_2="anagram-output:in2"
        NUM_BINDING_ACTUATORS=10
        NUM_BLOCKS_PER_PRESET=12
        NUM_BLOCK_CHAIN_ROWS=2
        NUM_SCENES_PER_PRESET=126
        NDEBUG
)

target_compile_options(mod-connector-wasm
    PUBLIC
        -fexceptions
        -ffast-math
        -fno-finite-math-only
        -fdata-sections
        -ffunction-sections
        -fvisibility=hidden
        -fPIC
        -O3
)

target_link_libraries(mod-connector-wasm
    PUBLIC
        mod::connector
)

target_link_options(mod-connector-wasm
    PUBLIC
        # -Wl,--whole-archive
        # -Wl,--no-whole-archive
        --no-entry
        -fexceptions
        -Wl,--gc-sections
        -sAGGRESSIVE_VARIABLE_ELIMINATION=1
        -sALLOW_MEMORY_GROWTH
        -sALLOW_TABLE_GROWTH
        # -sASSERTIONS
        -sASYNCIFY
        -sENVIRONMENT=web
        -sEXPORT_NAME="connector"
        -sEXPORTED_FUNCTIONS=['_malloc','_free']
        -sEXPORTED_RUNTIME_METHODS=['HEAPU8','HEAPU32','Asyncify','addFunction','cwrap','lengthBytesUTF8','stringToUTF8','UTF8ToString']
        -sINITIAL_MEMORY=32Mb
        -sLLD_REPORT_UNDEFINED
        -sMAIN_MODULE=2
        -sMODULARIZE=1
        -sSTACK_SIZE=4Mb
)

target_sources(mod-connector-wasm
    PUBLIC
        wasm-exports.cpp
)
