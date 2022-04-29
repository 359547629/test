cmake_minimum_required (VERSION 2.6)
project(mytest)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -g")

set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS} -O0 -ggdb -Wall")
set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS} -O2 -DNDEBUG -Wall")

aux_source_directory(./nd_core ND_CORE_SOURCES)

include_directories(./nd_core)

include_directories(../libevent/include ../libevent/build/include)
link_directories( ${CMAKE_CURRENT_SOURCE_DIR}/../libevent/build/lib )

set(
    COMMON_SOURCES
    "my_protocol.c"
    "my_tools.c"
)

if (WIN32)
	set(COMMON_SOURCES ${COMMON_SOURCES} getopt.c)
	MESSAGE( STATUS "COMMON_SOURCES = ${COMMON_SOURCES}\n")
endif()

add_executable(tcp_s tcp_s.c ${ND_CORE_SOURCES} ${COMMON_SOURCES})
add_executable(tcp_c tcp_c.c ${ND_CORE_SOURCES} ${COMMON_SOURCES})
add_executable(udp_c udp_c.c ${ND_CORE_SOURCES} ${COMMON_SOURCES})
add_executable(udp_s udp_s.c ${ND_CORE_SOURCES} ${COMMON_SOURCES})

if (WIN32)
	target_link_libraries(tcp_s event)
	target_link_libraries(tcp_c event)
elseif(APPLE)
	target_link_libraries(tcp_s pthread event)
	target_link_libraries(tcp_c pthread event)
else()
	target_link_libraries(tcp_s pthread event)
	target_link_libraries(tcp_c pthread event)
endif()



# build xquic_s, xquic_c
if(BUILD_XQUIC_TEST)

#bbr2
ADD_DEFINITIONS(-DXQC_ENABLE_BBR2=1)

	if(NOT XQUIC_PATH)
		set(XQUIC_PATH
			../xquic
		)
	endif()

	if(NOT XQUIC_INC_PATH)
		set(XQUIC_INC_PATH
			${XQUIC_PATH}/include
		)
	endif()

	if(NOT XQUIC_LIB_PATH)
		set(XQUIC_LIB_PATH
			${XQUIC_PATH}/lib/libxquic.so
		)
	endif()

	MESSAGE( STATUS "XQUIC_INC_PATH = ${XQUIC_INC_PATH}\n")
	MESSAGE( STATUS "XQUIC_LIB_PATH = ${XQUIC_LIB_PATH}\n")

	include_directories(${XQUIC_INC_PATH})
	link_directories( /usr/local/lib )
	link_directories( ${CMAKE_CURRENT_SOURCE_DIR}/../xquic/build )
	
	add_executable(xquic_s xquic_s.c ${ND_CORE_SOURCES} ${COMMON_SOURCES})
	add_executable(xquic_c xquic_c.c ${ND_CORE_SOURCES} ${COMMON_SOURCES})

	target_link_libraries(xquic_s pthread event ${XQUIC_LIB_PATH} "-ldl" -lm)
	target_link_libraries(xquic_c pthread event ${XQUIC_LIB_PATH} "-ldl" -lm)
endif()
