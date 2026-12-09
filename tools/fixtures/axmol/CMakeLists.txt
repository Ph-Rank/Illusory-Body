cmake_minimum_required(VERSION 3.22...4.2)
set(APP_NAME VnAxmolFixture)
project(${APP_NAME} LANGUAGES C CXX)

if(NOT WIN32 OR NOT DEFINED ENV{AX_ROOT})
  message(FATAL_ERROR "Use the verified Windows Axmol SDK and set a process-local AX_ROOT")
endif()

file(TO_CMAKE_PATH "$ENV{AX_ROOT}" _AX_ROOT)
list(APPEND CMAKE_MODULE_PATH "${_AX_ROOT}/cmake/Modules")
include(AXBuildSet)

add_subdirectory("${_AX_ROOT}/core" "${ENGINE_BINARY_PATH}/axmol/core")
add_executable(${APP_NAME} WIN32 Fixture.cpp)
target_link_libraries(${APP_NAME} PRIVATE axmol)
target_compile_features(${APP_NAME} PRIVATE cxx_std_20)
set_target_properties(${APP_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/${APP_NAME}")
target_link_options(${APP_NAME} PRIVATE "/STACK:4194304")
# Copy shader assets to the fixture directory so it also works on an exFAT project drive.
add_custom_command(TARGET ${APP_NAME} POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E copy_directory "${AXSLCC_OUT_DIR}" "$<TARGET_FILE_DIR:${APP_NAME}>/axslc"
  VERBATIM)
ax_sync_target_dlls(${APP_NAME})
ax_setup_app_props(${APP_NAME})
