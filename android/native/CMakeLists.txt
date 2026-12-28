add_library(pspc SHARED
	${CMAKE_SOURCE_DIR}/src/android/pspc_jni.cpp
)
target_include_directories(pspc PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(pspc PRIVATE pspc_runtime pspc_game_library pspc_common android log)
