include(CTest)

set(CMAKE_INCLUDE_CURRENT_DIR ON)
set(CMAKE_AUTOMOC ON)

set(LMMS_TESTS
	src/core/ArrayVectorTest.cpp
	src/core/AudioBufferTest.cpp
	src/core/AutomatableModelTest.cpp
	src/core/MathTest.cpp
	src/core/MidiPortTest.cpp
	src/core/ProjectVersionTest.cpp
	src/core/RelativePathsTest.cpp
	src/core/TimelineTest.cpp
	src/tracks/AutomationTrackTest.cpp
)

if(LMMS_BUILD_APPLE)
	list(APPEND LMMS_TESTS src/core/MidiAppleTest.cpp)
endif()

if(LMMS_HAVE_CONTROL_SOCKET)
	list(APPEND LMMS_TESTS
		src/core/ControlApiTest.cpp
		src/core/ControlServerTest.cpp
	)
endif()

foreach(LMMS_TEST_SRC IN LISTS LMMS_TESTS)
	# TODO CMake 3.20: Use cmake_path
	get_filename_component(LMMS_TEST_NAME ${LMMS_TEST_SRC} NAME_WE)

	add_executable(${LMMS_TEST_NAME} ${LMMS_TEST_SRC})
	add_test(NAME ${LMMS_TEST_NAME} COMMAND ${LMMS_TEST_NAME})

	# TODO CMake 3.12: Propagate usage requirements by linking to lmmsobjs
	target_include_directories(${LMMS_TEST_NAME} PRIVATE $<TARGET_PROPERTY:lmmsobjs,INCLUDE_DIRECTORIES>)

	target_static_libraries("${LMMS_TEST_NAME}" PRIVATE lmmsobjs)
	target_link_libraries(${LMMS_TEST_NAME} PRIVATE
		${QT_LIBRARIES}
		${QT_QTTEST_LIBRARY}
	)

	target_compile_features(${LMMS_TEST_NAME} PRIVATE cxx_std_20)
	target_compile_definitions(${LMMS_TEST_NAME} PRIVATE LMMS_TESTING)
endforeach()

# AUTOMOC must see the header of the fake MIDI client
target_sources(MidiPortTest PRIVATE src/core/FakeMidiClient.h)

if(LMMS_HAVE_CONTROL_SOCKET)
	# ControlApiTest loads the real plugins from the build tree: TripleOscillator,
	# and every instrument plugin for the knob path test.
	# The plugins find the LMMS symbols in the test executable.
	get_property(PLUGINS_BUILT GLOBAL PROPERTY PLUGINS_BUILT)
	target_sources(ControlApiTest PRIVATE src/core/FakeMidiClient.h)
	add_dependencies(ControlApiTest ${PLUGINS_BUILT})
	if(LMMS_HAVE_CMT)
		# The LADSPA libraries are not in PLUGINS_BUILT. The effect tests load an effect from CMT.
		add_dependencies(ControlApiTest cmt)
		target_compile_definitions(ControlApiTest PRIVATE LMMS_TEST_CMT)
	endif()
	# The knob table test loads the German translation
	target_compile_definitions(ControlApiTest PRIVATE LMMS_TEST_LOCALE_DIR="${CMAKE_SOURCE_DIR}/data/locale")
	if(TARGET de.qm)
		add_dependencies(ControlApiTest de.qm)
	endif()
	set_target_properties(ControlApiTest PROPERTIES ENABLE_EXPORTS ON)
	set_tests_properties(ControlApiTest PROPERTIES
		ENVIRONMENT "LMMS_PLUGIN_DIR=${CMAKE_BINARY_DIR}/plugins"
	)
	if(LMMS_HAVE_WEAKCARLA)
		# The Carla plugins link to the dummy Carla library, which cannot make a Carla instrument
		target_compile_definitions(ControlApiTest PRIVATE LMMS_TEST_DUMMY_CARLA)
	endif()
endif()
