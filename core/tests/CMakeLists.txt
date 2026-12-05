# 測試可以直接看核心內部的標頭（core/src）。
# 執行緒：test_link 把可能卡住的接收機放在另一條執行緒跑，等不到就算失敗。
find_package(Threads REQUIRED)

# PARTS n：整個測試要很久時分成 n 份登記（名稱後面加 _1 … _n），ctest 可以一起跑；
# 測試程式收到「k/n」只跑第 k 份（怎麼分見 test_link.cpp 的 main）。
function(nbtv_add_test name)
  cmake_parse_arguments(ARG "" "PARTS" "" ${ARGN})
  add_executable(test_${name} test_${name}.cpp)
  target_link_libraries(test_${name} PRIVATE nbtvcore nbtvsim Threads::Threads)
  target_include_directories(test_${name} PRIVATE ${PROJECT_SOURCE_DIR}/core/src ${PROJECT_SOURCE_DIR}/tools)
  target_compile_definitions(test_${name} PRIVATE
    NBTV_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
    NBTV_MODEL_DIR="${PROJECT_SOURCE_DIR}/models")
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_${name} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  if(ARG_PARTS)
    foreach(part RANGE 1 ${ARG_PARTS})
      add_test(NAME ${name}_${part} COMMAND test_${name} ${part}/${ARG_PARTS})
    endforeach()
  else()
    add_test(NAME ${name} COMMAND test_${name})
  endif()
endfunction()

nbtv_add_test(modes)
nbtv_add_test(mode_family)
nbtv_add_test(bits)
nbtv_add_test(frame)
nbtv_add_test(hq_recover)
nbtv_add_test(kernels)
nbtv_add_test(learned)
nbtv_add_test(merge)
nbtv_add_test(link PARTS 4)
nbtv_add_test(duplex)
nbtv_add_test(c_api)

if(TARGET nbtv_icom_lan)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_executable(test_icom_lan_client test_icom_lan_client.cpp)
    target_link_libraries(test_icom_lan_client PRIVATE nbtv_icom_lan)
    add_test(NAME icom_lan COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_icom_lan.py"
             --client $<TARGET_FILE:test_icom_lan_client>)
  endif()
endif()

# 在有專用卷積核心的平台也驗證通用路徑。零件測試用單執行緒，PyTorch 對照則用預設執行緒數。
# learned_generic 只做和卷積核心有關的那幾項（每個模型都和 PyTorch 對照；見 test_learned.cpp 的 main），
# 收發、幀、兩個模型一起用……那些和用哪一種核心無關，learned 已經用這個平台自己的核心跑過了。
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64|arm64|ARM64|aarch64|AARCH64)$")
  add_test(NAME kernels_generic COMMAND test_kernels)
  set_tests_properties(kernels_generic PROPERTIES ENVIRONMENT "NBTV_KERNEL=generic;NBTV_THREADS=1")
  add_test(NAME learned_generic COMMAND test_learned kernels)
  set_tests_properties(learned_generic PROPERTIES ENVIRONMENT "NBTV_KERNEL=generic" COST 150)
endif()

# ctest --parallel 先開始跑久的，最後才不會剩一項長的自己在跑。數字是 CI 的機器上大約幾秒，只看相對大小；
# 同一個建置目錄跑過一次之後，ctest 改用它自己記下的時間。
set_tests_properties(learned PROPERTIES COST 300)
set_tests_properties(link_1 link_2 link_3 link_4 PROPERTIES COST 200)
set_tests_properties(c_api PROPERTIES COST 180)
set_tests_properties(merge PROPERTIES COST 100)
set_tests_properties(duplex PROPERTIES COST 60)
