cmake_minimum_required (VERSION 3.28)
project (flash)

if (MSVC)
	set(SOURCES
			interop/Flash9e_i.c
			interop/axflash.h
			interop/TimerHelper.h

			producer/FlashAxContainer.cpp
			producer/FlashAxContainer.h
			producer/flash_producer.cpp
			producer/flash_producer.h

			util/swf.cpp
			util/swf.h

			flash.cpp
			flash.h
			StdAfx.h
	)
else()
	set(SOURCES
			producer/flash_npapi_host.cpp
			producer/flash_npapi_host.h
			producer/flash_producer_linux.cpp
			producer/flash_producer.h

			util/swf.cpp
			util/swf.h

			flash.cpp
			flash.h
			StdAfx.h
	)
endif()

casparcg_add_module_project(flash
	SOURCES ${SOURCES}
	INIT_FUNCTION "flash::init"
)

if (MSVC)
	target_include_directories(flash PRIVATE
		${ZLIB_INCLUDE_PATH}
	)
else()
	find_package(ZLIB REQUIRED)
	find_package(X11 REQUIRED)
	target_include_directories(flash PRIVATE
		${ZLIB_INCLUDE_DIRS}
		${X11_INCLUDE_DIR}
		${CMAKE_SOURCE_DIR}/../third_party/adobe-flash-linux/npapi-sdk
	)
	target_compile_definitions(flash PRIVATE XP_UNIX=1 MOZ_X11=1)
	target_link_libraries(flash PRIVATE ZLIB::ZLIB ${X11_LIBRARIES} ${CMAKE_DL_LIBS})
	set(FLASH_PLUGIN_SO "${CMAKE_SOURCE_DIR}/../third_party/adobe-flash-linux/npapi/libflashplayer.so")
	if (EXISTS "${FLASH_PLUGIN_SO}")
		install(FILES "${FLASH_PLUGIN_SO}" DESTINATION ".")
	endif()
endif()

target_precompile_headers(flash PRIVATE "StdAfx.h")

set_target_properties(flash PROPERTIES FOLDER modules)
source_group(sources\\interop interop/*)
source_group(sources\\producer producer/*)
source_group(sources\\util util/*)
source_group(sources ./*)
