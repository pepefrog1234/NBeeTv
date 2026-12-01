# 測試可以直接看核心內部的標頭（core/src）。
# 執行緒：test_link 把可能卡住的接收機放在另一條執行緒跑，等不到就算失敗。
find_package(Threads REQUIRED)

function(nbtv_add_test name)
  add_executable(test_${name} test_${name}.cpp)
  target_link_libraries(test_${name} PRIVATE nbtvcore nbtvsim Threads::Threads)
  target_include_directories(test_${name} PRIVATE ${PROJECT_SOURCE_DIR}/core/src ${PROJECT_SOURCE_DIR}/tools)
  target_compile_definitions(test_${name} PRIVATE
    NBTV_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
    NBTV_MODEL_DIR="${PROJECT_SOURCE_DIR}/models")
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_${name} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  add_test(NAME ${name} COMMAND test_${name})
endfunction()

nbtv_add_test(modes)
nbtv_add_test(mode_family)
nbtv_add_test(bits)
nbtv_add_test(frame)
nbtv_add_test(hq_recover)
nbtv_add_test(kernels)
nbtv_add_test(learned)
nbtv_add_test(merge)
nbtv_add_test(link)
nbtv_add_test(duplex)
nbtv_add_test(c_api)

# 在有專用卷積核心的平台也驗證通用路徑。零件測試用單執行緒，PyTorch 對照則用預設執行緒數。
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64|arm64|ARM64|aarch64|AARCH64)$")
  add_test(NAME kernels_generic COMMAND test_kernels)
  set_tests_properties(kernels_generic PROPERTIES ENVIRONMENT "NBTV_KERNEL=generic;NBTV_THREADS=1")
  add_test(NAME learned_generic COMMAND test_learned)
  set_tests_properties(learned_generic PROPERTIES ENVIRONMENT "NBTV_KERNEL=generic")
endif()
