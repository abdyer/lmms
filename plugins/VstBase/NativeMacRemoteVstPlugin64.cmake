IF(LMMS_BUILD_APPLE)
	# Build the host for the same architectures and macOS version as LMMS.
	# A list such as "arm64;x86_64" must not split into many arguments, so
	# use "|" as the list separator.
	string(REPLACE ";" "|" MAC_HOST_ARCHITECTURES "${CMAKE_OSX_ARCHITECTURES}")
	ExternalProject_Add(NativeMacRemoteVstPlugin64
		"${EXTERNALPROJECT_ARGS}"
		LIST_SEPARATOR "|"
		CMAKE_ARGS
			"${EXTERNALPROJECT_CMAKE_ARGS}"
			"-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
			"-DCMAKE_OSX_ARCHITECTURES=${MAC_HOST_ARCHITECTURES}"
			"-DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
			"-DCMAKE_OSX_SYSROOT=${CMAKE_OSX_SYSROOT}"
	)
	INSTALL(PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/../NativeMacRemoteVstPlugin64" DESTINATION "${PLUGIN_DIR}")
ENDIF()
