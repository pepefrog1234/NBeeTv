# 語音模組的測試。沒有把編解碼器編進來時（預設），只檢查空殼的行為。
find_package(Threads REQUIRED)
function(nbtv_voice_test target name)
  add_executable(${target} test_${name}.cpp)
  target_link_libraries(${target} PRIVATE nbtvvoice nbtvcore nbtvsim Threads::Threads)
  target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/core/src ${PROJECT_SOURCE_DIR}/core/tests ${PROJECT_SOURCE_DIR}/tools)
  target_compile_definitions(${target} PRIVATE
    NBTV_TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/core/tests/data"
    NBTV_MODEL_DIR="${PROJECT_SOURCE_DIR}/models"
    NBTV_VOICE_SAMPLE="${NBTV_VOICE_SAMPLE}")
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  add_test(NAME ${name} COMMAND ${target})
endfunction()
nbtv_voice_test(test_voice voice)
nbtv_voice_test(nbtv_test_pause pause)
nbtv_voice_test(nbtv_test_follow follow)
if(NBTV_VOICE)
  nbtv_voice_test(nbtv_test_nora nora)
  nbtv_voice_test(nbtv_test_voice_id voice_id)
  target_link_libraries(nbtv_test_voice_id PRIVATE nbtvnora)
endif()
# 編解碼器編進來時要一兩分鐘：ctest --parallel 早一點開始跑它（見 core/tests/CMakeLists.txt 的 COST）
set_tests_properties(voice PROPERTIES COST 100)
