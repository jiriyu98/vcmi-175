set(jaxAI_SRCS
		JaxAI.cpp
)

set(jaxAI_HEADERS
		StdInc.h

		JaxAI.h
)

if(NOT ENABLE_STATIC_LIBS)
	list(APPEND jaxAI_SRCS main.cpp StdInc.cpp)
endif()
assign_source_group(${jaxAI_SRCS} ${jaxAI_HEADERS})

if(ENABLE_STATIC_LIBS)
	add_library(JaxAI STATIC ${jaxAI_SRCS} ${jaxAI_HEADERS})
else()
	add_library(JaxAI SHARED ${jaxAI_SRCS} ${jaxAI_HEADERS})
	install(TARGETS JaxAI RUNTIME DESTINATION ${AI_LIB_DIR} LIBRARY DESTINATION ${AI_LIB_DIR})
endif()

target_link_libraries(JaxAI PRIVATE vcmi)
target_include_directories(JaxAI PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

vcmi_set_output_dir(JaxAI "AI")
enable_pch(JaxAI)
