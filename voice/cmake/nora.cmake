# Each adapter compiles its own copy of the upstream receiver and supplies one
# verified, embedded weight file, so no installation-time data path is needed.
add_library(nbtvnora STATIC)
set_target_properties(nbtvnora PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
if(MSVC)
  target_compile_definitions(nbtvnora PRIVATE restrict=__restrict _CRT_SECURE_NO_WARNINGS)
  target_compile_options(nbtvnora PRIVATE /fp:fast)
elseif(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  # Follow the upstream DSP build flags without changing NBeeTV's floating point settings.
  target_compile_options(nbtvnora PRIVATE -O3 -ffast-math)
endif()
if(UNIX AND NOT APPLE)
  target_link_libraries(nbtvnora PRIVATE m)
endif()

function(nbtv_add_vocoder codec sha256)
  set(dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../third_party/${codec}")
  set(adapter "${CMAKE_CURRENT_BINARY_DIR}/${codec}_adapter.c")
  set(weights "${CMAKE_CURRENT_BINARY_DIR}/${codec}_weights.c")
  set(embed "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/embed_weights.cmake")
  configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/nora_adapter.c.in" "${adapter}" @ONLY)
  add_custom_command(OUTPUT "${weights}"
    COMMAND "${CMAKE_COMMAND}" "-DINPUT=${dir}/${codec}.bin" "-DOUTPUT=${weights}"
            "-DNAME=${codec}" "-DSHA256=${sha256}" -P "${embed}"
    DEPENDS "${dir}/${codec}.bin" "${embed}" "${CMAKE_CURRENT_FUNCTION_LIST_FILE}"
    VERBATIM)
  target_sources(nbtvnora PRIVATE "${adapter}" "${weights}")
  target_include_directories(nbtvnora PUBLIC "${dir}")
endfunction()

nbtv_add_vocoder(nora     bb8011b88d141eff438d658d1449bb492ee36a0eb068b167cccff1e56512c124)
nbtv_add_vocoder(nora2    f0582a627f22b99bd21629b6e9443be68f3c33dcb920acb25cd5d50af082ffe6)
nbtv_add_vocoder(mondrian 0ed4159a40a8af90926457c9a92584faaeaee7702bd1ce63cf22bf018a75a9aa)
target_link_libraries(nbtvvoice PRIVATE nbtvnora)
