file(READ "${CMAKE_CURRENT_LIST_DIR}/pack.json" PACK_JSON)
string(JSON PACK_NAME GET "${PACK_JSON}" name)

# Windows decodes natively via Media Foundation; FFmpeg stays the default elsewhere.
if(WIN32)
	option(RIGVIDEO_USE_FFMPEG "Decode video via system FFmpeg/libav in rigVideo" OFF)
else()
	option(RIGVIDEO_USE_FFMPEG "Decode video via system FFmpeg/libav in rigVideo" ON)
endif()

set(_rigvideo_ffmpeg_libs "")
set(_rigvideo_ffmpeg_includes "")
set(_rigvideo_has_ffmpeg OFF)
if(RIGVIDEO_USE_FFMPEG)
	find_package(PkgConfig QUIET)
	if(PkgConfig_FOUND)
		pkg_check_modules(RIGVIDEO_AVCODEC QUIET libavcodec)
		pkg_check_modules(RIGVIDEO_AVFORMAT QUIET libavformat)
		pkg_check_modules(RIGVIDEO_AVUTIL QUIET libavutil)
		pkg_check_modules(RIGVIDEO_SWSCALE QUIET libswscale)
		if(RIGVIDEO_AVCODEC_FOUND AND RIGVIDEO_AVFORMAT_FOUND AND RIGVIDEO_AVUTIL_FOUND AND RIGVIDEO_SWSCALE_FOUND)
			set(_rigvideo_has_ffmpeg ON)
			list(APPEND _rigvideo_ffmpeg_libs
				${RIGVIDEO_AVCODEC_LIBRARIES}
				${RIGVIDEO_AVFORMAT_LIBRARIES}
				${RIGVIDEO_AVUTIL_LIBRARIES}
				${RIGVIDEO_SWSCALE_LIBRARIES})
			list(APPEND _rigvideo_ffmpeg_includes
				${RIGVIDEO_AVCODEC_INCLUDE_DIRS}
				${RIGVIDEO_AVFORMAT_INCLUDE_DIRS}
				${RIGVIDEO_AVUTIL_INCLUDE_DIRS}
				${RIGVIDEO_SWSCALE_INCLUDE_DIRS})
		endif()
	endif()
	if(NOT _rigvideo_has_ffmpeg)
		find_path(RIGVIDEO_AVCODEC_INCLUDE_DIR libavcodec/avcodec.h)
		find_library(RIGVIDEO_AVCODEC_LIBRARY avcodec)
		find_library(RIGVIDEO_AVFORMAT_LIBRARY avformat)
		find_library(RIGVIDEO_AVUTIL_LIBRARY avutil)
		find_library(RIGVIDEO_SWSCALE_LIBRARY swscale)
		if(RIGVIDEO_AVCODEC_INCLUDE_DIR AND RIGVIDEO_AVCODEC_LIBRARY AND RIGVIDEO_AVFORMAT_LIBRARY
		   AND RIGVIDEO_AVUTIL_LIBRARY AND RIGVIDEO_SWSCALE_LIBRARY)
			set(_rigvideo_has_ffmpeg ON)
			list(APPEND _rigvideo_ffmpeg_libs
				${RIGVIDEO_AVCODEC_LIBRARY}
				${RIGVIDEO_AVFORMAT_LIBRARY}
				${RIGVIDEO_AVUTIL_LIBRARY}
				${RIGVIDEO_SWSCALE_LIBRARY})
			list(APPEND _rigvideo_ffmpeg_includes ${RIGVIDEO_AVCODEC_INCLUDE_DIR})
		endif()
	endif()
endif()

add_library(${PACK_NAME} STATIC
	src/rigVideo.cpp
	src/rigVideo.h
	src/WebcamCapture.cpp
	src/WebcamCapture.h
	src/VideoDecoder.cpp
	src/VideoDecoder.h
	src/VideoFileIo.cpp
	src/VideoFileIo.h
	src/VideoHub.cpp
	src/VideoHub.h
	src/MediaUrl.cpp
	src/MediaUrl.h
)
target_link_libraries(${PACK_NAME} PUBLIC rigkit)
if(WIN32)
	target_link_libraries(${PACK_NAME} PRIVATE vfw32 mf mfplat mfreadwrite mfuuid ole32 urlmon propsys shlwapi cfgmgr32)
endif()
if(_rigvideo_has_ffmpeg)
	target_compile_definitions(${PACK_NAME} PRIVATE RIGVIDEO_HAS_FFMPEG=1)
	target_include_directories(${PACK_NAME} PRIVATE ${_rigvideo_ffmpeg_includes})
	target_link_libraries(${PACK_NAME} PRIVATE ${_rigvideo_ffmpeg_libs})
	message(STATUS "Configured pack: ${PACK_NAME} (webcam + FFmpeg video decode)")
elseif(WIN32)
	message(STATUS "Configured pack: ${PACK_NAME} (webcam + Media Foundation video decode)")
else()
	message(STATUS "Configured pack: ${PACK_NAME} (webcam; video decode OFF - no FFmpeg)")
endif()
target_include_directories(${PACK_NAME} PUBLIC
	$<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/src>
)
target_compile_definitions(${PACK_NAME} PUBLIC RIGKIT_HAS_RIGVIDEO=1)
target_include_directories(${PACK_NAME} PRIVATE
	"${CMAKE_CURRENT_LIST_DIR}/third_party/stb"
)

if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/tools/video_smoke.cpp")
	add_executable(video_smoke "${CMAKE_CURRENT_LIST_DIR}/tools/video_smoke.cpp")
	target_link_libraries(video_smoke PRIVATE ${PACK_NAME})
	if(WIN32)
		target_link_libraries(video_smoke PRIVATE mf mfplat mfreadwrite mfuuid ole32 propsys shlwapi)
	endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/RigVideoTools.cmake")
