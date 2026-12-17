cmake_minimum_required(VERSION 3.22)

if(NOT DEFINED METAMODULE_SDK_DIR)
	set(METAMODULE_SDK_DIR "${CMAKE_CURRENT_LIST_DIR}/../..")
endif()
include(${METAMODULE_SDK_DIR}/plugin.cmake)

project(UsbMidiLoopPlugin
	VERSION 0.1
	DESCRIPTION "USB MIDI loop tester: the far end of the USB MIDI Echo module, on a second MetaModule"
	LANGUAGES C CXX ASM
)

add_library(UsbMidiLoop STATIC src/main.cc)

set_property(TARGET UsbMidiLoop PROPERTY CXX_STANDARD 20)

if(NOT DEFINED INSTALL_DIR)
	set(INSTALL_DIR ${CMAKE_CURRENT_BINARY_DIR}/plugin)
endif()

create_plugin(
	SOURCE_LIB UsbMidiLoop
	PLUGIN_NAME UsbMidiLoop
	PLUGIN_JSON ${CMAKE_CURRENT_LIST_DIR}/plugin.json
	SOURCE_ASSETS ${CMAKE_CURRENT_LIST_DIR}/assets
	DESTINATION ${INSTALL_DIR}
)
